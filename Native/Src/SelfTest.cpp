#include "pch.h"
#include "SelfTest.h"
#include "Lang.h"
#include "Setting.h"
#include "Util.h"
#include "CommandKeys.h"
#include "BlacklistMatch.h"
#include "ConfigMerge.h"
#include "TextInitials.h"
#include "Security/FowStore.h"
#include "Shape/RoundBox.h"
#include "Shape/LinkGeom.h"
#include "Shape/ShapeBase.h"
#include "Shape/ArrowPoly.h"
#include "Shape/FreehandStroke.h"
#include "Win/PixLens.h"
#include "Win/CursorImage.h"
#include "Win/MagnifierDraw.h"
#include "Win/LongMatch.h"
#include "Translate/TranslateLangs.h"
#include "ClipboardAlpha.h"
#include "Ocr/OcrGeometry.h"
#include "Win/LongCrop.h"
#include "Win/ClipboardPlacement.h"
#include "Win/InfoBarPlacement.h"
#include "Win/KeyCapture.h"
#include "Win/ImageTransform.h"
#include "Win/VideoGif.hpp"
#include "Tool/DpiUtil.h"
#include "Win/ShadowBlur.h"
#include "Win/PinShadow.h"
#include "UpdateSchedule.h"
#include "Ocr/OcrBadge.h"
#include "ClipboardPaging.h"
#include <cstdio>

namespace
{
	FILE* g_log{ nullptr };
	int g_fail{ 0 };

	void check(bool ok, const wchar_t* name)
	{
		if (!ok) ++g_fail;
		if (g_log) fwprintf(g_log, L"[%s] %s\n", ok ? L"PASS" : L"FAIL", name);
	}

	bool approx(float a, float b, float eps = 0.001f)
	{
		return std::fabs(a - b) <= eps;
	}

	// 三次贝塞尔在参数 t 处的有符号曲率
	double penCurvature(const ArrowPolyState::PenSeg& s, float t)
	{
		if (s.line) return 0.0;
		const double u = 1.0 - t;
		const double d1x = 3.0 * (u * u * (s.c1.x - s.p0.x) + 2.0 * u * t * (s.c2.x - s.c1.x) + t * t * (s.p1.x - s.c2.x));
		const double d1y = 3.0 * (u * u * (s.c1.y - s.p0.y) + 2.0 * u * t * (s.c2.y - s.c1.y) + t * t * (s.p1.y - s.c2.y));
		const double d2x = 6.0 * (u * (s.c2.x - 2.0 * s.c1.x + s.p0.x) + t * (s.p1.x - 2.0 * s.c2.x + s.c1.x));
		const double d2y = 6.0 * (u * (s.c2.y - 2.0 * s.c1.y + s.p0.y) + t * (s.p1.y - 2.0 * s.c2.y + s.c1.y));
		const double speed = std::hypot(d1x, d1y);
		if (speed < 1e-9) return 0.0;
		return (d1x * d2y - d1y * d2x) / (speed * speed * speed);
	}

	double bezX(const ArrowPolyState::PenSeg& s, float t)
	{
		const double u = 1.0 - t;
		return s.p0.x * u * u * u + 3.0 * s.c1.x * u * u * t + 3.0 * s.c2.x * u * t * t + s.p1.x * t * t * t;
	}
	double bezY(const ArrowPolyState::PenSeg& s, float t)
	{
		const double u = 1.0 - t;
		return s.p0.y * u * u * u + 3.0 * s.c1.y * u * u * t + 3.0 * s.c2.y * u * t * t + s.p1.y * t * t * t;
	}
}

