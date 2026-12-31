#include "pch.h"
#include <UIAutomationClient.h>
// 「放大镜 API 抓帧」这条支线已整体换成 Windows.Graphics.Capture（见 WgcCapture.h）：
//  - WGC 通过 COM 激活使用，exe 导入表里不再有任何"可选系统组件"的静态依赖；
//  - 自身遮罩用 WDA_EXCLUDEFROMCAPTURE 排除（WGC 认它，DXGI 桌面复制不认）。
#include "WgcCapture.h"
#pragma comment(lib, "UIAutomationCore.lib")
#include <timeapi.h>
#include <dwmapi.h>
#pragma comment(lib, "winmm.lib")
#include <include/Ling.h>
#include <mutex>
#include <thread>
#include <memory>
#include <functional>
#include <unordered_map>
#include "CapLong.h"
#include "LongCrop.h"
#include "../RunLog.h"
#include "../TrayIcon.h"
#include "WinCap.h"
#include "CutMask.h"
#include "WinPin.h"
#include "../Tool/ToolLong.h"
#include "../Tool/ToolbarTheme.h"
#include "../App.h"
#include "../Util.h"
#include "ScreenCapture.h"
#include "../Lang.h"
#include "../Setting.h"
#include "../Tool/DpiUtil.h"
using namespace Microsoft::WRL;

namespace {
	// 定时器 id（同一窗口内唯一即可）
	constexpr UINT autoStepMsgId = 18;     // 自动滚动：按节拍投递滚轮
	constexpr UINT pumpMsgId = 19;         // 预览刷新 / 到底判定
	constexpr UINT previewDragPanMsgId = 20;

	constexpr int pumpTickMs = 60;
	// 自动滚动：匀速。按拍投递很小的滚轮量，让页面连续滑而不是一顿一顿。
	// 投递量与投递频率由“画布实际滚过的像素”闭环校准，因此不同应用（一个 notch 走多远
	// 各不相同）表现出的滚动速度一致。
	constexpr int autoTickMs = 8;                     // 节拍源（真正的投递间隔由算法决定）
	constexpr double autoMinPulseIntervalMs = 8.0;    // 事件最密 125 次/秒，再快对页面没意义
	constexpr double autoTargetViewportPerSec = 1.00; // 目标速度：每秒滚过 1 个视口
	constexpr ULONGLONG autoSpeedSampleMs = 320;      // 稳态下每这么久校准一次速度
	constexpr ULONGLONG autoQuickSampleMs = 48;       // 起步窗口取 3 帧左右：16 ms 内通常只有一帧，测速噪声会导致速度估计失真
	constexpr double autoAssumedPxPerUnit = 0.45;     // 给“第一拍”定速用的常见滚轮刻度
	constexpr ULONGLONG autoInjectionFallbackMs = 420; // 投递无效多久后改用真实输入
	constexpr ULONGLONG autoBottomStopMs = 900;       // 画面多久没滚动就认为到底
	constexpr ULONGLONG autoStartGraceMs = 450;       // 起步阶段先给目标应用一点反应时间
	constexpr ULONGLONG autoCaptureStallMs = 1500;    // 这么久一帧都没抓到 = 采集异常（不是"到底"）
	constexpr ULONGLONG autoChangeHoldMs = 3000;      // 画面一直在变却估不出位移时，最多再等这么久
	constexpr double autoMaxWheelUnitsPerSec = 1200;  // 滚轮吞吐硬上限（120 单位 = 一个 notch）
	constexpr double autoMaxRateStep = 1.5;           // 单窗口单次速度调整的最大倍率，限制噪声引起的正反馈
	constexpr int kTooFastRejects = 3;                // 连续这么多帧“在动但拼不上”就提示滚太快
	constexpr ULONGLONG kTooFastHintMs = 1600;        // “滚得太快”提示显示多久
	constexpr int previewRefreshMs = 130;
	constexpr int previewDragPanMs = 16;
	constexpr int captureLoopIdleMs = 40;
	constexpr int captureLoopBusyMs = 6;
	constexpr int maxLongHeight = 36000;
	constexpr int maxPreviewTexDim = 8192;
	constexpr ULONG_PTR syntheticWheelMark = 0x534E4F57;
	CapLong* g_mouseHookOwner = nullptr;

	// 首帧内容校验：HDR 未映射/采集接口异常时常见“尺寸正确、内容全黑”。
	// 只判近黑（并同时要求无明显亮部），避免把正常的深色页面误判成空白。
	bool frameLooksBlank(const std::vector<BYTE>& data, size_t need)
	{
		if (data.size() < need || need < 4) return true;
		const size_t pixels = need / 4;
		const size_t step = std::max<size_t>(1, pixels / 4096);
		const BYTE* p = data.data();
		unsigned maxLuma = 0;
		unsigned long long sum = 0;
		size_t samples = 0;
		for (size_t i = 0; i < pixels; i += step) {
			const unsigned b = p[i * 4], g = p[i * 4 + 1], r = p[i * 4 + 2];
			const unsigned luma = (r * 77 + g * 150 + b * 29) >> 8;
			if (luma > maxLuma) maxLuma = luma;
			sum += luma;
			++samples;
		}
		if (!samples) return true;
		const unsigned avg = (unsigned)(sum / samples);
		return maxLuma < 16 && avg < 8;
	}

	uint64_t frameSignature(const std::vector<BYTE>& data)
	{
		uint64_t h = 1469598103934665603ull;
		const size_t step = std::max<size_t>(4, (data.size() / 4096 / 4) * 4);
		for (size_t i = 0; i + 3 < data.size(); i += step) {
			h = (h ^ data[i]) * 1099511628211ull;
			h = (h ^ data[i + 1]) * 1099511628211ull;
			h = (h ^ data[i + 2]) * 1099511628211ull;
		}
		return h;
	}

	// 每个应用（按进程名）上一次校准好的投递参数：下次在这个应用上开始滚动时直接用，
	// 不需要再从“保守速度”慢慢加速——这就是“一开始就是匀速”的做法。
	struct ScrollRate
	{
		double units{ 0.0 };
		double intervalMs{ 0.0 };
	};
	std::mutex g_scrollRateMutex;
	std::unordered_map<std::wstring, ScrollRate> g_scrollRates;

	// 目标窗口所属进程的可执行文件名（小写）；拿不到时返回空串
	std::wstring processNameOf(HWND hwnd)
	{
		if (!hwnd) return {};
		DWORD pid = 0;
		GetWindowThreadProcessId(hwnd, &pid);
		if (!pid) return {};
		HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
		if (!proc) return {};
		wchar_t path[MAX_PATH]{};
		DWORD size = MAX_PATH;
		std::wstring name;
		if (QueryFullProcessImageNameW(proc, 0, path, &size)) {
			std::wstring full(path, size);
			const auto slash = full.find_last_of(L"\\/");
			name = (slash == std::wstring::npos) ? full : full.substr(slash + 1);
			for (auto& ch : name) ch = (wchar_t)::towlower(ch);
		}
		CloseHandle(proc);
		return name;
	}

	// 选区中心下面是目标应用的窗口；从 z 序顶部找第一个不属于本进程、可见、可用的顶层窗口，
	// 再下钻到真正处理滚轮的渲染子窗口。
	HWND scrollTargetAt(POINT screenPt)
	{
		const DWORD selfPid = GetCurrentProcessId();
		HWND target = nullptr;
		for (HWND w = GetTopWindow(nullptr); w; w = GetWindow(w, GW_HWNDNEXT)) {
			DWORD pid = 0;
			GetWindowThreadProcessId(w, &pid);
			if (pid == selfPid || !IsWindowVisible(w) || !IsWindowEnabled(w)) continue;
			const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
			constexpr LONG_PTR passThrough = WS_EX_LAYERED | WS_EX_TRANSPARENT;
			if ((ex & passThrough) == passThrough) continue;
			RECT bounds{};
			if (GetWindowRect(w, &bounds) && PtInRect(&bounds, screenPt)) {
				target = w;
				break;
			}
		}
		for (int guard = 0; target && guard < 16; ++guard) {
			POINT client = screenPt;
			if (!ScreenToClient(target, &client)) return target;
			HWND child = ChildWindowFromPointEx(target, client,
				CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT);
			if (!child || child == target) break;
			target = child;
		}
		return target;
	}
}

// 按位置滚动用的最小状态：文档总高、当前位置百分比、以及“这个容器到底认不认”的探测结果
struct CapLong::UiaScroll
{
	ComPtr<IUIAutomation> automation;
	ComPtr<IUIAutomationScrollPattern> pattern;
	double totalPx{ 0.0 };   // 文档总高（按 viewSize 换算）
	double pct{ -1.0 };      // 我们命令到的位置百分比
	double startPct{ -1.0 }; // 刚拿到时的位置百分比（用来判断容器是否响应）
	bool confirmed{ false };
	bool disabled{ false };
};

CapLong::CapLong(WinCap* win) : win(win)
{
	auto d2d = Ling::D2D::get();
	d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), textBrush.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0x000000, 0.68f), bgBrush.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0x14 / 255.f, 0x16 / 255.f, 0x1c / 255.f, 1.f), viewportBgBrush.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0x34 / 255.f, 0xC7 / 255.f, 0x59 / 255.f, 0.5f), previewFrameBrush.GetAddressOf());
}

CapLong::~CapLong()
{
	removeMouseHook();
	stopGrabThread();
	stopStitchThread();
}

void CapLong::dispose()
{
	win->killTimer(autoStepMsgId);
	win->killTimer(pumpMsgId);
	win->killTimer(previewDragPanMsgId);
	removeMouseHook();
	stopGrabThread();
	stopStitchThread();
	ensureExcludeFromCapture(false);
	releaseUiaScroll();
	if (tool) tool->close();
}

void CapLong::ensureExcludeFromCapture(bool on)
{
	if (on == excludedFromCapture) return;
	excludedFromCapture = on;
	if (on) App::excludeFromCapture(win->hwnd);
	else App::clearCaptureExclusion(win->hwnd);
}

bool CapLong::showSelViewport() const
{
	if (resultH <= 0) return false;
	// 偏移模式平时显示实时视口（不显示长图切片/绿框）；只有悬停/拖动右侧预览时临时显示长图结果
	if (offsetMode_) return previewHot || previewPanning || selViewportPanning;
	return isFinish || isPaused || previewHot || previewPanning
		|| selViewportPanning || isEditMode();
}

float CapLong::viewRatio() const
{
	return std::clamp(inspectRatio, 0.f, 1.f);
}

float CapLong::viewportRatio() const
{
	const int visH = std::min(imgH, resultH);
	const int maxTop = std::max(1, resultH - visH);
	return std::clamp((float)std::clamp(viewportTop, 0, maxTop) / (float)maxTop, 0.f, 1.f);
}

void CapLong::paint(ID2D1DeviceContext* ctx)
{
	paintImgPreview(ctx);
	paintTrimHandles(ctx);
	// 选区里的主预览（当前视口那一段 1:1 画面）。裁剪改动期间被误删过一次，
	// 表现就是"主窗口没有预览了" —— 它和右侧缩略图是两件事，不能省。
	paintSelViewport(ctx);
	paintTrimLineInSel(ctx);
	// 拖边 / 拖移选区时工具条会被临时收起，右上角的文字提示也一起收起，
	// 否则它压在选区边上，量尺寸的时候很碍事
	if (!isCapturing && !isFinish && !toolChromeHidden) paintStartHint(ctx);
	// 滚动太快、这一帧拼不上：给个临时提示（不中断采集）
	if (isCapturing && !isFinish) paintTooFastHint(ctx);
	if (isFinish && layoutTextEnd && !offsetMode_) {
		auto borderRadius{ 4.f * selDpi() };
		ctx->FillRoundedRectangle(D2D1::RoundedRect(stopTextRect, borderRadius, borderRadius), bgBrush.Get());
		ctx->DrawTextLayout(stopTextPos, layoutTextEnd.Get(), textBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
	}
}

float CapLong::selDpi() const
{
	if (!win) return 1.f;
	// 没有选区时沿用宿主 dpi：与旧行为一致，也避免拿空矩形去猜显示器
	if (!win->cutMask || !win->cutMask->hasRect()) return win->dpi;
	const auto& m = win->cutMask->maskRect;
	if (m.right <= m.left || m.bottom <= m.top) return win->dpi;
	const RECT scr{
		(LONG)std::lround((float)win->x + m.left),
		(LONG)std::lround((float)win->y + m.top),
		(LONG)std::lround((float)win->x + m.right),
		(LONG)std::lround((float)win->y + m.bottom)
	};
	return DpiUtil::dpiForRect(scr);
}

void CapLong::paintStartHint(ID2D1DeviceContext* ctx)
{
	if (!ctx || !win->cutMask || !win->cutMask->hasRect()) return;
	const float d = selDpi();
	if (!hintLayout || std::fabs(hintDpi - d) > 0.01f) {
		hintLayout = Ling::D2D::get()->makeTextLayout(Lang::get(L"long.hintStart"), 13 * d);
		hintDpi = d;
	}
	paintHintBadge(ctx, hintLayout.Get());
}

// 滚动太快、这一帧拼不上时的临时提示（不会中断采集，滚慢一点就自己消失）
void CapLong::paintTooFastHint(ID2D1DeviceContext* ctx)
{
	if (!ctx || tooFastUntilMs.load() <= GetTickCount64()) return;
	const float d = selDpi();
	if (!hintTooFastLayout || std::fabs(hintTooFastDpi - d) > 0.01f) {
		hintTooFastLayout = Ling::D2D::get()->makeTextLayout(Lang::get(L"long.tooFast"), 13 * d);
		hintTooFastDpi = d;
	}
	paintHintBadge(ctx, hintTooFastLayout.Get());
}

// 半透明底 + 文字上下左右居中，位置在选框内部的底部居中
void CapLong::paintHintBadge(ID2D1DeviceContext* ctx, IDWriteTextLayout* layout)
{
	if (!ctx || !layout || !win->cutMask || !win->cutMask->hasRect()) return;
	auto& mask = win->cutMask->maskRect;
	if (mask.right <= mask.left || mask.bottom <= mask.top) return;
	DWRITE_TEXT_METRICS tm{};
	if (FAILED(layout->GetMetrics(&tm)) || tm.width <= 0.f || tm.height <= 0.f) return;

	const float hintDpi = selDpi();
	const float pad = 8.f * hintDpi;
	const float padX = pad + 2.f * hintDpi; // 左右比上下多留 2
	// 底的高度按字号算：布局框含行距，直接用会把上下留白撑得比左右大
	const float boxW = tm.width + padX * 2.f;
	const float boxH = 13.f * hintDpi + pad * 2.f;
	// 距选框底边留一点余量，不要压住选区边线
	const float gap = win->cutMask->strokeWidth + 10.f * hintDpi;
	float left = (mask.left + mask.right) * 0.5f - boxW * 0.5f;
	float top = mask.bottom - gap - boxH;
	// 选区太矮时往上顶会超出选区，夹在选区内部
	top = std::max(mask.top + gap, top);

	if (boxW <= (mask.right - mask.left) - gap * 2.f) {
		left = std::clamp(left, mask.left + gap, mask.right - gap - boxW);
	}
	else {
		// 选区比提示还窄：横向限制在屏幕工作区内，避免跑到屏幕外
		POINT probe{ (LONG)mask.left, (LONG)mask.bottom };
		ClientToScreen(win->hwnd, &probe);
		MONITORINFO mi{ sizeof(MONITORINFO) };
		if (GetMonitorInfo(MonitorFromPoint(probe, MONITOR_DEFAULTTONEAREST), &mi)) {
			POINT pt{ (LONG)std::lround(left), 0 };
			ClientToScreen(win->hwnd, &pt);
			const float maxX = (float)std::max<LONG>(mi.rcWork.left, mi.rcWork.right - (LONG)boxW);
			pt.x = (LONG)std::lround(std::clamp((float)pt.x, (float)mi.rcWork.left, maxX));
			ScreenToClient(win->hwnd, &pt);
			left = (float)pt.x;
		}
	}

	const float radius = std::min(6.f * hintDpi, boxH * 0.5f);
	const D2D1_RECT_F box{ left, top, left + boxW, top + boxH };
	ctx->FillRoundedRectangle(D2D1::RoundedRect(box, radius, radius), bgBrush.Get());
	ctx->DrawTextLayout(
		D2D1::Point2F(box.left + (boxW - tm.width) * 0.5f, box.top + (boxH - tm.height) * 0.5f),
		layout, textBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
}

float CapLong::previewFrameH() const
{
	if (previewFullH <= 0.f || resultH <= 0 || imgH <= 0) return 0.f;
	return std::clamp(previewFullH * ((float)imgH / (float)resultH),
		4.f * win->dpi, previewFullH);
}

void CapLong::syncPreviewPanToRatio(float ratio)
{
	const float maxPan = std::max(0.f, previewFullH - previewViewH);
	if (maxPan <= 0.5f) { previewPanY = 0.f; return; }
	ratio = std::clamp(ratio, 0.f, 1.f);
	if (ratio <= 0.001f) { previewPanY = 0.f; return; }
	if (ratio >= 0.999f) { previewPanY = maxPan; return; }
	// 绿框高度通常小于预览窗：不能用 ratio*maxPan（那会把框推到窗口上方），
	// 应按“框在整张缩略图里的实际位置”滚，并留出上下相等的可视余量。
	const float maxTop = std::max(0.f, previewFullH - previewFrameH());
	const float margin = std::max(0.f, previewViewH - previewFrameH()) * 0.5f;
	previewPanY = std::clamp(ratio * maxTop - margin, 0.f, maxPan);
}

void CapLong::updatePreviewLayout()
{
	previewViewRect = {};
	previewFullH = 0.f;
	previewViewH = 0.f;
	if (!imgPreview || !tool) return;
	const auto sz = imgPreview->GetPixelSize();
	previewFullH = (float)sz.height;
	const float drawW = (float)sz.width;
	// 与工具栏到选区的间距一致：strokeWidth + 2×dpi
	const float gap = (win->cutMask ? win->cutMask->strokeWidth : 0.f) + 2.f * win->dpi;
	const float topMargin = 12.f * win->dpi; // 顶部留白，不贴死屏幕上沿

	HMONITOR mon = MonitorFromWindow(tool->hwnd, MONITOR_DEFAULTTONEAREST);
	MONITORINFO mi{ sizeof(mi) };
	GetMonitorInfo(mon, &mi);
	const float maxH = std::max(80.f, (float)tool->y - gap - (float)mi.rcWork.top - topMargin);
	previewViewH = std::min(previewFullH, maxH);
	const float maxPan = std::max(0.f, previewFullH - previewViewH);

	// 悬停/拖预览时冻结贴顶/贴底，否则内容被每帧拖走（看不清）
	const bool userInspecting = previewHot || previewPanning;
	if (userInspecting) {
		previewPanY = std::clamp(previewPanY, 0.f, maxPan);
		inspectRatio = std::clamp(inspectRatio, 0.f, 1.f);
	}
	else if (isCapturing && !isPaused && !isFinish) {
		// 跟随“当前采集视口”在长图里的位置：往上滚比例变小（预览上移），往下滚变大（往下移）。
		inspectRatio = std::clamp(inspectRatio, 0.f, 1.f);
		syncPreviewPanToRatio(inspectRatio);
	}
	else if (previewFollowTop) {
		previewFollowBottom = false;
		inspectRatio = 0.f;
		syncPreviewPanToRatio(inspectRatio);
	}
	else if (previewFollowBottom) {
		inspectRatio = 1.f;
		syncPreviewPanToRatio(inspectRatio);
	}
	else {
		inspectRatio = std::clamp(inspectRatio, 0.f, 1.f);
		syncPreviewPanToRatio(inspectRatio);
	}

	POINT pos{ tool->x, tool->y - (int)previewViewH - (int)gap };
	// 工具栏在选区底部时，预览改贴选区右侧（放不下则左侧），避免盖住选区
	if (win->cutMask) {
		auto& mask = win->cutMask->maskRect;
		POINT maskR{ (LONG)mask.right, (LONG)mask.top };
		POINT maskL{ (LONG)mask.left, (LONG)mask.top };
		ClientToScreen(win->hwnd, &maskR);
		ClientToScreen(win->hwnd, &maskL);
		HMONITOR monPrev = MonitorFromWindow(tool->hwnd, MONITOR_DEFAULTTONEAREST);
		MONITORINFO miPrev{ sizeof(miPrev) };
		GetMonitorInfo(monPrev, &miPrev);
		POINT screenPos{ 0, tool->y - (int)previewViewH - (int)gap };
		if (maskR.x + (int)gap + (int)drawW <= miPrev.rcWork.right)
			screenPos.x = maskR.x + (int)gap;
		else
			screenPos.x = maskL.x - (int)drawW - (int)gap;
		if (screenPos.x < miPrev.rcWork.left) screenPos.x = miPrev.rcWork.left;
		if (screenPos.x + (int)drawW > miPrev.rcWork.right)
			screenPos.x = miPrev.rcWork.right - (int)drawW;
		if (screenPos.y < miPrev.rcWork.top) screenPos.y = miPrev.rcWork.top;
		pos = screenPos;
	}
	ScreenToClient(win->hwnd, &pos);
	previewViewRect = D2D1::RectF((float)pos.x, (float)pos.y, pos.x + drawW, pos.y + previewViewH);
}

void CapLong::paintImgPreview(ID2D1DeviceContext* ctx)
{
	if (!imgPreview || !tool) return;
	updatePreviewLayout();
	if (previewViewH <= 0.f) return;
	const auto sz = imgPreview->GetPixelSize();
	const float rr = std::min(10.f * win->dpi,
		std::min((previewViewRect.right - previewViewRect.left), (previewViewRect.bottom - previewViewRect.top)) * 0.5f);
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
	Ling::D2D::get()->d2dFactory->CreateRoundedRectangleGeometry(
		D2D1::RoundedRect(previewViewRect, rr, rr), clipGeo.GetAddressOf());
	ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clipGeo.Get()), nullptr);
	D2D1_RECT_F dest{
		previewViewRect.left,
		previewViewRect.top - previewPanY,
		previewViewRect.left + (float)sz.width,
		previewViewRect.top - previewPanY + (float)sz.height
	};
	ctx->DrawBitmap(imgPreview.Get(), dest);
	ctx->PopLayer();
	paintPreviewViewFrame(ctx);
}

