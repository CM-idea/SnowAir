#include "pch.h"
#include "ClipboardOcr.h"
#include "../Setting.h"
#include "../Util.h"
#include "SystemOcr.h"
#include "PluginPaths.h"
#include "OcrPackVariant.h"
#include "lw_infer.h"
#include "../Win/WinClipboard.h"
#include "../App.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>
#include <cwctype>
#include <winrt/base.h>

namespace {

struct Api {
	decltype(&lw_ocr_create) create{ nullptr };
	decltype(&lw_ocr_free) free_{ nullptr };
	decltype(&lw_ocr_get_info) getInfo{ nullptr };
	decltype(&lw_ocr_run_bgr_u8) run{ nullptr };
	decltype(&lw_ocr_options_init) optionsInit{ nullptr };
	decltype(&lw_ocr_info_init) infoInit{ nullptr };
	decltype(&lw_ocr_result_init) resultInit{ nullptr };
	decltype(&lw_error_init) errorInit{ nullptr };
};

std::wstring utf8ToW(const char* s, size_t len)
{
	if (!s || len == 0) return {};
	const int n = MultiByteToWideChar(CP_UTF8, 0, s, (int)len, nullptr, 0);
	if (n <= 0) return {};
	std::wstring out((size_t)n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s, (int)len, out.data(), n);
	return out;
}

// OCR 文本用来提炼隐藏标签并写全文索引，不显示、不参与复制。
// bigText：按行高筛出来的大字（标题、印章、卡号等），发票/银行卡只认大字，
// 避免发票里的开户行、纳税人识别号这类小字把整张发票误判成银行卡。
// hasQr：这张图另外还有二维码（发票上的二维码可以作为发票的辅助特征）。
std::vector<std::wstring> analyzeTags(const std::wstring& text, const std::wstring& bigText, bool hasQr)
{
	std::vector<std::wstring> tags;
	auto compactOf = [](const std::wstring& s) {
		std::wstring out;
		out.reserve(s.size());
		for (wchar_t c : s) {
			const wchar_t lc = (wchar_t)towlower(c);
			if (!iswspace(c)) out.push_back(lc);
		}
		return out;
	};
	const std::wstring all = compactOf(text);
	const std::wstring big = compactOf(bigText.empty() ? text : bigText);
	auto hasAll = [&](const wchar_t* needle) {
		return all.find(needle) != std::wstring::npos;
	};
	auto hasBig = [&](const wchar_t* needle) {
		return big.find(needle) != std::wstring::npos;
	};
	auto hasDigitsBig = [&](int need) {
		int digits = 0;
		for (wchar_t c : big) {
			if (c >= L'0' && c <= L'9') {
				if (++digits >= need) return true;
			}
			else {
				digits = 0;
			}
		}
		return false;
	};
	// 同一行内 a 后面不远处出现 b（big 里用 \n 分行）。用于「增值税…发票」这种标题短语：
	// 允许中间夹「电子 / 普通 / 专用」或个别 OCR 错字，但不允许跨行。
	if (!all.empty()) {
		// 身份证：正面「公民身份号码 + 姓名/住址/性别/民族/出生」，背面「签发机关 + 有效期限」；
		// 只看到「身份证」三个字不算，必须有号码/姓名/签发机关等组合。
		const bool idFront = hasAll(L"公民身份号码")
			&& (hasAll(L"姓名") || hasAll(L"住址") || hasAll(L"性别")
				|| hasAll(L"民族") || hasAll(L"出生"));
		const bool idBack = hasAll(L"签发机关") && hasAll(L"有效期限");
		const bool idMention = hasAll(L"身份证")
			&& (hasAll(L"姓名") || hasAll(L"号码") || hasAll(L"签发机关") || hasAll(L"有效期限"));
		if (idFront || idBack || idMention) {
			tags.push_back(L"身份证");
		}

		// 银行卡：银联/银行名/卡号/背面特征至少两两组合；单独一个「银联」不算。
		const bool unionPayBig = hasBig(L"银联") || hasBig(L"unionpay");
		const bool bankWordAll = hasAll(L"银行") || hasAll(L"储蓄卡") || hasAll(L"信用卡") || hasAll(L"借记卡");
		const bool cardNumberBig = hasDigitsBig(16);
		const bool bankBackBig = hasBig(L"有效期") || hasBig(L"cvv") || hasBig(L"安全码")
			|| hasBig(L"客服") || hasBig(L"签名");
		const bool bankCard = (unionPayBig && (bankWordAll || cardNumberBig || bankBackBig))
			|| (bankWordAll && (cardNumberBig || bankBackBig));
		if (bankCard) {
			tags.push_back(L"银行卡");
		}

		// 合同 / 协议 / 传票：标题 + 一个正文特征，至少两个特征才命中。
		const bool contract = (hasBig(L"合同")
				&& (hasAll(L"甲方") || hasAll(L"乙方") || hasAll(L"签订") || hasAll(L"违约")
					|| hasAll(L"合同编号") || hasAll(L"盖章") || hasAll(L"签字")))
			|| (hasAll(L"甲方") && hasAll(L"乙方") && hasAll(L"违约责任"));
		if (contract) {
			tags.push_back(L"合同");
		}
		const bool agreement = hasBig(L"协议")
			&& (hasAll(L"甲方") || hasAll(L"乙方") || hasAll(L"签订") || hasAll(L"达成")
				|| hasAll(L"盖章") || hasAll(L"签字"));
		if (agreement) {
			tags.push_back(L"协议");
		}
		const bool summons = (hasBig(L"传票")
				&& (hasAll(L"人民法院") || hasAll(L"案号") || hasAll(L"传唤")
					|| hasAll(L"开庭") || hasAll(L"被传唤人")))
			|| (hasAll(L"人民法院") && hasAll(L"案号")
				&& (hasAll(L"传唤") || hasAll(L"开庭")));
		if (summons) {
			tags.push_back(L"传票");
		}

		// 发票：强特征 + 次要特征组合，任何单个特征都不算。
		// 发票类型（电子/普通/专用/机打）只算一个强特征：一张单类别发票不可能同时属于多个类别；
		// 普通+专用、电子+机打 同时出现视为科普图/对比图，直接不满足。
		const bool typeElectronic = hasAll(L"电子发票") || hasAll(L"电子普通发票")
			|| hasAll(L"电子专用发票")
			|| (hasAll(L"电子") && (hasAll(L"普通发票") || hasAll(L"专用发票") || hasAll(L"专业发票")));
		const bool typeOrdinary = hasAll(L"普通发票");
		const bool typeSpecial = hasAll(L"专用发票") || hasAll(L"专业发票");
		const bool typeMachine = hasAll(L"机打发票");
		const bool hasInvoiceType = typeElectronic || typeOrdinary || typeSpecial || typeMachine;
		const bool invoiceTypeConflict = (typeOrdinary && typeSpecial) || (typeElectronic && typeMachine);
		// 强特征：二维码、发票号码、发票代码、增值税、发票类型（上面只算一票）、发票联；
		// 「大写 + 小写」同时出现算一个强特征（票面金额栏）。
		int invoiceStrong = 0;
		if (hasQr) ++invoiceStrong;
		if (hasAll(L"发票号码")) ++invoiceStrong;
		if (hasAll(L"发票代码")) ++invoiceStrong;
		if (hasAll(L"增值税")) ++invoiceStrong;
		if (hasInvoiceType && !invoiceTypeConflict) ++invoiceStrong;
		if (hasAll(L"发票联")) ++invoiceStrong;
		if (hasAll(L"大写") && hasAll(L"小写")) ++invoiceStrong;
		// 次要特征：机器编号、收款人、复核、开票人、销售方、发票专用章、购买方、密码区、
		// 名称、纳税人、开户行、价税合计、国家税务、税务局、代开。
		int invoiceSecondary = 0;
		for (const wchar_t* word : { L"机器编号", L"收款人", L"复核", L"开票人", L"销售方",
			L"发票专用章", L"购买方", L"密码区", L"名称", L"纳税人", L"开户行",
			L"价税合计", L"国家税务", L"税务局", L"代开" }) {
			if (hasAll(word)) ++invoiceSecondary;
		}
		const bool invoice = !invoiceTypeConflict
			&& ((invoiceStrong >= 1 && invoiceSecondary >= 2)
				|| (invoiceStrong >= 2 && invoiceSecondary >= 1)
				|| (invoiceStrong >= 3));
		if (invoice) {
			tags.push_back(L"发票");
		}

		// 会员卡：标题「会员卡 / 会员」+ 卡号 / 积分 / 等级 / 编号 / VIP / 姓名 / 有效期 / 余额。
		const bool memberCard = (hasBig(L"会员卡") || hasBig(L"会员"))
			&& (hasAll(L"卡号") || hasAll(L"积分") || hasAll(L"等级") || hasAll(L"编号")
				|| hasAll(L"vip") || hasAll(L"姓名") || hasAll(L"有效期") || hasAll(L"余额"));
		if (memberCard) {
			tags.push_back(L"会员卡");
		}
		// 证明：「证明」标题 + 兹证明 / 特此 / 盖章 / 单位 / 证明人 / 收入 / 在职 / 户籍 / 无犯罪。
		const bool proof = (hasBig(L"证明") || hasAll(L"兹证明") || hasAll(L"特此证明"))
			&& (hasAll(L"兹证明") || hasAll(L"特此") || hasAll(L"盖章") || hasAll(L"单位")
				|| hasAll(L"证明人") || hasAll(L"收入") || hasAll(L"在职")
				|| hasAll(L"户籍") || hasAll(L"无犯罪"));
		if (proof) {
			tags.push_back(L"证明");
		}
	}
	// 标记：这张图已经跑过自动识别（成功或确认没字），同一内容再次复制不重复跑。
	tags.push_back(kClipboardOcrMarker);
	return tags;
}

struct OcrText {
	std::wstring all;
	std::wstring big;
};

struct Job {
	std::wstring id;
	std::wstring path;
	bool hasQr{ false };
	bool history{ false };
};

// 写进隐藏搜索索引的全文上限：够覆盖一屏/一页文字，避免超长截图把库撑大。
constexpr size_t kOcrIndexCap{ 20000 };

} // namespace

