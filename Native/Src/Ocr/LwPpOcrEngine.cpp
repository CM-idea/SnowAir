#include "pch.h"
#include "LwPpOcrEngine.h"
#include "lw_infer.h"          // lw.PPOCR.C 的公开 C ABI（头文件原样引入，见其 MIT 许可）
#include "OcrPackVariant.h"
#include "PluginPaths.h"
#include "../Util.h"

#include <mutex>
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>
#include <intrin.h>

namespace {

// 识别置信度下限：低于它的行整行丢弃（对齐 PP-OCR 官方后处理的 drop_score=0.5）
constexpr float kMinScore = 0.5f;

// 输出容量上限：运行时返回的容量/行数来自外部 DLL，不能直接当作可信值使用。
constexpr uint32_t kMaxLineCapacity = 8192;
constexpr uint64_t kMaxTextCapacity = 16ull * 1024 * 1024;
constexpr size_t kMaxImagePixels = 64ull * 1024 * 1024;
constexpr float kMaxOcrCoordinate = 1.0e6f;

// 离线运行时的 x64 DET 后端要求 AVX2 + FMA。缺少这些指令集的 CPU/虚拟机上
// 执行会触发非法指令，必须在加载 DLL 和推理之前检查。
bool cpuSupportsPpOcr()
{
    int regs[4]{};
    __cpuid(regs, 0);
    if (regs[0] < 7) return false;
    __cpuid(regs, 1);
    const bool osxsave = (regs[2] & (1u << 27)) != 0;
    const bool avx = (regs[2] & (1u << 28)) != 0;
    const bool fma = (regs[2] & (1u << 12)) != 0;
    if (!osxsave || !avx || !fma) return false;
    const unsigned long long xcr0 = _xgetbv(0);
    if ((xcr0 & 0x6ull) != 0x6ull) return false;
    __cpuidex(regs, 7, 0);
    return (regs[1] & (1u << 5)) != 0;   // AVX2
}

// 引擎与 DLL 都是进程级单例：OCR 会在后台线程被调用，故全程加锁
std::mutex g_mtx;
HMODULE g_mod{ nullptr };
lw_ocr* g_ocr{ nullptr };
// 引擎在原生代码里崩过一次（访问冲突被下面兜住）：它的内部状态已经不可信。
// 之后再调用一律直接返回错误，也不再走 free/FreeLibrary —— 对一个已经崩坏的引擎
// 再做析构同样是踩雷。重启程序即可恢复。
std::atomic<bool> g_poisoned{ false };

// 输出缓冲：容量按 lw_ocr_get_info 报的上限一次性分配，之后复用（不随识别次数增长）
std::vector<lw_ocr_line> g_lines;
std::vector<char> g_text;
std::vector<BYTE> g_bgr;   // BGRA → BGR 的转换缓冲

// lw.PPOCR.C 导出符号（C ABI v1）
struct Api {
	decltype(&lw_ocr_create) create{ nullptr };
	decltype(&lw_ocr_free) free_{ nullptr };
	decltype(&lw_ocr_get_info) getInfo{ nullptr };
	decltype(&lw_ocr_run_bgr_u8) run{ nullptr };
	decltype(&lw_ocr_options_init) optionsInit{ nullptr };
	decltype(&lw_ocr_info_init) infoInit{ nullptr };
	decltype(&lw_ocr_result_init) resultInit{ nullptr };
	decltype(&lw_error_init) errorInit{ nullptr };
	decltype(&lw_status_string) statusString{ nullptr };
};
Api g_api;

// —— 原生推理调用的隔离边界 ——
// 访问冲突是 SEH，C++ 的 try/catch 抓不到；不兜住的话一次越界就把整个进程带走。
// 兜的位置必须在**持锁函数的下层**：SEH 不会展开中间帧，若把 __try 放在锁的外面，
// recognize 里的 lock_guard 就析构不到，互斥量永久卡死（之后每次识别都会挂住）。
// 这里只传 POD，函数里没有任何需要析构的对象。
struct NativeRunArgs {
	lw_ocr* ocr;
	const uint8_t* bgr;
	uint64_t bgrSize;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	lw_ocr_line* lines;
	uint32_t lineCapacity;
	char* text;
	uint64_t textCapacity;
	lw_ocr_result* result;
	lw_error* error;
};

lw_status callNativeRun(NativeRunArgs* a)
{
	__try {
		return g_api.run(a->ocr, a->bgr, a->bgrSize, a->width, a->height, a->stride,
			a->lines, a->lineCapacity, a->text, a->textCapacity, a->result, a->error);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		return static_cast<lw_status>(-1);   // 约定：-1 = 原生引擎崩溃
	}
}

std::wstring utf8ToW(const char* s, size_t len)
{
	if (!s || len == 0) return {};
	const int n = MultiByteToWideChar(CP_UTF8, 0, s, (int)len, nullptr, 0);
	if (n <= 0) return {};
	std::wstring out((size_t)n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s, (int)len, out.data(), n);
	return out;
}

std::wstring errText(lw_status st, const lw_error& e)
{
	std::wstring out = g_api.statusString ? utf8ToW(g_api.statusString(st), strlen(g_api.statusString(st))) : L"";
	const std::wstring msg = utf8ToW(e.message, strnlen(e.message, LW_ERROR_MESSAGE_CAPACITY));
	if (!msg.empty()) out += out.empty() ? msg : (L"：" + msg);
	return out.empty() ? L"未知错误" : out;
}

// 当前生效的档位（设置里选的是哪个就用哪个；没装则退到另一个已装档位）
OcrPackVariant g_variant{ OcrPackVariant::Small };
// 引擎里实际加载的档位：与 g_variant 不一致时释放重建
OcrPackVariant g_loadedVariant{ OcrPackVariant::Small };

bool modelsReady(OcrPackVariant v)
{
	std::error_code ec;
	const auto dir = PluginPaths::ocrModels() / OcrPack::folderName(v);
	for (const wchar_t* name : { L"det.lwm", L"cls.lwm", L"rec.lwm", L"ppocr_keys.txt" }) {
		const auto p = dir / name;
		if (!std::filesystem::is_regular_file(p, ec)) return false;
		if (std::filesystem::file_size(p, ec) == 0) return false;
	}
	return true;
}

OcrPackVariant resolveVariant()
{
	auto* s = Setting::get();
	const OcrPackVariant want = OcrPack::clampVariant(s ? s->getOcrPackVariant() : 0);
	if (modelsReady(want)) return want;
	// 用户删除了所选档位：回退到另一档，避免整个 OCR 直接不可用
	const OcrPackVariant other = want == OcrPackVariant::Small ? OcrPackVariant::Tiny : OcrPackVariant::Small;
	if (modelsReady(other)) return other;
	return want;
}

std::filesystem::path modelsDir()
{
	return PluginPaths::ocrModels() / OcrPack::folderName(g_variant);
}

bool isCjkChar(wchar_t c)
{
	return (c >= 0x3000 && c <= 0x303F) || (c >= 0x3040 && c <= 0x30FF)
		|| (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF)
		|| (c >= 0xFF00 && c <= 0xFFEF);
}

// 检测框把"图标 + 中文标签"并在了一行时（侧栏条目很常见），用像素列找图标与文字之间的空白。
// 做法：以框最外一圈的中位亮度当底色（深底浅字/浅底深字都适用），逐列数墨迹像素；
// 行首第一簇墨迹与其后内容之间若有一段明显空白，就把这段空白之后的起点当成真正的文字起点。
// 正常字间距只有 1~3px，而图标与标签之间通常是 0.5 行高以上。
// 返回 true 时 textStartX = 文字实际开始的列（绝对坐标）。
bool findLeadingIconGap(const BYTE* bgr, int imgW, int imgH,
	int x0, int y0, int x1, int y1, int& textStartX, int& gapW, int& clusterW)
{
	x0 = std::clamp(x0, 0, imgW - 1);
	y0 = std::clamp(y0, 0, imgH - 1);
	x1 = std::clamp(x1, x0 + 1, imgW);
	y1 = std::clamp(y1, y0 + 1, imgH);
	const int bw = x1 - x0, bh = y1 - y0;
	if (bw < 8 || bh < 6) return false;

	auto gray = [&](int x, int y) -> int {
		const BYTE* p = bgr + ((size_t)y * imgW + x) * 3;
		return (p[2] * 299 + p[1] * 587 + p[0] * 114) / 1000;
	};
	std::vector<int> border;
	border.reserve((size_t)(bw + bh) * 2);
	for (int x = x0; x < x1; ++x) { border.push_back(gray(x, y0)); border.push_back(gray(x, y1 - 1)); }
	for (int y = y0; y < y1; ++y) { border.push_back(gray(x0, y)); border.push_back(gray(x1 - 1, y)); }
	std::nth_element(border.begin(), border.begin() + border.size() / 2, border.end());
	const int bg = border[border.size() / 2];

	std::vector<int> cols((size_t)bw, 0);
	for (int y = y0; y < y1; ++y) {
		for (int x = x0; x < x1; ++x) {
			if (std::abs(gray(x, y) - bg) > 40) ++cols[(size_t)(x - x0)];
		}
	}

	int first = -1;
	for (int c = 0; c < bw; ++c) if (cols[(size_t)c] > 0) { first = c; break; }
	if (first < 0) return false;

	// 图标本身可能是两三笔、甚至像齿轮那样有多个大缺口，不能"遇到第一个大缝就当图标结束"。
	// 做法：在框左侧 45% 里找**最宽的空白**，只有它左侧那一簇的宽度像图标（0.55~1.35 行高）
	// 且右侧还接着一段像正文的墨迹时，才把这里当图标与文字的分界。
	const int bigGap = std::max(3, (int)std::lround(bh * 0.36f));
	const int searchEnd = std::min(bw - 1, first + (int)std::lround(bw * 0.45f));
	int gapStart = -1, gapLen = 0;
	for (int c = first; c <= searchEnd; ++c) {
		if (cols[(size_t)c] > 0) continue;
		const int s = c;
		while (c < bw && cols[(size_t)c] == 0) ++c;
		if (c - s > gapLen) { gapLen = c - s; gapStart = s; }
	}
	if (gapStart < 0 || gapLen < bigGap) return false;
	const int leftClusterW = gapStart - first;
	if (leftClusterW < (int)std::lround(bh * 0.55f) || leftClusterW > (int)std::lround(bh * 1.35f))
		return false;
	int n = gapStart;
	while (n < bw && cols[(size_t)n] == 0) ++n;
	if (n >= bw) return false;   // 整个框只有一簇：没有可切的东西
	if (bw - n < (int)std::lround(bh * 1.2f)) return false;   // 右侧太短：多半不是正文

	textStartX = x0 + n;
	gapW = gapLen;
	clusterW = gapStart - first;
	return true;
}


// 加载 lw_ppocr_c.dll 并绑定符号。已加载则直接返回
bool loadModule(std::wstring& err)
{
	if (g_mod) return true;
	const auto dll = PluginPaths::ocrRuntime(OcrPackVariant::Tiny) / L"lw_ppocr_c.dll";
	std::error_code ec;
	if (!std::filesystem::is_regular_file(dll, ec)) {
		err = L"PP-OCRv6 运行时未安装，请到「插件集成」下载";
		return false;
	}
	HMODULE mod = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!mod) {
		const DWORD loadError = GetLastError();
		err = L"lw_ppocr_c.dll 加载失败（错误码 " + std::to_wstring(loadError)
			+ L"，可能缺少 Universal C Runtime 或同目录运行库）";
		return false;
	}
	auto sym = [mod](const char* name) { return GetProcAddress(mod, name); };
	g_api.create = (decltype(g_api.create))sym("lw_ocr_create");
	g_api.free_ = (decltype(g_api.free_))sym("lw_ocr_free");
	g_api.getInfo = (decltype(g_api.getInfo))sym("lw_ocr_get_info");
	g_api.run = (decltype(g_api.run))sym("lw_ocr_run_bgr_u8");
	g_api.optionsInit = (decltype(g_api.optionsInit))sym("lw_ocr_options_init");
	g_api.infoInit = (decltype(g_api.infoInit))sym("lw_ocr_info_init");
	g_api.resultInit = (decltype(g_api.resultInit))sym("lw_ocr_result_init");
	g_api.errorInit = (decltype(g_api.errorInit))sym("lw_error_init");
	g_api.statusString = (decltype(g_api.statusString))sym("lw_status_string");
	if (!g_api.create || !g_api.free_ || !g_api.getInfo || !g_api.run || !g_api.optionsInit
		|| !g_api.infoInit || !g_api.resultInit || !g_api.errorInit) {
		FreeLibrary(mod);
		err = L"lw_ppocr_c.dll 导出符号不匹配（需要 lw.PPOCR.C 1.x 的 C ABI v1）";
		return false;
	}
	g_mod = mod;
	return true;
}