void CapLong::paintPreviewViewFrame(ID2D1DeviceContext* ctx)
{
	// 悬停/拖/暂停/结束：线框标出选区当前预览对应的长图片段
	if (!previewFrameBrush) return;
	if (offsetMode_) {
		// 偏移模式不显示绿框；只有鼠标悬停/拖动预览框、临时预览长图结果时才显示视口框
		if (!(previewHot || previewPanning)) return;
	}
	else if (!(previewHot || previewPanning || isPaused || isFinish)) return;
	if (previewViewH <= 0.f || resultH <= imgH || !win->cutMask) return;

	const float frameH = previewFrameH();
	if (frameH <= 0.f) return;
	const float maxTop = std::max(0.f, previewFullH - frameH);
	const float frameTop = viewRatio() * maxTop;
	const float y0 = previewViewRect.top + frameTop - previewPanY;
	const float y1 = y0 + frameH;
	const float left = previewViewRect.left;
	const float right = previewViewRect.right;
	const float top = previewViewRect.top;
	const float bottom = previewViewRect.bottom;
	const float cy0 = std::clamp(y0, top, bottom);
	const float cy1 = std::clamp(y1, top, bottom);
	if (cy1 - cy0 < 1.f) return;

	const float rr = std::min(10.f * win->dpi,
		std::min(right - left, bottom - top) * 0.5f);
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
	Ling::D2D::get()->d2dFactory->CreateRoundedRectangleGeometry(
		D2D1::RoundedRect(previewViewRect, rr, rr), clipGeo.GetAddressOf());
	ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clipGeo.Get()), nullptr);
	const float stroke = std::max(1.5f, 1.5f * win->dpi);
	const float boxW = right - left - stroke;
	const float boxH = cy1 - cy0 - stroke;
	// 与外层预览图的圆角**同心**：预览裁切圆角是 rr，线框在它里面再内缩 stroke/2，
	// 所以线框圆角要同步减掉这份内缩；否则线框顶到预览上/下沿时，四角比裁切弧更靠外而被削掉。
	const float inset = stroke * 0.5f;
	const float boxR = std::min(std::max(0.f, rr - inset), std::min(boxW, boxH) * 0.5f);
	// 编辑态（裁剪）才降到 50%：那时它只是"当前视口在哪"的参考框；
	// 平时（滚动/暂停/结束）还是实一点的 95%，别让定位框变得看不清。
	previewFrameBrush->SetColor(D2D1::ColorF(0x34 / 255.f, 0xC7 / 255.f, 0x59 / 255.f,
		isEditMode() ? 0.5f : 0.95f));
	ctx->DrawRoundedRectangle(
		D2D1::RoundedRect(
			D2D1::RectF(left + inset, cy0 + inset, right - inset, cy1 - inset),
			boxR, boxR),
		previewFrameBrush.Get(), stroke);
	ctx->PopLayer();
}

// —— 编辑态：预览图上下两条手柄，做二次裁剪 ——
// 长截图容易过长（页面末尾一大段空白、或者把无关内容也接进来），这里让用户在
// 编辑态直接拖两条边把首尾去掉，导出的就是裁完的长度。
namespace {
constexpr int kTrimMinKeep = 40;   // 裁剪后至少保留的源像素

void applyTrimDragX(int handle, int imgX, int imgW, int& trimLeft, int& trimRight)
{
	const int minW = std::min(kTrimMinKeep, imgW);
	if (handle == 2) {
		const int maxTrim = std::max(0, imgW - trimRight - minW);
		trimLeft = std::clamp(imgX, 0, maxTrim);
	}
	else {
		const int lo = trimLeft + minW;
		const int rightX = std::clamp(imgX, std::min(lo, imgW), imgW);
		trimRight = imgW - rightX;
	}
}

void applyTrimDragY(int handle, int imgY, int total, int& trimTop, int& trimBottom)
{
	if (handle == 0) {
		const int maxTrim = std::max(0, total - trimBottom - kTrimMinKeep);
		trimTop = std::clamp(imgY, 0, maxTrim);
	}
	else {
		const int lo = trimTop + kTrimMinKeep;
		const int bot = std::clamp(imgY, std::min(lo, total), total);
		trimBottom = total - bot;
	}
}
}

float CapLong::previewImgScale() const
{
	if (!imgPreview || resultH <= 0) return 0.f;
	return (float)imgPreview->GetPixelSize().height / (float)resultH;
}

float CapLong::previewImgScaleX() const
{
	if (!imgPreview || imgW <= 0) return 0.f;
	return (float)imgPreview->GetPixelSize().width / (float)imgW;
}

int CapLong::hitTrimHandle(POINT p) const
{
	if (!isEditMode() || !imgPreview || previewViewH <= 0.f) return -1;
	if (p.x < previewViewRect.left || p.x > previewViewRect.right) return -1;
	if (p.y < previewViewRect.top || p.y > previewViewRect.bottom) return -1;
	const float scaleY = previewImgScale();
	const float scaleX = previewImgScaleX();
	if (!(scaleY > 0.f) || !(scaleX > 0.f)) return -1;
	const float band = std::max(6.f, 8.f * win->dpi);
	const float top = previewViewRect.top, bottom = previewViewRect.bottom;
	const float left = previewViewRect.left, right = previewViewRect.right;
	auto pinY = [&](float y) {
		return std::clamp(y, top + 2.f * win->dpi, bottom - 2.f * win->dpi);
	};
	auto pinX = [&](float x) {
		return std::clamp(x, left + 2.f * win->dpi, right - 2.f * win->dpi);
	};
	const float yTop = pinY(top + (float)trimTop_ * scaleY - previewPanY);
	const float yBot = pinY(top + (float)(resultH - trimBottom_) * scaleY - previewPanY);
	const float xLeft = pinX(left + (float)trimLeft_ * scaleX);
	const float xRight = pinX(left + (float)(imgW - trimRight_) * scaleX);
	float best = band + 1.f;
	int hit = -1;
	auto consider = [&](float distance, int handle) {
		if (distance <= band && distance < best) { best = distance; hit = handle; }
	};
	consider(std::fabs((float)p.y - yTop), 0);
	consider(std::fabs((float)p.y - yBot), 1);
	consider(std::fabs((float)p.x - xLeft), 2);
	consider(std::fabs((float)p.x - xRight), 3);
	return hit;
}

void CapLong::dragTrimTo(int handle, POINT pos)
{
	const float scaleY = previewImgScale();
	const float scaleX = previewImgScaleX();
	if (!(scaleY > 0.f) || !(scaleX > 0.f)) return;
	const int total = resultH;
	if (handle >= 2) {
		const float imgX = ((float)pos.x - previewViewRect.left) / scaleX;
		applyTrimDragX(handle, (int)std::lround(imgX), imgW, trimLeft_, trimRight_);
		win->refresh();
		return;
	}
	const float imgY = ((float)pos.y - previewViewRect.top + previewPanY) / scaleY;
	applyTrimDragY(handle, (int)std::lround(imgY), total, trimTop_, trimBottom_);
	// 主预览跟到手柄位置：正在裁的那条边放到视口中间，上下都留一截上下文，
	// 这样松手前能看清到底切在哪一行。
	{
		const int visH = std::min(imgH, total);
		const int maxTop = std::max(1, total - visH);
		const int bound = (handle == 0) ? trimTop_ : (total - trimBottom_);
		// 这里**不调 syncPreviewPanToRatio**：拖动时滚动右侧预览会让人以为"拖上边下面也在动"
		int top = std::clamp(bound - visH / 2, 0, maxTop);
		inspectRatio = (float)top / (float)maxTop;
		previewFollowTop = false;
		previewFollowBottom = false;
		if (showSelViewport()) ensureSelPreviewBmp();   // 主预览换成这一段
	}
	win->refresh();
}

void CapLong::paintTrimHandles(ID2D1DeviceContext* ctx)
{
	if (!isEditMode() || !imgPreview || previewViewH <= 0.f) return;
	const float scaleY = previewImgScale();
	const float scaleX = previewImgScaleX();
	if (!(scaleY > 0.f) || !(scaleX > 0.f)) return;
	auto d2d = Ling::D2D::get();
	if (!trimDimBrush_) d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0.f, 0.f, 0.f, 0.55f), trimDimBrush_.GetAddressOf());
	if (!trimGripBrush_) d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0x34 / 255.f, 0xC7 / 255.f, 0x59 / 255.f, 1.f), trimGripBrush_.GetAddressOf());
	if (!trimDimBrush_ || !trimGripBrush_) return;

	const float left = previewViewRect.left;
	const float right = previewViewRect.right;
	const float top = previewViewRect.top;
	const float bottom = previewViewRect.bottom;
	auto pinY = [&](float y) { return std::clamp(y, top + 2.f * win->dpi, bottom - 2.f * win->dpi); };
	auto pinX = [&](float x) { return std::clamp(x, left + 2.f * win->dpi, right - 2.f * win->dpi); };
	const float yTop = pinY(top + (float)trimTop_ * scaleY - previewPanY);
	const float yBot = pinY(top + (float)(resultH - trimBottom_) * scaleY - previewPanY);
	const float xLeft = pinX(left + (float)trimLeft_ * scaleX);
	const float xRight = pinX(left + (float)(imgW - trimRight_) * scaleX);

	const float rr = std::min(10.f * win->dpi, std::min(right - left, bottom - top) * 0.5f);
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
	d2d->d2dFactory->CreateRoundedRectangleGeometry(
		D2D1::RoundedRect(previewViewRect, rr, rr), clipGeo.GetAddressOf());
	ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clipGeo.Get()), nullptr);

	const float cutTop = std::clamp(yTop, top, bottom);
	const float cutBottom = std::clamp(yBot, top, bottom);
	const float cutLeft = std::clamp(xLeft, left, right);
	const float cutRight = std::clamp(xRight, left, right);
	const D2D1_RECT_F dimTop{ left, top, right, cutTop };
	const D2D1_RECT_F dimBot{ left, cutBottom, right, bottom };
	if (dimTop.bottom > dimTop.top) ctx->FillRectangle(dimTop, trimDimBrush_.Get());
	if (dimBot.bottom > dimBot.top) ctx->FillRectangle(dimBot, trimDimBrush_.Get());
	// 左右只在保留下来的上下范围内压暗，避免和上下两块的半透明叠加成四角更黑。
	const D2D1_RECT_F dimLeft{ left, cutTop, cutLeft, cutBottom };
	const D2D1_RECT_F dimRight{ cutRight, cutTop, right, cutBottom };
	if (dimLeft.right > dimLeft.left && dimLeft.bottom > dimLeft.top)
		ctx->FillRectangle(dimLeft, trimDimBrush_.Get());
	if (dimRight.right > dimRight.left && dimRight.bottom > dimRight.top)
		ctx->FillRectangle(dimRight, trimDimBrush_.Get());

	const float stroke = std::max(2.f, 2.f * win->dpi);
	const float cx = (left + right) * 0.5f;
	for (float y : { yTop, yBot }) {
		if (y < top - 1.f || y > bottom + 1.f) continue;
		const float yy = std::clamp(y, top + stroke * 0.5f, bottom - stroke * 0.5f);
		ctx->DrawLine(D2D1::Point2F(left, yy), D2D1::Point2F(right, yy), trimGripBrush_.Get(), stroke);
		// 中间的把手做成圆角胶囊（不是方块）
		const float pillW = 28.f * win->dpi;
		const float pillH = 10.f * win->dpi;
		const D2D1_RECT_F pill{ cx - pillW * 0.5f, yy - pillH * 0.5f, cx + pillW * 0.5f, yy + pillH * 0.5f };
		ctx->FillRoundedRectangle(D2D1::RoundedRect(pill, pillH * 0.5f, pillH * 0.5f), trimGripBrush_.Get());
	}
	const float cy = (top + bottom) * 0.5f;
	for (float x : { xLeft, xRight }) {
		if (x < left - 1.f || x > right + 1.f) continue;
		const float xx = std::clamp(x, left + stroke * 0.5f, right - stroke * 0.5f);
		ctx->DrawLine(D2D1::Point2F(xx, top), D2D1::Point2F(xx, bottom), trimGripBrush_.Get(), stroke);
		// 竖向手柄用竖胶囊，和横线的横胶囊在中间一眼能区分。
		const float pillW = 10.f * win->dpi;
		const float pillH = 28.f * win->dpi;
		const D2D1_RECT_F pill{ xx - pillW * 0.5f, cy - pillH * 0.5f, xx + pillW * 0.5f, cy + pillH * 0.5f };
		ctx->FillRoundedRectangle(D2D1::RoundedRect(pill, pillW * 0.5f, pillW * 0.5f), trimGripBrush_.Get());
	}
	ctx->PopLayer();
}

// 拖裁剪手柄时，在选区里画一条紫线，指向当前这条裁剪边落在长图上的哪一行。
// 配合 dragTrimTo 里把主预览跟到该位置，就成了"边拖边看清切在哪"。
// 主窗口里的裁剪线：要求当前没选标注工具
int CapLong::hitTrimLineInSel(POINT p) const
{
	if (!win->cutMask) return -1;
	if (win && !win->getCurToolId().empty()) return -1;   // 已选择标注工具时不抢占鼠标输入
	if (trimTop_ <= 0 && trimBottom_ <= 0 && trimLeft_ <= 0 && trimRight_ <= 0) return -1;
	float scaleX = 1.f; int mapY = 0, mapH = 0;
	if (!getSelViewMapping(scaleX, mapY, mapH)) return -1;
	const auto& sel = win->cutMask->maskRect;
	const float scaleY = (sel.bottom - sel.top) / (float)std::max(1, mapH);
	const float band = std::max(5.f, 6.f * win->dpi);
	float best = band + 1.f;
	int hit = -1;
	auto consider = [&](float distance, int handle) {
		if (distance <= band && distance < best) { best = distance; hit = handle; }
	};
	if (p.x >= sel.left - 4.f && p.x <= sel.right + 4.f) {
		auto nearRow = [&](int row, int handle) {
			const float y = sel.top + (float)(row - mapY) * scaleY;
			if (y < sel.top - 2.f || y > sel.bottom + 2.f) return;
			consider(std::fabs((float)p.y - y), handle);
		};
		if (trimTop_ > 0) nearRow(trimTop_, 0);
		if (trimBottom_ > 0) nearRow(resultH - trimBottom_, 1);
	}
	if (p.y >= sel.top - 4.f && p.y <= sel.bottom + 4.f) {
		auto nearCol = [&](int col, int handle) {
			const float x = sel.left + (float)col * scaleX;
			if (x < sel.left - 2.f || x > sel.right + 2.f) return;
			consider(std::fabs((float)p.x - x), handle);
		};
		if (trimLeft_ > 0) nearCol(trimLeft_, 2);
		if (trimRight_ > 0) nearCol(imgW - trimRight_, 3);
	}
	return hit;
}

bool CapLong::beginTrimLineDrag(POINT clientPos)
{
	const int h = hitTrimLineInSel(clientPos);
	if (h < 0) return false;
	trimDrag_ = h;
	trimDragInSel_ = true;
	if (GetCapture() != win->hwnd) SetCapture(win->hwnd);
	win->refresh();
	return true;
}

// 主窗口里拖动裁剪线：主预览是 1:1 像素，所以行号/列号直接由鼠标位置反推，跟手最准
void CapLong::dragTrimToInSel(int handle, POINT pos)
{
	if (!win->cutMask) return;
	const auto& sel = win->cutMask->maskRect;
	const int total = resultH;
	if (total <= 0 || imgW <= 0) return;
	float scaleX = 1.f; int mapY = 0, mapH = 0;
	if (!getSelViewMapping(scaleX, mapY, mapH)) return;
	const float scaleY = (sel.bottom - sel.top) / (float)std::max(1, mapH);
	if (handle >= 2) {
		const int imgX = (int)std::lround((pos.x - sel.left) / std::max(0.0001f, scaleX));
		applyTrimDragX(handle, imgX, imgW, trimLeft_, trimRight_);
	}
	else {
		const int imgY = mapY + (int)std::lround((pos.y - sel.top) / std::max(0.0001f, scaleY));
		applyTrimDragY(handle, imgY, total, trimTop_, trimBottom_);
	}
	win->refresh();
}