struct ClipboardOcr::Impl {
	std::mutex mtx;
	std::condition_variable cv;
	std::deque<Job> queue;
	std::thread worker;
	bool stop{ false };

	HMODULE mod{ nullptr };
	Api api;
	lw_ocr* ocr{ nullptr };
	OcrPackVariant engineVariant{ OcrPackVariant::Tiny };
	std::vector<lw_ocr_line> lines;
	std::vector<char> textBuf;
	std::vector<BYTE> bgr;

	~Impl() { releaseEngine(); if (mod) { FreeLibrary(mod); mod = nullptr; } }

	bool loadModule()
	{
		if (mod) return true;
		const auto dll = PluginPaths::ocrRuntime(OcrPackVariant::Tiny) / L"lw_ppocr_c.dll";
		std::error_code ec;
		if (!std::filesystem::is_regular_file(dll, ec)) return false;
		HMODULE m = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (!m) return false;
		auto sym = [m](const char* name) { return GetProcAddress(m, name); };
		api.create = (decltype(api.create))sym("lw_ocr_create");
		api.free_ = (decltype(api.free_))sym("lw_ocr_free");
		api.getInfo = (decltype(api.getInfo))sym("lw_ocr_get_info");
		api.run = (decltype(api.run))sym("lw_ocr_run_bgr_u8");
		api.optionsInit = (decltype(api.optionsInit))sym("lw_ocr_options_init");
		api.infoInit = (decltype(api.infoInit))sym("lw_ocr_info_init");
		api.resultInit = (decltype(api.resultInit))sym("lw_ocr_result_init");
		api.errorInit = (decltype(api.errorInit))sym("lw_error_init");
		if (!api.create || !api.free_ || !api.getInfo || !api.run || !api.optionsInit
			|| !api.infoInit || !api.resultInit || !api.errorInit) {
			FreeLibrary(m);
			return false;
		}
		mod = m;
		return true;
	}