// 建引擎（已建则直接返回）。det/cls/rec 用官方的 .lwm 权重，字典是 ppocr_keys.txt
bool ensureEngine(std::wstring& err)
{
	// 档位跟着设置走（设置里切了档位 → 放掉旧引擎重建）
	g_variant = resolveVariant();
	if (g_ocr && g_variant != g_loadedVariant) {
		LwPpOcrEngine::release();
	}
	if (g_ocr) return true;
	if (!loadModule(err)) return false;

	const auto dir = modelsDir();
	const auto det = dir / L"det.lwm";
	const auto cls = dir / L"cls.lwm";
	const auto rec = dir / L"rec.lwm";
	const auto dict = dir / L"ppocr_keys.txt";
	std::error_code ec;
	for (const auto& p : { det, cls, rec, dict }) {
		if (!std::filesystem::is_regular_file(p, ec)) {
			err = L"PP-OCRv6 模型文件缺失（" + p.filename().wstring() + L"），请到「插件集成」重新下载";
			return false;
		}
	}

	lw_ocr_options options;
	g_api.optionsInit(&options);
	// 方向分类阈值：默认值偏高（约 0.9），"竖排但置信度中等"的整列会被判成 0°、不做 180° 翻转，
	// 识别结果直接变成乱码（实测 539×730 日文里有一列被认成"十1"）。0.7 能把这类列翻正，
	// 横排文本的分类置信度通常接近 1.0，不受影响。
	options.classifier_threshold = 0.7f;
	// REC 动态宽度上限。只限制最长行，短行仍按自身宽度算、不受影响；
	// 压到 640 会把长行水平压扁（867px 宽的英文行实测识别成乱码、置信度 0.39 被整行丢弃）。
	options.recognizer.target_width = 3200;
	// worker_count 留 0 = 平台默认（按 CPU 上限 8）：截图选区一般只有几行，够用；
	// 想更省内存可以在这里设 1（实测峰值 103MB → 约 84MB），代价是多行的识别慢一些。

	const std::string sDet = Ling::Util::convertToStr(det.wstring());
	const std::string sCls = Ling::Util::convertToStr(cls.wstring());
	const std::string sRec = Ling::Util::convertToStr(rec.wstring());
	const std::string sDict = Ling::Util::convertToStr(dict.wstring());

	lw_error error;
	g_api.errorInit(&error);
	const lw_status st = g_api.create(sDet.c_str(), sCls.c_str(), sRec.c_str(), sDict.c_str(),
		&options, &g_ocr, &error);
	if (st != LW_STATUS_OK || !g_ocr) {
		g_ocr = nullptr;
		err = L"PP-OCRv6 引擎初始化失败：" + errText(st, error);
		return false;
	}

	lw_ocr_info info;
	g_api.infoInit(&info);
	if (g_api.getInfo(g_ocr, &info) != LW_STATUS_OK
		|| info.max_line_capacity == 0 || info.max_line_capacity > kMaxLineCapacity
		|| info.max_text_capacity == 0 || info.max_text_capacity > kMaxTextCapacity) {
		err = L"PP-OCRv6 输出容量无效";
		g_api.free_(g_ocr);
		g_ocr = nullptr;
		return false;
	}
	g_lines.assign(info.max_line_capacity, lw_ocr_line{});
	g_text.assign((size_t)info.max_text_capacity, 0);
	g_loadedVariant = g_variant;
	return true;
}

} // namespace