// 拖主窗口裁剪线时的放大镜：跟随光标，放大当前位置上下几行，看清到底切在哪
void CapLong::paintTrimMagnifier(ID2D1DeviceContext* ctx)
{
	if (trimDrag_ < 0 || trimDrag_ > 3 || !trimDragInSel_ || !fullPreviewBmp || !win->cutMask) return;
	if (fullPreviewW <= 0 || fullPreviewSrcH <= 0) return;
	POINT cur{};
	GetCursorPos(&cur);
	ScreenToClient(win->hwnd, &cur);
	const auto& sel = win->cutMask->maskRect;
	const bool horizontal = trimDrag_ >= 2;
	float srcCx = 0.f, srcCy = 0.f;
	if (horizontal) {
		// 左右裁剪：放大镜横向以裁剪边所在列为准，纵向跟着光标
		const int col = (trimDrag_ == 2) ? trimLeft_ : (imgW - trimRight_);
		srcCx = (float)col * ((float)fullPreviewW / (float)std::max(1, imgW));
		if (srcCx < 0.f || srcCx > (float)fullPreviewW) return;
		srcCy = (float)cur.y - sel.top;
	}
	else {
		const int row = (trimDrag_ == 0) ? trimTop_ : (resultH - trimBottom_);
		srcCy = (float)(row - fullPreviewSrcY);
		if (srcCy < 0.f || srcCy > (float)fullPreviewSrcH) return;
		srcCx = (float)cur.x - sel.left;
	}

	// 外观对齐截图里那个放大镜：深色外壳 + 圆角 + 投影，画面内缩（pad），
	// 正方形；中心一条绿线标出裁剪位置，不带任何文字。
	const float dpiL = win->dpi > 0.f ? win->dpi : 1.f;
	const float total = 136.f * dpiL;
	const float pad = 4.f * dpiL;
	const float content = total - pad * 2.f;
	const float radius = 6.f * dpiL;
	const float innerRadius = std::max(1.f, radius - pad);
	const float zoom = (std::max)(1.2f, 4.f);
	const float halfSrc = content / (2.f * zoom);

	D2D1_RECT_F src{
		srcCx - halfSrc,
		srcCy - halfSrc,
		srcCx + halfSrc,
		srcCy + halfSrc
	};
	src.left = std::clamp(src.left, 0.f, std::max(0.f, (float)fullPreviewW - 2.f));
	src.right = std::clamp(src.right, src.left + 2.f, (float)fullPreviewW);
	src.top = std::clamp(src.top, 0.f, std::max(0.f, (float)fullPreviewSrcH - 2.f));
	src.bottom = std::clamp(src.bottom, src.top + 2.f, (float)fullPreviewSrcH);

	float x0 = (float)cur.x - total - 18.f * dpiL;
	float y0 = (float)cur.y - total - 18.f * dpiL;
	if (x0 < sel.left) x0 = (float)cur.x + 18.f * dpiL;
	if (y0 < sel.top) y0 = (float)cur.y + 18.f * dpiL;

	auto d2d = Ling::D2D::get();
	if (!trimShellBrush_) d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0.11f, 0.11f, 0.12f, 0.96f), trimShellBrush_.GetAddressOf());
	if (!trimShadowBrush_) d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0.f, 0.f, 0.f, 0.35f), trimShadowBrush_.GetAddressOf());
	if (!trimLineBrush_) d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0x34 / 255.f, 0xC7 / 255.f, 0x59 / 255.f, 1.f), trimLineBrush_.GetAddressOf());
	if (!trimShellBrush_ || !trimLineBrush_) return;

	// 投影 + 外壳（与正常放大镜同一套观感）
	ctx->FillRoundedRectangle(
		D2D1::RoundedRect(D2D1::RectF(x0, y0 + dpiL, x0 + total, y0 + total + dpiL), radius, radius),
		trimShadowBrush_.Get());
	const D2D1_RECT_F shell{ x0, y0, x0 + total, y0 + total };
	ctx->FillRoundedRectangle(D2D1::RoundedRect(shell, radius, radius), trimShellBrush_.Get());

	// 画面区：内缩 pad，四角与外壳同心
	const D2D1_RECT_F contentRect{ x0 + pad, y0 + pad, x0 + pad + content, y0 + pad + content };
	D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(0.f, 0.f, content, content), innerRadius, innerRadius);
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> geom;
	Microsoft::WRL::ComPtr<ID2D1Layer> layer;
	if (d2d->d2dFactory
		&& SUCCEEDED(d2d->d2dFactory->CreateRoundedRectangleGeometry(rr, geom.GetAddressOf()))
		&& SUCCEEDED(ctx->CreateLayer(nullptr, layer.GetAddressOf()))) {
		D2D1_LAYER_PARAMETERS1 lp{};
		lp.contentBounds = D2D1::InfiniteRect();
		lp.geometricMask = geom.Get();
		lp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
		lp.maskTransform = D2D1::Matrix3x2F::Translation(contentRect.left, contentRect.top);
		lp.opacity = 1.f;
		lp.layerOptions = D2D1_LAYER_OPTIONS1_NONE;
		ctx->PushLayer(lp, layer.Get());
	}
	else {
		ctx->PushAxisAlignedClip(contentRect, D2D1_ANTIALIAS_MODE_ALIASED);
	}
	ctx->DrawBitmap(fullPreviewBmp.Get(), contentRect, 1.f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &src);
	// 正中绿线 = 裁剪位置：上下裁剪画横线，左右裁剪画竖线
	const float lineW = std::max(1.5f, 1.5f * dpiL);
	if (horizontal) {
		const float cx = contentRect.left + (srcCx - src.left) / std::max(1.f, (src.right - src.left)) * content;
		ctx->DrawLine(D2D1::Point2F(cx, contentRect.top), D2D1::Point2F(cx, contentRect.bottom),
			trimLineBrush_.Get(), lineW);
	}
	else {
		const float cy = contentRect.top + (srcCy - src.top) / std::max(1.f, (src.bottom - src.top)) * content;
		ctx->DrawLine(D2D1::Point2F(contentRect.left, cy), D2D1::Point2F(contentRect.right, cy),
			trimLineBrush_.Get(), lineW);
	}
	ctx->PopLayer();
}

void CapLong::paintTrimLineInSel(ID2D1DeviceContext* ctx)
{
	// 裁剪线可见性仅由裁剪区域是否存在决定，不依赖 trimDrag_ 或编辑状态。
	// 否则在松开鼠标、滚动或切换工具后，裁剪线和遮罩会消失。
	if (!win->cutMask || resultH <= 0 || imgH <= 0) return;
	if (trimTop_ <= 0 && trimBottom_ <= 0 && trimLeft_ <= 0 && trimRight_ <= 0) return;
	float scaleX = 1.f; int mapY = 0, mapH = 0;
	if (!getSelViewMapping(scaleX, mapY, mapH)) return;
	const auto& sel = win->cutMask->maskRect;
	const float scaleY = (sel.bottom - sel.top) / (float)std::max(1, mapH);
	const int total = resultH;

	auto d2d = Ling::D2D::get();
	// D2D1::ColorF(uint) 的参数是 0xRRGGBB（不是 RRGGBBAA）
	if (!trimLineBrush_) d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0x34 / 255.f, 0xC7 / 255.f, 0x59 / 255.f, 1.f), trimLineBrush_.GetAddressOf());
	if (!trimDimBrush_) d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0.f, 0.f, 0.f, 0.55f), trimDimBrush_.GetAddressOf());
	if (!trimLineBrush_ || !trimDimBrush_) return;

	Microsoft::WRL::ComPtr<ID2D1RectangleGeometry> clipGeo;
	d2d->d2dFactory->CreateRectangleGeometry(sel, clipGeo.GetAddressOf());
	ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clipGeo.Get()), nullptr);

	// 四条边各算各的：谁的线不在视野里就只跳过那条线，置灰照画（按选区边界夹紧）。
	const float yTop = sel.top + (float)(trimTop_ - mapY) * scaleY;
	const float yBot = sel.top + (float)((total - trimBottom_) - mapY) * scaleY;
	const float xLeft = std::clamp(sel.left + (float)trimLeft_ * scaleX, sel.left, sel.right);
	const float xRight = std::clamp(sel.left + (float)(imgW - trimRight_) * scaleX, sel.left, sel.right);
	if (trimLeft_ > 0) {
		const float cut = xLeft;
		if (cut > sel.left) ctx->FillRectangle(D2D1::RectF(sel.left, sel.top, cut, sel.bottom), trimDimBrush_.Get());
	}
	if (trimRight_ > 0) {
		const float cut = xRight;
		if (cut < sel.right) ctx->FillRectangle(D2D1::RectF(cut, sel.top, sel.right, sel.bottom), trimDimBrush_.Get());
	}
	if (trimTop_ > 0) {
		const float cut = std::clamp(yTop, sel.top, sel.bottom);
		if (cut > sel.top) ctx->FillRectangle(D2D1::RectF(xLeft, sel.top, xRight, cut), trimDimBrush_.Get());
	}
	if (trimBottom_ > 0) {
		const float cut = std::clamp(yBot, sel.top, sel.bottom);
		if (cut < sel.bottom) ctx->FillRectangle(D2D1::RectF(xLeft, cut, xRight, sel.bottom), trimDimBrush_.Get());
	}

	const float stroke = std::max(2.f, 2.f * win->dpi);
	// 主窗口用虚线：它只是"标记到哪一行"，虚一点不挡内容
	if (!trimDashStyle_ && d2d->d2dFactory) {
		d2d->d2dFactory->CreateStrokeStyle(
			D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
				D2D1_LINE_JOIN_MITER, 10.f, D2D1_DASH_STYLE_DASH, 0.f),
			nullptr, 0, trimDashStyle_.GetAddressOf());
	}
	auto drawLineAt = [&](float y) {
		if (y < sel.top - 1.f || y > sel.bottom + 1.f) return;
		ctx->DrawLine(D2D1::Point2F(sel.left, y), D2D1::Point2F(sel.right, y),
			trimLineBrush_.Get(), stroke, trimDashStyle_.Get());
	};
	if (trimTop_ > 0) drawLineAt(yTop);
	if (trimBottom_ > 0) drawLineAt(yBot);
	auto drawLineAtX = [&](float x) {
		if (x < sel.left - 1.f || x > sel.right + 1.f) return;
		ctx->DrawLine(D2D1::Point2F(x, sel.top), D2D1::Point2F(x, sel.bottom),
			trimLineBrush_.Get(), stroke, trimDashStyle_.Get());
	};
	if (trimLeft_ > 0) drawLineAtX(xLeft);
	if (trimRight_ > 0) drawLineAtX(xRight);

	ctx->PopLayer();
	paintTrimMagnifier(ctx);
}

void CapLong::paintSelViewport(ID2D1DeviceContext* ctx)
{
	if (!showSelViewport() || !fullPreviewBmp) return;
	auto& sel = win->cutMask->maskRect;
	ctx->FillRectangle(sel, viewportBgBrush.Get());
	if (fullPreviewW <= 0 || fullPreviewSrcH <= 0) return;

	Microsoft::WRL::ComPtr<ID2D1RectangleGeometry> clipGeo;
	Ling::D2D::get()->d2dFactory->CreateRectangleGeometry(sel, clipGeo.GetAddressOf());
	ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clipGeo.Get()), nullptr);
	// 位图就是当前选中那一屏的 1:1 像素，直接贴到选区左上角
	D2D1_RECT_F dest{
		sel.left,
		sel.top,
		sel.left + (float)fullPreviewW,
		sel.top + (float)fullPreviewSrcH
	};
	ctx->DrawBitmap(fullPreviewBmp.Get(), dest, 1.f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
	ctx->PopLayer();
}

bool CapLong::getSelViewMapping(float& scale, int& srcY, int& srcH) const
{
	if (!win->cutMask || resultH <= 0 || imgW <= 0) return false;
	const auto& sel = win->cutMask->maskRect;
	scale = (sel.right - sel.left) / (float)imgW;
	if (scale <= 0.f) return false;
	// 用 floor，避免 lround 多算 1 行导致暂停时画面往上偏
	srcH = std::max(1, (int)std::floor((sel.bottom - sel.top) / scale + 1e-3f));
	srcH = std::min(srcH, resultH);
	if (imgH > 0 && std::abs(srcH - imgH) <= 1)
		srcH = std::min(imgH, resultH);
	const int maxSrcY = std::max(0, resultH - srcH);
	srcY = std::clamp((int)std::lround(viewRatio() * maxSrcY), 0, maxSrcY);
	return true;
}

POINT CapLong::clientToLongImg(POINT client) const
{
	float scale = 1.f;
	int srcY = 0, srcH = 0;
	if (!getSelViewMapping(scale, srcY, srcH) || !win->cutMask) return client;
	const auto& sel = win->cutMask->maskRect;
	POINT out;
	out.x = (LONG)std::lround((client.x - sel.left) / scale);
	out.y = (LONG)std::lround((client.y - sel.top) / scale) + srcY;
	return out;
}

D2D1_POINT_2F CapLong::longImgToClient(float ix, float iy) const
{
	float scale = 1.f;
	int srcY = 0, srcH = 0;
	if (!getSelViewMapping(scale, srcY, srcH) || !win->cutMask)
		return D2D1::Point2F(ix, iy);
	const auto& sel = win->cutMask->maskRect;
	return D2D1::Point2F(sel.left + ix * scale, sel.top + (iy - (float)srcY) * scale);
}

bool CapLong::beginLongAnnotPaint(ID2D1DeviceContext* ctx, const D2D1_MATRIX_3X2_F& parentXform)
{
	if (!ctx || !showSelViewport() || !win->cutMask) return false;
	float scale = 1.f;
	int srcY = 0, srcH = 0;
	if (!getSelViewMapping(scale, srcY, srcH)) return false;
	const auto& sel = win->cutMask->maskRect;
	Microsoft::WRL::ComPtr<ID2D1RectangleGeometry> clipGeo;
	Ling::D2D::get()->d2dFactory->CreateRectangleGeometry(sel, clipGeo.GetAddressOf());
	ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clipGeo.Get()), nullptr);
	const auto xform = D2D1::Matrix3x2F::Scale(scale, scale)
		* D2D1::Matrix3x2F::Translation(sel.left, sel.top - (float)srcY * scale);
	ctx->SetTransform(xform * parentXform);
	return true;
}

bool CapLong::beginLongPreviewAnnotPaint(ID2D1DeviceContext* ctx, const D2D1_MATRIX_3X2_F& parentXform)
{
	// 与选区同一套 paintShapes，只是缩放到侧栏；每帧绘制，标注立即可见
	if (!ctx || !imgPreview || imgW <= 0) return false;
	updatePreviewLayout();
	if (previewViewH <= 0.f) return false;
	const auto sz = imgPreview->GetPixelSize();
	const float scale = (float)sz.width / (float)imgW;
	if (scale <= 0.f) return false;
	const float rr = std::min(10.f * win->dpi,
		std::min((previewViewRect.right - previewViewRect.left),
			(previewViewRect.bottom - previewViewRect.top)) * 0.5f);
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
	if (FAILED(Ling::D2D::get()->d2dFactory->CreateRoundedRectangleGeometry(
			D2D1::RoundedRect(previewViewRect, rr, rr), clipGeo.GetAddressOf())) || !clipGeo)
		return false;
	ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clipGeo.Get()), nullptr);
	const auto xform = D2D1::Matrix3x2F::Scale(scale, scale)
		* D2D1::Matrix3x2F::Translation(previewViewRect.left, previewViewRect.top - previewPanY);
	ctx->SetTransform(xform * parentXform);
	return true;
}

void CapLong::endLongAnnotPaint(ID2D1DeviceContext* ctx, const D2D1_MATRIX_3X2_F& parentXform)
{
	if (!ctx) return;
	ctx->SetTransform(parentXform);
	ctx->PopLayer();
}

bool CapLong::exportPixels(std::vector<BYTE>& out, int* outH, int* outW)
{
	if (!isCapturing && !isFinish) return false;
	flushTail();
	std::lock_guard<std::mutex> lock(canvasMutex);
	if (!stitcher.ready() || stitcher.height() <= 0) return false;
	resultH = stitcher.height();
	if (resultH <= 0 || imgW <= 0) return false;
	// 编辑态裁掉的四边在这里生效：复制 / 存文件 / 贴图都走本函数，所以裁剪只需做一处
	const LongCrop::Rect crop = LongCrop::resolve(imgW, resultH,
		trimTop_, trimBottom_, trimLeft_, trimRight_);
	const int y0 = crop.y0;
	const int x0 = crop.x0;
	const int h = crop.height();
	const int w = crop.width();
	// 导出宽高回传给调用方：裁剪生效时它们 ≠ imgW/resultH，落盘 / 剪贴板 / 贴图都得用
	// 导出后的真实尺寸，否则按原尺寸读裁剪后的缓冲区就是越界读，文件/贴图的尺寸也会错。
	if (outW) *outW = w;
	if (outH) *outH = h;
	const size_t rowBytes = (size_t)imgW * 4;
	const size_t outRowBytes = (size_t)w * 4;
	auto cropRows = [&](const BYTE* full) {
		out.resize(outRowBytes * (size_t)h);
		for (int y = 0; y < h; ++y) {
			const BYTE* src = full + (size_t)(y0 + y) * rowBytes + (size_t)x0 * 4;
			memcpy(out.data() + (size_t)y * outRowBytes, src, outRowBytes);
		}
	};
	// 没有标注：直接从拼接缓冲裁出目标区域。走 composeAnnotOnImage 它会整张复制一遍再裁，
	// 几千万像素的长图多这一次拷贝就是几十毫秒 + 一百多 MB 的瞬时内存。
	if (!win->hasAnnotShapes()) {
		if (x0 == 0 && w == imgW) {
			const BYTE* src = stitcher.data() + (size_t)y0 * rowBytes;
			out.assign(src, src + rowBytes * (size_t)h);
		}
		else {
			cropRows(stitcher.data());
		}
		return true;
	}
	std::vector<BYTE> full;
	if (!win->composeAnnotOnImage(stitcher.data(), imgW, resultH, full)) return false;
	if (h == resultH && w == imgW) { out = std::move(full); return true; }
	cropRows(full.data());
	return true;
}

bool CapLong::hitPreview(POINT clientPos) const
{
	if (previewViewH <= 0.f) return false;
	return clientPos.x >= previewViewRect.left && clientPos.x <= previewViewRect.right
		&& clientPos.y >= previewViewRect.top && clientPos.y <= previewViewRect.bottom;
}

bool CapLong::hitSelViewport(POINT clientPos) const
{
	if (!showSelViewport() || !win->cutMask) return false;
	const auto& r = win->cutMask->maskRect;
	return clientPos.x >= (int)r.left && clientPos.x <= (int)r.right
		&& clientPos.y >= (int)r.top && clientPos.y <= (int)r.bottom;
}

bool CapLong::beginSelViewportPan(POINT clientPos)
{
	if (!hitSelViewport(clientPos) || resultH <= imgH) return false;
	selViewportPanning = true;
	selPanLast = clientPos;
	previewFollowBottom = false;
	previewFollowTop = false;
	previewHot = false;
	ensureSelPreviewBmp();
	win->refresh();
	return true;
}

void CapLong::setInspectRatio(float r, bool fromUser)
{
	const float next = std::clamp(r, 0.f, 1.f);
	if (fromUser) {
		previewFollowTop = (next <= 0.001f);
		previewFollowBottom = (next >= 0.999f);
	}
	if (std::abs(next - inspectRatio) < 0.001f && !fromUser) return;
	inspectRatio = next;
	syncPreviewPanToRatio(inspectRatio);
	if (showSelViewport()) ensureSelPreviewBmp();
	win->refresh();
}

void CapLong::nudgeInspectByDelta(float dyPx)
{
	// 仅滚轮：相对滚动（与点击/拖动的绝对跟手分开）
	dyPx *= 0.28f;
	const float oneScreen = std::max(1.f, previewFullH * ((float)std::max(1, imgH) / (float)std::max(1, resultH)));
	setInspectRatio(inspectRatio + dyPx / (oneScreen * 2.2f), true);
}

void CapLong::scrubInspectAtClientY(float clientY)
{
	updatePreviewLayout();
	if (previewViewH <= 0.f || previewFullH <= 0.f || resultH <= 0) return;

	const float frameH = previewFrameH();
	if (frameH <= 0.f) return;
	const float maxTop = std::max(0.f, previewFullH - frameH);
	const float maxPan = std::max(0.f, previewFullH - previewViewH);
	const float localY = clientY - previewViewRect.top;
	float ratio = 0.f;

	if (frameH < previewViewH - 0.5f) {
		// 拖动绿框：把“框在预览窗里能走的行程”直接映射成整张长图的 0~100。
		// 拖到预览窗顶 = 长图最上面，拖到底 = 最下面，不再依赖边缘缓滚。
		const float travel = previewViewH - frameH;
		const float desiredTop = std::clamp(localY - frameH * 0.5f, 0.f, travel);
		ratio = travel > 0.5f ? desiredTop / travel : 0.f;
		// 缩略图自身跟着滚，让绿框顶边正好落在 desiredTop 处
		previewPanY = std::clamp(ratio * maxTop - desiredTop, 0.f, maxPan);
	}
	else {
		// 绿框几乎占满预览窗（长图只比选区长一点）：没有可拖行程，按整窗高度映射
		ratio = std::clamp(localY / std::max(1.f, previewViewH), 0.f, 1.f);
		previewPanY = std::clamp(ratio * maxPan, 0.f, maxPan);
	}

	previewFollowBottom = (ratio >= 0.999f);
	previewFollowTop = (ratio <= 0.001f);
	inspectRatio = ratio;
	if (showSelViewport()) ensureSelPreviewBmp();
	win->refresh();
}