	// 某一档的 4 个模型文件是否齐全。只查文件、不做缓存：用户可能刚下载/删除过，
	// 缓存一次"没装"会让自动识别在本次运行里永远不再生效。
	static bool hasModelFiles(OcrPackVariant v)
	{
		const auto dir = PluginPaths::ocrModels() / OcrPack::folderName(v);
		std::error_code ec;
		for (const wchar_t* name : { L"det.lwm", L"cls.lwm", L"rec.lwm", L"ppocr_keys.txt" }) {
			const auto file = dir / name;
			if (!std::filesystem::is_regular_file(file, ec)) return false;
		}
		return true;
	}

	// 已装好模型的档位：设置里选中的优先，另一档兜底。两档都装时优先用户选的那档；
	// 只装了标准（或只装了轻量）时也能用，不再硬编码只认轻量。
	static std::vector<OcrPackVariant> installedVariants()
	{
		OcrPackVariant pref = OcrPackVariant::Small;
		if (auto* s = Setting::get()) pref = OcrPack::clampVariant(s->getOcrPackVariant());
		const OcrPackVariant other = pref == OcrPackVariant::Tiny
			? OcrPackVariant::Small : OcrPackVariant::Tiny;
		std::vector<OcrPackVariant> out;
		for (OcrPackVariant v : { pref, other }) {
			if (hasModelFiles(v)) out.push_back(v);
		}
		return out;
	}