bool LwPpOcrEngine::isInstalled()
{
	std::error_code ec;
	if (!std::filesystem::is_regular_file(
		PluginPaths::ocrRuntime(OcrPackVariant::Tiny) / L"lw_ppocr_c.dll", ec))
		return false;
	return modelsReady(OcrPackVariant::Tiny) || modelsReady(OcrPackVariant::Small);
}

OcrResult LwPpOcrEngine::recognize(int w, int h, const BYTE* bgra)
{
	OcrResult r;
	r.engineUsed = OcrEngineKind::PpOcrV6;
	if (w <= 0 || h <= 0 || !bgra) {
		r.error = L"图片为空";
		return r;
	}
	if (!cpuSupportsPpOcr()) {
		r.error = L"当前 CPU 不支持 AVX2/FMA，离线 OCR 无法运行；请改用系统 OCR 或更换运行环境";
		r.engineUnavailable = true;
		return r;
	}

	if (g_poisoned.load(std::memory_order_relaxed)) {
		r.error = L"OCR 引擎此前崩溃过，已停用；重启软件后可恢复";
		r.engineUnavailable = true;
		return r;
	}

	std::lock_guard<std::mutex> lock(g_mtx);
	std::wstring err;
	if (!ensureEngine(err)) {
		r.error = err;
		r.engineUnavailable = true;   // 未安装 / 初始化失败：可以交给兜底引擎
		return r;
	}
	// 推理层面的失败（运行时报错、容量上限）同样是「引擎不可用」，与「没认出字」分开记
	bool engineFailed = false;

	// 原始识别行（原图坐标，尚未做置信度过滤）
	struct RawLine {
		std::wstring text;
		float score{ 0.f };
		float x{ 0.f }, y{ 0.f }, w{ 0.f }, h{ 0.f };
		bool vertical{ false };
		// 倾斜行：检测框四点（原图坐标，左上→右上→右下→左下）与真实行尺寸。
		// 书页拍照、贴纸旋转这类场景检测框是斜的，包围盒（x/y/w/h）会被角度撑高，
		// 叠加层靠 quad 还原角度，才能把背景和文字一起转回原位。
		bool rotated{ false };
		float quadX[4]{}, quadY[4]{};
		float angle{ 0.f };           // 弧度，屏幕坐标正值 = 向右下倾斜
		float lineW{ 0.f }, lineH{ 0.f };   // 基线长度 / 行厚（原图坐标）
	};

	// 把一张 BGRA（可能是放大后的图）跑一遍，坐标按 invScale 除回原图空间
	auto runOnce = [&](const BYTE* src, int sw, int sh, float invScale,
		std::wstring& error) -> std::vector<RawLine> {
		std::vector<RawLine> out;
		const size_t pixels = (size_t)sw * (size_t)sh;
		if (sw <= 0 || sh <= 0 || pixels > kMaxImagePixels) {
			error = L"PP-OCRv6 输入尺寸超出限制";
			engineFailed = true;
			return {};
		}
		g_bgr.resize(pixels * 3);
		for (size_t i = 0; i < pixels; ++i) {
			g_bgr[i * 3 + 0] = src[i * 4 + 0];
			g_bgr[i * 3 + 1] = src[i * 4 + 1];
			g_bgr[i * 3 + 2] = src[i * 4 + 2];
		}

		for (int attempt = 0; attempt < 2; ++attempt) {
			lw_ocr_result res;
			g_api.resultInit(&res);
			lw_error e;
			g_api.errorInit(&e);
			NativeRunArgs args{
				.ocr = g_ocr,
				.bgr = g_bgr.data(),
				.bgrSize = (uint64_t)g_bgr.size(),
				.width = (uint32_t)sw,
				.height = (uint32_t)sh,
				.stride = (uint32_t)sw * 3u,
				.lines = g_lines.data(),
				.lineCapacity = (uint32_t)g_lines.size(),
				.text = g_text.data(),
				.textCapacity = (uint64_t)g_text.size(),
				.result = &res,
				.error = &e,
			};
			const lw_status st = callNativeRun(&args);
			if (st == static_cast<lw_status>(-1)) {
				// 原生引擎在推理里崩了：进程还活着，但引擎内部状态已经不可信。
				// 标记作废，之后的调用直接失败（由 OcrService 换系统 OCR 兜底），
				// 也不再对它做 free/FreeLibrary。
				g_poisoned.store(true, std::memory_order_relaxed);
				g_ocr = nullptr;
				error = L"PP-OCRv6 引擎崩溃（已拦截）";
				engineFailed = true;
				return {};
			}
			if (st != LW_STATUS_OK) {
				error = L"PP-OCRv6 识别失败：" + errText(st, e);
				engineFailed = true;
				return {};
			}
			// 容量不够（比如行数比预估多）：按报出来的需求扩一次再跑
			if (res.required_line_capacity > g_lines.size()
				|| res.required_text_capacity > g_text.size()) {
				if (attempt == 0
					&& res.required_line_capacity <= kMaxLineCapacity
					&& res.required_text_capacity <= kMaxTextCapacity) {
					g_lines.resize(res.required_line_capacity);
					g_text.resize((size_t)res.required_text_capacity);
					continue;
				}
				error = L"PP-OCRv6 结果超出容量上限";
				engineFailed = true;
				return {};
			}
			// 运行时返回的行数不能超过实际提供的数组容量。
			if (res.line_count > g_lines.size()) {
				error = L"PP-OCRv6 返回的行数超出容量";
				engineFailed = true;
				return {};
			}

			for (uint32_t i = 0; i < res.line_count; ++i) {
				const lw_ocr_line& ln = g_lines[i];
				if (ln.text_offset >= g_text.size()) continue;
				const size_t len = (size_t)std::min<uint64_t>(ln.text_length, g_text.size() - ln.text_offset);
				std::wstring text = utf8ToW(g_text.data() + ln.text_offset, len);
				if (text.empty()) continue;

				// 四点四边形 → 包围盒（调用方按 x/y/w/h 排版）
				const float xs[4]{ ln.box.x1, ln.box.x2, ln.box.x3, ln.box.x4 };
				const float ys[4]{ ln.box.y1, ln.box.y2, ln.box.y3, ln.box.y4 };
				bool finite = true;
				for (int k = 0; k < 4; ++k) {
					if (!std::isfinite(xs[k]) || !std::isfinite(ys[k])) { finite = false; break; }
				}
				if (!finite) continue;
				float minX = xs[0], maxX = xs[0], minY = ys[0], maxY = ys[0];
				for (int k = 1; k < 4; ++k) {
					minX = std::min(minX, xs[k]); maxX = std::max(maxX, xs[k]);
					minY = std::min(minY, ys[k]); maxY = std::max(maxY, ys[k]);
				}
				if (minX < -kMaxOcrCoordinate || minY < -kMaxOcrCoordinate
					|| maxX > kMaxOcrCoordinate || maxY > kMaxOcrCoordinate) continue;
				// 规范四点顺序：从「和最小」的角出发，保持屏幕顺时针，得到
				// 左上→右上→右下→左下。再按上下两条边求文字方向，方向朝左时整体翻转 180°，
				// 让 angle 落在 ±90° 内；倾斜超过 1.5° 且是横排长框才按斜排处理。
				float nqx[4]{ xs[0], xs[1], xs[2], xs[3] };
				float nqy[4]{ ys[0], ys[1], ys[2], ys[3] };
				int start = 0;
				for (int k = 1; k < 4; ++k) {
					if (xs[k] + ys[k] < nqx[start] + nqy[start]) start = k;
				}
				{
					float tmpX[4], tmpY[4];
					for (int k = 0; k < 4; ++k) { tmpX[k] = xs[(start + k) & 3]; tmpY[k] = ys[(start + k) & 3]; }
					// 叉积判断绕向：y 向下坐标系里顺时针为正；反了就倒序
					const float area = (tmpX[1] - tmpX[0]) * (tmpY[3] - tmpY[0])
						- (tmpY[1] - tmpY[0]) * (tmpX[3] - tmpX[0]);
					for (int k = 0; k < 4; ++k) {
						nqx[k] = (area >= 0.f) ? tmpX[k] : tmpX[(4 - k) & 3];
						nqy[k] = (area >= 0.f) ? tmpY[k] : tmpY[(4 - k) & 3];
					}
				}
				// 「和最小」在倾斜接近 45° 时可能落到短边的端点（斜框的"最上角"未必要
				// 从左端起），那样 0→1 是行厚方向，长宽会判反、斜排被当成横排。
				// 用两组对边的长度挑出真正的一组：长的那对才是文字方向。
				auto edgePairLen = [&](int shift) {
					int a = shift & 3, b = (shift + 1) & 3, c = (shift + 2) & 3, d = (shift + 3) & 3;
					return std::hypot(nqx[b] - nqx[a], nqy[b] - nqy[a])
						+ std::hypot(nqx[c] - nqx[d], nqy[c] - nqy[d]);
				};
				if (edgePairLen(1) > edgePairLen(0)) {
					// 长边是 1→2 / 3→0：整体错开一位，让 0→1 变成文字方向（仍保持顺时针）
					const float tx = nqx[0], ty = nqy[0];
					for (int k = 0; k < 3; ++k) { nqx[k] = nqx[k + 1]; nqy[k] = nqy[k + 1]; }
					nqx[3] = tx; nqy[3] = ty;
				}
				float dirX = (nqx[1] - nqx[0]) + (nqx[2] - nqx[3]);
				float dirY = (nqy[1] - nqy[0]) + (nqy[2] - nqy[3]);
				if (dirX < 0.f) {   // 方向朝左：等价于文字整体转了 180°
					std::swap(nqx[0], nqx[2]); std::swap(nqy[0], nqy[2]);
					std::swap(nqx[1], nqx[3]); std::swap(nqy[1], nqy[3]);
					dirX = -dirX; dirY = -dirY;
				}
				const float angle = std::atan2(dirY, dirX);
				const float lineW = 0.5f * (
					std::hypot(nqx[1] - nqx[0], nqy[1] - nqy[0])
					+ std::hypot(nqx[2] - nqx[3], nqy[2] - nqy[3]));
				const float lineH = 0.5f * (
					std::hypot(nqx[3] - nqx[0], nqy[3] - nqy[0])
					+ std::hypot(nqx[2] - nqx[1], nqy[2] - nqy[1]));
				// 竖排与否按四点的**真实长轴**判，而不是包围盒：书页拍照的横排长句
				// 包围盒会被角度撑成高瘦框（60° 时高 ≈ 0.87 长），按包围盒判会把它
				// 误当竖排列 —— 既不旋转、还按"每字一行"重排，与原图完全对不上。
				// 阈值 58° 略小于叠加层接受的 60°，保证"这里判斜排"到那边一定能旋转。
				const bool vertical = std::fabs(angle) > 1.02f;   // 长轴比 58° 更竖 = 竖排
				const bool rotated = !vertical && lineH > 1.f && lineW > lineH * 1.2f
					&& std::fabs(angle) > 0.026f;   // ≈1.5°：更小的倾斜按横排处理

				// 行首图标：检测框把图标和中文标签并在了一起（侧栏 "H系统按键"），识别结果会多出一个
				// 孤立字符，叠在原图上还会压住图标。判据：
				//   ① 行首不是圆点（圆点是条目符号，要保留），后面紧跟（可隔一个空格）方块字；
				//   ② 像素列上图标与文字之间有明显空白（≥0.45 行高，正常字间距只有 1~3px），
				//      且行首那一簇的宽度像图标（0.55~1.2 行高；细字够不到下限）；
				//   ③ 整行置信度不是满分（图标不是文字，会把这个值拉低）。
				// 注意：图标不一定被认成 ASCII —— 实测会认成 必 / ① / 丝 / .5 / 7 这类字符，
				// 所以这里不限制首字符类型，只靠像素列上的空白判断。
				const bool leadIsBullet = text[0] == L'\u2022' || text[0] == L'\u00B7' ||
					text[0] == L'\u25CF' || text[0] == L'\u25CB';
				// 像素列上确认"图标 → 文字"有分界后：框一律从文字起点开始（图标留给原图），
				// 但**只删确实属于图标的前缀**。此前只要 gap 成立就删第一个字符，
				// 于是"历史记录/检查更新/反馈问题/开源仓库"这些本身就以正文开头的行
				// 会被误删成"史记录/查更新…"。正文首字不能动，除非它是图标常见的
				// 误识别字形（口/必/①/丝…）或 ASCII/符号。
				if (!rotated && text.size() >= 3 && !leadIsBullet) {
					size_t k = 1;
					while (k < text.size() && k <= 2 && !isCjkChar(text[k])) ++k;
					if (k >= 1 && k <= 2 && k < text.size() && isCjkChar(text[k])) {
						int textStartX = 0, gapW = 0, clusterW = 0;
						const float boxH = maxY - minY;
						if (findLeadingIconGap(g_bgr.data(), sw, sh,
								(int)std::floor(minX), (int)std::floor(minY),
								(int)std::ceil(maxX), (int)std::ceil(maxY),
								textStartX, gapW, clusterW)
							&& (float)gapW >= std::max(4.f, boxH * 0.36f)
							&& (float)clusterW >= boxH * 0.55f
							&& (float)clusterW <= boxH * 1.2f) {
							const wchar_t lead = text[0];
							const bool leadCjk = isCjkChar(lead);
							const bool iconLikeCjk = lead == L'\u53E3' || lead == L'\u5FC5'
								|| lead == L'\u2460' || lead == L'\u4E1D'
								|| lead == L'\u3007' || lead == L'\u56D7';
							const bool iconLikeSymbol = lead == L'\u00A9' || lead == L'\u00AE'
								|| lead == L'\u2122';   // ©/®/™ 是正文，不当图标删
							if (!leadCjk ? !iconLikeSymbol : iconLikeCjk) {
								text.erase(0, k);
								while (!text.empty() && (text[0] == L' ' || text[0] == L'\t'))
									text.erase(0, 1);
							}
							if (!text.empty()) {
								minX = std::max(minX, (float)textStartX);
								maxX = std::max(maxX, minX + 2.f);
							}
						}
					}
				}

				RawLine line;
				line.text = std::move(text);
				line.score = ln.recognition_score;
				line.vertical = vertical;
				line.x = minX * invScale;
				line.y = minY * invScale;
				line.w = (maxX - minX) * invScale;
				line.h = (maxY - minY) * invScale;
				line.rotated = rotated;
				line.angle = angle;
				line.lineW = lineW * invScale;
				line.lineH = lineH * invScale;
				for (int k = 0; k < 4; ++k) {
					line.quadX[k] = nqx[k] * invScale;
					line.quadY[k] = nqy[k] * invScale;
				}
				out.push_back(std::move(line));
			}
			return out;
		}
		return out;
	};

	// 过滤 + 打包成 OcrResult（放大图/原图两条路共用）
	auto Finish = [&](const std::vector<RawLine>& lines, int fw, int fh,
		const std::wstring& runErr) -> OcrResult {
		OcrResult out;
		out.engineUsed = OcrEngineKind::PpOcrV6;
		if (lines.empty()) {
			out.error = runErr.empty() ? L"PP-OCRv6 未识别到文字" : runErr;
			return out;
		}
		std::wstring joined;
		for (const auto& line : lines) {
			// 丢弃低置信度结果（PP-OCR 官方后处理的 drop_score 默认就是 0.5）。
			// 深色 UI 截图里的图标、分隔线常被误检成一两个字符，不滤掉会盖住原图非文字区域。
			if (line.score < kMinScore) continue;
			// 单字符 + 框近似正方形 + 置信度不高 → 基本是图标被认成了字
			if (line.text.size() == 1 && line.score < 0.95f
				&& std::fabs(line.w - line.h) <= 0.35f * std::max(line.w, line.h))
				continue;
			// 图标被认成两三个 ASCII（侧栏的钥匙/人脸图标实测会成 "63"、"8"）：
			// 框小、近乎正方形、置信度中等、且整串没有汉字 —— 归到图标，不参与重绘/复制。
			// 真正的两字母标签（OK、AI）置信度通常接近 1，不受影响。
			if (line.text.size() <= 2 && line.score < 0.90f
				&& line.w < 48.f && line.h < 48.f
				&& std::fabs(line.w - line.h) <= 0.5f * std::max(line.w, line.h)) {
				bool anyCjk = false;
				for (wchar_t c : line.text) {
					if (isCjkChar(c)) { anyCjk = true; break; }
				}
				if (!anyCjk) continue;
			}

			// 按短边向外补 0.15 的边距：横排短边就是行高（与原来一致）；竖排按行高取会把
			// 31px 宽的列撑到 240px、相邻列叠在一起。（背景取样与字号标定需要这圈边距）
			// 倾斜行的包围盒被角度撑高，边距必须按真实行厚算，否则会多扩出一大圈。
			const float pad = (line.rotated
				? std::min(line.lineW, line.lineH)
				: std::min(line.w, line.h)) * 0.15f;
			OcrRegion reg;
			reg.text = line.text;
			reg.displayText = line.text;
			reg.vertical = line.vertical;
			if (line.rotated && line.lineW > 1.f && line.lineH > 1.f) {
				// 斜排：沿文字方向/法线方向外扩，保存外扩后的四点。
				// 叠加层据此把背景块和文字一起旋转到原角度（包围盒仅用于取色和命中）。
				const float cx = (line.quadX[0] + line.quadX[1] + line.quadX[2] + line.quadX[3]) * 0.25f;
				const float cy = (line.quadY[0] + line.quadY[1] + line.quadY[2] + line.quadY[3]) * 0.25f;
				const float ux = std::cos(line.angle), uy = std::sin(line.angle);
				const float vx = -uy, vy = ux;
				const float hw = line.lineW * 0.5f + pad;
				const float hh = line.lineH * 0.5f + pad;
				reg.quadX[0] = cx - ux * hw - vx * hh; reg.quadY[0] = cy - uy * hw - vy * hh;
				reg.quadX[1] = cx + ux * hw - vx * hh; reg.quadY[1] = cy + uy * hw - vy * hh;
				reg.quadX[2] = cx + ux * hw + vx * hh; reg.quadY[2] = cy + uy * hw + vy * hh;
				reg.quadX[3] = cx - ux * hw + vx * hh; reg.quadY[3] = cy - uy * hw + vy * hh;
				float qMinX = reg.quadX[0], qMaxX = reg.quadX[0];
				float qMinY = reg.quadY[0], qMaxY = reg.quadY[0];
				for (int k = 1; k < 4; ++k) {
					qMinX = std::min(qMinX, reg.quadX[k]); qMaxX = std::max(qMaxX, reg.quadX[k]);
					qMinY = std::min(qMinY, reg.quadY[k]); qMaxY = std::max(qMaxY, reg.quadY[k]);
				}
				reg.angle = line.angle;
				reg.rotated = true;
				reg.x = (std::max)(0.f, qMinX);
				reg.y = (std::max)(0.f, qMinY);
				reg.w = std::max(2.f, (std::min)(qMaxX, (float)fw) - reg.x);
				reg.h = std::max(2.f, (std::min)(qMaxY, (float)fh) - reg.y);
			}
			else {
				const float x0 = (std::max)(0.f, line.x - pad);
				const float y0 = (std::max)(0.f, line.y - pad);
				const float x1 = (std::min)(line.x + line.w + pad, (float)fw);
				const float y1 = (std::min)(line.y + line.h + pad, (float)fh);
				reg.x = x0;
				reg.y = y0;
				reg.w = std::max(2.f, x1 - x0);
				reg.h = std::max(2.f, y1 - y0);
			}
			out.regions.push_back(reg);

			if (!joined.empty()) joined += L'\n';
			joined += line.text;
		}
		out.text = joined;
		out.ok = !out.regions.empty();
		if (!out.ok) out.error = L"PP-OCRv6 未识别到文字";
		return out;
	};

	// 单次推理。检测器长边上限通常取 960：小图直接送进去时检测器只按"最大边"缩小、
	// 不会放大，细窄的竖列容易漏检/漏字（实测 539×730 会丢掉最左一列）。这里先把长边补到
	// 960 再送，一次就够用；整屏大图不缩放。
	// 横向小图也不能漏：513×57 的英文终端截图不放大时，标准模型把 "from Rich" 认成
	// "frōm_Source"、"Run" 认成 "Rūn"（带重音的拉丁字母又会让语言检测退回 auto，#250
	// 里的「英译英 / 只翻两句」就由此触发）。短边小的横向文字条同样补到长边 960；
	// 800×600 这类正常窗口不放大，保持原来的速度。

	// 收尾：把「引擎不可用」这个信号一并带出去（与「跑通了但没认出字」区分开）
	auto finishWith = [&](std::vector<RawLine> lines) {
		OcrResult out = Finish(lines, w, h, err);
		out.engineUnavailable = engineFailed;
		return out;
	};

	std::vector<BYTE> scaled;
	const int longSide = (std::max)(w, h);
	const int shortSide = (std::min)(w, h);
	if (longSide < 960 && (h >= w || shortSide <= 240)) {
		const float f = (std::min)(960.f / (float)longSide, 3.f);
		const int nw = (int)std::lround((float)w * f);
		const int nh = (int)std::lround((float)h * f);
		if ((int64_t)nw * nh <= 4'000'000) {
			scaled = Util::scaleBGRA(bgra, w, h, nw, nh);
			if (!scaled.empty()) {
				return finishWith(runOnce(scaled.data(), nw, nh, 1.f / f, err));
			}
		}
	}
	return finishWith(runOnce(bgra, w, h, 1.f, err));
}