bool CapLong::autoPanPreviewAtEdge(float clientY)
{
	const float maxPan = std::max(0.f, previewFullH - previewViewH);
	if (maxPan < 0.5f || previewViewH <= 0.f) return false;

	const float edge = std::max(36.f * win->dpi, previewViewH * 0.22f);
	const float maxStep = 4.5f * win->dpi; // 缓慢，方便扫完整长图
	const float ly = clientY - previewViewRect.top;
	float dy = 0.f;
	if (ly < edge) {
		const float t = 1.f - std::clamp(ly / edge, 0.f, 1.f);
		dy = -maxStep * (0.35f + 0.65f * t); // 上沿 → 缩略图上滚
	}
	else if (ly > previewViewH - edge) {
		const float t = 1.f - std::clamp((previewViewH - ly) / edge, 0.f, 1.f);
		dy = maxStep * (0.35f + 0.65f * t); // 下沿 → 缩略图下滚
	}
	if (std::abs(dy) < 0.05f) return false;

	const float next = std::clamp(previewPanY + dy, 0.f, maxPan);
	if (std::abs(next - previewPanY) < 0.05f) return false;
	previewPanY = next;
	previewFollowBottom = (previewPanY >= maxPan - 0.5f);
	return true;
}

void CapLong::startPreviewDragPanTimer()
{
	win->killTimer(previewDragPanMsgId);
	win->setTimer(previewDragPanMs, previewDragPanMsgId);
}

void CapLong::stopPreviewDragPanTimer()
{
	win->killTimer(previewDragPanMsgId);
}

void CapLong::ensureSelPreviewBmp()
{
	if (resultH <= 0 || imgW <= 0) return;
	std::unique_lock<std::mutex> lock(canvasMutex, std::try_to_lock);
	if (!lock.owns_lock() || !stitcher.ready()) return;
	const int canvasH = stitcher.height();
	const BYTE* src = stitcher.data();
	if (!src || canvasH <= 0) return;
	resultH = canvasH;

	// 只建“当前可见那一屏”的 1:1 位图：选区大图本来就是按 1:1 显示的，
	// 存整张长图会超过 D2D 纹理上限，降采样后又会把标注背景糊掉。
	float scale = 1.f;
	int srcY = 0, srcH = 0;
	if (!getSelViewMapping(scale, srcY, srcH)) return;
	if (scale <= 0.f || srcH <= 0) return;
	if (srcY + srcH > canvasH) srcH = std::max(1, canvasH - srcY);
	const int bmpW = std::min(maxPreviewTexDim, std::max(1, (int)std::lround((float)imgW * scale)));
	const int bmpH = std::min(maxPreviewTexDim, std::max(1, (int)std::lround((float)srcH * scale)));
	if (fullPreviewBmp) {
		const auto s = fullPreviewBmp->GetPixelSize();
		if ((int)s.width == bmpW && (int)s.height == bmpH
			&& fullPreviewSrcY == srcY && fullPreviewRows == canvasH
			&& fullPreviewStamp == canvasStamp) {
			fullPreviewW = bmpW;
			fullPreviewSrcH = bmpH;
			return;
		}
	}

	std::vector<BYTE> pixels((size_t)bmpW * 4 * bmpH);
	const size_t srcStride = (size_t)imgW * 4;
	if (bmpW == imgW && bmpH == srcH) {
		memcpy(pixels.data(), src + (size_t)srcY * srcStride, (size_t)srcH * srcStride);
	}
	else {
		// 选区与抓帧宽度一般相等（scale=1）；只有 DPI/跨屏极端情况才需要横向重采样。
		const float inv = 1.f / scale;
		for (int y = 0; y < bmpH; ++y) {
			const int sy = std::min(canvasH - 1, srcY + (int)((float)y * inv));
			const BYTE* srcRow = src + (size_t)sy * srcStride;
			BYTE* dst = pixels.data() + (size_t)y * bmpW * 4;
			for (int x = 0; x < bmpW; ++x) {
				const BYTE* p = srcRow + (size_t)std::min(imgW - 1, (int)((float)x * inv)) * 4;
				dst[(size_t)x * 4] = p[0];
				dst[(size_t)x * 4 + 1] = p[1];
				dst[(size_t)x * 4 + 2] = p[2];
				dst[(size_t)x * 4 + 3] = p[3];
			}
		}
	}

	D2D1_BITMAP_PROPERTIES1 props = {
		.pixelFormat{D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)},
		.dpiX{96.0f}, .dpiY{96.0f}, .bitmapOptions{D2D1_BITMAP_OPTIONS_NONE}
	};
	if (fullPreviewBmp) {
		const auto s = fullPreviewBmp->GetPixelSize();
		if ((int)s.width == bmpW && (int)s.height == bmpH) {
			// 尺寸没变：直接覆盖像素，避免反复创建 D2D 位图
			fullPreviewBmp->CopyFromMemory(nullptr, pixels.data(), (UINT32)(bmpW * 4));
		}
		else {
			fullPreviewBmp.Reset();
		}
	}
	if (!fullPreviewBmp) {
		Ling::D2D::get()->deviceContext->CreateBitmap(
			D2D1::SizeU((UINT32)bmpW, (UINT32)bmpH), pixels.data(), (UINT32)(bmpW * 4),
			props, fullPreviewBmp.GetAddressOf());
	}
	fullPreviewW = bmpW;
	fullPreviewSrcY = srcY;
	fullPreviewSrcH = bmpH;
	fullPreviewRows = canvasH;
	fullPreviewStamp = canvasStamp;
}

void CapLong::syncPierceWithPreviewHot()
{
	if (!isCapturing || isPaused || isFinish) return;
	if (offsetMode_) return; // 偏移浏览自己管理窗口还原/挖洞
	// 悬停/拖右侧预览时要在选区画大图，必须暂时取消挖洞。
	// 只有抓帧线程确实走 WGC、且遮罩已被 WDA_EXCLUDEFROMCAPTURE 排除出画面时才能安全恢复：
	// 这时遮罩不会进入抓帧；否则会拍到遮罩，只能保持挖洞。
	if (!cleanCaptureActive) {
		win->hollowWin();
		raiseTool();
		return;
	}
	if (previewHot || previewPanning) {
		win->restoreWin();
		ensureSelPreviewBmp();
	}
	else {
		win->hollowWin();
		raiseTool();
	}
}

void CapLong::setCursor()
{
	POINT cur{};
	GetCursorPos(&cur);
	ScreenToClient(win->hwnd, &cur);
	if (offsetMode_ && !previewHot && !previewPanning) {
		SetCursor(LoadCursor(nullptr, IDC_ARROW));
		return;
	}
	if (const int trimHit = hitTrimLineInSel(cur); trimHit >= 0) {
		SetCursor(LoadCursor(nullptr, trimHit >= 2 ? IDC_SIZEWE : IDC_SIZENS));
		return;
	}
	// 缩略图里的四边手柄也给对应的缩放光标（横边↕、竖边↔），和其他裁剪实现一致。
	if (const int previewTrim = hitTrimHandle(cur); previewTrim >= 0) {
		SetCursor(LoadCursor(nullptr, previewTrim >= 2 ? IDC_SIZEWE : IDC_SIZENS));
		return;
	}
	if (previewHot || previewPanning || selViewportPanning
		|| (isEditMode() && resultH > imgH && hitSelViewport(cur))) {
		SetCursor(LoadCursor(nullptr, IDC_SIZENS));
		return;
	}
	// 未开始滚动：光标与 Adjust 阶段一致，提示选区可拖边 / 可整体移动
	if (!isCapturing && !isFinish && win->cutMask && win->cutMask->hasRect()) {
		switch (win->cutMask->hitTest(cur)) {
		case MaskHit::TopLeft:
		case MaskHit::BottomRight:
			SetCursor(LoadCursor(nullptr, IDC_SIZENWSE));
			return;
		case MaskHit::TopRight:
		case MaskHit::BottomLeft:
			SetCursor(LoadCursor(nullptr, IDC_SIZENESW));
			return;
		case MaskHit::Left:
		case MaskHit::Right:
			SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
			return;
		case MaskHit::Top:
		case MaskHit::Bottom:
			SetCursor(LoadCursor(nullptr, IDC_SIZENS));
			return;
		case MaskHit::Inside:
			SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
			return;
		default:
			break;
		}
	}
	SetCursor(LoadCursor(nullptr, IDC_ARROW));
}

void CapLong::onDown(POINT pos, bool isRight)
{
	if (isRight) return;

	updatePreviewLayout();
	// 编辑态先判裁剪手柄：它压在预览窗里，必须先于拖动预览被认出来
	if (const int h = hitTrimHandle(pos); h >= 0) {
		trimDrag_ = h;
		trimDragInSel_ = false;
		ensureSelPreviewBmp();  // 主窗口的放大镜要用它
		if (GetCapture() != win->hwnd) SetCapture(win->hwnd);
		return;
	}
	// 主窗口里直接抓裁剪线（要求：有裁剪、且当前没选标注工具）
	if (beginTrimLineDrag(pos)) return;
	if (hitPreview(pos) && resultH > imgH) {
		if (offsetMode_) win->restoreWin(); // 偏移模式下拖预览也要临时切回完整窗口显示结果
		// 按下就进入临时暂停：onMove 的 hot 分支可能还没跑到（取决于进入方式）
		// 编辑态（裁剪）不算：裁剪只是选范围，不应该暂停采集，松手也不该停在暂停态
		if (isCapturing && !isPaused && !isFinish && !isEditMode()) {
			previewHot = true;
			enterPreviewHold();
		}
		previewPanning = true;
		previewHot = true;
		previewFollowBottom = false;
		previewFollowTop = false;
		// 拖动期间光标可能移出预览窗甚至窗口边界：抓住鼠标，继续收到移动与抬起
		if (GetCapture() != win->hwnd) SetCapture(win->hwnd);
		// 拖动期间由定时器在贴近上下沿时持续缓滚；不先启动会在 onUp 之前一直不触发
		startPreviewDragPanTimer();
		if (!previewHold) syncPierceWithPreviewHot();
		// 拖动开始前一定要有大图位图，否则 paintSelViewport 会直接跳过，
		// 表现为“拖右侧预览没反应”（尤其刚恢复窗口时）。
		ensureSelPreviewBmp();
		scrubInspectAtClientY((float)pos.y);
	}
}

void CapLong::onMove(POINT pos)
{
	// 唯一的拖拽收尾判据：左键是否还按着。抬起消息可能被别的窗口截走 / 捕获丢失，
	// 只靠 WM_LBUTTONUP 收尾会残留成"松手后还跟着鼠标走"（预览框、裁剪线都是这个成因）。
	if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) {
		bool changed = false;
		if (trimDrag_ >= 0) { trimDrag_ = -1; trimDragInSel_ = false; changed = true; }
		if (previewPanning) { previewPanning = false; stopPreviewDragPanTimer(); changed = true; }
		if (selViewportPanning) { selViewportPanning = false; changed = true; }
		if (changed) {
			if (GetCapture() == win->hwnd) ReleaseCapture();
			win->refresh();
		}
	}
	if (offsetMode_) {
		// 偏移模式也保留原来的预览窗交互：悬停右侧预览框临时暂停偏移、显示长图结果
		updatePreviewLayout();
		const bool hot = previewViewH > 0.f && hitPreview(pos);
		if (hot != previewHot) {
			if (hot) {
				previewHot = true;
				previewFollowTop = false;
				previewFollowBottom = false;
				inspectRatio = (isCapturing && !isPaused && !isFinish) ? viewportRatio() : viewRatio();
				syncPreviewPanToRatio(inspectRatio);
				win->restoreWin(); // 预览结果要完整窗口，不能挖洞
				ensureSelPreviewBmp();
				win->refresh();
			}
			else {
				previewHot = false;
				previewPanning = false;
				stopPreviewDragPanTimer();
				if (isCapturing && !isPaused && !isFinish) {
					inspectRatio = viewportRatio();
					previewFollowTop = inspectRatio <= 0.001f;
					previewFollowBottom = inspectRatio >= 0.999f;
					syncPreviewPanToRatio(inspectRatio);
				}
				if (offsetWindowHollow_) win->hollowWin(); // 回到偏移视口的实时画面（无绿框）
				win->refresh();
			}
			return;
		}
		if (previewPanning) {
			updatePreviewLayout();
			scrubInspectAtClientY((float)pos.y);
		}
		return;
	}	if (trimDrag_ >= 0) {
		if (trimDragInSel_) {
			dragTrimToInSel(trimDrag_, pos);
		}
		else {
			updatePreviewLayout();
			dragTrimTo(trimDrag_, pos);
		}
		return;
	}
	if (selViewportPanning) {
		const float dy = (float)(pos.y - selPanLast.y);
		selPanLast = pos;
		if (std::abs(dy) > 0.01f) nudgeInspectByDelta(dy);
		return;
	}
	if (previewPanning) {
		updatePreviewLayout();
		scrubInspectAtClientY((float)pos.y);
		return;
	}

	updatePreviewLayout();
	const bool hot = hitPreview(pos);
	if (hot != previewHot) {
		if (hot && isCapturing && !isPaused && !isFinish && !isEditMode()) {
			// 悬停预览窗 = 临时暂停并进入预览：停滚动、停抓帧，选区里显示大图
			// 编辑态（裁剪）不算：裁剪不该暂停
			previewHot = true;
			enterPreviewHold();
			return;
		}
		if (!hot && previewHold) {
			// 移出预览窗 = 恢复滚动与实时模式
			exitPreviewHold();
			return;
		}
		previewHot = hot;
		if (hot) {
			// 悬停冻结：采集阶段先对齐到当前滚动视口，避免使用上一帧的旧位置；
			// 暂停/结束阶段则保留用户正在浏览的位置。
			inspectRatio = (isCapturing && !isPaused && !isFinish) ? viewportRatio() : viewRatio();
			syncPreviewPanToRatio(inspectRatio);
		}
		else if (isCapturing && !isPaused && !isFinish) {
			// 悬停浏览结束：回到当前采集视口对应的位置，继续随滚动方向移动
			inspectRatio = viewportRatio();
			previewFollowTop = inspectRatio <= 0.001f;
			previewFollowBottom = inspectRatio >= 0.999f;
			syncPreviewPanToRatio(inspectRatio);
		}
		syncPierceWithPreviewHot();
		if (hot && (isPaused || isFinish || isEditMode())) ensureSelPreviewBmp();
		win->refresh();
	}
}

void CapLong::onUp(POINT pos)
{
	if (trimDrag_ >= 0) {
		trimDrag_ = -1;
		trimDragInSel_ = false;
		if (GetCapture() == win->hwnd) ReleaseCapture();
		win->refresh();
		return;
	}
	if (selViewportPanning) {
		selViewportPanning = false;
		win->refresh();
		return;
	}
	if (previewPanning) {
		previewPanning = false;
		stopPreviewDragPanTimer();
		if (GetCapture() == win->hwnd) ReleaseCapture();
		updatePreviewLayout();
		if (offsetMode_) {
			if (!hitPreview(pos)) {
				// 偏移模式：松开在预览外就回到偏移视口的实时画面
				previewHot = false;
				if (isCapturing && !isPaused && !isFinish) {
					inspectRatio = viewportRatio();
					previewFollowTop = inspectRatio <= 0.001f;
					previewFollowBottom = inspectRatio >= 0.999f;
					syncPreviewPanToRatio(inspectRatio);
				}
				if (offsetWindowHollow_) win->hollowWin();
			}
			win->refresh();
			return;
		}
		// 松开时如果已不在预览窗里（拖出了边界），直接恢复采集
		if (!hitPreview(pos) && previewHold) {
			previewHot = false;
			exitPreviewHold();
			return;
		}
		if (!previewHold) syncPierceWithPreviewHot();
		win->refresh();
		return;
	}
	// 未开始的点击不再触发滚动：开始只走空格 / 工具条图标 / 滚轮
}

bool CapLong::onWheel(POINT pos, float space)
{
	bool inside = false;
	if (win->cutMask) {
		const auto& r = win->cutMask->maskRect;
		inside = pos.x >= (int)r.left && pos.x <= (int)r.right
			&& pos.y >= (int)r.top && pos.y <= (int)r.bottom;
	}

	// 编辑标注：滚轮只作用预览画面（选区大图 / 右侧预览），
	// 不再启动手动滚动，也绝不把滚轮转给桌面。
	if (isEditMode()) {
		if (resultH <= imgH) return false;
		updatePreviewLayout();
		if (inside) {
			// 编辑标注时滚轮翻“选区大图”：一格约 80% 屏，而不是缩略图那种细微步进
			const float notch = space / (60.f * std::max(1.f, win->dpi));
			const int visibleH = std::min(imgH, resultH);
			const int maxSrcY = std::max(1, resultH - visibleH);
			setInspectRatio(inspectRatio - notch * 0.8f * (float)visibleH / (float)maxSrcY, true);
			return true;
		}
		if (hitPreview(pos)) {
			previewHot = true;
			previewFollowBottom = false;
			previewFollowTop = false;
			nudgeInspectByDelta(-space * 0.16f);
			return true;
		}
		return false;
	}

	if (!offsetMode_ && win->cutMask && inside) {
		if (isFinish) {
			// 自动滚到底结束后，仍然可以在选区内用滚轮把内容往回滚（回顶部补截顶部）
			if (resumeManualAfterFinish(space)) return true;
		}
		else {
			// 选区内滚轮：进入手动滚动，并把这一下滚轮转给页面
			startManualScroll(space);
			return true;
		}
	}
	// 侧栏预览可滚轮浏览；截图视窗不响应滚轮翻页
	updatePreviewLayout();
	if (resultH <= imgH) return offsetMode_ ? true : false;
	if (!hitPreview(pos)) return offsetMode_ ? true : false;
	previewHot = true;
	previewFollowBottom = false;
	previewFollowTop = false;
	if (offsetMode_) {
		// 偏移模式下滚轮悬停在预览框上：暂停偏移自动滚动，临时显示并翻看长图结果
		if (isCapturing && !isPaused && !isFinish) inspectRatio = viewportRatio();
		win->restoreWin();
	}
	else {
		syncPierceWithPreviewHot();
	}
	ensureSelPreviewBmp();
	nudgeInspectByDelta(-space * 0.16f);
	return true;
}

void CapLong::toggleCapture()
{
	if (offsetMode_) {
		// 偏移模式下这一颗按钮控制的是「自动滚动视口」：暂停 / 继续 / 从已结束状态开始 / 手动转自动
		if (isFinish) { startOffsetAutoDrive(); return; }
		if (!isCapturing) return;
		if (manualMode || isPaused) { startOffsetAutoDrive(); return; }
		isPaused = true;
		stopAutoScroll();
		syncToolBtn();
		win->refresh();
		return;
	}
	// 已结束（到达底部、达到长度上限或被判定结束）时，再次点击将重新开始。
	if (isFinish) { restartCapture(); return; }
	if (!isCapturing) { startCapture(); return; }
	// 手动滚动中点按钮：把滚动交给自动（无缝接上）；自动中则是暂停/继续。
	if (manualMode) { switchToAuto(); return; }
	setPaused(!isPaused);
}

// 「已结束」状态下的重新开始：把结束标记放掉，再走一遍正常启动流程。
// 采集线程 / 定时器 / UIA 在 stopCap() 里已经收干净，这里只负责把界面状态复位。
void CapLong::restartCapture()
{
	if (!isFinish) return;
	if (!win || !win->cutMask || !win->cutMask->hasRect()) return;
	isFinish = false;
	stoppedAtEnd = false;
	hitMaxHeight = false;
	bottomHoldMs = 0;
	layoutTextEnd.Reset();   // 结束提示不再画
	startCaptureMode(manualMode);
}

void CapLong::startCapture()
{
	if (isFinish) return;
	if (!isCapturing) { startCaptureMode(false); return; }
	if (manualMode) switchToAuto();
	else if (isPaused) setPaused(false);
}