	void releaseEngine()
	{
		if (ocr) {
			if (api.free_) api.free_(ocr);
			ocr = nullptr;
		}
		lines.clear();
		textBuf.clear();
		bgr.clear();
	}

	bool ensureEngine(OcrPackVariant v)
	{
		if (ocr) {
			if (engineVariant == v) return true;
			releaseEngine();
		}
		if (!hasModelFiles(v) || !loadModule()) return false;
		const auto dir = PluginPaths::ocrModels() / OcrPack::folderName(v);
		lw_ocr_options options;
		api.optionsInit(&options);
		options.classifier_threshold = 0.7f;
		// 后台快速通道：4 个 worker 足够，内存/占用都比手动识别的 8 worker 低。
		options.worker_count = 4;
		options.recognizer.target_width = 3200;
		lw_error error;
		api.errorInit(&error);
		lw_ocr* handle = nullptr;
		const std::string det = Ling::Util::convertToStr((dir / L"det.lwm").wstring());
		const std::string cls = Ling::Util::convertToStr((dir / L"cls.lwm").wstring());
		const std::string rec = Ling::Util::convertToStr((dir / L"rec.lwm").wstring());
		const std::string dict = Ling::Util::convertToStr((dir / L"ppocr_keys.txt").wstring());
		const lw_status st = api.create(det.c_str(), cls.c_str(), rec.c_str(), dict.c_str(),
			&options, &handle, &error);
		if (st != LW_STATUS_OK || !handle) return false;
		lw_ocr_info info;
		api.infoInit(&info);
		if (api.getInfo(handle, &info) != LW_STATUS_OK
			|| info.max_line_capacity == 0 || info.max_line_capacity > 8192
			|| info.max_text_capacity == 0 || info.max_text_capacity > 4ull * 1024 * 1024) {
			api.free_(handle);
			return false;
		}
		ocr = handle;
		engineVariant = v;
		lines.assign(info.max_line_capacity, lw_ocr_line{});
		textBuf.assign((size_t)info.max_text_capacity, 0);
		return true;
	}