namespace {
	// 调用方必须已经持有 g_mtx
	void releaseLocked()
	{
		// 崩过一次的引擎不再做析构：lw_ocr_free / FreeLibrary 对一个内部状态已损坏的引擎
		// 同样可能再崩。DLL 留着（重启进程自然回收），只把缓冲还掉。
		if (!g_poisoned.load(std::memory_order_relaxed)) {
			if (g_ocr && g_api.free_) g_api.free_(g_ocr);
			g_ocr = nullptr;
			if (g_mod) {
				FreeLibrary(g_mod);
				g_mod = nullptr;
			}
			g_api = Api{};
		}
		// 缓冲区也一起还掉（不 shrink 的话那几十 KB~百 KB 会挂到进程退出）
		std::vector<lw_ocr_line>().swap(g_lines);
		std::vector<char>().swap(g_text);
		std::vector<BYTE>().swap(g_bgr);
	}
}

void LwPpOcrEngine::release()
{
	// 引擎已作废时不需要（也不能）再碰它：直接按空操作返回，别把调用方卡在锁上
	if (g_poisoned.load(std::memory_order_relaxed)) return;
	std::lock_guard<std::mutex> lock(g_mtx);
	releaseLocked();
}

void LwPpOcrEngine::releaseIfIdle()
{
	if (g_poisoned.load(std::memory_order_relaxed)) return;
	// 识别线程正拿着引擎跑：这次不还（等下一次收工点）。UI 线程的收尾路径不能在这里等 ——
	// 贴图识别已经挪到后台线程，关窗时若正好在识别，阻塞几秒就是"关个贴图卡住"。
	std::unique_lock<std::mutex> lock(g_mtx, std::try_to_lock);
	if (!lock.owns_lock()) return;
	releaseLocked();
}