void CapLong::startManualScroll(float wheelSpace)
{
	if (isFinish) return;
	if (!isCapturing) {
		// 首次手动开始滚动：用遮罩下方早已冻结的整屏快照种下第一帧。
		startCaptureMode(true, true);
		if (!isCapturing || isFinish) return;
	}
	else if (!manualMode) {
		switchToManual();
	}
	if (isPaused) setPaused(false);
	// 这一下滚轮被本窗口收到了（说明页面没收到），按原方向和原幅度补发一次
	int delta = (int)std::lround(wheelSpace * WHEEL_DELTA / (60.f * std::max(1.f, win->dpi)));
	if (delta == 0) delta = wheelSpace >= 0.f ? WHEEL_DELTA : -WHEEL_DELTA;
	sendWheelDelta(delta);
}

void CapLong::switchToAuto()
{
	if (!isCapturing || isFinish || !manualMode) return;
	manualMode = false;
	isPaused = false;
	win->hollowWin();
	ensureExcludeFromCapture(true);
	raiseTool();
	installMouseHook();
	startGrabThread();
	startStitchThread();
	win->setTimer(pumpTickMs, pumpMsgId);
	initUiaScroll();
	startAutoScroll();
	syncToolBtn();
	win->refresh();
}

void CapLong::switchToManual()
{
	if (!isCapturing || isFinish || manualMode) return;
	manualMode = true;
	isPaused = false;
	stopAutoScroll();
	manualUnits = 0;
	manualScaleMs = GetTickCount64();
	if (rateKey_.empty()) {
		if (HWND target = scrollTarget()) rateKey_ = processNameOf(target);
	}
	win->setTimer(pumpTickMs, pumpMsgId);
	win->hollowWin();
	ensureExcludeFromCapture(true);
	raiseTool();
	startGrabThread();
	startStitchThread();
	previewDirty = true; // 切换后立刻刷一次缩略图，让用户看到当前进度
	syncToolBtn();
	win->refresh();
}

void CapLong::sendWheelDelta(int delta)
{
	if (!delta) return;
	INPUT input{};
	input.type = INPUT_MOUSE;
	input.mi.dwFlags = MOUSEEVENTF_WHEEL;
	input.mi.mouseData = (DWORD)delta;
	input.mi.dwExtraInfo = syntheticWheelMark;
	SendInput(1, &input, sizeof(INPUT));
}

void CapLong::resolveScrollTarget()
{
	if (!win->cutMask) return;
	auto& r = win->cutMask->maskRect;
	scrollCenterScreen.x = (LONG)((r.left + r.right) * 0.5f);
	scrollCenterScreen.y = (LONG)((r.top + r.bottom) * 0.5f);
	ClientToScreen(win->hwnd, &scrollCenterScreen);
}

HWND CapLong::scrollTarget()
{
	const ULONGLONG now = GetTickCount64();
	// 目标窗口每 0.5 秒重新找一次：滚动期间每秒要投递上百次，不能每次都枚举窗口
	if (scrollTargetCache && IsWindow(scrollTargetCache) && now - scrollTargetCacheMs < 500)
		return scrollTargetCache;
	resolveScrollTarget();
	scrollTargetCache = scrollTargetAt(scrollCenterScreen);
	scrollTargetCacheMs = now;
	return scrollTargetCache;
}

bool CapLong::postWheelStep(int delta)
{
	if (!win->cutMask || delta == 0) return false;
	const HWND target = scrollTarget();
	if (!target) return false;
// 投递到目标窗口：不移动光标、不抢占焦点，用户鼠标可以停留在任意位置。
	const WPARAM wheelParam = MAKEWPARAM(0, (WORD)delta);
	const LPARAM pointParam = MAKELPARAM((short)scrollCenterScreen.x, (short)scrollCenterScreen.y);
	return PostMessageW(target, WM_MOUSEWHEEL, wheelParam, pointParam) != FALSE;
}

bool CapLong::injectWheelStep(int delta)
{
	if (!win->cutMask || delta == 0) return false;
	resolveScrollTarget();
	// 光标已经在选区内时滚轮天然会落到页面上，不必挪动用户的鼠标；
	// 只有光标在选区外才临时挪一下再挪回来。
	POINT cursor{};
	bool moved = false;
	if (GetCursorPos(&cursor)) {
		POINT client = cursor;
		ScreenToClient(win->hwnd, &client);
		const auto& r = win->cutMask->maskRect;
		const bool insideSel = client.x >= r.left && client.x <= r.right
			&& client.y >= r.top && client.y <= r.bottom;
		if (!insideSel) moved = SetCursorPos(scrollCenterScreen.x, scrollCenterScreen.y) != FALSE;
	}
	sendWheelDelta(delta);
	if (moved) SetCursorPos(cursor.x, cursor.y);
	return true;
}

void CapLong::installMouseHook()
{
	if (mouseHook) return;
	g_mouseHookOwner = this;
	mouseHook = SetWindowsHookExW(WH_MOUSE_LL, mouseHookProc, GetModuleHandleW(nullptr), 0);
	if (!mouseHook && g_mouseHookOwner == this) g_mouseHookOwner = nullptr;
}

void CapLong::removeMouseHook()
{
	if (mouseHook) {
		UnhookWindowsHookEx(mouseHook);
		mouseHook = nullptr;
	}
	if (g_mouseHookOwner == this) g_mouseHookOwner = nullptr;
	takeoverPending = false;
}

LRESULT CALLBACK CapLong::mouseHookProc(int code, WPARAM wParam, LPARAM lParam)
{
	if (code == HC_ACTION && g_mouseHookOwner) {
		const MSLLHOOKSTRUCT* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
		// 只排除本软件自己注入的滚轮（自动滚动、手动转发都带 syntheticWheelMark）。
		// 第三方注入的滚轮（鼠标驱动平滑滚动、远程桌面、虚拟机等）也算用户滚动：
		// 这些环境下页面会滚动；若只按 LLMHF_INJECTED 过滤，注入的滚轮会被忽略，无法进入手动滚动模式。
		if (info && info->dwExtraInfo != syntheticWheelMark) {
			if (wParam == WM_MOUSEWHEEL)
			{
				const int wd = GET_WHEEL_DELTA_WPARAM(info->mouseData);
				// 偏移模式下，滚轮用于移动视口；该事件应被消费，不滚动底层页面内容
				if (g_mouseHookOwner->offsetMode_ && g_mouseHookOwner->handleOffsetWheel(info->pt, wd))
					return 1;
				g_mouseHookOwner->noteUserWheel(info->pt, wd);
			}
			else if (wParam == WM_MBUTTONDOWN)
				g_mouseHookOwner->noteUserWheel(info->pt, 0);
		}
	}
	return CallNextHookEx(nullptr, code, wParam, lParam);
}

void CapLong::noteUserWheel(POINT screenPt, int wheelDelta)
{
	if (!isCapturing || isFinish) return;
	if (offsetMode_) return;
	// 编辑态（裁剪/标注）滚轮只用于翻预览，绝不能切到手动滚动
	if (isEditMode()) return;
	if (manualMode) {
		// 手动滚动时累计滚轮单位数，并结合画布实际位移计算该应用的滚轮刻度；
		// 切回自动滚动后可直接按校准后的速度执行，无需重新试探。
		if (wheelDelta) manualUnits += std::abs(wheelDelta);
		return;
	}
	if (!win->cutMask) return;
	requestManualTakeover(screenPt);
}

void CapLong::requestManualTakeover(POINT screenPt)
{
	if (takeoverPending || isEditMode() || offsetMode_) return;
	POINT client = screenPt;
	ScreenToClient(win->hwnd, &client);
	const auto& r = win->cutMask->maskRect;
	if (client.x < (LONG)r.left || client.x > (LONG)r.right
		|| client.y < (LONG)r.top || client.y > (LONG)r.bottom)
		return;
	updatePreviewLayout();
	if (previewViewH > 0.f && hitPreview(client)) return; // 鼠标位于预览窗时，滚轮用于浏览预览
	takeoverPending = true;
	// 钩子回调运行在本线程的消息循环中，切换仅更新状态、开销较低，可直接执行；
	// 不排到定时器，避免定时器未触发时长期处于待接管状态。
	switchToManual();
	takeoverPending = false;
}

void CapLong::onTimerCB(UINT timerId)
{
	// 拖动预览：贴边时持续缓滚缩略图（暂停/结束后也能用）
	if (timerId == previewDragPanMsgId) {
		win->killTimer(previewDragPanMsgId);
		if (!previewPanning) return;
		POINT pt{};
		GetCursorPos(&pt);
		ScreenToClient(win->hwnd, &pt);
		updatePreviewLayout();
		if (autoPanPreviewAtEdge((float)pt.y))
			scrubInspectAtClientY((float)pt.y);
		startPreviewDragPanTimer();
		return;
	}

	if (timerId == autoStepMsgId) {
		autoPulseTick();
		return;
	}
	if (timerId == pumpMsgId) {
		pumpTick();
		return;
	}
}

void CapLong::startAutoScroll()
{
	win->killTimer(autoStepMsgId);
	autoPulseAccum = 0.0;
	autoPulseMs = 0;
	movedPx = 0;
	acceptedFrames = 0;
	unmatchedMotion = 0;
	uiaPxCarry = 0.0;
	autoStartMs = GetTickCount64();
	speedSampleMs = autoStartMs;
	autoUseInjection = false;
	lastMotionMs = autoStartMs;
	// 采集心跳从当前时间起算：起步阶段尚未抓帧或画面未变化属于正常情况
	lastFrameMs = autoStartMs;
	lastChangeMs = autoStartMs;
	bottomHoldMs = 0;
	// 滚轮回退路径的起步值：先按“常见应用的滚轮刻度”直接算到目标速度，
	// 不在低速上试探；这个应用之前校准过的话，直接用上次收敛好的参数。
	// （能按位置滚动的容器根本走不到这里，它们的速度由位置精确给定。）
	{
		const double targetPx = std::max(60.0, (double)imgH * autoTargetViewportPerSec);
		autoPulseIntervalMs = autoMinPulseIntervalMs;
		autoUnitsPerPulse = std::clamp(
			targetPx / autoAssumedPxPerUnit * autoPulseIntervalMs / 1000.0, 1.0, 64.0);
	}
	autoQuickSamples = 2;
	rateKey_.clear();
	if (HWND target = scrollTarget()) {
		rateKey_ = processNameOf(target);
		if (!rateKey_.empty()) {
			std::lock_guard<std::mutex> lock(g_scrollRateMutex);
			auto it = g_scrollRates.find(rateKey_);
			if (it != g_scrollRates.end() && it->second.units >= 1.0 && it->second.intervalMs >= autoMinPulseIntervalMs) {
				autoUnitsPerPulse = it->second.units;
				autoPulseIntervalMs = it->second.intervalMs;
				autoQuickSamples = 0; // 已缓存刻度，无需重新试探
			}
		}
	}
	// 定时器仅负责触发节拍，是否发送及发送量由 autoPulseAccum / autoPulseIntervalMs 决定
	win->setTimer(autoTickMs, autoStepMsgId);
}

// —— 按位置滚动（UIA ScrollPattern）——
// 目标应用会对滚轮事件做平滑处理，其动画包含加速段；即使输入间隔均匀，页面速度仍会先慢后快。
// 因此自动滚动优先直接设置滚动位置：每拍将位置推进 speed×dt 像素，由本软件给定位置，
// 从第一拍起即为匀速，不包含应用自身的加速段。
// 容器不暴露 ScrollPattern（自绘滚动容器）时，退回滚轮事件流。
bool CapLong::initUiaScroll()
{
	releaseUiaScroll();
	auto impl = std::make_unique<UiaScroll>();
	// 进程内只初始化一次 COM；之后即使借用 UI 线程已有的套间也不再配对 CoUninitialize
	static bool comReady = false;
	if (!comReady) {
		const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
		if (!SUCCEEDED(coHr) && coHr != RPC_E_CHANGED_MODE) return false;
		comReady = true;
	}
	if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(impl->automation.GetAddressOf()))) || !impl->automation)
		return false;
	ComPtr<IUIAutomation2> automation2;
	if (SUCCEEDED(impl->automation.As(&automation2)) && automation2) {
		automation2->put_ConnectionTimeout(200);
		automation2->put_TransactionTimeout(200);
	}

	resolveScrollTarget();
	ComPtr<IUIAutomationElement> el;
	if (FAILED(impl->automation->ElementFromPoint(scrollCenterScreen, el.GetAddressOf())) || !el)
		return false;

	const ULONGLONG walkStart = GetTickCount64();
	for (int depth = 0; depth < 10 && el; ++depth) {
		if (GetTickCount64() - walkStart > 250) break; // 跨进程查询总预算，避免开始滚动卡太久
		CONTROLTYPEID type = 0;
		el->get_CurrentControlType(&type);
		const bool scrollableKind = type == UIA_DocumentControlTypeId
			|| type == UIA_PaneControlTypeId
			|| type == UIA_ListControlTypeId
			|| type == UIA_TreeControlTypeId
			|| type == UIA_TableControlTypeId
			|| type == UIA_DataGridControlTypeId
			|| type == UIA_GroupControlTypeId;
		ComPtr<IUIAutomationScrollPattern> pattern;
		if (scrollableKind && SUCCEEDED(el->GetCurrentPatternAs(UIA_ScrollPatternId,
				IID_PPV_ARGS(pattern.GetAddressOf()))) && pattern) {
			BOOL vertical = FALSE;
			double pct = -1.0, view = 0.0;
			RECT bounds{};
			if (SUCCEEDED(pattern->get_CurrentVerticallyScrollable(&vertical)) && vertical
				&& SUCCEEDED(pattern->get_CurrentVerticalScrollPercent(&pct)) && pct >= 0.0
				&& SUCCEEDED(pattern->get_CurrentVerticalViewSize(&view)) && view > 0.0 && view < 100.0
				&& SUCCEEDED(el->get_CurrentBoundingRectangle(&bounds))
				&& bounds.bottom > bounds.top + 32) {
				const double viewportPx = (double)(bounds.bottom - bounds.top);
				impl->totalPx = viewportPx * 100.0 / view;
				impl->pct = pct;
				impl->startPct = pct;
				impl->pattern = pattern;
				uia = std::move(impl);
				return true;
			}
		}
		ComPtr<IUIAutomationTreeWalker> walker;
		impl->automation->get_ControlViewWalker(walker.GetAddressOf());
		ComPtr<IUIAutomationElement> parent;
		if (!walker || FAILED(walker->GetParentElement(el.Get(), parent.GetAddressOf())) || !parent)
			break;
		el = parent;
	}
	return false;
}

void CapLong::releaseUiaScroll()
{
	uia.reset();
}

// 把滚动位置推进 px 像素（正数向下）。返回 false 表示这个容器不可用。
bool CapLong::uiaDrive(double px)
{
	if (!uia || uia->disabled || !uia->pattern || uia->pct < 0.0 || uia->totalPx < 100.0) return false;
	const double next = std::min(100.0, uia->pct + std::max(0.0, px) / uia->totalPx * 100.0);
	if (next <= uia->pct + 1e-9) return true; // 已经到底：位置不再前进
	if (FAILED(uia->pattern->SetScrollPercent(-1.0, next))) {
		uia->disabled = true;
		return false;
	}
	uia->pct = next;
	return true;
}

void CapLong::stopAutoScroll()
{
	win->killTimer(autoStepMsgId);
	autoPulseMs = 0;
	autoPulseAccum = 0.0;
	movedPx = 0;
}

// 自动滚动的节拍处理，两种驱动共用“到底”判定：
//   1) 能拿到滚动位置时直接按位置推进（匀速，没有应用自身的加速动画）；
//   2) 否则退回滚轮事件流：小份高频投递，并按“画布实际滚过的像素”闭环校准速度。
void CapLong::autoPulseTick()
{
	if (!isCapturing || isPaused || isFinish || manualMode) return;
	if (offsetMode_) { offsetAutoTick(); return; }
	// 悬停浏览预览时不滚，也不计入时间（恢复后不会补一大跳）
	const ULONGLONG now = GetTickCount64();
	if (isInspecting() || selViewportPanning) {
		autoPulseMs = now;
		return;
	}
	const ULONGLONG sinceMotion = now - lastMotionMs.load();
	const ULONGLONG sinceChange = now - lastChangeMs.load();
	const ULONGLONG sinceFrame = now - lastFrameMs.load();
	double dt = (now - autoPulseMs) / 1000.0;
	autoPulseMs = now;
	dt = std::clamp(dt, 0.002, 0.05);

	// 结束判定必须区分三种情况，不能一律视为「到底」：
	//   1) 超过 autoCaptureStallMs 未抓取到任何帧：采集异常；
	//   2) 画面既无位移、内容也无变化：已到达底部；
	//   3) 画面仍在变化但无法估计位移（滚动过快或页面有动画）：不立即判为到底，
	//      最多等待 autoChangeHoldMs，之后按「截图已停止」收尾。
	if (now - autoStartMs > autoStartGraceMs) {
		if (sinceFrame > autoCaptureStallMs) {
			stoppedAtEnd = false;
			stopCap();
			return;
		}
		if (sinceMotion > autoBottomStopMs) {
			if (sinceChange > autoBottomStopMs) {
				stoppedAtEnd = true;
				stopCap();
				return;
			}
			if (bottomHoldMs == 0) bottomHoldMs = now;
			if (now - bottomHoldMs > autoChangeHoldMs) {
				stoppedAtEnd = false;
				stopCap();
				return;
			}
		}
		else {
			bottomHoldMs = 0;
		}
	}

	// —— 位置驱动：每拍把位置推进 speed×dt 像素 ——
	// 位置是我们给定的，目标应用没有“自己的动画”可加速，所以从第一拍就是匀速。
	if (uia && !uia->disabled) {
		const double targetPx = std::max(60.0, (double)imgH * autoTargetViewportPerSec);
		uiaPxCarry += targetPx * dt;
		const double step = std::floor(uiaPxCarry);
		if (step >= 1.0) {
			uiaPxCarry -= step;
			uiaDrive(step);
		}
		// 探头：开始后 160ms 看滚动位置有没有真的跟着我们走
		if (!uia->confirmed && now - autoStartMs > 160) {
			double cur = -1.0;
			if (uia->pattern && SUCCEEDED(uia->pattern->get_CurrentVerticalScrollPercent(&cur))
				&& cur > uia->startPct + 1e-4)
				uia->confirmed = true;
			else
				uia->disabled = true; // 这个容器不认百分比：退回滚轮事件流
		}
		if (!uia->disabled) return;
	}

	// —— 滚轮事件流（容器不支持按位置滚动时）——
	// 速度闭环。窗口长度必须用真实经过的时间：给窗口设下限会让短窗口里测出的速度偏低，
	// 控制器就会误判"太慢"而在下一拍成倍加速——这正是起步出现加速段的来源。
	//
	// 但"实测速度"必须来自**可信**的窗口：只有「成功落子」的位移才算数；
	// 一旦出现「画面在动却拼不上」的帧，说明滚太快（位移超出可拼接范围），
	// 这一窗口的实测值就不可信 —— 既不能据此加速，反而要降速。
	const ULONGLONG windowMs = autoQuickSamples > 0 ? autoQuickSampleMs : autoSpeedSampleMs;
	if (now - speedSampleMs >= windowMs) {
		const ULONGLONG elapsedMs = now - speedSampleMs;
		speedSampleMs = now;
		const int moved = movedPx.exchange(0);
		const int accepted = acceptedFrames.exchange(0);
		const int unmatched = unmatchedMotion.exchange(0);
		if (autoQuickSamples > 0) --autoQuickSamples;

		const double secs = std::max(0.005, (double)elapsedMs / 1000.0);
		const double target = std::max(60.0, (double)imgH * autoTargetViewportPerSec);

		if (unmatched >= 2) {
			// 连续多帧「画面在动却拼不上」= 多半滚太快。小幅降速并给出"滚得太快"提示，
			// 这一窗口绝不加速、也不写缓存。（单帧偶发拒绝是正常的，不算。）
			autoUnitsPerPulse = std::clamp(autoUnitsPerPulse * 0.8, 1.0, 64.0);
			autoPulseIntervalMs = std::clamp(autoPulseIntervalMs / 0.8,
				autoMinPulseIntervalMs, 80.0);
			tooFastUntilMs = GetTickCount64() + kTooFastHintMs;
		}
		else if (accepted > 0 && moved > 8) {
			const double actual = (double)moved / secs;
			// 单窗口只做小幅修正，避免测量噪声被逐步放大为“越滚越快”的正反馈。
			const double factor = std::clamp(target / std::max(1.0, actual),
				1.0 / autoMaxRateStep, autoMaxRateStep);
			// 吞吐 = 每次投递量 / 事件间隔。先把 factor 全部压到"每次投递量"上，
			// 只有它已经到 1 或 64（压不动）时，剩下的部分交给事件间隔。
			const double a = std::clamp(factor, 1.0 / autoUnitsPerPulse, 64.0 / autoUnitsPerPulse);
			autoUnitsPerPulse = std::clamp(autoUnitsPerPulse * a, 1.0, 64.0);
			const double b = a / factor; // 间隔需要乘的倍数（等价于把剩余差额补上）
			autoPulseIntervalMs = std::clamp(autoPulseIntervalMs * b, autoMinPulseIntervalMs, 80.0);

			// 吞吐硬上限：防止“越快越加速”的正反馈（64 单位 / 8 ms ≈ 8000 单位/秒，约为正常值的数十倍）
			const double unitsPerSec = autoUnitsPerPulse * 1000.0 / autoPulseIntervalMs;
			if (unitsPerSec > autoMaxWheelUnitsPerSec) {
				autoUnitsPerPulse = std::max(1.0, autoUnitsPerPulse * (autoMaxWheelUnitsPerSec / unitsPerSec));
			}

			// 仅当窗口干净且速度已接近目标时才记录刻度。
			// 加速过程中的中间值不写入缓存，避免一次误加速影响后续滚动。
			if (!rateKey_.empty() && factor > 0.85 && factor < 1.2 && moved >= target * 0.7) {
				std::lock_guard<std::mutex> lock(g_scrollRateMutex);
				g_scrollRates[rateKey_] = ScrollRate{ autoUnitsPerPulse, autoPulseIntervalMs };
			}
		}
	}

	// 投递无效：目标窗口多半不理会投递的滚轮，改用真实输入
	if (!autoUseInjection && now - autoStartMs > autoStartGraceMs && sinceMotion > autoInjectionFallbackMs)
		autoUseInjection = true;

	autoPulseAccum += dt * 1000.0;
	if (autoPulseAccum < autoPulseIntervalMs) return;
	// 只扣掉一个间隔、保留余量：定时器抖动不会让平均事件频率变慢（变慢就会被当成“要加速”）
	autoPulseAccum -= autoPulseIntervalMs;
	if (autoPulseAccum > autoPulseIntervalMs * 3.0) autoPulseAccum = 0.0;

	const int units = std::max(1, (int)std::lround(autoUnitsPerPulse));
	const int delta = -units; // 负数 = 页面向下滚
	if (autoUseInjection) injectWheelStep(delta);
	else if (!postWheelStep(delta)) {
		autoUseInjection = true;
		injectWheelStep(delta);
	}
}