	OcrText runEngine(int w, int h, const BYTE* bgra)
	{
		if (!ocr) return {};
		const size_t pixels = (size_t)w * (size_t)h;
		bgr.resize(pixels * 3);
		for (size_t i = 0; i < pixels; ++i) {
			bgr[i * 3 + 0] = bgra[i * 4 + 0];
			bgr[i * 3 + 1] = bgra[i * 4 + 1];
			bgr[i * 3 + 2] = bgra[i * 4 + 2];
		}
		for (int attempt = 0; attempt < 2; ++attempt) {
			lw_ocr_result res;
			api.resultInit(&res);
			lw_error error;
			api.errorInit(&error);
			const lw_status st = api.run(ocr, bgr.data(), (uint64_t)bgr.size(),
				(uint32_t)w, (uint32_t)h, (uint32_t)w * 3u,
				lines.data(), (uint32_t)lines.size(), textBuf.data(), (uint64_t)textBuf.size(),
				&res, &error);
			if (st != LW_STATUS_OK) return {};
			if (res.required_line_capacity > lines.size() || res.required_text_capacity > textBuf.size()) {
				if (attempt == 0 && res.required_line_capacity <= 8192
					&& res.required_text_capacity <= 4ull * 1024 * 1024) {
					lines.resize(res.required_line_capacity);
					textBuf.resize((size_t)res.required_text_capacity);
					continue;
				}
				return {};
			}
			struct LinePart {
				std::wstring text;
				float height{ 0.f };
			};
			std::vector<LinePart> parts;
			const uint32_t count = (std::min)(res.line_count, (uint32_t)lines.size());
			parts.reserve(count);
			float maxHeight = 0.f;
			for (uint32_t i = 0; i < count; ++i) {
				const auto& line = lines[i];
				if (line.text_length == 0 || line.text_offset + line.text_length > textBuf.size()) continue;
				std::wstring part = utf8ToW(textBuf.data() + line.text_offset, (size_t)line.text_length);
				if (part.empty()) continue;
				const auto& b = line.box;
				const float minY = (std::min)({ b.y1, b.y2, b.y3, b.y4 });
				const float maxY = (std::max)({ b.y1, b.y2, b.y3, b.y4 });
				const float height = maxY > minY ? maxY - minY : 0.f;
				maxHeight = (std::max)(maxHeight, height);
				parts.push_back(LinePart{ std::move(part), height });
			}
			OcrText out;
			for (const auto& part : parts) {
				if (!out.all.empty()) out.all += L'\n';
				out.all += part.text;
				// 行高前 70% 的行算「大字」：发票标题/发票专用章、银行卡号/银联标志都在里面，
				// 发票里的开户行、账号、纳税人识别号这类小字会被排除。
				if (maxHeight <= 0.f || part.height >= maxHeight * 0.7f) {
					if (!out.big.empty()) out.big += L'\n';
					out.big += part.text;
				}
			}
			if (out.big.empty()) out.big = out.all;
			return out;
		}
		return {};
	}

	// ran = 真的跑了识别（即使没认出字）；两个引擎都不可用时为 false。
	OcrText recognize(int w, int h, const BYTE* bgra, bool& ran)
	{
		ran = false;
		// 装了哪一档就用哪一档：两档都装时优先设置里选中的，另一档兜底。
		// 引擎自己初始化失败时不写标记（ran 保持 false），等模型修好还能再试。
		for (OcrPackVariant v : installedVariants()) {
			if (!ensureEngine(v)) continue;
			ran = true;
			return runEngine(w, h, bgra);
		}
		if (SystemOcr::isAvailable()) {
			ran = true;
			OcrText out;
			const auto result = SystemOcr::recognize(w, h, bgra);
			out.all = result.text;
			float maxHeight = 0.f;
			for (const auto& region : result.regions)
				maxHeight = (std::max)(maxHeight, region.h);
			for (const auto& region : result.regions) {
				if (region.text.empty()) continue;
				if (maxHeight > 0.f && region.h < maxHeight * 0.7f) continue;
				if (!out.big.empty()) out.big += L'\n';
				out.big += region.text;
			}
			if (out.big.empty()) out.big = out.all;
			return out;
		}
		return {};
	}