int RunSelfTest()
{
	wchar_t exe[MAX_PATH]{};
	GetModuleFileNameW(nullptr, exe, MAX_PATH);
	std::wstring dir(exe);
	const auto slash = dir.find_last_of(L"\\/");
	if (slash != std::wstring::npos) dir.resize(slash + 1);
	_wfopen_s(&g_log, (dir + L"SnowAir-selftest.log").c_str(), L"w, ccs=UTF-8");

	// —— 内嵌语言包：XPRESS 解压后必须仍能解析为原来的 JSON ——
	{
		const std::wstring zh = Lang::loadBuiltinJson(L"zh-CN");
		const std::wstring en = Lang::loadBuiltinJson(L"en-US");
		check(!zh.empty() && !en.empty(), L"内置语言包可解压");
		bool bothParse{ false };
		bool bothToast{ false };
		try
		{
			if (!zh.empty() && !en.empty())
			{
				const JsonObject zhObj = JsonObject::Parse(zh);
				const JsonObject enObj = JsonObject::Parse(en);
				bothParse = zhObj.GetNamedObject(L"cap", nullptr) != nullptr
					&& enObj.GetNamedObject(L"cap", nullptr) != nullptr;
				const JsonObject zhClip = zhObj.GetNamedObject(L"clip", nullptr);
				const JsonObject enClip = enObj.GetNamedObject(L"clip", nullptr);
				bothToast = zhClip && enClip
					&& std::wstring{ zhClip.GetNamedString(L"unsupportedFileType", L"") }
						== L"不支持的文件类型"
					&& std::wstring{ enClip.GetNamedString(L"unsupportedFileType", L"") }
						== L"Unsupported file type";
			}
		}
		catch (...) {}
		check(bothParse, L"内置语言包解压后为完整 JSON");
		check(bothToast, L"剪贴板不支持项提示：中英文文案齐全");
	}

	// —— 剪贴板文件项：命名空间虚拟项不能入库；真实文件与文件夹可以 ——
	{
		check(Util::isShellNamespacePath(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}"),
			L"剪贴板文件项：「此电脑」识别为 Shell 命名空间");
		check(Util::isShellNamespacePath(L"shell:RecycleBinFolder"),
			L"剪贴板文件项：shell: 开头识别为 Shell 命名空间");
		check(!Util::isSupportedClipboardFile(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}"),
			L"剪贴板文件项：「此电脑」不予入库");

		const std::wstring probeDir = dir + L"selftest-clipboard-support";
		const std::wstring probeFile = probeDir + L"\\file.txt";
		std::error_code ec;
		std::filesystem::create_directories(probeDir, ec);
		FILE* f = nullptr;
		_wfopen_s(&f, probeFile.c_str(), L"wb");
		if (f) fclose(f);
		check(Util::isSupportedClipboardFile(probeDir),
			L"剪贴板文件项：真实文件夹可以入库");
		check(Util::isSupportedClipboardFile(probeFile),
			L"剪贴板文件项：真实文件可以入库");
		wchar_t winDir[MAX_PATH]{};
		if (GetWindowsDirectoryW(winDir, MAX_PATH)) {
			const std::wstring root = std::filesystem::path(winDir).root_path().wstring();
			check(!root.empty() && Util::isSupportedClipboardFile(root),
				L"剪贴板文件项：盘符根目录可以入库");
		}
		std::filesystem::remove(probeFile, ec);
		std::filesystem::remove(probeDir, ec);
	}

	// —— RoundBox ——
	const D2D1_RECT_F r10x4{ 0.f, 0.f, 10.f, 4.f };
	check(approx(RoundBox::maxRadius(r10x4), 2.f), L"RoundBox::maxRadius(10x4) == 2");

	float radii[4]{ 100.f, 100.f, 100.f, 100.f };
	float clamped[4]{};
	RoundBox::clamp(r10x4, radii, clamped);
	check(clamped[0] <= 2.f && clamped[1] <= 2.f && clamped[2] <= 2.f && clamped[3] <= 2.f,
		L"RoundBox::clamp 半径不超过短边一半");

	float squareRadii[4]{ 0.f, 0.f, 0.f, 0.f };
	check(RoundBox::isSquare(squareRadii), L"RoundBox::isSquare 全零为直角");
	float some[4]{ 2.f, 0.f, 0.f, 0.f };
	check(!RoundBox::isSquare(some), L"RoundBox::isSquare 非零不为直角");

	// —— LinkGeom：轴线交点 ——
	{
		float none[4]{ 0.f, 0.f, 0.f, 0.f };
		D2D1_POINT_2F p{};
		const bool ok = LinkGeom::edgeOnRect(5.f, 3.f, none, 0.f, p);
		check(ok && approx(p.x, 5.f) && approx(p.y, 0.f), L"LinkGeom::edgeOnRect 0° 交于右中点");
		D2D1_POINT_2F e{};
		check(LinkGeom::edgeOnEllipse(5.f, 3.f, 0.f, e) && approx(e.x, 5.f),
			L"LinkGeom::edgeOnEllipse 0° 交于右端点");
	}
	check(LinkGeom::insideRect(r10x4, 5.f, 2.f), L"LinkGeom::insideRect 内部为真");
	check(!LinkGeom::insideRect(r10x4, 11.f, 2.f), L"LinkGeom::insideRect 外部为假");
	{
		const D2D1_POINT_2F c{ 0.f, 0.f };
		check(LinkGeom::insideEllipse(c, 5.f, 3.f, 4.f, 0.f), L"LinkGeom::insideEllipse 内部为真");
		check(!LinkGeom::insideEllipse(c, 5.f, 3.f, 0.f, 3.5f), L"LinkGeom::insideEllipse 外部为假");
	}

	// —— 颜色打包 ——
	check(ShapeBase::packColor(D2D1::ColorF(1.f, 0.5f, 0.f, 0.25f)) == 0xFF800040u,
		L"ShapeBase::packColor 1/0.5/0/0.25 -> 0xFF800040");
	check(ShapeBase::packColor(D2D1::ColorF(0.f, 0.f, 0.f, 0.f)) == 0x00000000u,
		L"ShapeBase::packColor 全零 -> 0");

	// —— 拼音首字母：字体搜索 / 窗口黑名单补全共用 ——
	{
		// 系统缺 zh-CN 排序数据时拿不到首字母：那种机器上只要求「不给错键」
		const std::wstring yh = TextInitials::of(L"微软雅黑");
		check(yh.empty() || yh == L"wryh", L"拼音首字母 微软雅黑 -> wryh");
		const std::wstring wx = TextInitials::of(L"微信");
		check(wx.empty() || wx == L"wx", L"拼音首字母 微信 -> wx");
		check(TextInitials::of(L"Microsoft YaHei").empty(), L"拼音首字母 纯英文为空");
		if (!wx.empty()) {
			// 缩写键：中英混排的名字要把英文部分也带上（黑名单补全用）
			check(TextInitials::abbreviation(L"QQ影音") == L"qqyy", L"拼音缩写 QQ影音 -> qqyy");
			check(TextInitials::abbreviation(L"WPS 文字") == L"wpswz", L"拼音缩写 WPS 文字 -> wpswz");
			// 名字命中：分类名 / 标签名按首字母也能搜到（剪切板 / 历史筛选用）
			check(TextInitials::nameHits(L"图片", L"tp"), L"首字母命中 图片 -> tp");
			check(TextInitials::nameHits(L"全部", L"qb"), L"首字母命中 全部 -> qb");
			check(TextInitials::nameHits(L"工作", L"gz"), L"首字母命中 工作 -> gz");
			check(!TextInitials::nameHits(L"图片", L"tpx"), L"首字母不命中 图片 -> tpx");
			check(!TextInitials::nameHits(L"图片", L"t"), L"单字母不按首字母命中 图片 -> t");
		}
	}

	// —— 剪切板搜索：分类名 / 标签首字母（临时 SQLite 内存库跑一遍）——
	{
		const int sqlStage = Setting::selfTestClipboardSearchSql();
		wchar_t name[128]{};
		swprintf_s(name, L"剪切板搜索 分类 / 标签首字母在 SQL 侧生效（stage=%d）", sqlStage);
		check(sqlStage == 0, name);
	}
	// —— 剪切板图文混排：HTML 按原始顺序拆成 [文字 / 图片 / 文字 …]，parts JSON 可往返 ——
	{
		const int richStage = Setting::selfTestClipboardRichParts();
		wchar_t name[128]{};
		swprintf_s(name, L"剪切板图文块 顺序 / 多图 / 实体 / JSON 往返（stage=%d）", richStage);
		check(richStage == 0, name);
	}

	// —— 钢笔曲线：曲率贴合样条 ——
	{
		auto buildPen = [](const std::vector<D2D1_POINT_2F>& pts) {
			ArrowPolyState st;
			st.pen = true;
			st.pts = pts;
			st.penStraight.assign(pts.size() - 1, false);
			return st;
		};
		const std::vector<D2D1_POINT_2F> arcPts{
			D2D1::Point2F(119.f, 382.f), D2D1::Point2F(428.f, 102.f),
			D2D1::Point2F(497.f, 101.f), D2D1::Point2F(806.f, 381.f) };
		const auto arcSegs = buildPen(arcPts).penSegments();
		double kMin = 1e9, kMax = 0.f;
		double kFirst = 0.f, kLast = 0.f;
		for (size_t i = 0; i < arcSegs.size(); i++) {
			for (int j = 0; j <= 40; j++) {
				const double k = penCurvature(arcSegs[i], (float)j / 40.f);
				if (i == 0 && j == 0) kFirst = k;
				if (i + 1 == arcSegs.size() && j == 40) kLast = k;
				kMin = std::min(kMin, k);
				kMax = std::max(kMax, k);
			}
		}
		// 前两个锚点与末锚点的外接圆：四点近似共圆时，参考曲线就是这条圆弧
		const double ax = arcPts[0].x, ay = arcPts[0].y;
		const double bx = arcPts[1].x, by = arcPts[1].y;
		const double cx = arcPts[3].x, cy = arcPts[3].y;
		const double dd = 2.0 * (ax * (by - cy) + bx * (cy - ay) + cx * (ay - by));
		const double ox = ((ax * ax + ay * ay) * (by - cy) + (bx * bx + by * by) * (cy - ay)
			+ (cx * cx + cy * cy) * (ay - by)) / dd;
		const double oy = ((ax * ax + ay * ay) * (cx - bx) + (bx * bx + by * by) * (ax - cx)
			+ (cx * cx + cy * cy) * (bx - ax)) / dd;
		const double radius = std::hypot(ax - ox, ay - oy);
		double dev = 0.f;
		for (const auto& sg : arcSegs)
			for (int j = 1; j <= 40; j++) {
				const double px = bezX(sg, (float)j / 40.f), py = bezY(sg, (float)j / 40.f);
				dev = std::max(dev, std::abs(std::hypot(px - ox, py - oy) - radius));
			}
		wchar_t buf[256]{};
		swprintf_s(buf, L"钢笔曲线 切线迭代求解 κ∈[%.5f,%.5f] 端 κ %.5f/%.5f 偏离外接圆 %.2fpx",
			kMin, kMax, kFirst, kLast, dev);
		check(kMin >= 0.f && kMax < 0.005f && dev < 30.f, buf);

		// 共线锚点必须仍是直线
		const std::vector<D2D1_POINT_2F> linePts{
			D2D1::Point2F(0.f, 0.f), D2D1::Point2F(100.f, 0.f),
			D2D1::Point2F(200.f, 0.f), D2D1::Point2F(300.f, 0.f) };
		const auto lineSegs = buildPen(linePts).penSegments();
		double lineDev = 0.f;
		for (const auto& sg : lineSegs)
			for (int j = 1; j <= 40; j++)
				lineDev = std::max(lineDev, std::fabs(bezY(sg, (float)j / 40.f)));
		swprintf_s(buf, L"钢笔曲线 共线锚点保持直线 法向偏移 %.3fpx", lineDev);
		check(lineDev < 0.05f, buf);

		// 预览跟手：同一笔连续下点，已定型段应当完全不动
		ArrowPolyState warm = buildPen(arcPts);
		const auto still = warm.penSegments();
		warm.penPreview = true;
		warm.penPreviewPt = D2D1::Point2F(806.f, 389.f);
		warm.penCacheValid = false;
		const auto moved = warm.penSegments();
		double drift = 0.f;
		for (size_t i = 0; i + 1 < still.size() && i + 1 < moved.size(); i++)
			for (int j = 0; j <= 20; j++) {
				drift = std::max(drift, std::hypot(
					bezX(moved[i], (float)j / 20.f) - bezX(still[i], (float)j / 20.f),
					bezY(moved[i], (float)j / 20.f) - bezY(still[i], (float)j / 20.f)));
			}
		swprintf_s(buf, L"钢笔曲线 预览移动 8px 定型段最大位移 %.2fpx", drift);
		check(drift < 1.0f, buf);
	}

	// —— 放大镜落位：只避让、不记忆（默认右下，放不下才换边，放得下立刻回右下） ——
	{
		const float W = 128.f, H = 190.f, G = 12.f;
		const float AL = 0.f, AT = 0.f, AR = 2560.f, AB = 1080.f;
		auto inside = [&](const PixLensBox& b) {
			return b.x >= AL - 0.5f && b.y >= AT - 0.5f
				&& b.x + W <= AR + 0.5f && b.y + H <= AB + 0.5f;
		};
		// 外壳是「取样点旁边的取色窗」，压住光标就等于挡住了要看的那一格
		auto coversCursor = [&](const PixLensBox& b, float cx, float cy) {
			return cx > b.x && cx < b.x + W && cy > b.y && cy < b.y + H;
		};
		auto run = [&](float cx, float cy, int wantQuad, const wchar_t* name) {
			PixLensBox b{};
			const int q = pixLensQuadrant(cx, cy, W, H, G, AL, AT, AR, AB, &b);
			wchar_t buf[256]{};
			swprintf_s(buf, L"放大镜落位 %s 象限=%d 盒=(%.0f,%.0f)", name, q, b.x, b.y);
			check(q == wantQuad && inside(b) && !coversCursor(b, cx, cy), buf);
		};

		run(1280.f, 540.f, 0, L"屏幕中央→右下");
		run(2540.f, 540.f, 1, L"右边→左下");
		run(1280.f, 1060.f, 2, L"下边→右上");
		run(2540.f, 1060.f, 3, L"右下角→左上");
		run(5.f, 5.f, 0, L"左上角→右下");
		run(1280.f, 5.f, 0, L"上边→右下");
		run(5.f, 540.f, 0, L"左边→右下");
		// 只避让不记忆：从右下角挪回屏幕中央必须立刻回右下
		run(2540.f, 1060.f, 3, L"右下角（避让）");
		run(1280.f, 540.f, 0, L"离开边缘立刻回右下");

		// 全屏扫描：任何位置外壳都要整块留在显示器内，且不压住取样点
		bool sweepOk = true;
		for (float cx = 1.f; cx < 2560.f; cx += 37.f)
			for (float cy = 1.f; cy < 1080.f; cy += 41.f) {
				PixLensBox b{};
				pixLensQuadrant(cx, cy, W, H, G, AL, AT, AR, AB, &b);
				if (!inside(b) || coversCursor(b, cx, cy)) sweepOk = false;
			}
		check(sweepOk, L"放大镜落位 全屏扫描均不出界、不压光标");

		// 显示器比外壳还小：没有完整解，返回 -1，但仍要夹在区域内
		PixLensBox tiny{};
		const int tq = pixLensQuadrant(50.f, 50.f, W, H, G, 0.f, 0.f, 100.f, 100.f, &tiny);
		check(tq == -1 && tiny.x >= 0.f && tiny.y >= 0.f && tiny.x <= 100.f && tiny.y <= 100.f,
			L"放大镜落位 区域过小时夹回区域内");
	}

	// —— 光标位图解析：单色（工字）与彩色光标都必须能解出可见像素 ——
	{
		HDC screenDc = GetDC(nullptr);
		HDC memDc = screenDc ? CreateCompatibleDC(screenDc) : nullptr;
		auto tryCursor = [&](LPCWSTR id, const wchar_t* name) {
			HCURSOR cur = LoadCursorW(nullptr, id);
			ICONINFO ii{};
			int w = 0, h = 0;
			std::vector<BYTE> px;
			const bool ok = cur && GetIconInfo(cur, &ii)
				&& CursorImage::ChooseSize(ii, &w, &h)
				&& memDc && CursorImage::Extract(memDc, ii, w, h, px)
				&& px.size() == (size_t)w * h * 4;
			if (ii.hbmColor) DeleteObject(ii.hbmColor);
			if (ii.hbmMask) DeleteObject(ii.hbmMask);
			wchar_t buf[192]{};
			swprintf_s(buf, L"光标位图 %s 解析 %dx%d 且有不透明像素", name, w, h);
			check(ok, buf);
		};
		tryCursor(IDC_IBEAM, L"工字");
		tryCursor(IDC_ARROW, L"箭头");
		tryCursor(IDC_HAND, L"手型");
		tryCursor(IDC_SIZEALL, L"移动");
		if (memDc) DeleteDC(memDc);
		if (screenDc) ReleaseDC(nullptr, screenDc);
	}

	// —— 配置三路合并：不同键的修改共存、同键最后写入者赢、删除生效 ——
	{
		using namespace winrt::Windows::Data::Json;
		const auto parse = [](const wchar_t* s) { return JsonObject::Parse(s); };
		auto latest = parse(LR"({"common":{"lang":"zh","autoStart":true},"features":{"tray":1},"other":"keep"})");
		auto base = parse(LR"({"common":{"lang":"zh","autoStart":true},"features":{"tray":1}})");
		auto mine = parse(LR"({"common":{"lang":"en","autoStart":true},"features":{"tray":2},"toolPin":{"x":1}})");
		ConfigMerge::MergeObjects(latest, base, mine);
		check(std::wstring{ latest.GetNamedObject(L"common").GetNamedString(L"lang", L"") } == L"en",
			L"配置合并 自己改的键生效");
		check(latest.GetNamedObject(L"features").GetNamedNumber(L"tray") == 2,
			L"配置合并 同键最后写入者赢");
		check(std::wstring{ latest.GetNamedString(L"other", L"") } == L"keep",
			L"配置合并 保留对方/其它键");
		check(latest.GetNamedObject(L"toolPin").GetNamedNumber(L"x") == 1,
			L"配置合并 新增对象键");

		auto latest2 = parse(LR"({"features":{"a":1},"keep":true})");
		auto base2 = parse(LR"({"features":{"a":1}})");
		auto mine2 = parse(LR"({"keep":true})");
		ConfigMerge::MergeObjects(latest2, base2, mine2);
		check(!latest2.HasKey(L"features") && latest2.GetNamedBoolean(L"keep"),
			L"配置合并 删除的键生效");
	}

	// —— 窗口黑名单：标题会变，必须同时认任务管理器里的进程名 ——
	{
		using BlacklistMatch::matches;
		// AI 对话类软件的标题就是当前对话，标题里完全看不到应用名
		check(matches(L"DeepSeek Harness", L"帮我改一下黑名单逻辑", L"DeepSeek Harness", L"DeepSeek Harness"),
			L"黑名单 标题随对话变化时按进程名命中");
		// 开始菜单显示名和进程名不同：Illustrator.exe / Code.exe
		check(matches(L"Adobe Illustrator 2026", L"未命名-1.ai @ 100% (RGB/预览)", L"Illustrator", L"Adobe Illustrator"),
			L"黑名单 显示名与进程名不同（Illustrator）也命中");
		check(matches(L"Visual Studio Code", L"Setting.cpp - SnowAir", L"Code", L"Visual Studio Code"),
			L"黑名单 进程名是显示名里的一个词（Code）也命中");
		check(matches(L"ChatGPT.exe", L"新对话", L"ChatGPT", L"ChatGPT"),
			L"黑名单 词条带 .exe 也能匹配进程名");
		check(matches(L"deepseek-harness", L"某个会话", L"DeepSeek Harness", L""),
			L"黑名单 空白/连字符写法差异也能匹配");
		check(matches(L"Figma", L"设计稿 - Figma", L"Figma", L"Figma"),
			L"黑名单 标题没变时仍按标题命中（旧词条不受影响）");
		check(!matches(L"AI", L"email from boss", L"outlook", L"Microsoft Outlook"),
			L"黑名单 两字母词条不会误伤 email");
		check(matches(L"AI", L"AI 绘画 - 豆包", L"Doubao", L"豆包"),
			L"黑名单 两字母词条按整词命中标题");
		check(!matches(L"", L"任意标题", L"anything", L""), L"黑名单 空词条不匹配");
	}

	// —— 长截图拼接：位移估计 + 覆盖式拼接 ——
	// 合成一页内容（文字行 + 照片块 + 渐变条），按真实滚动位置切帧，验证：
	//   1. 各种步长（含一次滚过大半个视口）都能定位并拼上，画面逐行对得上；
	//   2. 吸顶/吸底固定栏不会被反复拼进长图，也不会留在长图中间；
	//   3. 来回滚动不重复写入；
	//   4. 快滚帧（带运动模糊）之后补抓的清晰帧能刷新底部条带；
	//   5. 固定背景（整帧背景不变）时只靠滚动的内容定位；
	//   6. 噪声、慢滚、纯动画、跳太远都不会把长图拼坏；
	//   7. 从页面中间往上滚能向上长；
	//   8. 固定背景 + 长串滚动时正文连续、不重复（按文字像素逐行核对）。
	{
		const int W = 640, H = 720, PAGE_H = 12000;
		const int barTop = 56, barBottom = 48; // 吸顶/吸底栏高度
		std::vector<BYTE> page((size_t)W * PAGE_H * 4, 250);
		for (int y = 0; y < PAGE_H; ++y) {
			BYTE* row = page.data() + (size_t)y * W * 4;
			const int line = y / 24;
			const bool textRow = (y % 24) < 16;
			const bool photo = (line % 37) >= 30;
			const bool gradient = (line % 53) >= 48;
			for (int x = 0; x < W; ++x) {
				int v = 250;
				if (textRow && x > 30 && x < W - 40) {
					uint32_t hv = (uint32_t)y * 2654435761u ^ (uint32_t)(x / 3) * 40503u ^ (uint32_t)line;
					hv ^= hv >> 13; hv *= 1274126177u; hv ^= hv >> 16;
					if (hv % 5 < 2) v = 25 + (int)(hv % 40);
				}
				if (photo) {
					uint32_t hv = (uint32_t)y * 2246822519u ^ (uint32_t)x * 3266489917u;
					hv ^= hv >> 15; hv *= 668265263u; hv ^= hv >> 13;
					v = 40 + (int)(hv % 170);
				}
				else if (gradient) {
					v = 60 + (int)((y % 130) * 120 / 130) + (x * 20 / W);
				}
				BYTE* p = row + (size_t)x * 4;
				p[0] = p[1] = p[2] = (BYTE)v;
				p[3] = 255;
			}
		}
		// 固定栏：带边框与竖条，页面本身永远不出现这些像素
		std::vector<BYTE> topBarPix((size_t)W * barTop * 4);
		std::vector<BYTE> bottomBarPix((size_t)W * barBottom * 4);
		for (int y = 0; y < barTop; ++y) {
			for (int x = 0; x < W; ++x) {
				BYTE* p = topBarPix.data() + ((size_t)y * W + x) * 4;
				const int v = (y < 2 || y >= barTop - 2) ? 60 : (((x / 40) % 2) ? 90 : 210);
				p[0] = p[1] = p[2] = (BYTE)v;
				p[3] = 255;
			}
		}
		for (int y = 0; y < barBottom; ++y) {
			for (int x = 0; x < W; ++x) {
				BYTE* p = bottomBarPix.data() + ((size_t)y * W + x) * 4;
				const int v = (y < 2 || y >= barBottom - 2) ? 70 : (((x / 30) % 2) ? 110 : 200);
				p[0] = p[1] = p[2] = (BYTE)v;
				p[3] = 255;
			}
		}
		auto pageRow = [&](int y) -> const BYTE* { return page.data() + (size_t)y * W * 4; };

		struct FrameOpt { bool bars{ false }; int blur{ 0 }; };
		auto makeFrame = [&](int scroll, const FrameOpt& opt) {
			std::vector<BYTE> f((size_t)W * H * 4, 250);
			for (int y = 0; y < H; ++y) {
				const int sy = std::clamp(scroll + y, 0, PAGE_H - 1);
				memcpy(f.data() + (size_t)y * W * 4, pageRow(sy), (size_t)W * 4);
			}
			if (opt.blur > 0) {
				// 垂直方向把相邻两行混合：模拟快速滚动时的运动模糊
				std::vector<BYTE> src = f;
				for (int y = 0; y < H; ++y) {
					const int y2 = std::min(H - 1, y + opt.blur);
					BYTE* dst = f.data() + (size_t)y * W * 4;
					const BYTE* a = src.data() + (size_t)y * W * 4;
					const BYTE* b = src.data() + (size_t)y2 * W * 4;
					for (int i = 0; i < W * 4; ++i) dst[i] = (BYTE)(((int)a[i] + (int)b[i]) / 2);
				}
			}
			if (opt.bars) {
				memcpy(f.data(), topBarPix.data(), topBarPix.size());
				memcpy(f.data() + (size_t)(H - barBottom) * W * 4, bottomBarPix.data(), bottomBarPix.size());
			}
			return f;
		};

		auto compareRows = [&](const std::vector<BYTE>& canvas, int canvasH, int fromRow, const wchar_t* name) {
			int bad = -1;
			for (int r = fromRow; r < canvasH && bad < 0; ++r) {
				if (memcmp(canvas.data() + (size_t)r * W * 4, pageRow(r), (size_t)W * 4) != 0) bad = r;
			}
			wchar_t buf[192]{};
			if (bad < 0) swprintf_s(buf, L"%s：画面与页面逐行一致（%d 行）", name, canvasH);
			else swprintf_s(buf, L"%s：第 %d 行与页面对不上", name, bad);
			check(bad < 0, buf);
		};

		struct RunResult { bool ok{ false }; int scroll{ 0 }; int maxScroll{ 0 }; int canvasH{ 0 }; std::vector<BYTE> canvas; std::vector<int> shifts; };
		auto runSteps = [&](const std::vector<int>& steps, const FrameOpt& opt) {
			RunResult out;
			LongStitch::Stitcher st;
			auto first = makeFrame(0, opt);
			out.ok = st.begin(first.data(), W, H, W * 4, 36000, 256ull << 20);
			if (!out.ok) return out;
			for (int step : steps) {
				out.scroll = std::clamp(out.scroll + step, 0, PAGE_H - H);
				if (out.scroll > out.maxScroll) out.maxScroll = out.scroll;
				auto f = makeFrame(out.scroll, opt);
				const auto r = st.push(f.data(), W * 4);
				out.shifts.push_back(r.shift);
			}
			out.canvasH = st.height();
			if (st.data() && st.bytes() > 0) out.canvas.assign(st.data(), st.data() + st.bytes());
			return out;
		};

		// 1) 普通页面：各种步长（含一次滚过大半个视口）
		{
			FrameOpt opt;
			const std::vector<int> steps{ 120, 240, 360, 420, 60, 33 };
			auto r = runSteps(steps, opt);
			wchar_t buf[192]{};
			swprintf_s(buf, L"长截图拼接 大步小步混合：画布高度 %d（应为 %d）", r.canvasH, r.maxScroll + H);
			check(r.ok && r.canvasH == r.maxScroll + H, buf);
			compareRows(r.canvas, r.canvasH, 0, L"长截图拼接 大步小步混合");
			bool shiftsOk = (r.shifts.size() == steps.size());
			for (size_t i = 0; shiftsOk && i < steps.size(); ++i)
				shiftsOk = std::abs(r.shifts[i] + steps[i]) <= 1;
			check(shiftsOk, L"长截图拼接 每步位移都估对（误差 <= 1 行）");
		}

		// 2) 吸顶/吸底固定栏：新行只从内容区取，固定栏不会被反复拼进去
		{
			FrameOpt opt;
			opt.bars = true;
			const std::vector<int> steps{ 120, 240, 360, 400, 180 };
			auto r = runSteps(steps, opt);
			const int expectH = r.scroll + (H - barBottom);
			wchar_t buf[192]{};
			swprintf_s(buf, L"长截图拼接 固定栏：画布高度 %d（应为 %d）", r.canvasH, expectH);
			check(r.ok && std::abs(r.canvasH - expectH) <= 2, buf);
			compareRows(r.canvas, r.canvasH, barTop, L"长截图拼接 固定栏");
			// 顶部保留首帧的固定栏，而不是页面内容
			bool topBarKept = r.canvas.size() >= (size_t)barTop * W * 4
				&& memcmp(r.canvas.data(), topBarPix.data(), topBarPix.size()) == 0;
			check(topBarKept, L"长截图拼接 顶部固定栏保留在长图开头");
		}

		// 3) 来回滚动：回看已拼区域不重复写入
		{
			FrameOpt opt;
			auto r = runSteps({ 300, 300, -200, 400, -100 }, opt);
			wchar_t buf[192]{};
			swprintf_s(buf, L"长截图拼接 来回滚动：画布高度 %d（应为 %d）", r.canvasH, r.maxScroll + H);
			check(r.ok && r.canvasH == r.maxScroll + H, buf);
			compareRows(r.canvas, r.canvasH, 0, L"长截图拼接 来回滚动");
		}

		// 4) 快滚帧带运动模糊，最后用停稳帧刷新底部条带
		{
			FrameOpt opt;
			opt.blur = 2;
			LongStitch::Stitcher st;
			auto first = makeFrame(0, opt);
			bool ok = st.begin(first.data(), W, H, W * 4, 36000, 256ull << 20);
			int scroll = 0;
			bool shiftsOk = true;
			for (int step : { 220, 260, 240 }) {
				scroll += step;
				auto f = makeFrame(scroll, opt);
				const auto r = st.push(f.data(), W * 4);
				if (!r.accepted || std::abs(r.shift + step) > 1) shiftsOk = false;
			}
			check(ok && shiftsOk, L"长截图拼接 运动模糊帧仍能估对位移");
			auto sharp = makeFrame(scroll, FrameOpt{});
			const bool refreshed = st.refreshTail(sharp.data(), W * 4);
			int bad = -1;
			const int canvasH = st.height();
			for (int r = std::max(0, canvasH - 300); r < canvasH && bad < 0; ++r) {
				if (memcmp(st.data() + (size_t)r * W * 4, pageRow(r), (size_t)W * 4) != 0) bad = r;
			}
			wchar_t buf[192]{};
			swprintf_s(buf, L"长截图拼接 停稳帧刷新底部条带（首个不一致行 %d）", bad);
			check(refreshed && bad < 0, buf);
		}

		// 5) 固定背景：整帧背景每帧一样，只有滚动的内容在动
		{
			std::vector<BYTE> backdrop((size_t)W * H * 4);
			for (int y = 0; y < H; ++y) {
				for (int x = 0; x < W; ++x) {
					uint32_t hv = (uint32_t)y * 2654435761u ^ (uint32_t)x * 40503u;
					hv ^= hv >> 13; hv *= 1274126177u; hv ^= hv >> 16;
					BYTE* p = backdrop.data() + ((size_t)y * W + x) * 4;
					p[0] = p[1] = p[2] = (BYTE)(30 + hv % 160);
					p[3] = 255;
				}
			}
			auto frameWithBackdrop = [&](int scroll) {
				auto f = backdrop;
				for (int y = 0; y < H; ++y) {
					const int docY = std::clamp(scroll + y, 0, PAGE_H - 1);
					const BYTE* src = pageRow(docY);
					BYTE* dst = f.data() + (size_t)y * W * 4;
					for (int x = 0; x < W; ++x) {
						const BYTE* s = src + (size_t)x * 4;
						if (s[0] < 200) memcpy(dst + (size_t)x * 4, s, 4); // 只有文字像素盖到背景上
					}
				}
				return f;
			};
			LongStitch::Stitcher st;
			auto f0 = frameWithBackdrop(0);
			bool ok = st.begin(f0.data(), W, H, W * 4, 36000, 256ull << 20);
			int scroll = 0, badShifts = 0;
			for (int step : { 160, 220, 180, 240 }) {
				scroll += step;
				auto f = frameWithBackdrop(scroll);
				const auto r = st.push(f.data(), W * 4);
				if (!r.accepted || std::abs(r.shift + step) > 1) ++badShifts;
			}
			check(ok && badShifts == 0, L"长截图拼接 固定背景下只靠滚动内容定位");
		}

		// 6) 完全重复的帧不增长；一次跳太远（没有重叠）不写入
		{
			LongStitch::Stitcher st;
			FrameOpt opt;
			auto first = makeFrame(0, opt);
			bool ok = st.begin(first.data(), W, H, W * 4, 36000, 256ull << 20);
			auto again = makeFrame(0, opt);
			const auto r0 = st.push(again.data(), W * 4);
			const bool stable0 = !r0.accepted && !r0.grew && st.height() == H;
			auto jump = makeFrame(H * 4, opt); // 位移远超帧高：没有重叠
			const auto r1 = st.push(jump.data(), W * 4);
			const bool stable1 = !r1.grew && st.height() == H;
			check(ok && stable0, L"长截图拼接 画面没动时不增长");
			check(stable1, L"长截图拼接 跳太远的一帧不写入");
		}

		// 7) 每帧带轻微噪声：噪声不能把定位带偏
		{
			auto noisy = [&](std::vector<BYTE> f, unsigned seed, int amp) {
				unsigned s = seed;
				for (size_t i = 0; i + 3 < f.size(); i += 4) {
					s = s * 1664525u + 1013904223u;
					const int d = (int)((s >> 24) % (unsigned)(amp * 2 + 1)) - amp;
					f[i] = (BYTE)std::clamp((int)f[i] + d, 0, 255);
					f[i + 1] = (BYTE)std::clamp((int)f[i + 1] + d, 0, 255);
					f[i + 2] = (BYTE)std::clamp((int)f[i + 2] + d, 0, 255);
				}
				return f;
			};
			LongStitch::Stitcher st;
			auto f0 = noisy(makeFrame(0, FrameOpt{}), 7, 3);
			bool ok = st.begin(f0.data(), W, H, W * 4, 36000, 256ull << 20);
			int scroll = 0, bad = 0;
			for (int step : { 140, 260, 320, 190 }) {
				scroll += step;
				auto f = noisy(makeFrame(scroll, FrameOpt{}), 100 + (unsigned)scroll, 3);
				const auto r = st.push(f.data(), W * 4);
				if (!r.accepted || std::abs(r.shift + step) > 1) ++bad;
			}
			wchar_t buf[192]{};
			swprintf_s(buf, L"长截图拼接 帧间噪声下仍能定位（失败 %d 步）", bad);
			check(ok && bad == 0 && st.height() == scroll + H, buf);
		}

		// 8) 慢速滚动：每次只滚 1~3 行
		{
			LongStitch::Stitcher st;
			auto f0 = makeFrame(0, FrameOpt{});
			bool ok = st.begin(f0.data(), W, H, W * 4, 36000, 256ull << 20);
			int scroll = 0, bad = 0;
			for (int step : { 1, 2, 1, 3, 2, 3 }) {
				scroll += step;
				auto f = makeFrame(scroll, FrameOpt{});
				const auto r = st.push(f.data(), W * 4);
				if (!r.accepted || r.shift != -step) ++bad;
			}
			wchar_t buf[192]{};
			swprintf_s(buf, L"长截图拼接 慢滚 1~3 行（失败 %d 步）", bad);
			check(ok && bad == 0 && st.height() == scroll + H, buf);
		}

		// 9) 只有局部动画、页面没有滚动：不能增长
		{
			LongStitch::Stitcher st;
			auto f0 = makeFrame(0, FrameOpt{});
			bool ok = st.begin(f0.data(), W, H, W * 4, 36000, 256ull << 20);
			int grew = 0;
			for (int k = 1; k <= 3; ++k) {
				auto f = makeFrame(0, FrameOpt{});
				for (int y = 300; y < 380; ++y)
					for (int x = 100; x < 260; ++x) {
						BYTE* p = f.data() + ((size_t)y * W + x) * 4;
						p[0] = p[1] = p[2] = (k % 2) ? 20 : 240;
					}
				const auto r = st.push(f.data(), W * 4);
				if (r.grew) ++grew;
			}
			check(ok && grew == 0 && st.height() == H, L"长截图拼接 只有局部动画时不增长");
		}

		// 10) 从页面中间开始、往上滚：长图向上长，且依然逐行对得上、不重复
		{
			LongStitch::Stitcher st;
			int scroll = 800;
			auto f0 = makeFrame(scroll, FrameOpt{});
			bool ok = st.begin(f0.data(), W, H, W * 4, 36000, 256ull << 20);
			bool shiftsOk = true;
			for (int step : { -100, -200, -300, -200 }) {
				scroll += step;
				auto f = makeFrame(scroll, FrameOpt{});
				const auto r = st.push(f.data(), W * 4);
				if (!r.accepted || r.shift != -step || !r.fromTop) shiftsOk = false;
			}
			int bad = -1;
			for (int y = 0; y < st.height() && bad < 0; ++y)
				if (memcmp(st.data() + (size_t)y * W * 4, pageRow(y), (size_t)W * 4) != 0) bad = y;
			wchar_t buf[192]{};
			swprintf_s(buf, L"长截图拼接 从中间往上滚：画布 %d 行（应为 %d），首个不一致行 %d",
				st.height(), 800 + H, bad);
			check(ok && shiftsOk && st.height() == 800 + H && bad < 0, buf);
		}

		// 11) 固定背景 + 长串自动滚动：正文必须连续、不能重复
		// 背景是每帧都一样、且始终比文字亮的浅色噪点，所以“文字像素”能单独拎出来核对。
		{
			std::vector<BYTE> backdrop((size_t)W * H * 4);
			for (int y = 0; y < H; ++y) {
				for (int x = 0; x < W; ++x) {
					uint32_t hv = (uint32_t)y * 2654435761u ^ (uint32_t)x * 40503u;
					hv ^= hv >> 13; hv *= 1274126177u; hv ^= hv >> 16;
					BYTE* p = backdrop.data() + ((size_t)y * W + x) * 4;
					p[0] = p[1] = p[2] = (BYTE)(185 + hv % 60);
					p[3] = 255;
				}
			}
			auto frameWithBackdrop = [&](int scroll) {
				auto f = backdrop;
				for (int y = 0; y < H; ++y) {
					const int docY = std::clamp(scroll + y, 0, PAGE_H - 1);
					const BYTE* src = pageRow(docY);
					BYTE* dst = f.data() + (size_t)y * W * 4;
					for (int x = 0; x < W; ++x) {
						if (src[(size_t)x * 4] < 150) memcpy(dst + (size_t)x * 4, src + (size_t)x * 4, 4);
					}
				}
				return f;
			};
			LongStitch::Stitcher st;
			int scroll = 0;
			auto f0 = frameWithBackdrop(0);
			bool ok = st.begin(f0.data(), W, H, W * 4, 36000, 256ull << 20);
			int badAccept = 0;
			for (int i = 0; i < 20; ++i) {
				const int step = 110 + (i * 37) % 60; // 模拟自动滚动的不等步长
				scroll = std::clamp(scroll + step, 0, PAGE_H - H);
				auto f = frameWithBackdrop(scroll);
				const auto r = st.push(f.data(), W * 4);
				if (!r.accepted || !r.grew) ++badAccept;
			}
			int bad = -1;
			for (int y = 0; y < st.height() && bad < 0; ++y) {
				const BYTE* cv = st.data() + (size_t)y * W * 4;
				const BYTE* pg = pageRow(std::clamp(y, 0, PAGE_H - 1));
				int diff = 0, total = 0;
				for (int x = 2; x < W - 2; x += 3) {
					const bool a = cv[(size_t)x * 4] < 150;
					const bool b = pg[(size_t)x * 4] < 150;
					if (a != b) ++diff;
					++total;
				}
				if (diff > total / 50) bad = y;
			}
			wchar_t buf[192]{};
			swprintf_s(buf, L"长截图拼接 固定背景长串滚动：%d 行（应为 %d），失手 %d 步，首个重复/错位行 %d",
				st.height(), scroll + H, badAccept, bad);
			check(ok && badAccept == 0 && st.height() == scroll + H && bad < 0, buf);
		}
	}
	// —— FowStore：剪切板独立存储文件（local.fow）——
	{
		const std::wstring fowPath = dir + L"SnowAir-fow-selftest.fow";
		const std::wstring payload = LR"({"items":[{"id":"c1","type":"text","text":"hello 你好"}]})";
		std::wstring error;

		check(FowStore::selfCheck(error), L"FowStore::selfCheck（本机可读写）");
		DeleteFileW(fowPath.c_str());
		check(FowStore::save(fowPath, payload, error), L"FowStore::save 写入成功");

		std::wstring loaded;
		check(FowStore::load(fowPath, loaded, error) == FowStore::Status::Ok && loaded == payload,
			L"FowStore::load 读出后与原文一致");

		// 改一个字节：必须判为读不出，而不是悄悄给出一份空数据
		{
			HANDLE h = CreateFileW(fowPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
				OPEN_EXISTING, 0, nullptr);
			check(h != INVALID_HANDLE_VALUE, L"FowStore 篡改测试：文件可打开");
			if (h != INVALID_HANDLE_VALUE) {
				LARGE_INTEGER size{};
				GetFileSizeEx(h, &size);
				LARGE_INTEGER pos{};
				pos.QuadPart = size.QuadPart - 1;
				BYTE b = 0;
				DWORD got = 0;
				SetFilePointerEx(h, pos, nullptr, FILE_BEGIN);
				if (ReadFile(h, &b, 1, &got, nullptr) && got == 1) {
					b ^= 0x5A;
					SetFilePointerEx(h, pos, nullptr, FILE_BEGIN);
					WriteFile(h, &b, 1, &got, nullptr);
				}
				CloseHandle(h);
			}
			std::wstring tampered;
			check(FowStore::load(fowPath, tampered, error) == FowStore::Status::Unreadable,
				L"FowStore::load 被改过的文件判为读不出");
		}

		std::wstring missing;
		check(FowStore::load(fowPath + L".missing", missing, error) == FowStore::Status::Missing,
			L"FowStore::load 文件不存在返回 Missing");
		DeleteFileW(fowPath.c_str());
	}

	// —— 截取焦点窗口的固定文件名（不提供格式设置）——
	{
		const std::wstring fmt = Setting::focusedWindowSaveFormat();
		check(fmt == L"焦点窗口_{{YYYY-MM-DD_HH-mm-ss}}", L"焦点窗口文件名模板固定");
		const std::wstring name = Util::previewFileName(fmt, fmt, L"");
		bool ok = name.rfind(L"焦点窗口_", 0) == 0 && name.size() == 24;
		if (ok) {
			auto digit = [&name](size_t i) { return name[i] >= L'0' && name[i] <= L'9'; };
			ok = digit(5) && digit(6) && digit(7) && digit(8) && name[9] == L'-'
				&& digit(10) && digit(11) && name[12] == L'-' && digit(13) && digit(14)
				&& name[15] == L'_' && digit(16) && digit(17) && name[18] == L'-'
				&& digit(19) && digit(20) && name[21] == L'-' && digit(22) && digit(23);
		}
		check(ok, L"焦点窗口文件名 = 焦点窗口_YYYY-MM-DD_HH-mm-ss");
	}

	// —— 文字 / 底色可读性（OCR 结果重绘）——
	{
		const uint32_t white = 0xFFFFFFFFu;
		const uint32_t black = 0x000000FFu;
		check(approx(Util::relativeLuminance(white), 1.f, 0.01f), L"相对亮度：白 = 1");
		check(approx(Util::relativeLuminance(black), 0.f, 0.01f), L"相对亮度：黑 = 0");
		check(Util::contrastRatio(white, black) > 20.9f, L"对比度：黑白 ≈ 21");

		// 关键回归：深色底上的中灰字必须变亮，不能按"文字自身亮度"判成深色字
		const uint32_t darkBg = 0x1E1E1FFF;
		const uint32_t midGray = 0x3C3C3CFF;   // 与深色底几乎同色
		const uint32_t onDark = Util::readableTextColor(darkBg, midGray);
		check(Util::contrastRatio(onDark, darkBg) >= 4.4f, L"深底中灰字 → 提亮到可读");
		check(Util::relativeLuminance(onDark) > Util::relativeLuminance(darkBg), L"深底字色比底色亮");

		// 浅底同理：中灰/浅灰字要压暗
		const uint32_t lightBg = 0xFFFFFFFFu;
		const uint32_t lightGray = 0xD0D0D0FF;
		const uint32_t onLight = Util::readableTextColor(lightBg, lightGray);
		check(Util::contrastRatio(onLight, lightBg) >= 4.4f, L"浅底浅灰字 → 压暗到可读");
		check(Util::relativeLuminance(onLight) < Util::relativeLuminance(lightBg), L"浅底字色比底色暗");

		// 字色与底色完全相同：也必须被救回来（这就是"完全看不出来"的那一类）
		check(Util::contrastRatio(Util::readableTextColor(darkBg, darkBg), darkBg) >= 4.4f,
			L"字色 = 底色 时仍可读");

		// 彩色文字：对比度足够时保持原色（蓝链接不该被抹成黑白）
		const uint32_t linkBlue = 0x1890FFFFu;
		check(Util::readableTextColor(lightBg, linkBlue) == linkBlue, L"浅底蓝链接保留原色");

		// 深底上的暗彩字：保留色相、提亮到可读
		const uint32_t dimBlue = 0x0000AAFFu;
		const uint32_t liftedBlue = Util::readableTextColor(darkBg, dimBlue);
		check(Util::contrastRatio(liftedBlue, darkBg) >= 2.9f, L"深底暗彩字 → 提亮到可读");
		const int lr = (int)((liftedBlue >> 24) & 0xFF), lg = (int)((liftedBlue >> 16) & 0xFF),
			lb = (int)((liftedBlue >> 8) & 0xFF);
		check(lb > lr && lb > lg, L"提亮后仍是偏蓝（色相保留）");

		// 性质测试：颜色空间里任意 (底, 字) 组合，重绘后的对比度都必须达标 ——
		// 也就是"字和底同色、完全看不出来"这种事不该再出现。
		bool allReadable = true;
		float worst = 99.f;
		for (int br = 0; br <= 255 && allReadable; br += 51) {
			for (int bgc = 0; bgc <= 255 && allReadable; bgc += 51) {
				for (int bb = 0; bb <= 255 && allReadable; bb += 51) {
					const uint32_t bg = ((uint32_t)br << 24) | ((uint32_t)bgc << 16)
						| ((uint32_t)bb << 8) | 0xFFu;
					for (int fr = 0; fr <= 255 && allReadable; fr += 51) {
						for (int fg = 0; fg <= 255 && allReadable; fg += 51) {
							for (int fb = 0; fb <= 255; fb += 51) {
								const uint32_t fgc = ((uint32_t)fr << 24) | ((uint32_t)fg << 16)
									| ((uint32_t)fb << 8) | 0xFFu;
								const float ratio = Util::contrastRatio(
									Util::readableTextColor(bg, fgc), bg);
								worst = (std::min)(worst, ratio);
								if (ratio < 2.9f) { allReadable = false; break; }
							}
						}
					}
				}
			}
		}
		check(allReadable, L"任意底色/字色组合重绘后都可读（对比度 ≥ 2.9）");
		if (g_log) fwprintf(g_log, L"      最低对比度 = %.2f\n", worst);
	}

	// —— 翻译方向：拉丁字母语种不能硬判成英语（#261）——
	{
		const std::wstring es = L"Hola, \u00bfc\u00f3mo est\u00e1s?";
		const std::wstring fr = L"Bonjour, comment allez-vous ?";
		const std::wstring de = L"Guten Morgen, wie geht es Ihnen?";
		const std::wstring pt = L"Ol\u00e1, como vai voc\u00ea?";
		const std::wstring en = L"This is a test for the translator.";
		check(TranslateLangs::detect(es).empty(), L"翻译检测：西语不被强行判成英语");
		check(TranslateLangs::detect(L"Hola, como estas?").empty(), L"翻译检测：无重音西语也不被当成英语");
		check(TranslateLangs::detect(fr).empty(), L"翻译检测：法语不被强行判成英语");
		check(TranslateLangs::detect(de).empty(), L"翻译检测：德语不被强行判成英语");
		check(TranslateLangs::detect(pt).empty(), L"翻译检测：葡语不被强行判成英语");
		check(TranslateLangs::detect(L"Ola, como vai voce?").empty(), L"翻译检测：无重音葡语也不被当成英语");
		check(TranslateLangs::detect(L"As coisas sao boas").empty(), L"翻译检测：葡语常用词不被当成英语");
		check(TranslateLangs::detect(en) == L"en", L"翻译检测：明显英语仍识别为 en");
		check(TranslateLangs::detect(L"Please select an option:") == L"en",
			L"翻译检测：Please…an 不再被德语 an 抵消成 auto（#250）");
		// 离线模型没有服务端 auto，本地也要把常见拉丁语种认出来；否则 auto→en 时会把
		// 德语等当成英文，再触发 en→en 自动换向，最后把「德语→英语」翻成中文。
		const std::wstring deSms = L"Vielen Dank für diese Information. Ihre zeitnahe Antwort wird sehr geschätzt. Es tut mir leid zu hören, dass Sie Probleme beim Empfang von SMS-Nachrichten hatten.\n"
			L"Bevor wir mit der dauerhaften Löschung des Kontos fortfahren, können wir zunächst helfen, indem wir die SMS-Zwei-Faktor-Authentifizierung (2FA) deaktivieren, damit Sie leichter wieder Zugriff erhalten können.";
		const bool hasOfflineLid = FastTextModel::ensureLoaded();
		if (hasOfflineLid) {
			check(TranslateLangs::detectOffline(de) == L"de", L"离线语种：Guten Morgen… 识别为德语");
			check(TranslateLangs::detectOffline(es) == L"es", L"离线语种：Hola, ¿cómo estás? 识别为西语");
			check(TranslateLangs::detectOffline(fr) == L"fr", L"离线语种：Bonjour… 识别为法语");
			check(TranslateLangs::detectOffline(pt) == L"pt", L"离线语种：Olá, como vai você? 识别为葡语");
			check(TranslateLangs::detectOffline(L"Hola, como estas?") == L"es", L"离线语种：无重音西语也能认出");
			check(TranslateLangs::detectOffline(L"Ola, como vai voce?") == L"pt", L"离线语种：无重音葡语也能认出");
			check(TranslateLangs::detectOffline(deSms) == L"de", L"离线语种：德语短信整段不被判成英语");
			check(TranslateLangs::detectOffline(en) == L"en" && TranslateLangs::detectOffline(L"Hello") == L"en",
				L"离线语种：明显英语仍识别为 en");
		}

		std::wstring src = L"auto", tgt = L"zh-CN";
		TranslateLangs::resolveDirection(src, tgt, es);
		check(src == L"auto" && tgt == L"zh-CN", L"翻译方向：auto→中文 西语保留 auto（谷歌走 sl=auto）");

		src = L"auto"; tgt = L"en";
		TranslateLangs::resolveDirection(src, tgt, es);
		check(src == L"auto" && tgt == L"en", L"翻译方向：auto→en 西语保留 auto，不误换向");

		src = L"auto"; tgt = L"es";
		TranslateLangs::resolveDirection(src, tgt, es);
		check(src == L"auto" && tgt == L"es", L"翻译方向：auto→西语 保留 auto（同语种由服务端处理）");

		src = L"auto"; tgt = L"auto";
		TranslateLangs::resolveDirection(src, tgt, es);
		check(src == L"auto" && tgt == L"zh-CN", L"翻译方向：截图目标自动 西语默认翻成中文");

		src = L"auto"; tgt = L"en";
		TranslateLangs::resolveDirection(src, tgt, en);
		check(src == L"en" && tgt == L"zh-CN", L"翻译方向：明显英语 + 目标 en 仍自动换向中文");

		src = L"auto"; tgt = L"en";
		TranslateLangs::resolveDirection(src, tgt, L"Hello");
		check(src == L"en" && tgt == L"zh-CN", L"翻译方向：简短英语问候仍自动换向中文");

		if (hasOfflineLid) {
			src = L"auto"; tgt = L"en";
			TranslateLangs::resolveDirection(src, tgt, es, true);
			check(src == L"es" && tgt == L"en", L"翻译方向：离线模式识别出西语，目标 en 不换向");

			src = L"auto"; tgt = L"en";
			TranslateLangs::resolveDirection(src, tgt, deSms, true, true);
			check(src == L"de" && tgt == L"en",
				L"翻译方向：离线 自动→英语 德语识别为 de，保持目标英语（不再误翻成中文）");
		}

		// 截图翻译用户明确选了目标语言：严格保留所选目标，哪怕源语与目标同名。
		src = L"auto"; tgt = L"en";
		TranslateLangs::resolveDirection(src, tgt, en, false, true);
		check(src == L"en" && tgt == L"en",
			L"翻译方向：锁定目标 en，英文原文仍按 en→en（不自动换向中文）");

		src = L"auto"; tgt = L"zh-CN";
		TranslateLangs::resolveDirection(src, tgt, L"这是一个中文测试句子。", false, true);
		check(src == L"zh-CN" && tgt == L"zh-CN",
			L"翻译方向：锁定目标中文，中文原文仍按 zh→zh（不自动换向英语）");

		src = L"en"; tgt = L"en";
		TranslateLangs::resolveDirection(src, tgt, en, false, true);
		check(tgt == L"en", L"翻译方向：显式源语也等于目标时，锁定目标不被改掉");

		src = L"auto"; tgt = L"auto";
		TranslateLangs::resolveDirection(src, tgt, en, false, false);
		check(src == L"en" && tgt == L"zh-CN",
			L"翻译方向：auto 目标仍保持原自动规则（未锁定时英文默认翻中文）");
	}

	// —— 剪贴板 24bpp DIB：透明圆角/投影不能直接丢 alpha 变黑（#256）——
	{
		// 预乘黑色投影：RGB=0、alpha=64，白底应得到浅灰（255-(255-64)=191），而不是纯黑
		BYTE src[4]{ 0, 0, 0, 64 };
		BYTE dst[3]{};
		ClipboardAlpha::flattenOverWhite(src, 1, dst, true);
		check(dst[0] == 191 && dst[1] == 191 && dst[2] == 191,
			L"剪贴板透明：预乘黑色投影铺白底后为浅灰（不是 0 黑块）");
		// 预乘彩色半透明：白底 = c + (255-a)
		BYTE prem[4]{ 50, 100, 150, 128 };
		ClipboardAlpha::flattenOverWhite(prem, 1, dst, true);
		check(dst[0] == 177 && dst[1] == 227 && dst[2] == 255,
			L"剪贴板透明：预乘彩色像素按 c+(255-a) 铺白底");
		// 直通 alpha：白底 = (c*a + 255*(255-a) + 127) / 255
		BYTE straight[4]{ 200, 100, 50, 128 };
		ClipboardAlpha::flattenOverWhite(straight, 1, dst, false);
		check(dst[0] == (BYTE)((200 * 128 + 255 * 127 + 127) / 255)
			&& dst[1] == (BYTE)((100 * 128 + 255 * 127 + 127) / 255)
			&& dst[2] == (BYTE)((50 * 128 + 255 * 127 + 127) / 255),
			L"剪贴板透明：直通 alpha 按标准白底合成");
		BYTE clear[4]{ 12, 34, 56, 0 };
		ClipboardAlpha::flattenOverWhite(clear, 1, dst, true);
		check(dst[0] == 255 && dst[1] == 255 && dst[2] == 255,
			L"剪贴板透明：全透明像素铺白底为纯白");
		BYTE opaque[4]{ 12, 34, 56, 255 };
		ClipboardAlpha::flattenOverWhite(opaque, 1, dst, true);
		check(dst[0] == 12 && dst[1] == 34 && dst[2] == 56,
			L"剪贴板透明：不透明像素保持原色");
		BYTE both[8]{ 1, 2, 3, 255, 4, 5, 6, 128 };
		check(!ClipboardAlpha::hasTransparency(both, 1)
			&& ClipboardAlpha::hasTransparency(both, 2),
			L"剪贴板透明：大图快路径只在全不透明时启用");

		// 文件编码前的 alpha 归一化：预乘边缘必须还原成直通色，不能把暗边写进 PNG。
		BYTE pngEdge[4]{ 128, 64, 32, 128 };   // 预乘 BGRA，对应直通 (B,G,R,A)=(255,128,64,128)
		ClipboardAlpha::unpremultiplyInPlace(pngEdge, 1);
		check(pngEdge[0] == 255 && pngEdge[1] == 128 && pngEdge[2] == 64 && pngEdge[3] == 128,
			L"PNG 透明：预乘边缘还原直通 alpha，避免圆角/投影出现暗描边");
		BYTE clearEdge[4]{ 9, 8, 7, 0 };
		ClipboardAlpha::unpremultiplyInPlace(clearEdge, 1);
		check(clearEdge[0] == 0 && clearEdge[1] == 0 && clearEdge[2] == 0 && clearEdge[3] == 0,
			L"PNG 透明：全透明像素的 RGB 不保留无意义的预乘残留");
		BYTE flatBgra[4]{};
		ClipboardAlpha::flattenOverWhiteBgra(both + 4, 1, flatBgra, true);
		check(flatBgra[0] == 131 && flatBgra[1] == 132 && flatBgra[2] == 133 && flatBgra[3] == 255,
			L"JPEG/BMP 透明：无 alpha 容器按白底铺平为不透明 BGRA");
		BYTE straightEdge[4]{ 50, 100, 150, 128 };
		ClipboardAlpha::flattenOverWhiteBgra(straightEdge, 1, flatBgra, false);
		check(flatBgra[0] == (BYTE)((50 * 128 + 255 * 127 + 127) / 255)
			&& flatBgra[1] == (BYTE)((100 * 128 + 255 * 127 + 127) / 255)
			&& flatBgra[2] == (BYTE)((150 * 128 + 255 * 127 + 127) / 255)
			&& flatBgra[3] == 255,
			L"JPEG/BMP 透明：直通输入按标准 alpha 合成铺白底");

		// 走一遍真实的 PNG 写盘/解码：2×1 预乘像素写盘后，半透明边必须仍是直通颜色。
		const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		const std::wstring probe = dir + L"selftest-premult.png";
		DeleteFileW(probe.c_str());
		BYTE two[8]{ 128, 64, 32, 128, 10, 20, 30, 255 };
		bool roundTrip = Util::saveToFile(probe, 2, 1, two, 0, true);
		if (roundTrip) {
			auto [rw, rh, back] = Util::loadImagePixels(probe);
			roundTrip = rw == 2 && rh == 1 && back.size() >= 8
				&& back[0] == 255 && back[1] == 128 && back[2] == 64 && back[3] == 128
				&& back[4] == 10 && back[5] == 20 && back[6] == 30 && back[7] == 255;
		}
		if (SUCCEEDED(com)) CoUninitialize();
		check(roundTrip, L"PNG 写盘：预乘输入还原直通 alpha 后落盘，解码边缘不再二次压暗");
	}

	// —— OCR 小图：行框收边 / 背景取色 / 行字高 / 译文定字号 / 合并分段 ——
	{
		g_fail += RunOcrOverlaySelfTest(g_log);
		g_fail += RunOcrTextLayoutSelfTest(g_log);
		// OcrService 对三个引擎统一调用的行框收边（这里直接测同一个共享算法）。
		std::vector<OcrRegion> r(6);
		r[0].x = 0;   r[0].w = 200; r[0].y = 0;  r[0].h = 20;  // center 10
		r[1].x = 0;   r[1].w = 120; r[1].y = 14; r[1].h = 20;  // center 24 → 边界 17
		r[2].x = 0;   r[2].w = 180; r[2].y = 30; r[2].h = 16;  // center 38 → 边界 31
		r[3].x = 0;   r[3].w = 100; r[3].y = 46; r[3].h = 18;  // center 55 → 边界 46.5
		r[4].x = 150; r[4].w = 20;  r[4].y = 4;  r[4].h = 40;  r[4].vertical = true;
		r[5].x = 250; r[5].w = 50;  r[5].y = 3;  r[5].h = 12;
		OcrGeometry::clampHorizontalRegionOverlap(r);
		auto closeTo = [](float a, float b) { return std::fabs(a - b) <= 0.01f; };
		const bool clamped = closeTo(r[0].y, 0.f) && closeTo(r[0].y + r[0].h, 17.f)
			&& closeTo(r[1].y, 17.f) && closeTo(r[1].y + r[1].h, 31.f)
			// r[2] 原始下沿就是 46，尚未碰到中心线边界 46.5；收边只会往里收，不能把框撑大。
			&& closeTo(r[2].y, 31.f) && closeTo(r[2].y + r[2].h, 46.f)
			&& closeTo(r[3].y, 46.5f) && closeTo(r[3].y + r[3].h, 64.f)
			&& r[0].y + r[0].h <= r[1].y + 0.01f
			&& r[1].y + r[1].h <= r[2].y + 0.01f
			&& r[2].y + r[2].h <= r[3].y + 0.01f
			&& closeTo(r[4].y, 4.f) && closeTo(r[4].h, 40.f)
			&& closeTo(r[5].y, 3.f) && closeTo(r[5].h, 12.f);
		check(clamped, L"OCR行框：三个引擎共用的收边不重叠，且不误伤竖排/跨列");
	}

	// —— 长截图四边裁剪导出矩形 ——
	{
		const auto zero = LongCrop::resolve(800, 1200, 0, 0, 0, 0);
		check(zero.x0 == 0 && zero.x1 == 800 && zero.y0 == 0 && zero.y1 == 1200
			&& zero.width() == 800 && zero.height() == 1200,
			L"长截图裁剪：未裁剪时导出矩形就是整张画布");
		const auto edges = LongCrop::resolve(800, 1200, 30, 40, 50, 60);
		check(edges.x0 == 50 && edges.x1 == 740 && edges.y0 == 30 && edges.y1 == 1160
			&& edges.width() == 690 && edges.height() == 1130,
			L"长截图裁剪：上下左右同时裁剪后，宽高与四边都按源像素换算");
		const auto single = LongCrop::resolve(800, 1200, 0, 0, 100, 25);
		check(single.x0 == 100 && single.x1 == 775 && single.y0 == 0 && single.y1 == 1200,
			L"长截图裁剪：只裁剪左右时高度不变，粘贴/复制用导出后的宽度");
		const auto tiny = LongCrop::resolve(800, 1200, 5000, 5000, 5000, 5000);
		check(tiny.width() == 1 && tiny.height() == 1 && tiny.x0 == 799 && tiny.x1 == 800
			&& tiny.y0 == 1199 && tiny.y1 == 1200,
			L"长截图裁剪：极端越界值夹紧到至少 1×1，不会导出越界或空图");
	}

	// —— 快捷浮窗弹出位置 ——
	{
		const RECT work{ 0, 0, 2560, 1600 };
		int x = 0, y = 0;
		ClipboardPlacement::resolve(work, POINT{ 1280, 700 }, 360, 520, 12, 0, x, y);
		const bool centered = x == 1100 && y == 440;
		ClipboardPlacement::resolve(work, POINT{ 1280, 700 }, 360, 520, 12, 1, x, y);
		const bool below = x == 1100 && y == 712;
		ClipboardPlacement::resolve(work, POINT{ 1280, 700 }, 360, 520, 12, 2, x, y);
		const bool above = x == 1100 && y == 168;
		ClipboardPlacement::resolve(work, POINT{ 1280, 700 }, 360, 520, 12, 3, x, y);
		const bool upperRight = x == 1292 && y == 168;
		ClipboardPlacement::resolve(work, POINT{ 1280, 700 }, 360, 520, 12, 4, x, y);
		const bool lowerRight = x == 1292 && y == 712;
		check(centered && below && above && upperRight && lowerRight,
			L"快捷浮窗位置：默认居中、中下、中上、右上、右下五种位置换算正确");
		const int uiOrder[] = { 0, 2, 1, 3, 4 };
		bool orderOk = true;
		for (int ui = 0; ui < 5; ++ui) {
			const int pos = ClipboardPlacement::uiIndexToPosition(ui);
			if (pos != uiOrder[ui] || ClipboardPlacement::positionToUiIndex(pos) != ui)
				orderOk = false;
		}
		check(orderOk, L"快捷浮窗位置：下拉顺序为默认、中上、中下、右上、右下且与旧配置值对应");

		ClipboardPlacement::resolve(RECT{ 0, 0, 1920, 1040 }, POINT{ 1000, 700 }, 360, 520, 12, 1, x, y);
		const bool belowFlips = x == 820 && y == 168;
		ClipboardPlacement::resolve(RECT{ 0, 0, 1920, 1040 }, POINT{ 1000, 700 }, 360, 520, 12, 2, x, y);
		const bool aboveFits = x == 820 && y == 168;
		check(belowFlips && aboveFits, L"快捷浮窗位置：下方空间不足时翻到上方，上方空间够时保持中上");

		ClipboardPlacement::resolve(RECT{ 0, 0, 1920, 1040 }, POINT{ 1800, 700 }, 360, 520, 12, 3, x, y);
		check(x == 1428 && y == 168, L"快捷浮窗位置：右上靠屏幕右边时翻到光标左侧");

		ClipboardPlacement::resolve(RECT{ 0, 0, 1920, 1040 }, POINT{ 1800, 700 }, 360, 520, 12, 4, x, y);
		check(x == 1428 && y == 168, L"快捷浮窗位置：右下靠屏幕右下角时翻到光标左上侧");
	}

	// —— 贴图垂直翻转 ——
	{
		std::vector<BYTE> px{ 1, 2, 3, 4,  5, 6, 7, 8,  9, 10, 11, 12 };
		ImageTransform::flipVertical(px, 1, 3);
		check(px == std::vector<BYTE>{ 9, 10, 11, 12,  5, 6, 7, 8,  1, 2, 3, 4 },
			L"贴图垂直翻转：上下两行互换，奇数行保持原地");
	}

	// —— DPI 逻辑↔物理像素：全项目只走 DpiUtil 这一套 ——
	{
		const float dpi = 1.5f;
		const float physical = DpiUtil::px(17.f, dpi);
		check(std::fabs(physical - 25.5f) < 0.001f
			&& std::fabs(DpiUtil::fromPx(physical, dpi) - 17.f) < 0.001f,
			L"DPI 换算：17 逻辑像素在 150% 下为 25.5 物理像素且可逆");
		const float wide = DpiUtil::px(17.f, 2.f);
		check(std::fabs(DpiUtil::fromPx(wide, 2.f) - 17.f) < 0.001f
			&& std::fabs(DpiUtil::fromPx(48.f, 0.f) - 48.f) < 0.001f
			&& DpiUtil::normalized(-1.f) == 1.f,
			L"DPI 换算：200% 往返一致，损坏的 DPI 统一按 100% 处理");
	}

	// —— 选区投影：连续柔化，不是一圈圈硬描边 ——
	{
		const auto shadow = ShadowBlur::make(40, 30, 20, 8.f, 1.5f, 10, 0, 0, 0, 64);
		bool smooth = shadow.width == 80 && shadow.height == 70 && !shadow.bgra.empty();
		if (smooth) {
			const int midY = 35;
			auto alphaAt = [&](int x) { return shadow.bgra[((size_t)midY * shadow.width + x) * 4 + 3]; };
			const int core = alphaAt(35);
			int prev = 256;
			for (int x = 60; x < 78; ++x) {
				const int a = alphaAt(x);
				if (a > prev) smooth = false;
				prev = a;
			}
			smooth = smooth && core >= 60 && core <= 64 && alphaAt(78) <= 2;
			const auto none = ShadowBlur::make(40, 30, 20, 8.f, 1.5f, 0, 0, 0, 0, 64);
			smooth = smooth && none.bgra.empty();
		}
		check(smooth, L"选区投影：实心圆角蒙版经连续柔化，向外平滑衰减、关闭时无图");
	}

	// —— 贴图重烘焙：去掉源阴影，按贴图更大的圆角重新裁内容并补回同配方阴影 ——
	{
		const int sw = 24, sh = 20;
		std::vector<BYTE> square((size_t)sw * sh * 4u, 255);
		ImageTransform::PixelRect src{ 0, 0, sw, sh, 0.f, 4, 0x00000040u };
		const auto rebuilt = PinShadow::rebuild(square, sw, sh, src, 6.f);
		bool ok = rebuilt.width == 40 && rebuilt.height == 36 && rebuilt.pad == 8
			&& rebuilt.radius == 6.f && rebuilt.pixels.size() == (size_t)40 * 36 * 4u;
		if (ok) {
			auto alpha = [&](int x, int y) { return rebuilt.pixels[((size_t)y * rebuilt.width + x) * 4u + 3u]; };
			// 外接方块的左上角落在圆角外：只能看到新阴影，不能再露出不透明的直角。
			ok = alpha(8, 8) < 128 && alpha(28, 26) > 250;
		}
		// 无源阴影时仍要把直角内容裁成贴图圆角（只裁轮廓，不凭空加阴影）。
		ImageTransform::PixelRect noShadow{ 0, 0, sw, sh, 0.f, 0, 0 };
		const auto clipped = PinShadow::rebuild(square, sw, sh, noShadow, 6.f);
		if (ok && clipped.width == sw && clipped.height == sh) {
			const size_t corner = (size_t)3, center = ((size_t)10 * sw + 12) * 4u + 3u;
			ok = clipped.pixels[corner] < 64 && clipped.pixels[center] == 255;
		}
		else ok = false;
		// 本来就不需要放大圆角时，方块仍保持不透明（对照，证明不是把内容无条件切角）。
		const auto squareKept = PinShadow::rebuild(square, sw, sh, src, 0.f);
		ok = ok && squareKept.width == 40 && squareKept.pixels[((size_t)8 * 40 + 8) * 4u + 3u] == 255;
		check(ok, L"贴图重烘焙：裁掉源阴影后按更大圆角重建，圆角外不露直角且可不再加阴影");
	}

	// —— 贴图内容范围：导出阴影的透明边不是可编辑底图内容 ——
	{
		const int w = 12, h = 10;
		std::vector<BYTE> px((size_t)w * h * 4, 0);
		for (int y = 0; y < h; ++y) {
			for (int x = 0; x < w; ++x) {
				BYTE a = 0;
				if (x >= 4 && x < 9 && y >= 2 && y < 8) a = 255;      // 实际截图内容
				else if (x >= 1 && x < 11 && y >= 1 && y < 9) a = 57; // 半透明阴影（<50%）
				px[(static_cast<size_t>(y) * w + x) * 4 + 3] = a;
			}
		}
		const auto r = ImageTransform::opaqueContentRect(px.data(), w, h);
		check(r.left == 4 && r.top == 2 && r.right == 9 && r.bottom == 8
			&& r.width() == 5 && r.height() == 6,
			L"钉图内容范围：忽略低透明阴影边，只保留不透明截图区域");

		std::vector<BYTE> translucent((size_t)w * h * 4, 127);
		const auto fallback = ImageTransform::opaqueContentRect(translucent.data(), w, h);
		check(fallback.left == 0 && fallback.top == 0 && fallback.right == w && fallback.bottom == h,
			L"钉图内容范围：没有不透明像素的图退回整张位图");
		translucent[(3 * w + 7) * 4 + 3] = 128;
		const auto one = ImageTransform::opaqueContentRect(translucent.data(), w, h);
		check(one.left == 7 && one.top == 3 && one.right == 8 && one.bottom == 4,
			L"钉图内容范围：50% alpha 边界按像素准确取闭开区间");

		// 只用 alpha 轮廓模拟圆角矩形的上边直段：首行从 x=3 开始、中间行铺到 x=0。
		// 扫描结果的外接框仍是整张内容，内缩 3 对应的保守蒙版半径为 6。
		const int rw = 14, rh = 12;
		std::vector<BYTE> rounded((size_t)rw * rh * 4, 0);
		for (int y = 0; y < rh; ++y) {
			for (int x = 0; x < rw; ++x) {
				const int inset = (y < 3 || y >= rh - 3) ? 3 : 0;
				if (x >= inset && x < rw - inset)
					rounded[(static_cast<size_t>(y) * rw + x) * 4 + 3] = 255;
			}
		}
		const auto rr = ImageTransform::opaqueContentRect(rounded.data(), rw, rh);
		check(rr.left == 0 && rr.top == 0 && rr.right == rw && rr.bottom == rh
			&& rr.cornerRadius == 6.f,
			L"钉图内容范围：从 alpha 外沿得到保守透明圆角蒙版");

		// 回归用户现场：0.1.35 日志 pin: created 568x224，配置 selection.shadow=10。
		// 导出在四边各加 shadow*2=20 的透明阴影边，可编辑内容应为中间 528x184。
		const int pinW = 568, pinH = 224, pad = 20;
		std::vector<BYTE> pinPixels((size_t)pinW * pinH * 4, 0);
		for (int y = pad; y < pinH - pad; ++y)
			for (int x = pad; x < pinW - pad; ++x)
				pinPixels[(static_cast<size_t>(y) * pinW + x) * 4 + 3] = 255;
		for (int y = 0; y < pinH; ++y)
			for (int x = 0; x < pinW; ++x) {
				const bool inside = x >= pad && x < pinW - pad && y >= pad && y < pinH - pad;
				if (!inside && x >= 2 && x < pinW - 2 && y >= 2 && y < pinH - 2)
					pinPixels[(static_cast<size_t>(y) * pinW + x) * 4 + 3] = 57;
			}
		const auto pinRect = ImageTransform::opaqueContentRect(pinPixels.data(), pinW, pinH);
		check(pinRect.left == pad && pinRect.top == pad
			&& pinRect.right == pinW - pad && pinRect.bottom == pinH - pad,
			L"钉图内容范围：568x224 阴影 10 的钉图只把中间 528x184 当水印范围");
	}

	// —— 常用系统快捷键提示：两套热键设置页共用的分类表 ——
	{
		auto notice = [](const wchar_t* chord) {
			return CommandKeys::shortcutNotice(chord);
		};
		auto isCommon = [&](const wchar_t* chord, const wchar_t* desc) {
			const auto n = notice(chord);
			return n.kind == CommandKeys::ShortcutNoticeKind::Common
				&& n.descriptionKey && wcscmp(n.descriptionKey, desc) == 0;
		};
		auto isReserved = [&](const wchar_t* chord) {
			return notice(chord).kind == CommandKeys::ShortcutNoticeKind::WindowsReserved;
		};
		check(isCommon(L"Ctrl+A", L"shortcut.common.selectAll"), L"快捷键提示：Ctrl+A 识别为全选");
		check(isCommon(L"Ctrl+C", L"shortcut.common.copy")
			&& isCommon(L"Ctrl+V", L"shortcut.common.paste")
			&& isCommon(L"Ctrl+X", L"shortcut.common.cut"), L"快捷键提示：Ctrl+C/V/X 均识别");
		check(isCommon(L"Ctrl+Shift+Z", L"shortcut.common.redo"),
			L"快捷键提示：修饰键顺序不影响常用快捷键识别");
		check(isReserved(L"Ctrl+Shift+Esc") && isReserved(L"Alt+F4") && isReserved(L"Win+R"),
			L"快捷键提示：Windows 系统保留键单独分类");
		check(notice(L"F1").kind == CommandKeys::ShortcutNoticeKind::None
			&& notice(L"F2").kind == CommandKeys::ShortcutNoticeKind::None
			&& notice(L"F5").kind == CommandKeys::ShortcutNoticeKind::None
			&& notice(L"PrintScreen").kind == CommandKeys::ShortcutNoticeKind::None
			&& notice(L"Alt+A").kind == CommandKeys::ShortcutNoticeKind::None
			&& notice(L"Ctrl+Q").kind == CommandKeys::ShortcutNoticeKind::None
			&& notice(L"Win+V").kind == CommandKeys::ShortcutNoticeKind::None
			&& notice(L"Ctrl+Alt+A").kind == CommandKeys::ShortcutNoticeKind::None,
			L"快捷键提示：单键与低频组合不误报");
		check(KeyCapture::keyToStr(VK_SNAPSHOT) == L"PrintScreen"
			&& Ling::Util::strToKey(L"printscreen") == VK_SNAPSHOT,
			L"全局热键：PrintScreen 录制名称与解析往返一致");
		check(CommandKeys::defaultBinding(L"cmd_toggle_magnifier") == L"Ctrl"
			&& CommandKeys::allowModifierOnly(L"cmd_toggle_magnifier"),
			L"系统按键：局部放大默认绑定为连按两次 Ctrl");
	}

	// —— 选区信息栏自适应避让 ——
	{
		using InfoBarPlacement::overlaps;
		const D2D1_RECT_F bounds = D2D1::RectF(0.f, 0.f, 1000.f, 800.f);
		const D2D1_RECT_F target = D2D1::RectF(100.f, 100.f, 300.f, 200.f);
		const auto normal = InfoBarPlacement::resolve(bounds, target, 180.f, 36.f, 4.f,
			false, 3.f, {});
		check(normal.left == 100.f && normal.bottom <= target.top
			&& !overlaps(normal, target), L"信息栏：默认贴在选区上方且不遮挡选区");

		const D2D1_RECT_F topTarget = D2D1::RectF(0.f, 0.f, 500.f, 600.f);
		const D2D1_RECT_F toolbar = D2D1::RectF(0.f, 604.f, 800.f, 650.f);
		const auto top = InfoBarPlacement::resolve(bounds, topTarget, 150.f, 36.f, 4.f,
			false, 3.f, { toolbar });
		check(!overlaps(top, topTarget) && !overlaps(top, toolbar),
			L"信息栏：贴顶选区避开选区并绕开下方工具栏");
		const auto below = InfoBarPlacement::resolve(bounds, topTarget, 150.f, 36.f, 4.f,
			true, 3.f, { toolbar });
		check(!overlaps(below, topTarget) && !overlaps(below, toolbar),
			L"信息栏：查找元素阶段下方被占用时继续尝试侧边");

		const D2D1_RECT_F rightTarget = D2D1::RectF(820.f, 80.f, 990.f, 180.f);
		const auto right = InfoBarPlacement::resolve(bounds, rightTarget, 180.f, 36.f, 4.f,
			false, 3.f, {});
		check(right.right <= bounds.right && right.left >= bounds.left
			&& right.top >= bounds.top && right.bottom <= bounds.bottom
			&& !overlaps(right, rightTarget), L"信息栏：靠右选区自动夹回屏幕内且不遮挡选区");

		const D2D1_RECT_F full = bounds;
		const auto fallback = InfoBarPlacement::resolve(bounds, full, 180.f, 36.f, 4.f,
			false, 3.f, {});
		check(fallback.left == 3.f && fallback.top == 3.f,
			L"信息栏：全屏四边都无空位时按原规则框内兜底");
	}

	// —— 更新检查：以本地上午 10 点换日 ——
	{
		check(UpdateSchedule::civilDay(1970, 1, 1) == 0, L"更新检查：1970-01-01 的日期序号为 0");
		check(UpdateSchedule::civilDay(2000, 1, 1) == 10957, L"更新检查：跨世纪日期序号正确");
		check(UpdateSchedule::civilDay(2026, 12, 24) == 20811, L"更新检查：2026-12-24 日期序号正确");

		const auto localTime = [](WORD year, WORD month, WORD day, WORD hour, WORD minute, WORD second, WORD ms) {
			SYSTEMTIME t{};
			t.wYear = year; t.wMonth = month; t.wDay = day;
			t.wHour = hour; t.wMinute = minute; t.wSecond = second; t.wMilliseconds = ms;
			return t;
		};
		const SYSTEMTIME beforeCheck = localTime(2026, 12, 24, 9, 59, 59, 500);
		const SYSTEMTIME checkTime = localTime(2026, 12, 24, 10, 0, 0, 0);
		const SYSTEMTIME justAfterCheck = localTime(2026, 12, 24, 10, 0, 0, 1);
		const SYSTEMTIME night = localTime(2026, 12, 24, 23, 59, 59, 999);
		const long long beforeCycle = UpdateSchedule::cycleDay(beforeCheck);
		const long long newCycle = UpdateSchedule::cycleDay(checkTime);
		check(beforeCycle == UpdateSchedule::civilDay(2026, 12, 23),
			L"更新检查：09:59 仍属于前一天开始的周期");
		check(newCycle == UpdateSchedule::civilDay(2026, 12, 24) && newCycle == beforeCycle + 1,
			L"更新检查：10:00 整进入新周期");
		check(!UpdateSchedule::due(beforeCycle, beforeCycle, 1)
			&& UpdateSchedule::due(beforeCycle, newCycle, 1),
			L"更新检查：每天在次日上午 10 点到期，10 点前不提前查");
		check(!UpdateSchedule::due(20811, 20817, 7) && UpdateSchedule::due(20811, 20818, 7),
			L"更新检查：每周满 7 天到期");
		check(!UpdateSchedule::due(20811, 20840, 30) && UpdateSchedule::due(20811, 20841, 30),
			L"更新检查：每月满 30 天到期");
		check(UpdateSchedule::due(0, beforeCycle, 30), L"更新检查：首次启动视为从未查过");
		check(UpdateSchedule::msUntilNextCheck(beforeCheck) == 500ull,
			L"更新检查：09:59:59.500 等到上午 10 点只差 500ms");
		check(UpdateSchedule::msUntilNextCheck(checkTime) == 24ull * 60 * 60 * 1000,
			L"更新检查：10:00 整启动立即检查，下一次等待为次日 10 点");
		check(UpdateSchedule::msUntilNextCheck(justAfterCheck) == 24ull * 60 * 60 * 1000 - 1,
			L"更新检查：10:00:00.001 启动立即检查，定时器指向次日 10 点");
		check(UpdateSchedule::msUntilNextCheck(night) == 10ull * 60 * 60 * 1000 + 1,
			L"更新检查：23:59:59.999 启动立即检查，定时器指向次日 10 点");
	}

	// —— OCR 勋章：版本与更新标记 ——
	{
		check(OcrBadge::runtime(L"运行时", L"可更新：", L"1.4.0", L"1.4.0", false)
			== L"运行时 v1.4.0", L"OCR 勋章：正常状态显示已安装的运行时版本");
		check(OcrBadge::runtime(L"运行时", L"可更新：", L"1.4.0", L"1.3.0", true)
			== L"可更新：运行时 v1.4.0", L"OCR 勋章：运行时更新时前置状态词并显示目标版本");
		check(OcrBadge::runtime(L"Runtime", L"New ", L"1.4.0", L"1.3.0", true)
			== L"New Runtime v1.4.0", L"OCR 勋章：英文更新状态在前并显示目标版本");
		check(OcrBadge::tier(L"PP-OCRv6 标准", L"可更新：", false) == L"PP-OCRv6 标准"
			&& OcrBadge::tier(L"PP-OCRv6 Tiny", L"New ", true) == L"New PP-OCRv6 Tiny",
			L"OCR 勋章：只有落后的模型档位带更新标记");
		check(OcrBadge::visible(true, false, false, true)
			&& !OcrBadge::visible(false, false, false, true)
			&& !OcrBadge::visible(false, false, true, false),
			L"OCR 勋章：共用运行时落后时不误标未安装的模型档位");
	}

	// —— 快捷剪贴板分页条数 ——
	{
		int value = 0;
		check(ClipboardPaging::kDefaultPageSize == 100
			&& ClipboardPaging::parsePageSize(L"10", value) == ClipboardPaging::ParseResult::Limited && value == 10,
			L"剪贴板分页：默认 100，自定义下限 10 有效");
		check(ClipboardPaging::parsePageSize(L"3333", value) == ClipboardPaging::ParseResult::Limited && value == 3333,
			L"剪贴板分页：自定义上限 3333 有效");
		check(ClipboardPaging::parsePageSize(L"3334", value) == ClipboardPaging::ParseResult::Unlimited && value == -1,
			L"剪贴板分页：超过 3333 按不限制处理");
		check(ClipboardPaging::parsePageSize(L"999999999999999999999999999999", value)
			== ClipboardPaging::ParseResult::Unlimited && value == -1,
			L"剪贴板分页：超长数字不会溢出并按不限制处理");
		check(ClipboardPaging::parsePageSize(L"9", value) == ClipboardPaging::ParseResult::Invalid
			&& ClipboardPaging::parsePageSize(L"0", value) == ClipboardPaging::ParseResult::Invalid
			&& ClipboardPaging::parsePageSize(L"", value) == ClipboardPaging::ParseResult::Invalid
			&& ClipboardPaging::parsePageSize(L"12x", value) == ClipboardPaging::ParseResult::Invalid
			&& ClipboardPaging::parsePageSize(L"-10", value) == ClipboardPaging::ParseResult::Invalid,
			L"剪贴板分页：0、低于 10、空值和非整数不生效");
		check(Setting::kClipboardPageSize == 50 && ClipboardPaging::kDefaultPageSize == 100,
			L"历史分页：每页 50，独立于快捷浮窗默认 100");
	}

	// —— 鼠标模拟：右键波纹的独立色号（录制侧重画用同一份） ——
	{
		auto countDominant = [](UINT32 clickColor, UINT32 layerColor, int& red, int& green) {
			MagnifierDraw::ClickOverlayFrame f;
			f.enabled = true;
			f.ripple = true;
			f.color = layerColor;
			f.dpi = 1.f;
			MagnifierDraw::ClickFx click;
			click.screenPt = POINT{ 32, 26 };
			click.t = GetTickCount64() - 40;
			click.color = clickColor;
			f.clicks.push_back(click);
			std::vector<BYTE> px(64u * 64u * 4u, 0);
			MagnifierDraw::drawClickOverlay(px, 64, 64, 0, 0, f, false);
			red = 0;
			green = 0;
			for (size_t i = 0; i < (size_t)64 * 64; ++i) {
				const BYTE* p = px.data() + i * 4;
				if (p[3] == 0) continue;
				const int r = p[2], g = p[1], b = p[0];
				if (r > g && r > b) ++red;
				else if (g > r && g > b) ++green;
			}
		};
		int red = 0, green = 0;
		countDominant(MouseFx::rightClickColor, 0x0FDC78FFu, red, green);
		check(red > 0 && green == 0, L"鼠标模拟：右键波纹按 FF383C 单独着色，不混入原单色");
		countDominant(0, 0x0FDC78FFu, red, green);
		check(green > 0 && red == 0, L"鼠标模拟：没有独立色号的点击仍沿用整层单色");
	}

	// —— 手写笔压感 / 倾斜 / 旋转：真实笔尖参数参与笔迹轮廓宽度；鼠标路径保持原样 ——
	{
		Microsoft::WRL::ComPtr<ID2D1Factory> d2d;
		const HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf());
		check(SUCCEEDED(hr) && d2d, L"手写笔压感：D2D 工厂可创建");
		if (d2d) {
			std::vector<D2D1_POINT_2F> pts;
			std::vector<int64_t> times;
			std::vector<FreehandStroke::InkSample> low, high;
			for (int i = 0; i < 48; ++i) {
				pts.push_back(D2D1::Point2F(10.f + (float)i * 6.f, 80.f));
				times.push_back((int64_t)i * 8);
				low.push_back({ 0.05f, 0.f, 0.f, 0.f });
				high.push_back({ 1.f, 0.f, 0.f, 0.f });
			}
			auto bounds = [](ID2D1Geometry* g) {
				D2D1_RECT_F r{};
				if (g) g->GetBounds(nullptr, &r);
				return r;
			};
			const auto gLow = FreehandStroke::outline(d2d.Get(), pts, 24.f, false, times, true, &low);
			const auto gHigh = FreehandStroke::outline(d2d.Get(), pts, 24.f, false, times, true, &high);
			const auto gMouse = FreehandStroke::outline(d2d.Get(), pts, 24.f, false, times, true);
			const auto rLow = bounds(gLow.Get());
			const auto rHigh = bounds(gHigh.Get());
			const auto rMouse = bounds(gMouse.Get());
			const float hLow = rLow.bottom - rLow.top;
			const float hHigh = rHigh.bottom - rHigh.top;
			const float hMouse = rMouse.bottom - rMouse.top;
			check(gLow && gHigh && gMouse && hHigh > hLow * 1.7f,
				L"手写笔压感：高压力笔迹明显粗于低压力笔迹");
			check(gMouse && approx(hMouse, 24.f, 0.6f),
				L"手写笔压感：鼠标硬笔仍为等宽");
			// 手写笔数据长度不匹配时退回鼠标路径，不崩、不误用
			std::vector<FreehandStroke::InkSample> shortPressure(2, { 0.1f, 0.f, 0.f, 0.f });
			const auto gFallback = FreehandStroke::outline(d2d.Get(), pts, 24.f, false, times, true, &shortPressure);
			const auto rFallback = bounds(gFallback.Get());
			check(gFallback && approx(rFallback.bottom - rFallback.top, 24.f, 0.6f),
				L"手写笔压感：压力数组不完整时退回等宽路径");

			// 旋转：有旋转传感器时笔尖是扁椭圆，水平笔画在 0° 与 90° 下宽度不同
			std::vector<FreehandStroke::InkSample> rot0(pts.size(), { 1.f, 0.f, 0.f, 0.f });
			std::vector<FreehandStroke::InkSample> rot90(pts.size(), { 1.f, 0.f, 0.f, 90.f });
			const auto gRot0 = FreehandStroke::outline(d2d.Get(), pts, 24.f, false, times, true, &rot0, false, true);
			const auto gRot90 = FreehandStroke::outline(d2d.Get(), pts, 24.f, false, times, true, &rot90, false, true);
			const auto rRot0 = bounds(gRot0.Get());
			const auto rRot90 = bounds(gRot90.Get());
			check(gRot0 && gRot90 && (rRot90.bottom - rRot90.top) > (rRot0.bottom - rRot0.top) * 1.5f,
				L"手写笔旋转：扁笔尖旋转 90° 后笔迹宽度变大");

			// 倾斜：没有旋转传感器时，倾斜方向决定扁笔尖方向
			std::vector<D2D1_POINT_2F> vpts;
			std::vector<int64_t> vtimes;
			for (int i = 0; i < 48; ++i) {
				vpts.push_back(D2D1::Point2F(80.f, 10.f + (float)i * 6.f));
				vtimes.push_back((int64_t)i * 8);
			}
			std::vector<FreehandStroke::InkSample> flat(vpts.size(), { 1.f, 0.f, 0.f, 0.f });
			std::vector<FreehandStroke::InkSample> tilted(vpts.size(), { 1.f, 60.f, 0.f, 0.f });
			const auto gFlat = FreehandStroke::outline(d2d.Get(), vpts, 24.f, false, vtimes, true, &flat, true, false);
			const auto gTilt = FreehandStroke::outline(d2d.Get(), vpts, 24.f, false, vtimes, true, &tilted, true, false);
			const auto rFlat = bounds(gFlat.Get());
			const auto rTilt = bounds(gTilt.Get());
			check(gFlat && gTilt && (rTilt.right - rTilt.left) > (rFlat.right - rFlat.left) * 1.1f,
				L"手写笔倾斜：倾斜后扁笔尖在横向变宽");
		}
	}

	// —— 动图录制：GIF/WebP/APNG 同帧源，边编边写，再实际解码校验 ——
	g_fail += RunVideoGifSelfTest(g_log);
#if defined(SNOWAIR_SELFTEST)
	VideoGif::RunVideoGifBenchmark(g_log);
	VideoGif::RunVideoGifPipelineBenchmark(g_log);
#endif

	if (g_log)
	{
		fwprintf(g_log, L"\n失败项：%d\n", g_fail);
		fclose(g_log);
	}
	return g_fail;
}