void CapLong::pumpTick()
{
	if (isFinish && !offsetMode_) return;
	if (hitMaxHeight && isCapturing && !offsetMode_) {
		stopCap();
		return;
	}
	// “滚得太快”提示的出没：拼接线程只写截止时间，界面这边负责重绘一次
	{
		const bool show = isCapturing && tooFastUntilMs.load() > GetTickCount64();
		if (show != hintTooFastShown) {
			hintTooFastShown = show;
			win->refresh();
		}
	}
	// 手动滚动时同时测量该应用的滚轮刻度：用户滚过的滚轮单位数与画布实际位移之比。
	// 校准后切回自动滚动即可直接保持匀速，无需重新试探。
	if (manualMode && isCapturing && !isPaused) {
		const ULONGLONG now = GetTickCount64();
		if (now - manualScaleMs >= 300) {
			manualScaleMs = now;
			const int units = manualUnits.exchange(0);
			const int moved = movedPx.exchange(0);
			if (units >= 120 && moved > 16 && !rateKey_.empty()) {
				const double pxPerUnit = (double)moved / (double)units;
				const double targetPx = std::max(60.0, (double)imgH * autoTargetViewportPerSec);
				const double interval = autoMinPulseIntervalMs;
				const double per = std::clamp(
					targetPx / std::max(0.05, pxPerUnit) * interval / 1000.0, 1.0, 64.0);
				std::lock_guard<std::mutex> lock(g_scrollRateMutex);
				g_scrollRates[rateKey_] = ScrollRate{ per, interval };
			}
		}
	}
	// 预览是整张长图的 O(长图高度) 重建，按固定节拍刷新，避免拖慢拼接
	if (previewDirty.exchange(false)) {
		const ULONGLONG now = GetTickCount64();
		if (now - lastPreviewMs >= previewRefreshMs) {
			if (!previewHot && !previewPanning && !selViewportPanning) {
				inspectRatio = viewportRatio();
				previewFollowTop = inspectRatio <= 0.001f;
				previewFollowBottom = inspectRatio >= 0.999f;
				syncPreviewPanToRatio(inspectRatio);
			}
			// 拼接线程正占着画布时这一拍先跳过，脏标记留着下一拍再刷
			if (makeImgPreview()) {
				lastPreviewMs = now;
				win->refresh();
			}
			else {
				previewDirty = true;
			}
		}
		else {
			previewDirty = true;
		}
	}
}

void CapLong::startCaptureMode(bool manual, bool fromFrozenSnapshot)
{
	if (isCapturing || isFinish) return;
	offsetMode_ = false;
	offsetHold_ = false;
	offsetWindowHollow_ = false;
	manualMode = manual;
	isCapturing = true;
	isPaused = false;
	if (!tool) makeTool();
	ensureExcludeFromCapture(true);
	if (win->cutMask) {
		win->cutMask->hideLabel = true;
		win->cutMask->showHandles = false;
	}
	raiseTool();
	previewFollowTop = false;
	previewFollowBottom = true;
	inspectRatio = 1.f;
	autoUseInjection = false;
	// 目标应用（按进程名）决定“滚轮刻度”缓存键：手动阶段量到的刻度也记在它名下
	rateKey_.clear();
	if (HWND target = scrollTarget()) rateKey_ = processNameOf(target);
	manualUnits = 0;
	manualScaleMs = GetTickCount64();
	// 手动滚轮入口的底图来自会话开始时（遮罩出现之前）已抓取的冻结画面。
	// 该画面即滚轮生效前的第一帧，因此首帧无需与启动抓帧线程、用户继续滚轮等操作竞争时序：
	// 即使用户连续滚动、页面在采集开始前已经移动，已建立的画布仍保留完整的顶部内容。
	// 取底图时遮罩尚未挖洞，等待期间的滚轮仍由遮罩接收，不会传递到页面。
	bool seeded = fromFrozenSnapshot && seedFromFrozenSnapshot();
	if (!seeded) {
		// 自动滚动，或冻结底图不可用时的备用路径：先挖洞，等合成稳定后从实时画面取首帧。
		win->hollowWin();
		DwmFlush();
		ScreenCapture::dropCachedFrames();
		firstStep();
		if (isFinish) {
			syncToolBtn();
			win->refresh();
			return;
		}
	}
	else {
		// 首帧已经落好；现在才挖洞让页面接收滚轮，并启动后续帧的实时采集与拼接。
		win->hollowWin();
		DwmFlush();
		ScreenCapture::dropCachedFrames();
	}
	installMouseHook();
	startGrabThread();
	startStitchThread();
	syncToolBtn();
	win->refresh();
}

void CapLong::resetStitchState()
{
	std::lock_guard<std::mutex> lock(canvasMutex);
	stitcher.reset();
	canvasStamp = 0;
	fullPreviewSrcY = -1;
	fullPreviewRows = 0;
	previewDirty = false;
	resultH = 0;
	viewportTop = 0;
	stoppedAtEnd = false;
	hitMaxHeight = false;
	trimTop_ = 0;
	trimBottom_ = 0;
	trimLeft_ = 0;
	trimRight_ = 0;
	trimDrag_ = -1;
	trimDragInSel_ = false;
	offsetHasSaved_ = false;
	offsetSavedTop_ = 0;
	offsetMoved_ = false;
	offsetRebasePending_ = false;
	offsetEntryViewportTop_ = 0;
	offsetRebasePos_ = 0;
	lastPreviewMs = 0;
	lastFullPreviewMs = 0;
	std::lock_guard<std::mutex> fl(frameMutex);
	latestFrame.clear();
	latestFresh = false;
}

bool CapLong::beginWithFirstFrame(std::vector<BYTE>&& first)
{
	const size_t need = (size_t)imgW * imgH * 4;
	if (imgW <= 0 || imgH <= 0 || first.size() < need) return false;
	int maxHeight = maxLongHeight;
	{
		const size_t rowBytes = (size_t)std::max(1, imgW) * 4;
		const int rowsByMem = (int)((256ull << 20) / rowBytes);
		maxHeight = std::min(maxLongHeight, std::max(imgH * 2, rowsByMem));
	}
	bool began = false;
	{
		std::lock_guard<std::mutex> lock(canvasMutex);
		began = stitcher.begin(first.data(), imgW, imgH, imgW * 4, maxHeight, 256ull << 20);
		if (began) {
			resultH = stitcher.height();
			++canvasStamp;
		}
	}
	if (!began) return false;
	previewFollowTop = false;
	previewFollowBottom = true;
	makeImgPreview();
	win->refresh();
	win->setTimer(pumpTickMs, pumpMsgId);
	if (!manualMode) {
		initUiaScroll();
		startAutoScroll();
	}
	return true;
}

bool CapLong::seedFromFrozenSnapshot()
{
	resetStitchState();
	auto& maskRect = win->cutMask->maskRect;
	imgW = (int)(maskRect.right - maskRect.left);
	imgH = (int)(maskRect.bottom - maskRect.top);
	if (imgW <= 0 || imgH <= 0) return false;
	resultH = imgH;
	capStartPos.x = (int)maskRect.left;
	capStartPos.y = (int)maskRect.top;
	ClientToScreen(win->hwnd, &capStartPos);
	capPipeline = -1;   // 后续实时帧首次抓取时再确定管线

	// 整屏冻结底图是截图会话一开始（覆盖窗出现之前）抓好的，零延迟、无遮罩、无捕获提示框。
	// 裁出选区这一块直接作为长图画布的第 0 行，滚轮/抓帧线程谁先谁后都不再影响开头。
	POINT origin{};
	int fullW = 0, fullH = 0;
	std::vector<BYTE> frozen;
	if (!win->copyFrozenSnapshot(origin, fullW, fullH, frozen)) return false;
	const int left = capStartPos.x - origin.x;
	const int top = capStartPos.y - origin.y;
	const size_t srcStride = (size_t)fullW * 4;
	const size_t rowBytes = (size_t)imgW * 4;
	if (fullW <= 0 || fullH <= 0 || left < 0 || top < 0
		|| left + imgW > fullW || top + imgH > fullH
		|| frozen.size() < srcStride * (size_t)fullH)
		return false;
	std::vector<BYTE> first(rowBytes * (size_t)imgH);
	for (int y = 0; y < imgH; ++y) {
		memcpy(first.data() + (size_t)y * rowBytes,
			frozen.data() + (size_t)(top + y) * srcStride + (size_t)left * 4,
			rowBytes);
	}
	// 冻结底图异常（全黑/受保护内容）时不拿它当开头，交回实时首帧路径。
	if (frameLooksBlank(first, first.size())) return false;
	return beginWithFirstFrame(std::move(first));
}

void CapLong::firstStep()
{
	resetStitchState();
	auto& maskRect = win->cutMask->maskRect;
	imgW = (int)(maskRect.right - maskRect.left);
	imgH = (int)(maskRect.bottom - maskRect.top);
	if (imgW <= 0 || imgH <= 0) { stopCap(); return; }
	resultH = imgH;
	capStartPos.x = (int)maskRect.left;
	capStartPos.y = (int)maskRect.top;
	ClientToScreen(win->hwnd, &capStartPos);
	capPipeline = -1;
	// 实时首帧：必须等「挖洞 / 排除捕获」后的合成落定，否则会拿到带遮罩的缓存帧。
	auto first = settledFirstFrame();
	if (first.size() < (size_t)imgW * imgH * 4) {
		// 首帧都拿不到（受保护内容/采集接口异常）：直接收尾，避免进入空转的采集状态
		stoppedAtEnd = false;
		stopCap();
		return;
	}
	if (!beginWithFirstFrame(std::move(first))) {
		stoppedAtEnd = false;
		stopCap();
	}
}

std::vector<BYTE> CapLong::captureFrame()
{
	if (imgW <= 0 || imgH <= 0) return {};
	const size_t need = (size_t)imgW * imgH * 4;
	const RECT sel{ capStartPos.x, capStartPos.y, capStartPos.x + imgW, capStartPos.y + imgH };
	// WGC 这条管线能把自己的遮罩排除出画面，是「抓长图时悬停看大图」的前提。
	// 该路径仅作为备用方案；首帧需等待会话实际输出画面，因此超时时间设置较宽。
	// 注意：WGC 的帧池是跨线程的，必须在 MTA 线程里建；这里可能在 UI 线程（STA）被调用，
	// 因此临时启动一个 MTA 线程执行后退出。仅首帧探测和中途降级会走到此路径，开销可接受。
	auto tryWgc = [&]() -> std::vector<BYTE> {
		std::vector<BYTE> out;
		std::thread th([&]() {
			WgcCapture::initApartment();
			{
				WgcCapture wc;
				if (wc.create(sel, { win->hwnd, tool ? tool->hwnd : nullptr }))
					out = wc.capture(sel, 600);
				wc.destroy();
			}
			WgcCapture::uninitApartment();
			});
		th.join();
		return out;
	};
	auto fetch = [&](int pipeline) -> std::vector<BYTE> {
		switch (pipeline) {
		case 0: return tryWgc();
		case 1: return ScreenCapture::capture(capStartPos.x, capStartPos.y, imgW, imgH);
		default: return Util::captureScreen(capStartPos.x, capStartPos.y, imgW, imgH);
		}
	};
	if (capPipeline < 0) {
		// 首帧用来确定本次会话用的采集管线：DXGI（HDR 友好）→ GDI → WGC。
		// WGC 只作补充；尺寸不足或产出近黑帧就继续换下一条，避免首帧全黑被当成底图。
		for (int pipeline : { 1, 2, 0 }) {
			auto d = fetch(pipeline);
			if (d.size() >= need && !frameLooksBlank(d, need)) {
				capPipeline = pipeline;
				return d;
			}
		}
		return {};
	}
	// WGC 管线由 grabLoop 持有的实例负责；走到这里说明它刚刚失败，不再重建重试。
	auto d = (capPipeline == 0) ? std::vector<BYTE>{} : fetch(capPipeline);
	if (d.size() >= need) return d;
	// 已选管线中途失败：按同样优先级降级。宁可混一条不同色彩的帧，也不能整帧空白。
	for (int pipeline : { 1, 2, 0 }) {
		if (pipeline == capPipeline) continue;
		auto fallback = fetch(pipeline);
		if (fallback.size() >= need) { capPipeline = pipeline; return fallback; }
	}
	return {};
}

// 取「合成已稳定」的首帧作为底图。挖洞（SetWindowRgn）或以 WDA 排除捕获后，需要等待 DWM 提交一轮；
// 桌面复制或 WGC 帧池中可能仍是带遮罩的缓存帧。将其作为底图会导致后续帧无法匹配，
// 最终使长截图退化为普通截图。此处要求连续两帧完全一致才采用，最多等待 6 帧；
// 画面持续变化（视频、动画）时退回最后一帧，交由拼接容差处理。
// 自动滚动和重新开始走此路径；首次手动滚动直接使用 seedFromFrozenSnapshot() 的冻结底图，
// 不再等待实时首帧。
std::vector<BYTE> CapLong::settledFirstFrame()
{
	if (imgW <= 0 || imgH <= 0) return {};
	const size_t need = (size_t)imgW * imgH * 4;
	ScreenCapture::dropCachedFrames();
	std::vector<BYTE> last;
	uint64_t lastHash = 0;
	for (int attempt = 0; attempt < 6; ++attempt) {
		auto frame = captureFrame();
		if (frame.size() >= need) {
			if (frame.size() > need) frame.resize(need);
			const uint64_t h = frameSignature(frame);
			if (!last.empty() && h == lastHash) return frame;
			lastHash = h;
			last = std::move(frame);
		}
		Sleep(6);
	}
	return last;
}

void CapLong::publishFrame(std::vector<BYTE>&& data)
{
	std::lock_guard<std::mutex> lock(frameMutex);
	latestFrame = std::move(data);
	latestFresh = true;
}

bool CapLong::takeFrame(std::vector<BYTE>& out)
{
	std::lock_guard<std::mutex> lock(frameMutex);
	if (!latestFresh || latestFrame.empty()) return false;
	out = std::move(latestFrame);
	latestFrame.clear();
	latestFresh = false;
	return true;
}

void CapLong::startGrabThread()
{
	if (!isCapturing || isPaused || isFinish) return;
	if (grabThread.joinable()) return;
	// 把定时器节拍提到 1ms：Sleep(6) 在默认节拍下实际会睡 ~15.6ms，
	// 快滚时相邻帧位移会大一倍，重叠不够就拼不上。
	if (!timerResRaised) {
		timeBeginPeriod(1);
		timerResRaised = true;
	}
	grabRunning = true;
	const RECT sel{ capStartPos.x, capStartPos.y, capStartPos.x + imgW, capStartPos.y + imgH };
	grabThread = std::thread([this, sel]() { grabLoop(sel); });
}

void CapLong::stopGrabThread()
{
	grabRunning = false;
	if (grabThread.joinable()) grabThread.join();
	cleanCaptureActive = false;
	if (timerResRaised) {
		timeEndPeriod(1);
		timerResRaised = false;
	}
	std::lock_guard<std::mutex> lock(frameMutex);
	latestFrame.clear();
	latestFresh = false;
}

void CapLong::grabLoop(const RECT& sel)
{
	// 抓帧线程没初始化过 COM；WGC 的帧池是跨线程的，这里切成 MTA 才能用
	WgcCapture::initApartment();

	WgcCapture wc;
	const bool cleanOk = capPipeline == 0
		&& wc.create(sel, { win->hwnd, tool ? tool->hwnd : nullptr });
	// 只有自身窗口确实被排除出画面时，才敢把遮罩恢复成非挖洞状态（悬停看大图）
	cleanCaptureActive = cleanOk && wc.ownWindowsExcluded();
	const size_t need = (size_t)imgW * imgH * 4;
	uint64_t lastHash = 0;
	bool haveLast = false;
	int idle = 0;
	while (grabRunning.load(std::memory_order_relaxed)) {
		std::vector<BYTE> data = cleanOk ? wc.capture(sel) : captureFrame();
		// WGC 只是补充路径：这一帧失败就立刻回到 captureFrame 的 DXGI/GDI 降级链。
		if (cleanOk && data.size() < need) data = captureFrame();
		if (data.size() >= need) {
			if (data.size() > need) data.resize(need);
			// 采集心跳：这一帧抓到了（哪怕画面没变）。"到底"判定要区分"抓不到帧"和"画面不动"。
			lastFrameMs = GetTickCount64();
			const uint64_t h = frameSignature(data);
			if (!haveLast || h != lastHash) {
				haveLast = true;
				lastHash = h;
				lastChangeMs = lastFrameMs.load();   // 画面内容发生变化
				publishFrame(std::move(data));
				idle = 0;
			}
			else {
				++idle;
			}
		}
		Sleep(idle > 20 ? captureLoopIdleMs : captureLoopBusyMs);
	}
	cleanCaptureActive = false;
	wc.destroy();
	WgcCapture::uninitApartment();
}