	void process(const Job& job)
	{
		auto [w, h, pixels] = Util::loadImagePixels(job.path);
		if (w <= 0 || h <= 0 || pixels.empty()) return;

		// 大图先缩到 1600 长边：卡证关键词不需要原始 4K 分辨率。
		if ((int64_t)w * h > 1600ll * 1600ll && (std::max)(w, h) > 1600) {
			const float f = 1600.f / (float)(std::max)(w, h);
			const int nw = (std::max)(1, (int)std::lround(w * f));
			const int nh = (std::max)(1, (int)std::lround(h * f));
			auto scaled = Util::scaleBGRA(pixels.data(), w, h, nw, nh);
			if (!scaled.empty()) { pixels = std::move(scaled); w = nw; h = nh; }
		}
		// 小竖图/方图补到 960 长边（与手动 OCR 同一经验：细窄竖列不放大容易漏字）。
		if ((std::max)(w, h) < 960 && h >= w) {
			const float f = (std::min)(960.f / (float)(std::max)(w, h), 3.f);
			const int nw = (int)std::lround((float)w * f);
			const int nh = (int)std::lround((float)h * f);
			if ((int64_t)nw * nh <= 4'000'000) {
				auto scaled = Util::scaleBGRA(pixels.data(), w, h, nw, nh);
				if (!scaled.empty()) { pixels = std::move(scaled); w = nw; h = nh; }
			}
		}

		bool ran = false;
		const OcrText text = recognize(w, h, pixels.data(), ran);
		if (!ran) return;   // 两个引擎都不可用：不写标记，等以后装了再试
		const auto tags = analyzeTags(text.all, text.big, job.hasQr);
		Setting* setting = Setting::get();
		if (!setting) return;
		// 识别全文只进隐藏搜索索引（不显示、不复制），搜剪切板时能按图里的任意文字找到它。
		std::wstring indexText = text.all;
		if (indexText.size() > kOcrIndexCap) indexText.resize(kOcrIndexCap);
		if (job.history) {
			// 截图历史：隐藏标签/全文写进历史条目，只参与搜索，卡片不显示。
			setting->addHistorySearchTags(job.path, tags, indexText);
			// 面板可能已经开着（截图后立刻搜）：让它在下一拍重读历史条目。
			if (auto* app = Ling::App::get())
				app->dq.TryEnqueue([]() { WinClipboard::onHistoryOcrUpdated(); });
			return;
		}
		const bool invoice = std::find(tags.begin(), tags.end(), L"发票") != tags.end();
		// 发票上的二维码算发票特征，不再同时占「二维码」标签；只对自动识别成功/确认无字的写回。
		if (invoice) setting->removeClipboardSearchTag(job.id, L"二维码");
		setting->addClipboardSearchTags(job.id, tags, indexText);
		const auto finalTags = setting->getClipboardSearchTags(job.id);

		// 通知已经打开的剪贴板面板刷新这一条的隐藏标签/全文；面板没开就只落库。
		if (auto* app = Ling::App::get()) {
			const std::wstring id = job.id;
			app->dq.TryEnqueue([id, finalTags, indexText]() {
				WinClipboard::onSearchTagsUpdated(id, finalTags, indexText);
			});
		}
	}

	void run()
	{
		try { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
		catch (...) {}
		for (;;) {
			Job job;
			{
				std::unique_lock<std::mutex> lock(mtx);
				cv.wait(lock, [&] { return stop || !queue.empty(); });
				if (stop) break;
				job = std::move(queue.front());
				queue.pop_front();
			}
			if (!Setting::get()) continue;
			process(job);
			{
				std::lock_guard<std::mutex> lock(mtx);
				if (queue.empty()) releaseEngine();
			}
		}
		releaseEngine();
	}
};

ClipboardOcr& ClipboardOcr::instance()
{
	static ClipboardOcr inst;
	return inst;
}

ClipboardOcr::ClipboardOcr() : impl_(new Impl()) {}

ClipboardOcr::~ClipboardOcr()
{
	dispose();
	delete impl_;
}

void ClipboardOcr::enqueue(const std::wstring& id, const std::wstring& path, bool hasQr, bool history)
{
	if (id.empty() || path.empty()) return;
	if (!Setting::get() || !Setting::get()->getClipboardAutoOcr()) return;
	Impl* d = impl_;
	std::lock_guard<std::mutex> lock(d->mtx);
	if (d->stop) return;
	for (const auto& queued : d->queue) {
		if (queued.id == id) return;
	}
	if (d->queue.size() >= 512) d->queue.pop_front();   // 历史补扫可能一次排很多张，保留最近 512 张
	d->queue.push_back(Job{ id, path, hasQr, history });
	if (!d->worker.joinable()) d->worker = std::thread([d]() { d->run(); });
	d->cv.notify_one();
}

void ClipboardOcr::dispose()
{
	Impl* d = impl_;
	if (!d) return;
	{
		std::lock_guard<std::mutex> lock(d->mtx);
		if (d->stop) return;
		d->stop = true;
	}
	d->cv.notify_all();
	if (d->worker.joinable()) d->worker.join();
	d->releaseEngine();
}