void CapLong::startStitchThread()
{
	if (!isCapturing || isPaused || isFinish) return;
	if (stitchThread.joinable()) return;
	stitchRunning = true;
	stitchThread = std::thread([this]() { stitchLoop(); });
}

void CapLong::stopStitchThread()
{
	stitchRunning = false;
	if (stitchThread.joinable()) stitchThread.join();
}

void CapLong::stitchLoop()
{
	std::vector<BYTE> frame;
	while (stitchRunning.load(std::memory_order_relaxed)) {
		if (!takeFrame(frame)) {
			Sleep(2);
			continue;
		}
		if (frame.size() < (size_t)imgW * imgH * 4) continue;
		LongStitch::Stitched r;
		{
			std::lock_guard<std::mutex> lock(canvasMutex);
			if (!stitcher.ready()) continue;
			r = stitcher.push(frame.data(), imgW * 4);
			viewportTop = stitcher.viewportTop();
			if (r.grew) {
				resultH = stitcher.height();
				++canvasStamp;
				previewDirty = true;
			}
			if (r.tooLong) hitMaxHeight = true;
		}
		if (r.sawMotion) lastMotionMs = GetTickCount64();
		// 测速用：只把「成功落子」的位移算作可信速度；「在动却拼不上」单独计数，
		// 一多就说明滚太快（位移超出可拼接范围），这一窗口的实测值不能拿来加速。
		if (r.accepted) {
			movedPx += std::abs(r.shift);
			++acceptedFrames;
		}
		else if (r.sawMotion) {
			++unmatchedMotion;
		}
		// 连续几帧“画面在动、却拼不上”＝滚得太快了（位移超过可拼接范围），提示一下
		if (r.accepted) {
			fastRejects = 0;
		}
		else if (r.sawMotion) {
			if (++fastRejects >= kTooFastRejects) {
				fastRejects = 0;
				tooFastUntilMs = GetTickCount64() + kTooFastHintMs;
			}
		}
	}
}

void CapLong::flushTail()
{
	if (!isCapturing || isFinish) return;
	if (imgW <= 0 || imgH <= 0) return;
	{
		std::lock_guard<std::mutex> lock(canvasMutex);
		if (!stitcher.ready()) return;
	}
	// 页面可能还在惯性里：先停掉采集，等它停稳，再补抓一帧，
	// 用这帧清晰画面覆盖画布底部条带（快滚过程中的帧常带运动模糊）。
	stopGrabThread();
	stopStitchThread();
	Sleep(90);
	auto frame = captureFrame();
	if (!frame.empty()) {
		std::lock_guard<std::mutex> lock(canvasMutex);
		if (stitcher.refreshTail(frame.data(), imgW * 4)) {
			resultH = stitcher.height();
			viewportTop = stitcher.viewportTop();
			++canvasStamp;
			previewDirty = true;
			lastPreviewMs = 0;
		}
	}
	if (isCapturing && !isPaused && !previewHold && !isFinish) {
		startGrabThread();
		startStitchThread();
	}
}

void CapLong::setPaused(bool on)
{
	if (!isCapturing || isFinish || isPaused == on) return;
	if (on) {
		isPaused = true;
		stopAutoScroll();
		win->killTimer(pumpMsgId);
		flushTail();
		stopGrabThread();
		stopStitchThread();
		win->restoreWin();
		win->ensureNoMousePierce();
		raiseTool();
		if (!previewHot && !previewPanning && !selViewportPanning) {
			// 暂停后停在“当前视口”对应的位置：往上滚就靠顶，往下滚就靠底，而不是固定贴某一端
			inspectRatio = viewportRatio();
			previewFollowTop = inspectRatio <= 0.001f;
			previewFollowBottom = inspectRatio >= 0.999f;
			syncPreviewPanToRatio(inspectRatio);
		}
		makeImgPreview();
	}
	else {
		isPaused = false;
		previewHot = false;
		previewPanning = false;
		selViewportPanning = false;
		stopPreviewDragPanTimer();
		win->hollowWin();
		ensureExcludeFromCapture(true);
		raiseTool();
		startGrabThread();
		startStitchThread();
		win->setTimer(pumpTickMs, pumpMsgId);
		if (!manualMode) {
			if (!uia) initUiaScroll();
			startAutoScroll();
		}
	}
	syncToolBtn();
	win->refresh();
}

void CapLong::toggleOffsetMode()
{
	setOffsetMode(!offsetMode_, true);
}

// 开关「偏移」：不开启时滚动内容是正常滚动；开启后同样的滚动输入改为滚动截图选框（采集视口）：
// 自动滚动继续自动走、鼠标滚轮继续由用户控，只是移动的是选框而不是页面内容。
// 视口移动时按新位置抓帧交给拼接器：下移接到底部、上移补到顶部。关闭恢复原选区位置，已补内容保留。
void CapLong::setOffsetMode(bool on, bool resumeCapture)
{
	if (on == offsetMode_) return;
	if (on) {
		if (isEditMode() || !win->cutMask || !win->cutMask->hasRect()
			|| resultH <= 0 || imgW <= 0 || imgH <= 0)
			return;
		if (stitcher.ready()) viewportTop = stitcher.viewportTop();
		offsetEntryViewportTop_ = viewportTop;
		offsetMoved_ = false;
		offsetHasSaved_ = false;
		offsetSavedTop_ = 0;
		offsetOriginalRect_ = win->cutMask->maskRect;
		offsetOriginalCap_ = capStartPos;
		offsetMode_ = true;
		offsetWindowHollow_ = false;
		offsetManualPxCarry_ = 0.0;
		offsetAutoAccum_ = 0.0;
		offsetAutoLastMs_ = GetTickCount64();
		// 手动偏移允许把视口一直推到屏幕最下沿（含任务栏），不被目标窗口底边卡住
		offsetMinTop_ = 0;
		offsetMaxTop_ = std::max(0, (int)win->h - imgH);
		// 每次打开偏移都从当前原视口开始（不记住上次偏移位置）；关闭时同样回到原视口
		previewHot = false;
		previewPanning = false;
		selViewportPanning = false;
		stopPreviewDragPanTimer();
		if (isCapturing && !isPaused && !isFinish) {
			// 原来的「滚内容」连同抓帧线程先挂起，改由偏移模式自己抓新视口的帧
			if (!previewHold) enterPreviewHold();
			offsetHold_ = true;
		}
		else if (previewHold) {
			offsetHold_ = true;
		}
		installMouseHook(); // 暂停/结束时也要能收到物理滚轮（用于滚动视口）
		// 偏移模式不显示绿色选框：直接挖掉视口区域，沿用正常滚动时的无框外观
		ensureExcludeFromCapture(true);
		win->hollowWin();
		offsetWindowHollow_ = true;
		layoutTool(); // 视口可能停在偏移后的位置：工具栏跟着避让，不压在视口上
		win->ensureNoMousePierce();
		raiseTool();
		win->setTimer(pumpTickMs, pumpMsgId);
		if (isCapturing && !isPaused && !isFinish && !manualMode) {
			// 进入偏移前本来就在自动滚动：换成自动滚动视口，接着走
			offsetAutoLastMs_ = GetTickCount64();
			win->setTimer(autoTickMs, autoStepMsgId);
		}
		syncToolBtn();
		win->refresh();
		return;
	}

	offsetMode_ = false;
	stopAutoScroll();
	if (offsetMoved_) {
		// 偏移改过视口：求“原视口”在当前画布坐标里的位置。
		// 不能直接用偏移前的 pos：向上补帧（growUp）会把画布原点往下挤，pos 会变。
		// 视口在屏幕上差多少行，它在画布里的位置就差多少行。
		const float curTop = win->cutMask ? win->cutMask->maskRect.top : offsetOriginalRect_.top;
		const int origPos = viewportTop + (int)std::lround(offsetOriginalRect_.top - curTop);
		offsetRebasePending_ = true;
		offsetRebasePos_ = origPos;
		viewportTop = origPos;
	}
	offsetMoved_ = false;
	const bool wasOffsetHold = offsetHold_;
	offsetHold_ = false;
	// 恢复原选区位置：偏移只是临时改变视口；已补进长图的内容保留
	if (win->cutMask) {
		win->cutMask->maskRect = offsetOriginalRect_;
		win->cutMask->refreshLabel();
	}
	capStartPos = offsetOriginalCap_;
	layoutTool(); // 视口回原位，工具栏也回到原来的避让位置
	if (offsetWindowHollow_) {
		if (offsetRebasePending_) {
			// 现在就按原视口抓一帧重设拼接基准，别等下一次滚内容；
			// 这样取消后马上再点偏移、或直接滚动内容，都不会重复拼接或错位。
			win->hollowWin(); // 洞也回到原视口位置，抓到的画面才干净
			DwmFlush();
			ScreenCapture::dropCachedFrames();
			std::vector<BYTE> frame = captureFrame();
			const size_t need = (size_t)imgW * (size_t)imgH * 4;
			if (frame.size() >= need) {
				frame.resize(need);
				std::lock_guard<std::mutex> lock(canvasMutex);
				if (stitcher.ready()) {
					stitcher.rebase(frame.data(), imgW * 4, offsetRebasePos_);
					viewportTop = stitcher.viewportTop();
					offsetRebasePending_ = false;
				}
			}
		}
		offsetWindowHollow_ = false;
		win->restoreWin();
	}
	previewHot = false;
	previewPanning = false;
	stopPreviewDragPanTimer();
	inspectRatio = viewportRatio();
	previewFollowTop = inspectRatio <= 0.001f;
	previewFollowBottom = inspectRatio >= 0.999f;
	syncPreviewPanToRatio(inspectRatio);
	previewDirty = true;
	bool resumed = false;
	if (previewHold && wasOffsetHold) {
		if (resumeCapture) {
			exitPreviewHold(); // 回到当前采集视口并重启原来的滚内容 / 抓帧
			resumed = isCapturing && !isPaused && !isFinish;
		}
		else {
			previewHold = false;
		}
	}
	if (!resumed) {
		win->killTimer(pumpMsgId);
		if (!previewHold) {
			ensureExcludeFromCapture(isCapturing && !isFinish);
			if (!isCapturing) removeMouseHook();
		}
		if (isFinish) makeStopText();
		makeImgPreview();
		lastPreviewMs = GetTickCount64();
	}
	else {
		// 已经恢复正常的滚内容采集：上一次“底/顶偏移停在哪”不再适用于后面的内容位置
		offsetHasSaved_ = false;
		offsetSavedTop_ = 0;
	}
	syncToolBtn();
	win->refresh();
}

// 自动滚到底结束后，用户还能在选区里滚轮把页面内容往回滚（例如回到顶部补截顶部）。
// 不重置已经拼好的长图，只恢复到“手动滚内容”的采集状态；必要时把匹配基准对齐回原视口。
bool CapLong::resumeManualAfterFinish(float wheelSpace)
{
	if (!isFinish || offsetMode_ || !win->cutMask || !win->cutMask->hasRect()
		|| resultH <= 0 || imgW <= 0 || imgH <= 0)
		return false;
	isFinish = false;
	isCapturing = true;
	isPaused = false;
	manualMode = true;
	layoutTextEnd.Reset();
	stoppedAtEnd = false;
	bottomHoldMs = 0;
	tooFastUntilMs = 0;
	previewHot = false;
	previewPanning = false;
	previewFollowBottom = false;
	previewFollowTop = false;
	offsetHasSaved_ = false;
	offsetSavedTop_ = 0;
	manualUnits = 0;
	manualScaleMs = GetTickCount64();
	ensureExcludeFromCapture(true);
	win->hollowWin();
	installMouseHook();
	DwmFlush();
	ScreenCapture::dropCachedFrames();
	if (offsetRebasePending_) {
		// 上一次偏移把视口挪走了：把拼接器的“上一帧”换成当前原视口的画面，
		// 视口位置用偏移前的基准。画布里的内容（含补进的底部）保持不动。
		std::vector<BYTE> frame = captureFrame();
		const size_t need = (size_t)imgW * (size_t)imgH * 4;
		if (frame.size() >= need) {
			frame.resize(need);
			std::lock_guard<std::mutex> lock(canvasMutex);
			if (stitcher.ready()) {
				stitcher.rebase(frame.data(), imgW * 4, offsetRebasePos_);
				viewportTop = stitcher.viewportTop();
			}
		}
		offsetRebasePending_ = false;
	}
	win->setTimer(pumpTickMs, pumpMsgId);
	startGrabThread();
	startStitchThread();
	// 这一下滚轮被本窗口收到了（页面没收到）：按原方向和幅度补发，开始往回滚内容
	int delta = (int)std::lround(wheelSpace * WHEEL_DELTA / (60.f * std::max(1.f, win->dpi)));
	if (delta == 0) delta = wheelSpace >= 0.f ? WHEEL_DELTA : -WHEEL_DELTA;
	sendWheelDelta(delta);
	syncToolBtn();
	win->refresh();
	return true;
}

// 偏移模式下的鼠标滚轮用于移动视口，不滚动页面内容。返回 true 表示该滚轮事件已被消费。
bool CapLong::handleOffsetWheel(POINT screenPt, int wheelDelta)
{
	if (!offsetMode_ || wheelDelta == 0 || !win->cutMask || !win->cutMask->hasRect()) return false;
	// 滚轮在偏移模式下全局生效（鼠标不在选框内也照样滚视口），但鼠标停在右侧预览框上时
	// 要保留原来的“悬停预览结果”交互：滚轮交给预览去翻长图。
	{
		POINT client = screenPt;
		ScreenToClient(win->hwnd, &client);
		updatePreviewLayout();
		if (previewViewH > 0.f && hitPreview(client)) return false;
	}
	if (isCapturing) {
		// 自动视口滚动中用户滚轮接管 = 切到手动视口滚动；暂停态滚轮则恢复为手动
		stopAutoScroll();
		manualMode = true;
		isPaused = false;
		if (!previewHold) {
			previewHold = true;
			offsetHold_ = true;
		}
		offsetAutoLastMs_ = 0;
		syncToolBtn();
	}
	offsetManualPxCarry_ += -(double)wheelDelta * 0.8;
	const int dy = (int)std::trunc(offsetManualPxCarry_);
	if (dy == 0) return true;
	offsetManualPxCarry_ -= dy;
	offsetMoveViewportBy(dy);
	lastPreviewMs = 0; // 手动偏移每滚一格都立刻重建长图缩略预览，不等节流节拍
	pumpTick();
	return true;
}

// 相对当前位置上下移动采集视口（正=下移、负=上移），每移动一段就抓一帧送入拼接。
// 返回实际移动的像素；0 表示已到窗口边界。
int CapLong::offsetMoveViewportBy(int dy)
{
	if (!offsetMode_ || !win->cutMask || !win->cutMask->hasRect() || dy == 0) return 0;
	const int maxStep = std::max(8, imgH / 4); // 一次别跳太远，保证和上一帧有足够重叠
	int remaining = dy;
	int total = 0;
	while (remaining != 0) {
		const int step = std::clamp(remaining, -maxStep, maxStep);
		auto& r = win->cutMask->maskRect;
		const float h = (float)imgH; // 用实际抓帧高度，保证能正好抵到屏幕最下沿
		const float oldTop = r.top;
		const float loTop = (float)offsetMinTop_;
		const float hiTop = (float)std::max(offsetMinTop_, offsetMaxTop_);
		const float newTop = std::clamp(std::floor(oldTop + (float)step + 0.5f), loTop, hiTop);
		const int moved = (int)std::lround(newTop - oldTop);
		if (moved == 0) break;
		r.top = newTop;
		r.bottom = newTop + h;
		offsetMoved_ = true;
		offsetSavedTop_ = (int)std::lround(newTop);
		offsetHasSaved_ = true; // 记下最后偏移位置，下次打开偏移接着显示这里
		// 只上下移动：x / 宽 / 高都不变；抓帧起点跟着选框走
		capStartPos.x = offsetOriginalCap_.x;
		capStartPos.y = offsetOriginalCap_.y + (LONG)std::lround(newTop - offsetOriginalRect_.top);
		layoutTool(); // 选框上下移动时工具栏自适应避让（放下方/上方，不压住视口）
		// 挖洞让选框内部露出真实页面；偏移期间仍能收到滚轮（物理滚轮走低级钩子）
		if (!offsetWindowHollow_) {
			ensureExcludeFromCapture(true);
			offsetWindowHollow_ = true;
		}
		win->hollowWin();
		DwmFlush();
		ScreenCapture::dropCachedFrames();
		captureOffsetFrame(moved);
		total += moved;
		remaining -= moved;
		if (hitMaxHeight) break;
	}
	if (total != 0) win->refresh();
	return total;
}

// 自动滚动视口：与自动滚内容同速（每秒约一个视口），按实际经过的时间累积位移。
void CapLong::offsetAutoTick()
{
	if (!offsetMode_ || !isCapturing || isPaused || isFinish || manualMode) return;
	const ULONGLONG now = GetTickCount64();
	if (previewHot || previewPanning || selViewportPanning) {
		// 悬停/拖动右侧预览看结果时，偏移自动滚动临时停住，离开后接着走
		offsetAutoLastMs_ = now;
		return;
	}
	if (offsetAutoLastMs_ == 0) offsetAutoLastMs_ = now;
	const ULONGLONG elapsed = now - offsetAutoLastMs_;
	if (elapsed < 16) return;
	offsetAutoLastMs_ = now;
	const double dt = std::clamp((double)elapsed / 1000.0, 0.001, 0.12);
	const double targetPx = std::max(60.0, (double)imgH * autoTargetViewportPerSec);
	offsetAutoAccum_ += targetPx * dt;
	int dy = (int)std::floor(offsetAutoAccum_);
	if (dy <= 0) return;
	const int maxStep = std::max(8, imgH / 4);
	if (dy > maxStep) dy = maxStep;
	offsetAutoAccum_ -= dy;
	const int moved = offsetMoveViewportBy(dy);
	if (moved < dy || hitMaxHeight) {
		offsetAutoAccum_ = 0.0;
		finishOffsetAutoAtLimit(); // 滚到边界就停在这个偏移位置，等用户取消偏移再回原位
	}
}

// 偏移自动滚到边界：只停住，不退出偏移、不恢复原选区（取消偏移才恢复）。
void CapLong::finishOffsetAutoAtLimit()
{
	stopAutoScroll();
	releaseUiaScroll();
	isFinish = true;
	isCapturing = false;
	isPaused = false;
	if (!hitMaxHeight) stoppedAtEnd = true;
	syncToolBtn();
	win->refresh();
}

// 在偏移模式下启动/恢复自动滚动视口（也可从已结束或暂停状态开始）。
void CapLong::startOffsetAutoDrive()
{
	if (!offsetMode_) return;
	if (!isCapturing) {
		if (!isFinish) return;
		isFinish = false;
		isCapturing = true;
		previewHold = true;
		offsetHold_ = true;
	}
	isPaused = false;
	manualMode = false;
	if (!previewHold) {
		previewHold = true;
		offsetHold_ = true;
	}
	offsetAutoAccum_ = 0.0;
	offsetAutoLastMs_ = GetTickCount64();
	win->setTimer(autoTickMs, autoStepMsgId);
	syncToolBtn();
	win->refresh();
}

// 偏移中把新视口位置的一帧交给拼接器：视口下移 = 页面内容在框内上移，
// 拼接器会接到底部；视口上移则会把顶部缺的行补到画布前面。
void CapLong::captureOffsetFrame(int shiftRows)
{
	if (imgW <= 0 || imgH <= 0 || resultH <= 0) return;
	const size_t need = (size_t)imgW * (size_t)imgH * 4;
	std::vector<BYTE> frame = captureFrame();
	if (frame.size() < need) return;
	if (frame.size() > need) frame.resize(need);
	std::lock_guard<std::mutex> lock(canvasMutex);
	if (!stitcher.ready()) return;
	const int beforeH = stitcher.height();
	// 偏移时视口移动量已知，直接按确定位移把新露出的行拼进去，不再靠图像匹配重猜落点
	const LongStitch::Stitched r = stitcher.pushViewportShift(frame.data(), imgW * 4, shiftRows);
	viewportTop = stitcher.viewportTop();
	if (r.grew) {
		resultH = stitcher.height();
		++canvasStamp;
		previewDirty = true;
		RunLog::info(wfmt(L"long: offset frame %s grew %d -> %d rows, viewportTop=%d shift=%d",
			r.fromTop ? L"top" : L"bottom", beforeH, resultH, viewportTop, r.shift));
	}
	else if (r.accepted) {
		previewDirty = true; // 即使没增长（在已有长图里上下浏览），侧栏预览也要跟着视口走
	}
	if (r.tooLong) hitMaxHeight = true;
}

void CapLong::enterPreviewHold()
{
	if (previewHold || !isCapturing || isPaused || isFinish) return;
	// 先置位再 flushTail：它收尾后不会再把抓帧线程拉起来，暂停期间不再产生新帧
	previewHold = true;
	stopAutoScroll();
	win->killTimer(pumpMsgId);
	flushTail();
	stopGrabThread();
	stopStitchThread();
	// 抓帧已停，遮罩不会再进入画面：取消挖洞，选区里才画得下大图预览
	win->restoreWin();
	win->ensureNoMousePierce();
	// 与主动暂停同一口径：停在当前采集视口对应的位置
	inspectRatio = viewportRatio();
	previewFollowTop = inspectRatio <= 0.001f;
	previewFollowBottom = inspectRatio >= 0.999f;
	syncPreviewPanToRatio(inspectRatio);
	ensureSelPreviewBmp();
	makeImgPreview();
	win->refresh();
}

void CapLong::exitPreviewHold()
{
	if (!previewHold) return;
	if (offsetMode_) return; // 偏移模式仍持有这次临时挂起
	previewHold = false;
	previewHot = false;
	previewPanning = false;
	selViewportPanning = false;
	stopPreviewDragPanTimer();
	if (!isCapturing || isPaused || isFinish) {
		win->refresh();
		return;
	}
	// 浏览结束：回到当前采集视口对应的位置，别停在偏移/悬停时看到的那一段
	inspectRatio = viewportRatio();
	previewFollowTop = inspectRatio <= 0.001f;
	previewFollowBottom = inspectRatio >= 0.999f;
	syncPreviewPanToRatio(inspectRatio);
	previewDirty = true;
	// 恢复采集：先挖洞再抓帧；丢掉“恢复窗口期间”的缓存帧，
	// 否则第一帧可能还是带大图预览的画面，接续会错位。
	win->hollowWin();
	ensureExcludeFromCapture(true);
	raiseTool();
	DwmFlush();
	ScreenCapture::dropCachedFrames();
	startGrabThread();
	startStitchThread();
	win->setTimer(pumpTickMs, pumpMsgId);
	if (!manualMode) {
		if (!uia) initUiaScroll();
		startAutoScroll();
	}
	syncToolBtn();
	win->refresh();
}

void CapLong::syncToolBtn()
{
	if (!tool) return;
	tool->setOffsetMode(offsetMode_);
	tool->syncCaptureState(isCapturing, isPaused, isFinish, !manualMode);
}

bool CapLong::makeImgPreview()
{
	if (!tool || imgW <= 0) return false;
	std::unique_lock<std::mutex> lock(canvasMutex, std::try_to_lock);
	if (!lock.owns_lock() || !stitcher.ready()) return false;
	// 抢到画布之后再丢旧位图：抢不到时保持旧预览，界面上不会闪一下空白
	imgPreview.Reset();
	const int canvasH = stitcher.height();
	const BYTE* src = stitcher.data();
	if (!src || canvasH <= 0) return false;
	resultH = canvasH;

	// 预览底图=原图；标注与选区共用 paintShapes，每帧叠上（即时）
	const float previewTargetW = (42.f * 5.f + ToolbarTheme::shadowPad * 2.f) * tool->dpi;
	float previewScaleW = previewTargetW / (float)imgW;
	// 又窄又长的选区：宽度缩小后高度仍可能超过纹理上限，按高度再缩一次
	previewScaleW = std::min(previewScaleW, (float)maxPreviewTexDim / (float)canvasH);
	if (!(previewScaleW > 0.f)) return false;
	const int previewW = std::max(1, (int)std::lround((float)imgW * previewScaleW));
	const int previewH = std::max(1, (int)std::lround((float)canvasH * previewScaleW));

	// 预计算行列映射：内层只做整数索引 + 4 字节拷贝。
	std::vector<int> colMap((size_t)previewW);
	std::vector<int> rowMap((size_t)previewH);
	for (int x = 0; x < previewW; ++x)
		colMap[(size_t)x] = std::min(imgW - 1, (int)((float)x / previewScaleW));
	for (int y = 0; y < previewH; ++y)
		rowMap[(size_t)y] = std::min(canvasH - 1, (int)((float)y / previewScaleW));

	std::vector<BYTE> scaledData((size_t)previewW * 4 * previewH);
	const size_t srcStride = (size_t)imgW * 4;
	for (int y = 0; y < previewH; ++y) {
		const BYTE* srcRow = src + (size_t)rowMap[(size_t)y] * srcStride;
		BYTE* dst = scaledData.data() + (size_t)y * previewW * 4;
		for (int x = 0; x < previewW; ++x) {
			const BYTE* p = srcRow + (size_t)colMap[(size_t)x] * 4;
			dst[(size_t)x * 4] = p[0];
			dst[(size_t)x * 4 + 1] = p[1];
			dst[(size_t)x * 4 + 2] = p[2];
			dst[(size_t)x * 4 + 3] = p[3];
		}
	}
	D2D1_BITMAP_PROPERTIES1 props = {
		.pixelFormat{D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)},
		.dpiX{96.0f}, .dpiY{96.0f}, .bitmapOptions{D2D1_BITMAP_OPTIONS_NONE}
	};
	Ling::D2D::get()->deviceContext->CreateBitmap(
		D2D1::SizeU(previewW, previewH), scaledData.data(), previewW * 4, props, imgPreview.GetAddressOf());
	lock.unlock();
	updatePreviewLayout();

	// 悬停/拖右侧预览时选区要显示对应长图；扫动惯性还在继续拼接时最多 4fps 刷新大图，
	// 避免大位图重建拖慢抓帧；暂停/结束/编辑时立即重建。
	const bool inspecting = previewHot || previewPanning || selViewportPanning;
	if (isPaused || isFinish || isEditMode()) {
		ensureSelPreviewBmp();
	}
	else if (inspecting) {
		const ULONGLONG now = GetTickCount64();
		if (now - lastFullPreviewMs >= 250) {
			ensureSelPreviewBmp();
			lastFullPreviewMs = now;
		}
	}
	return imgPreview != nullptr;
}

void CapLong::makeTool()
{
	if (tool) return;
	win->clearMainToolUserPlaced();
	tool = std::make_unique<ToolLong>(win);
	layoutTool();
	tool->createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP);
	SetWindowLongPtr(tool->hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(win->hwnd));
	layoutTool();
	SetWindowPos(tool->hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
	App::excludeFromCapture(tool->hwnd);
	syncToolBtn();
}

void CapLong::raiseTool()
{
	if (!tool || !tool->hwnd) return;
	SetWindowPos(tool->hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void CapLong::setToolVisible(bool visible)
{
	// 和工具栏同进退：拖边 / 拖移选区期间工具条隐藏，右上角的文字提示也一起隐藏
	if (toolChromeHidden != !visible) {
		toolChromeHidden = !visible;
		win->refresh();
	}
	if (!tool || !tool->hwnd) return;
	if (visible) {
		layoutTool();
		tool->show();
		raiseTool();
	}
	else {
		tool->hide();
	}
}

void CapLong::layoutTool()
{
	// 与截图栏复用同一套定位算法（含落点所在显示器的 DPI 校正、尺寸变化后重新贴边），
	// 唯一差别是固定右对齐、不跟随「工具栏对齐」设置。
	if (tool) win->layoutTool(tool.get(), 1);
}

bool CapLong::isEditMode() const
{
	return tool && tool->isEditMode();
}

bool CapLong::isPreviewPanning() const
{
	return previewPanning;
}

void CapLong::setEditMode(bool on)
{
	if (!tool) return;
	if (on) {
		// 编辑工具栏没有偏移按钮：进编辑前先退出偏移并恢复原选区位置
		if (offsetMode_) setOffsetMode(false, false);
		if (isCapturing && !isPaused && !isFinish) setPaused(true);
		win->restoreWin();
		win->ensureNoMousePierce();
		raiseTool();
		if (resultH > 0) {
			ensureSelPreviewBmp();
			makeImgPreview();
		}
	}
	else {
		tool->cancelAnnotSelect();
	}
	tool->setEditMode(on);
	raiseTool();
	win->refresh();
}

void CapLong::cancelAnnotSelect()
{
	if (tool) tool->cancelAnnotSelect();
}

void CapLong::notifyHistoryChanged()
{
	if (tool) tool->updateUndoEnabled();
}

HWND CapLong::toolHwnd() const
{
	return tool ? tool->hwnd : nullptr;
}

bool CapLong::queryBarAnchor(float& x, float& y, float& w, float& h, float& btnCenterX, float& dpi) const
{
	if (!tool) return false;
	x = (float)tool->x;
	y = (float)tool->y;
	w = tool->w;
	h = tool->h;
	btnCenterX = tool->getBtnCenterX();
	dpi = tool->dpi;
	return true;
}

void CapLong::stopCap()
{
	if (isFinish) return;
	win->killTimer(autoStepMsgId);
	win->killTimer(pumpMsgId);
	win->killTimer(previewDragPanMsgId);
	removeMouseHook();
	// 收尾前补抓一帧停稳画面刷一下底部条带：快滚到一半就结束时，最后一段常带运动模糊
	flushTail();
	stopGrabThread();
	stopStitchThread();
	releaseUiaScroll();
	// 偏移自动滚到边界时，先趁窗口仍挖着当前视口的洞把尾部补清楚，再恢复原选框位置
	if (offsetMode_) setOffsetMode(false, false);
	isFinish = true;
	isCapturing = false;
	isPaused = false;
	makeStopText();
	ensureExcludeFromCapture(false);
	win->restoreWin();
	win->ensureNoMousePierce();
	raiseTool();
	previewFollowBottom = false;
	previewFollowTop = false;
	previewHot = false;
	previewPanning = false;
	previewHold = false;
	if (GetCapture() == win->hwnd) ReleaseCapture();
	previewPanY = 0.f;
	inspectRatio = 0.f; // 结束后从顶部浏览；遮罩仍钉在底部当前截图
	makeImgPreview();
	syncToolBtn();
	win->refresh();
}

void CapLong::makeStopText()
{
	const float d = selDpi();
	if (hitMaxHeight) {
		layoutTextEnd = Ling::D2D::get()->makeTextLayout(Lang::get(L"long.tooLong"), 13 * d);
	}
	else if (stoppedAtEnd) {
		layoutTextEnd = Ling::D2D::get()->makeTextLayout(Lang::get(L"long.reachedBottom"), 13 * d);
	}
	else {
		layoutTextEnd = Ling::D2D::get()->makeTextLayout(Lang::get(L"long.stitchStopped"), 13 * d);
	}
	if (!layoutTextEnd) return;
	DWRITE_TEXT_METRICS tm = {};
	layoutTextEnd->GetMetrics(&tm);
	auto& maskRect = win->cutMask->maskRect;
	auto halfX = maskRect.left + (maskRect.right - maskRect.left) / 2;
	auto halfW = tm.width / 2;
	float padding{ 8 * d };
	stopTextRect.left = halfX - halfW - padding;
	// 选区很矮时不要把提示框顶到选区外（倒置的 D2D 矩形会画不出来）
	const float bottom = maskRect.bottom - padding;
	const float top = std::max(maskRect.top, bottom - 30 * d);
	stopTextRect.top = top;
	stopTextRect.right = halfX + halfW + padding;
	stopTextRect.bottom = std::max(top + 1.f, bottom);
	layoutTextEnd->SetMaxWidth(stopTextRect.right - stopTextRect.left);
	layoutTextEnd->SetMaxHeight(stopTextRect.bottom - stopTextRect.top);
	stopTextPos = { halfX - halfW, stopTextRect.top + (stopTextRect.bottom - stopTextRect.top - tm.height) / 2 };
}

namespace {
	// 大图保存属于 CPU 密集型操作（PNG 编码和文件写入，数千万像素约需 1~3 秒），
	// 放到后台线程执行，完成后再回到 UI 线程收尾。
	// 剪贴板文件写入和历史记录必须在 UI 线程执行：Setting 和剪贴板均非线程安全。
	// 通过 shared_ptr 传递像素数据，历史记录还需使用其生成网格缩略图。
	void savePixelsInBackground(std::wstring path, int w, int h,
		std::shared_ptr<std::vector<BYTE>> pixels,
		std::function<void(const std::wstring&)> done)
	{
		if (path.empty() || !pixels) return;
		std::thread([path = std::move(path), w, h, pixels = std::move(pixels), done = std::move(done)]() mutable {
			const ULONGLONG workerStart = GetTickCount64();
			// WIC 编码要 COM：工作线程单独初始化 MTA，别影响 UI 线程的 STA
			const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
			bool ok = false;
			// detach 线程里没有捕获点：编码/分配抛异常会直接 std::terminate 整个进程
			try {
				ok = Util::saveToFile(path, w, h, pixels->data());
			}
			catch (...) {
				ok = false;
			}
			const ULONGLONG savedAt = GetTickCount64();
			RunLog::info(wfmt(L"long: background save %s %dx%d encodeWrite=%llums",
				ok ? L"ok" : L"failed", w, h,
				(unsigned long long)(savedAt - workerStart)));
			if (SUCCEEDED(hr)) CoUninitialize();
			auto finish = [done = std::move(done), path, ok]() mutable {
				if (done) done(ok ? path : std::wstring{});
			};
			if (auto* app = Ling::App::get()) app->dq.TryEnqueue(finish);
			else finish();
		}).detach();
	}
}

bool CapLong::copyToClipboard()
{
	const ULONGLONG actionStart = GetTickCount64();
	std::vector<BYTE> pixels;
	int outH = resultH;   // 可能被编辑态裁剪改小：落盘 / 剪贴板 / 历史都必须用导出后的真实高度
	int outW = imgW;
	if (!exportPixels(pixels, &outH, &outW)) return false;
	// 与区域截图收工一致：按「截图完成执行」四档决定存不存文件、剪贴板放位图还是文件
	auto* st = Setting::get();
	if (!st) return false;
	const int action = st->getCaptureFinishAction();
	if (win && win->isSimulatedSession()) {
		// 功能演示：截图（含长截图）只模拟完成动作，不写剪贴板、文件与历史。
		TrayIcon::flashSuccess();
		return true;
	}
	RunLog::info(wfmt(L"long: copy action=%d size=%dx%d prepare=%llums",
		action, outW, outH, (unsigned long long)(GetTickCount64() - actionStart)));
	// 各档位统一先将位图放入剪贴板，确保点击「完成」后立即可以 Ctrl+V 粘贴。
	// 「保存并复制/剪切文件」档位随后再将文件补入同一份剪贴板（见下方回调）。
	Util::saveToClipboard(outW, outH, pixels.data());
	// 仅复制图片：像素直接写入剪贴板，无需保存文件或记录历史，耗时较低。
	if (action == 3) {
		TrayIcon::flashSuccess();
		return true;
	}
	// 其余三档均需保存到文件：先在 UI 线程计算路径（需读取设置），编码和文件写入放到后台线程。
	// 窗口可立即关闭，用户无需等待「完成」按钮数秒。
	const std::wstring focus = win ? win->focusAppName() : L"";
	const std::wstring path = Util::buildSavePath(st->getManualSaveFormat(),
		Setting::defaultManualSaveFormat(), Util::extensionFromSaveFormat(st->getSaveFormat()), focus);
	if (path.empty()) return true;   // 位图已经在剪贴板上
	auto buf = std::make_shared<std::vector<BYTE>>(std::move(pixels));
	const int w = outW;
	savePixelsInBackground(path, w, outH, buf, [buf, w, outH, action, actionStart](const std::wstring& saved) {
		// 落盘失败：位图在点完成时已经先放进剪贴板了，这里不用再覆盖
		if (saved.empty()) {
			RunLog::warn(L"long: background save failed");
			return;
		}
		RunLog::info(wfmt(L"long: saved %s", std::filesystem::path(saved).filename().wstring().c_str()));
		// 已回到 UI 线程
		const ULONGLONG readyStart = GetTickCount64();
		if (auto* s = Setting::get()) s->addHistoryFile(saved, w, outH, L"long", buf.get());
		if (action == 1 || action == 2) {
			// 「保存并复制/剪切文件」：先把文件放进剪贴板（内部会 EmptyClipboard），
			// 再把同一张图追加进去 —— 文件语义（含 MOVE）保留，聊天窗口也能直接粘图。
			if (action == 1) Util::addFileToClipboard(saved);
			else Util::addFileToClipboardCut(saved);
			Util::saveToClipboard(w, outH, buf->data(), true);
		}
		const ULONGLONG readyAt = GetTickCount64();
		RunLog::info(wfmt(L"long: file ready action=%d size=%dx%d finalize=%llums sinceAction=%llums",
			action, w, outH, (unsigned long long)(readyAt - readyStart),
			(unsigned long long)(readyAt - actionStart)));
		TrayIcon::flashSuccess();
	});
	return true;
}

bool CapLong::saveToFile()
{
	const ULONGLONG probeStart = GetTickCount64();
	std::vector<BYTE> pixels;
	int outH = resultH;
	int outW = imgW;
	if (!exportPixels(pixels, &outH, &outW)) return false;
	auto* st = Setting::get();
	if (!st) return false;
	// 与截图/贴图的手动保存一致：默认名取「手动保存文件名格式」的末段，起始目录 = 桌面
	std::wstring defName = Util::previewFileName(
		st->getManualSaveFormat(), Setting::defaultManualSaveFormat(), L"");
	if (auto slash = defName.find_last_of(L'/'); slash != std::wstring::npos) defName = defName.substr(slash + 1);
	auto path = Util::getImageSaveFilePath(win->hwnd,
		Util::extensionFromSaveFormat(st->getSaveFormat()), defName, Util::desktopDir().wstring());
	if (path.empty()) return false;
	if (win && win->isSimulatedSession()) {
		// 保存对话框照常弹出并取到路径，但演示中不落盘、不记历史。
		return true;
	}
	if (!Util::saveToFile(path, outW, outH, pixels.data())) return false;
	const ULONGLONG savedAt = GetTickCount64();
	st->addHistoryFile(path, outW, outH, L"long", &pixels);
	RunLog::info(wfmt(L"long: manual save size=%dx%d save=%llu history=%llums total=%llums",
		outW, outH, (unsigned long long)(savedAt - probeStart),
		(unsigned long long)(GetTickCount64() - savedAt),
		(unsigned long long)(GetTickCount64() - probeStart)));
	return true;
}

bool CapLong::pin()
{
	std::vector<BYTE> pixels;
	int outH = resultH;
	int outW = imgW;
	if (!exportPixels(pixels, &outH, &outW)) return false;
	if (!win->cutMask) return false;
	// 与普通截图「贴图」一致：落在选区所在的那块屏，而不是固定主屏
	const auto& r = win->cutMask->maskRect;
	const RECT selScr{
		win->x + (LONG)r.left, win->y + (LONG)r.top,
		win->x + (LONG)r.right, win->y + (LONG)r.bottom
	};
	MONITORINFO mi{ sizeof(MONITORINFO) };
	if (!GetMonitorInfo(MonitorFromRect(&selScr, MONITOR_DEFAULTTONEAREST), &mi))
		GetMonitorInfo(MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi);
	auto& workArea = mi.rcWork;
	const int screenW = workArea.right - workArea.left;
	const int screenH = workArea.bottom - workArea.top;
	const int posX = outW >= screenW ? workArea.left : workArea.left + (screenW - outW) / 2;
	const int posY = outH >= screenH ? workArea.top : workArea.top + (screenH - outH) / 2;
	return WinPin::initFromData(posX, posY, outW, outH, pixels) != nullptr;
}
