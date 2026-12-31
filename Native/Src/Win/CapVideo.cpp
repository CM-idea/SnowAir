#include "pch.h"
#include <include/Ling.h>
#include "CapVideo.h"
#include "KeySimManager.h"
#include "WinCap.h"
#include "MagLens.h"
#include "LensSceneTap.h"
#include "CutMask.h"
#include "CaptureTargets.h"
#include "../Tool/ToolVideo.h"
#include "../App.h"
#include "../Setting.h"
#include "../Lang.h"
#include "../Util.h"
#include "../RunLog.h"
// VideoMp4.hpp / VideoGif.hpp 里用的是裸 ComPtr，本项目的 pch 没有这条 using，
// 在包含它们之前补上，头文件本身保持原样。
using namespace Microsoft::WRL;
#include "VideoMp4.hpp"
#include "VideoGif.hpp"
#include <algorithm>
#include <atomic>
#include <thread>
#include <vector>
#include <mftransform.h>   // MFTEnumEx：探测本机有没有 H.265 / 硬件编码器

namespace {
    // 全局录制闸：跨 WinCap 会话也只有一个采集/编码在工作。
    // 快速关闭旧画布再开新画布时，旧录制的采集线程可能还在收尾；若放行新录制，
    // 会同时存在多个全屏抓屏与编码线程，最终把整个界面拖死。
    std::atomic<bool> g_recordSessionActive{ false };

    // 录制临时文件名直接用「视频文件名格式」的末段。
    // 录完点 ✓ 是把**这个临时文件**放进剪贴板，聊天软件会原样带上文件名 ——
    // 以前固定叫 temp.mp4 / temp.gif，粘贴出去就是 "temp"；现在和设置里看到的名字一致。
    std::wstring recordTempPath(const std::wstring& ext)
    {
        auto* st = Setting::get();
        std::wstring name = Util::previewFileName(
            st->getVideoRecordFormat(), Setting::defaultVideoRecordFormat(), L"");
        if (auto slash = name.find_last_of(L'/'); slash != std::wstring::npos)
            name = name.substr(slash + 1);
        // 格式模板是用户可编辑的：把文件名里不允许的字符换成下划线
        for (auto& c : name) {
            if (c == L'\\' || c == L':' || c == L'*' || c == L'?' || c == L'"'
                || c == L'<' || c == L'>' || c == L'|' || c < 0x20) c = L'_';
        }
        while (!name.empty() && (name.back() == L' ' || name.back() == L'.')) name.pop_back();
        if (name.empty()) name = L"SnowAir";
        // 录制中的半成品放系统临时目录：它不该出现在用户的配置/数据目录里，
        // 只有按 ✓ 存文件或复制时才复制到「录屏文件路径」
        std::filesystem::path dir;
        wchar_t tmp[MAX_PATH]{};
        if (GetTempPathW(MAX_PATH, tmp) > 0) dir = tmp;
        else dir = st->getDataPath();
        return (dir / (name + L"." + ext)).wstring();
    }

    // MP4 录制失败以前是静默 return，用户那边就是"录完什么都没有"，连缓存文件都不生成。
    // 失败原因基本都在对方机器上（混合显卡笔记本把进程放在独显上跑，桌面复制就不成立），
    // 实测让用户在系统图形设置里给本程序选"节能"（把进程放回核显）能解决，
    // 所以不去区分错误码了，统一给这一句最有用的话。
    // 录制界面的窗口是 WS_EX_TOPMOST 的，弹框得跟上，不然会被压在后面看不见
    void showRecordError(const std::wstring& text, const std::wstring& title)
    {
        MessageBoxW(nullptr, text.data(), title.data(), MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
    }

}

CapVideo::CapVideo(WinCap* win) : win(win)
{
	// 开录前不穿透：还要能拖/缩放选区；真正 startMp4/Gif 时再让出鼠标
}

CapVideo::~CapVideo()
{
	// 兜底：若还有采集线程未被 stopAsync 接管，先发停止请求并交给后台收尾，
	// 不能让线程留在原地继续抓屏，也不能把录制闸永久占住。
	if (mp4Param || gifParam || captureThread)
		stopAsync([](const RecordFinishResult& r) {
			if (!r.path.empty()) DeleteFileW(r.path.c_str());
		}, false, true);
	if (simulated_) {
		simulated_ = false;
		g_recordSessionActive.store(false, std::memory_order_release);
	}
}

void CapVideo::makeTool()
{
    tool = std::make_unique<ToolVideo>(win);
    layoutTool();
    tool->createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP);
    // 挂到宿主下并抬到最前，避免被全屏遮罩盖住（开录前不穿透）
    SetWindowLongPtr(tool->hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(win->hwnd));
    layoutTool();
    SetWindowPos(tool->hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    // 「录制时隐藏工具栏」= 把工具栏排除在录制画面之外（录制画面里看不到它），不是把工具栏藏起来
    if (Setting::get()->getHideToolbarInRecord()) App::excludeFromCapture(tool->hwnd);
}

void CapVideo::layoutTool()
{
    if (tool) win->layoutTool(tool.get());
}

void CapVideo::setToolVisible(bool visible)
{
	if (!tool || !tool->hwnd) return;
	if (visible) {
		layoutTool();
		tool->show();
	}
	else {
		tool->hide();
	}
}

void CapVideo::dispose()
{
    discard();
    if (tool) tool->close();
}

namespace {
// 一次录制的后台收尾：持有采集线程与参数的 shared_ptr，等采集线程自然退出后
// 判定成片有效性，再把结果经 UI DispatcherQueue 送回调用方。
// UI 只发「停止请求」；等待采集线程、编码落盘和成片检查都在后台完成，
// 结果再回 UI，所以托盘菜单不会因为收尾慢而卡死。
struct RecordFinisher
{
    std::shared_ptr<VideoMp4::DESKTOPCAPTUREPARAMS> mp4Param;
    std::shared_ptr<VideoGif::GifParam> gifParam;
    std::shared_ptr<std::jthread> captureThread;
    RecordFinishCallback cb;
    bool userAbort{ false };

    void run()
    {
        // 独占保活到 run 结束：CapVideo 此时可能已经销毁
        auto p = mp4Param;
        auto g = gifParam;
        auto th = captureThread;
        mp4Param.reset();
        gifParam.reset();
        captureThread.reset();

        const ULONGLONG t0 = GetTickCount64();
        if (th && th->joinable())
            th->join();

        RecordFinishResult res{};
        if (p)
        {
            res.path = p->f;
            // 未写入任何帧时，Finalize 可能生成 0 字节文件；
            // Finalize / WriteSample 失败时即使有部分帧，MP4 仍不完整。
            if (p->framesWritten == 0 || p->Failed)
            {
                DeleteFileW(res.path.c_str());
                res.path.clear();
                res.failed = true;
            }
        }
        else if (g)
        {
            res.path = g->path;
            bool bad = g->failed.load();
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (!bad && (!GetFileAttributesExW(res.path.c_str(), GetFileExInfoStandard, &fad)
                || (fad.nFileSizeHigh == 0 && fad.nFileSizeLow == 0)))
                bad = true;
            if (bad)
            {
                DeleteFileW(res.path.c_str());
                res.path.clear();
                res.failed = true;
            }
        }
        RunLog::info(wfmt(L"record: finish background wait=%llums path=%s failed=%d abort=%d",
            GetTickCount64() - t0, res.path.c_str(), res.failed ? 1 : 0, userAbort ? 1 : 0));

        if (cb)
        {
            auto fn = std::move(cb);
            if (auto* app = Ling::App::get();
                app && app->dq.TryEnqueue([fn, res]() {
                    // 旧录制的保存/复制/删除全部做完才放行下一次录制，
                    // 避免新录制在同一秒生成同名临时文件，覆盖还没处理完的成片。
                    try { fn(res); } catch (...) {}
                    g_recordSessionActive.store(false, std::memory_order_release);
                }))
            {
            }
            else
            {
                // UI 已退出时不能再在后台跑保存/剪贴板/关窗这些 UI 动作，
                // 只负责删掉本次临时文件，避免留下半成品。
                RunLog::warn(L"record: ui queue unavailable, discard finished temp file");
                if (!res.path.empty()) DeleteFileW(res.path.c_str());
                g_recordSessionActive.store(false, std::memory_order_release);
            }
        }
        else
        {
            g_recordSessionActive.store(false, std::memory_order_release);
        }
    }
};

void postResult(RecordFinishCallback cb, const RecordFinishResult& res)
{
    if (!cb) return;
    if (auto* app = Ling::App::get();
        app && app->dq.TryEnqueue([cb, res]() { cb(res); }))
    {
    }
    else
    {
        cb(res);
    }
}
}

void CapVideo::discard()
{
    // userAbort = true：用户主动放弃，收尾阶段的失败不该再弹「录屏失败」
    stopAsync([](const RecordFinishResult& r) {
        if (!r.path.empty()) DeleteFileW(r.path.c_str());
    }, true, true);
}

bool CapVideo::isRecording() const
{
    return mp4Param || gifParam || simulated_;
}

bool CapVideo::shouldShowSaveProgress(int durationSeconds) const
{
    const int sec = std::max(0, durationSeconds);
    if (gifParam) {
        // 三种动图都在录制时逐帧编码并写盘，停止只结算最后一帧、回填容器尾部和关文件。
        return false;
    }
    if (!mp4Param)
        return false;
    // 明确的产品阈值：按录制时长和实际编码器类型，不再伪装成逐个文件的精确耗时预测。
    const int thresholdSec = mp4Param->UsingHwEncoder.load(std::memory_order_relaxed)
        ? 20 * 60 : 5 * 60;
    return sec >= thresholdSec;
}

void CapVideo::setPaused(bool on)
{
	paused = on;
	if (mp4Param) mp4Param->Pause = on;
	if (gifParam) gifParam->isPaused = on;
	// 暂停时不采帧，预览镜头不能继续拿着暂停前那一刻的旧画面：
	// 先摘掉取景源，镜头回落到抓屏兜底；恢复后下一帧采集再自动接回来。
	if (lensTap_) lensTap_->setLive(!on);
}

void CapVideo::setCursorZoom(float scale)
{
	// 上限与 UI 侧的 clickZoomScale 一致，避免异常值把光标画得过大
	const float v = std::clamp(scale, 1.f, 1.8f);
	if (mp4Param) mp4Param->CursorZoom.store(v, std::memory_order_relaxed);
	if (gifParam) gifParam->cursorZoom.store(v, std::memory_order_relaxed);
}

void CapVideo::setCursorHidden(bool hidden)
{
	if (mp4Param) mp4Param->CursorHidden.store(hidden, std::memory_order_relaxed);
	if (gifParam) gifParam->cursorHidden.store(hidden, std::memory_order_relaxed);
}

void CapVideo::setLocalMagnifier(bool on)
{
	if (mp4Param) mp4Param->LocalMagnifierOn.store(on, std::memory_order_relaxed);
	if (gifParam) gifParam->localMagnifierOn.store(on, std::memory_order_relaxed);
}

void CapVideo::setLocalMagnifierZoom(float zoom)
{
	const float z = std::clamp(zoom, 1.2f, 4.f);
	if (mp4Param) mp4Param->LocalMagnifierZoom.store(z, std::memory_order_relaxed);
	if (gifParam) gifParam->localMagnifierZoom.store(z, std::memory_order_relaxed);
}

void CapVideo::syncClickOverlay()
{
	if (!win || (!mp4Param && !gifParam)) return;
	auto* st = Setting::get();
	const int mode = st ? st->getMouseClickEffect() : Setting::kMouseClickNone;
	MagnifierDraw::ClickOverlayFrame frame;
	frame.enabled = win->chrome_ && App::supportsCaptureExclusion();
	frame.ripple = mode == Setting::kMouseClickRipple || mode == Setting::kMouseClickCombo;
	frame.zoom = win->zoomCursorHidden_
		&& (mode == Setting::kMouseClickZoom || mode == Setting::kMouseClickCombo);
	frame.color = st ? st->getMouseHighlightColor() : 0;
	frame.dpi = win->dpi > 0.f ? win->dpi : 1.f;
	frame.clicks.reserve(win->mouseClicks_.size());
	for (const auto& fx : win->mouseClicks_) {
		POINT p = fx.pt;
		ClientToScreen(win->hwnd, &p);
		frame.clicks.push_back({ p, fx.t, fx.color });
	}
	GetCursorPos(&frame.cursorPos);
	if (frame.zoom && win->cursorValid) {
		frame.cursorValid = true;
		frame.cursorHotspot = win->cursorHotspot;
		frame.cursorW = win->cursorW;
		frame.cursorH = win->cursorH;
		frame.cursorPix = win->cursorPix;
	}
	// 鼠标状态模拟图标：和单击波纹共用同一条 overlay 帧，UI 侧预渲染；
	// 采集侧在镜头、光标和单击特效之后按 1:1 补画。
	POINT badgePos{};
	int badgeW = 0, badgeH = 0;
	std::vector<BYTE> badgePix;
	if (KeySimManager::get().currentBadgeOverlay(badgePos, badgeW, badgeH, badgePix)) {
		frame.badgeValid = true;
		frame.badgePos = badgePos;
		frame.badgeW = badgeW;
		frame.badgeH = badgeH;
		frame.badgePix = std::move(badgePix);
	}
	if (mp4Param) {
		std::lock_guard<std::mutex> lock(mp4Param->clickOverlayMutex);
		mp4Param->clickOverlay = frame;
	}
	if (gifParam) {
		std::lock_guard<std::mutex> lock(gifParam->clickOverlayMutex);
		gifParam->clickOverlay = frame;
	}

	// 高亮提醒 / 线条跟随：和单击层一样画在"排除捕获"的层里（镜头下面、光标上面），
	// 采集线程再按同一份点/时间戳在镜头之后重画 —— 屏幕与视频的顺序/大小完全一致。
	MouseFxDraw::Frame mfx;
	mfx.enabled = frame.enabled;
	const int trailMode = st ? st->getMouseTrailEffect() : Setting::kMouseTrailNone;
	mfx.highlight = trailMode == Setting::kMouseTrailHighlight;
	mfx.trail = trailMode == Setting::kMouseTrailLine;
	mfx.color = frame.color;
	mfx.dpi = frame.dpi;
	if (mfx.highlight) {
		POINT p{};
		if (GetCursorPos(&p)) {
			float ox = 0.f, oy = 0.f;
			Util::cursorBodyOffset(ox, oy);
			mfx.highlightCenter = POINT{ p.x + (LONG)ox, p.y + (LONG)oy };
		}
	}
	if (mfx.trail && win->mouseTrail_.points.size() >= 2
		&& LaserStroke::visible(win->mouseTrail_, (int64_t)GetTickCount64())) {
		mfx.trailData = win->mouseTrail_;
		// 轨迹点存的是主窗客户区坐标，换成虚拟桌面坐标给采集线程
		for (auto& p : mfx.trailData.points) {
			p.x += (float)win->x;
			p.y += (float)win->y;
		}
	}
	else {
		mfx.trail = false;   // 已经淡出：不必让采集线程白建一张效果层
	}
	if (mp4Param) {
		std::lock_guard<std::mutex> lock(mp4Param->mouseFxMutex);
		mp4Param->mouseFx = mfx;
	}
	if (gifParam) {
		std::lock_guard<std::mutex> lock(gifParam->mouseFxMutex);
		gifParam->mouseFx = mfx;
	}
}

void CapVideo::notifyHistoryChanged()
{
	if (tool) tool->updateUndoEnabled();
}

void CapVideo::cancelAnnotSelect()
{
	if (tool) tool->cancelAnnotSelect();
}

void CapVideo::syncPierceBtn(bool on)
{
	if (tool) tool->syncPierce(on);
}

HWND CapVideo::toolHwnd() const
{
	return tool ? tool->hwnd : nullptr;
}

bool CapVideo::queryBarAnchor(float& x, float& y, float& w, float& h, float& btnCenterX, float& dpi) const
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

// 与 targetDesk 同适配器的显示器列表。采集侧的换屏只可能在**同一个 D3D 设备（= 同一适配器）**
// 下的输出之间发生（Prepare 是从设备反查适配器的），所以这里按 DXGI 的适配器分组给出候选。
// 不建 D3D 设备，只用工厂枚举，UI 线程上每次进录屏调用一次。
std::vector<RECT> CapVideo::reachableMonitors(const RECT& targetDesk)
{
    std::vector<RECT> out;
    CComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory)) || !factory) return out;
    for (UINT i = 0;; ++i) {
        CComPtr<IDXGIAdapter1> ad;
        if (FAILED(factory->EnumAdapters1(i, &ad)) || !ad) break;
        std::vector<RECT> mine;
        bool hasTarget = false;
        for (UINT j = 0;; ++j) {
            CComPtr<IDXGIOutput> output;
            if (FAILED(ad->EnumOutputs(j, &output)) || !output) break;
            DXGI_OUTPUT_DESC desc{};
            if (FAILED(output->GetDesc(&desc))) continue;
            const RECT& r = desc.DesktopCoordinates;
            mine.push_back(r);
            if (r.left == targetDesk.left && r.top == targetDesk.top
                && r.right == targetDesk.right && r.bottom == targetDesk.bottom) hasTarget = true;
        }
        if (hasTarget) return mine;   // 同一块屏可能被多个适配器报告，取第一个命中的那组
    }
    return out;
}

// 只查一次：MFT 列表在一次会话里不会变，重复探测只是白花时间（magic static 自带线程安全）。
// MFTEnumEx 要求 MF 平台已启动 —— 采集线程里本来就 MFStartup 过，这里再起一次只是加引用计数。
// 结果只用于设置页标注 H.265 是否可用，不再参与自动档的编码器选择。
bool CapVideo::hasHevcEncoder()
{
    static const bool available = []() {
        const bool started = SUCCEEDED(MFStartup(MF_VERSION));
        bool found = false;
        MFT_REGISTER_TYPE_INFO outInfo{ MFMediaType_Video, MFVideoFormat_HEVC };
        IMFActivate** acts = nullptr;
        UINT32 count = 0;
        if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_ALL,
                nullptr, &outInfo, &acts, &count))) {
            found = count > 0;
            for (UINT32 i = 0; i < count; ++i) if (acts[i]) acts[i]->Release();
            CoTaskMemFree(acts);
        }
        if (started) MFShutdown();
        return found;
    }();
    return available;
}

// 本机有没有 HEVC **解码器**：只用于设置页给「仅 H.265」标注“无法播放”。
// 0.1.29 起自动档固定 H.264，不再用这个结果做自动回退。
bool CapVideo::hasHevcDecoder()
{
    static const bool available = []() {
        const bool started = SUCCEEDED(MFStartup(MF_VERSION));
        bool found = false;
        MFT_REGISTER_TYPE_INFO inInfo{ MFMediaType_Video, MFVideoFormat_HEVC };
        IMFActivate** acts = nullptr;
        UINT32 count = 0;
        if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_ALL,
                &inInfo, nullptr, &acts, &count))) {
            found = count > 0;
            for (UINT32 i = 0; i < count; ++i) if (acts[i]) acts[i]->Release();
            CoTaskMemFree(acts);
        }
        if (started) MFShutdown();
        return found;
    }();
    return available;
}

bool CapVideo::canSwitchToMonitor(const RECT& mon) const
{
    if (gifParam || !mp4Param) return true;   // 动图走 GDI / 还没开录：不设限
    // 采集线程已经试过、换不过去的那块屏（混合显卡上"适配器报告了这块屏、实际复制不起来"）
    if (mp4Param->hasBlocked.load(std::memory_order_relaxed)) {
        const long long p = mp4Param->switchBlocked.load(std::memory_order_relaxed);
        if ((long)(int)(p >> 32) == mon.left && (long)(int)(p & 0xFFFFFFFFll) == mon.top) return false;
    }
    if (reachable_.empty()) return true;   // 拿不到显卡分组信息时不设限（照旧只靠采集侧的兜底）
    for (const auto& r : reachable_) {
        if (r.left == mon.left && r.top == mon.top && r.right == mon.right && r.bottom == mon.bottom) return true;
    }
    return false;
}

bool CapVideo::hasActiveRecording()
{
    return g_recordSessionActive.load(std::memory_order_acquire);
}

bool CapVideo::startMp4(bool useSpeaker, bool useMic)
{
	// 同一实例已有一路录制在跑：绝不覆盖成员里的参数和线程，
	// 否则旧采集线程会失去唯一的停止入口，变成停不下来的后台录制。
	if (mp4Param || gifParam || captureThread) {
		RunLog::warn(L"record: ignored (recording already active)");
		return false;
	}
	bool expected = false;
	if (!g_recordSessionActive.compare_exchange_strong(expected, true,
			std::memory_order_acq_rel)) {
		RunLog::info(L"record: ignored (another recording is finishing)");
		return false;
	}
	if (win && win->isSimulatedSession()) {
		// 功能演示里 F2 只演出录屏界面：不建采集线程、不开编码器、不写临时文件。
		simulated_ = true;
		paused = false;
		RunLog::info(L"feature demo: simulated screen recording started");
		return true;
	}
    auto& cutMask = win->cutMask;
    auto* st = Setting::get();
    mp4Param = std::make_shared<VideoMp4::DESKTOPCAPTUREPARAMS>();
    // 「局部放大」是否开启由 UI 侧统一判定（设置里的「局部放大」或录制中快捷键临时叠加）
    {
        mp4Param->LocalMagnifierOn.store(win && win->localMagnifierOn());
        mp4Param->LocalMagnifierZoom.store(win && win->magnifierZoom_ > 0.f ? win->magnifierZoom_ : 1.5f);
        const float d = win && win->dpi > 0.f ? win->dpi : 1.f;
        mp4Param->LocalMagnifierSize.store((std::max)(32, (int)std::lround(230.f * d)));
    }
    syncClickOverlay();
    // 屏幕上的圆形镜头改从采集线程的干净帧取景（不再 BitBlt 屏幕）：
    // 预览与录制共用同一帧、同一套放大算法，也彻底避开"镜头把上一帧自己读进来"的拖影。
    if (!lensTap_) lensTap_ = std::make_shared<LensScene::Tap>();
    lensTap_->setLive(true);
    mp4Param->lensTap = lensTap_;
    {
        auto tap = lensTap_;
        MagLens::get().setSceneProvider([tap](const RECT& need, int& x, int& y, std::vector<BYTE>& out) {
            return tap->sample(need, x, y, out);
        });
    }
    // 录制中选区可整体拖动：记下开录时的原点，之后每帧按位移平移裁剪框（见 syncCaptureMove）
    capBaseX = (int)std::lround((float)win->x + cutMask->maskRect.left);
    capBaseY = (int)std::lround((float)win->y + cutMask->maskRect.top);
    syncCaptureMove();   // 把跟随打开并报一次初始原点（采集线程据它算跟随基准）
    // 编码格式不在这里定，交给下面采集线程里那个"HEVC 不行就退 H.264"的循环
    // 录制区域先夹回桌面范围，再做对齐 —— 只会往里缩，不会越出桌面。
    // HEVC 编码器要求宽高是偶数，链路中间的 RGB32->NV12 转换还会按对齐后的 stride
    // 去读我们交出去的缓冲区，宽度不是 4 的倍数（stride 凑不满 16 字节）时，
    // 有的驱动编码器会读到缓冲区外面，首帧就崩在驱动里。
    // 所以宽度对齐到 4、高度对齐到 2，代价是最多少录右侧 3 像素、底部 1 像素。
    long rcLeft = std::max((long)win->x, (long)(win->x + cutMask->maskRect.left));
    long rcTop = std::max((long)win->y, (long)(win->y + cutMask->maskRect.top));
    long rcRight = std::min((long)(win->x + win->w), (long)(win->x + cutMask->maskRect.right));
    long rcBottom = std::min((long)(win->y + win->h), (long)(win->y + cutMask->maskRect.bottom));
    // 左上角往里取整，宽高往下取整，两头都不会超出上面夹好的范围
    rcLeft = (rcLeft + 3) & ~3l;
    rcTop = (rcTop + 1) & ~1l;
    // 框选不会小到 4x2，此处只是避免宽高为 0：rx 全 0 会被判定为"录制整屏"
    const long rcW = std::max(4l, (rcRight - rcLeft) & ~3l);
    const long rcH = std::max(2l, (rcBottom - rcTop) & ~1l);
    mp4Param->rx = { rcLeft, rcTop, rcLeft + rcW, rcTop + rcH };
    // 「能跨过去的那几块屏」：与开录目标同显卡适配器的那些（选区跨屏时据此决定跟不跟）
    {
        RECT deskRect{ rcLeft, rcTop, rcLeft + rcW, rcTop + rcH };
        MONITORINFO mi{ sizeof(MONITORINFO) };
        HMONITOR hMon = MonitorFromRect(&deskRect, MONITOR_DEFAULTTONEAREST);
        reachable_.clear();
        if (hMon && GetMonitorInfoW(hMon, &mi)) reachable_ = reachableMonitors(mi.rcMonitor);
    }
    mp4Param->f = recordTempPath(L"mp4");
    mp4Param->EndMS = 0;
    // 「功能设置 → 录制」：分辨率 / 帧率 / 编码质量 / 硬件加速
    static const int kMaxOutH[]{ 480, 720, 1080, 1440, 2160 };
    mp4Param->MaxOutHeight = kMaxOutH[std::clamp(st->getVideoQuality(), 0, 4)];
    // 「视频帧率」：0/1/2 保持原来的 24/30/60，后面追加低帧率（体积更小）
    static const int kFps[]{ 24, 30, 60, 15, 10, 5 };
    mp4Param->fps = kFps[std::clamp(st->getVideoFps(), 0, 5)];
    // 质量分：只在编码器不支持恒定 QP 时的质量模式分支里用，按「屏幕内容」定
    // （文字边缘对量化最敏感，40/50/60 太软，实测 80 起步才不糊）。
    static const int kQuality[]{ 80, 88, 95 };
    // 「编码质量」对应恒定 QP：x264 使用 CRF，NVENC 使用 constqp，
    // AMF 使用 cqp(qp_i/qp_p)。质量模式由硬件 MFT 自行分配比特率，
    // 拖动窗口时大量块需要重画，编码器会降低比特数，旧位置的残差无法编码，
    // 留在参考帧中形成拖影或残影（需等到下一个 I 帧才清除）。固定 QP 后残差会被编码；
    // 静止画面通常仅需数 KB，动态画面可按需升至数十 Mbps。
    // QP 档位对应 CRF 22/25/28 的画质档位。
    static const int kQP[]{ 28, 25, 22 };
    const int speed = std::clamp(st->getEncodeSpeed(), 0, 2);
    // BR 不再是质量旋钮，只做两件事：写进媒体类型（MF_MT_AVG_BITRATE 必填，播放器/编辑器
    // 也用它估算体积），以及给不支持 QP 上下限的 MFT 当兜底平均码率。
    static const double kBitsPerPixel[]{ 0.09, 0.16, 0.26 };
    const double bits = kBitsPerPixel[speed] * (double)rcW * (double)rcH * (double)mp4Param->fps;
    mp4Param->BR = (int)std::clamp(bits / 1000.0, 400.0, 50000.0);   // kbps，400~50000
    mp4Param->vbrq = kQuality[speed];
    mp4Param->vbrm = 2;                                  // 质量模式：给不支持恒定 QP 的编码器兜底
    mp4Param->QP = kQP[speed];                           // 恒定 QP（MinQP==MaxQP），画质的主旋钮
    // CODECAPI_AVEncCommonQualityVsSpeed：0=低画质/快，100=高画质/慢。
    // 硬件编码取中快档；软件编码在 VideoMp4 里按实际编码器类型强制实时档，
    // 不限制 worker 线程数，由编码器自动选择并发以优先保证速度。
    static const int kQuHw[]{ 30, 50, 70 };
    mp4Param->Qu = kQuHw[speed];
    mp4Param->HwTransforms = st->getHwAccel();
    mp4Param->NumThreads = st->getSoftwareEncoderThreads();
    mp4Param->MustEnd = false;
    RunLog::info(wfmt(L"record: start %ldx%ld fps=%d qp=%d qu=%d hw=%d selFollow=%d pierce=%d trail=%d click=%d",
        rcW, rcH, mp4Param->fps, mp4Param->QP, mp4Param->Qu,
        mp4Param->HwTransforms ? 1 : 0, st->getSelFollowMouse() ? 1 : 0,
        st->getRecordDefaultPierce() ? 1 : 0, st->getMouseTrailEffect(),
        st->getMouseClickEffect()));
    // 麦克风：设置为「关闭」时，无视工具条上的麦克风开关
    const bool mic = useMic && st->getRecordMic() != 1;
    VideoMp4::setAudio(mp4Param.get(), useSpeaker, mic);
    // 编码器偏好：0 自动 / 1 仅 H.264 都走 H.264（兼容性优先）；2 仅 H.265。
    const bool hevcOnly = st->getVideoEncoder() == 2;
    const GUID codec = hevcOnly ? MFVideoFormat_HEVC : MFVideoFormat_H264;
    // 文案在这里先取出来按值带进线程：langObj 是 WinRT 对象，不往采集线程里带
    auto errTitle = Lang::get(L"about.sysTip");
    auto hevcText = Lang::get(L"video.hevcUnavailable");
    auto capText = Lang::get(L"video.recordFailedCapture");
    auto fileText = Lang::get(L"video.recordFailedFile");
    auto encText = Lang::get(L"video.recordFailedEncoder");
    auto otherText = Lang::get(L"video.recordFailedOther");
    // 用户明确只选 H.265：失败时值得单独说明（本机缺少该编码器），避免其面对
    // 笼统的「录屏失败」去猜。自动 / H.264 档不提示，属于设计行为。
    // 采集线程只捕获参数本身的 shared_ptr，不捕获 CapVideo*：
    // 停止后 CapVideo 可以立刻释放引用，线程仍安全地把这一帧录制收完。
    auto param = mp4Param;
    try {
        captureThread = std::make_shared<std::jthread>([param, errTitle, hevcText, hevcOnly, codec,
            capText, fileText, encText, otherText](std::stop_token st2) {
        // COM 与 Media Foundation 的初始化/清理顺序必须相反：
        // 初始化先 CoInitializeEx 后 MFStartup，退出先 MFShutdown 后 CoUninitialize。
        // 否则 MF 的清理线程可能在 COM 已反初始化后访问 COM 状态。
        // 采集线程和 MediaWriter 线程都在 MTA：SinkWriter 由采集线程创建，
        // writer 线程直接使用同一个 MTA 接口，不需要跨 apartment marshal。
        const ULONGLONG threadStartMs = GetTickCount64();
        RunLog::info(L"record: capture thread enter");
        const HRESULT coHr = CoInitializeEx(0, COINIT_MULTITHREADED);
        if (FAILED(coHr)) {
            showRecordError(otherText, errTitle);
            return;
        }
        HRESULT hr = MFStartup(MF_VERSION);
        if (FAILED(hr)) {
            if (coHr == S_OK) CoUninitialize();
            showRecordError(otherText, errTitle);
            return;
        }
        // 逐个候选试到桌面复制能成立为止。Prepare 挂得很早（缓存文件都还没建），
        // 所以换个候选整个重来最省事，也不用为了预探测多建一次复制对象。
        // targets 得活到 DesktopCapture 返回：dp.ad 是裸指针，生命周期归我们管
    	std::vector<CaptureTargets::DupTarget> targets;
    	CaptureTargets::CollectDupTargets(param->rx, targets);
        const RECT deskRx = param->rx; //每个候选都从桌面坐标重新换算
        param->rxDesk = deskRx;
        int code = 0;
        // 桌面复制在所有候选上都立不住（混合显卡 / 虚拟显示器 / 远程桌面 / 驱动限制）时，
        // 整体改用 GDI 抓屏接着录 —— 不要再把用户赶去「系统图形设置」里改省电模式。
        bool gdiOnly = false;
        // 编码器只按设置选一次（自动 / H.264 -> H.264，仅 H.265 -> HEVC）。
        // 这里不再有“换编码器重试”：自动档 0.1.29 起固定用兼容性最好的 H.264。
        param->VIDEO_ENCODING_FORMAT = codec;
        code = -2;
        do {
            if (!gdiOnly) {
                if (targets.empty()) {
                    param->ad = nullptr;
                    param->nOutput = 0;
                    param->rx = deskRx;
                    code = VideoMp4::DesktopCapture(*param); //一个都没匹配上，走库原来的默认行为
                }
                for (auto& t : targets) {
                    if (param->MustEnd) break; // 已请求停止，不再启动新的录制
                    if (code == 0) break;         //录完了
                    if (code != -1 && code != -2) break; //失败跟适配器/显示器无关，换候选也没用
                    param->ad = t.ad;
                    param->nOutput = t.output;
            param->rx = CaptureTargets::ToLocalRect(deskRx, t.mon);
                    code = VideoMp4::DesktopCapture(*param);
                }
                if (param->MustEnd) break;
                if (code == -1 || code == -2) gdiOnly = true;
                // HDR 帧已统一色调映射成 BGRA8；编码器仍失败时退回 GDI 再录一次
                else if ((code == -5 || code == -10) && param->LastCapturedHdr) gdiOnly = true;
            }
            if (gdiOnly) {
                param->GdiFallback = true;
                param->ad = nullptr;
                param->rxDesk = deskRx;
                code = VideoMp4::DesktopCapture(*param);
                param->GdiFallback = false;
                if (param->MustEnd) break;
            }
        } while (false);
        // Finalize 失败时，即使已写入部分帧，输出文件也不完整。结果由后台收尾回传，
        // 避免保存流程使用无效文件。
        param->Failed = (code != 0);
        RunLog::info(wfmt(L"record: capture thread exit code=%d frames=%llu gdi=%d elapsed=%llums",
            code, param->framesWritten,
            param->ad ? 0 : 1,
            GetTickCount64() - threadStartMs));
        // 用户主动取消（✕ / Esc / 退出）：这段录制本来就要丢弃，收尾失败（例如一帧都没写，
        // Finalize 会失败）不必再弹「录屏失败」—— 取消后弹报错既没用又吓人。
        // 只有"录制自己挂了"（没人点停止）才需要把失败原因告诉用户。
        if (code != 0 && !param->UserAbort) {
            // 以前不管停在哪一步都甩「请设为省电模式」，把编码器缺失、临时文件写不进去
            // 这类完全无关的失败也指到显卡设置上。按失败环节给不同的说明，并带上错误码，
            // 用户反馈时能直接看出停在哪一步。
            std::wstring text;
            if ((code == -5 || code == -10) && hevcOnly && !hasHevcEncoder()) text = hevcText;
            else if (code == -1 || code == -2) text = capText;
            else if (code == -3) text = fileText;
            else if (code == -5 || code == -10) text = encText;
            else text = otherText;
            text += L"\n\n(错误码 " + std::to_wstring(code) + L")";
            showRecordError(text, errTitle);
        }
        MFShutdown();
        if (coHr == S_OK) CoUninitialize();
        });
    } catch (...) {
        captureThread.reset();
        mp4Param.reset();
        g_recordSessionActive.store(false, std::memory_order_release);
        RunLog::warn(L"record: failed to create capture thread");
        return false;
    }


    return true;
}

bool CapVideo::startGif()
{
	if (mp4Param || gifParam || captureThread) {
		RunLog::warn(L"record: ignored (recording already active)");
		return false;
	}
	bool expected = false;
	if (!g_recordSessionActive.compare_exchange_strong(expected, true,
			std::memory_order_acq_rel)) {
		RunLog::info(L"record: ignored (another recording is finishing)");
		return false;
	}
	if (win && win->isSimulatedSession()) {
		simulated_ = true;
		paused = false;
		RunLog::info(L"feature demo: simulated GIF recording started");
		return true;
	}
    auto& cutMask = win->cutMask;
    gifParam = std::make_shared<VideoGif::GifParam>();
    // 同 MP4：由 UI 侧统一判定（设置里的「局部放大」或录制中快捷键临时叠加）
    {
        gifParam->localMagnifierOn.store(win && win->localMagnifierOn());
        gifParam->localMagnifierZoom.store(win && win->magnifierZoom_ > 0.f ? win->magnifierZoom_ : 1.5f);
        const float d = win && win->dpi > 0.f ? win->dpi : 1.f;
        gifParam->localMagnifierSize.store((std::max)(32, (int)std::lround(230.f * d)));
    }
    syncClickOverlay();
    // 与 MP4 同一条预览取景链路（见 startMp4）
    if (!lensTap_) lensTap_ = std::make_shared<LensScene::Tap>();
    lensTap_->setLive(true);
    gifParam->lensTap = lensTap_;
    {
        auto tap = lensTap_;
        MagLens::get().setSceneProvider([tap](const RECT& need, int& x, int& y, std::vector<BYTE>& out) {
            return tap->sample(need, x, y, out);
        });
    }
    // 同 MP4：记下开录时的原点，录制中整体拖动时按位移平移抓取区域
    capBaseX = (int)std::lround((float)win->x + cutMask->maskRect.left);
    capBaseY = (int)std::lround((float)win->y + cutMask->maskRect.top);
    gifParam->x = (int)(win->x + cutMask->maskRect.left);
    gifParam->y = (int)(win->y + cutMask->maskRect.top);
    gifParam->w = (int)(cutMask->maskRect.right - cutMask->maskRect.left);
    gifParam->h = (int)(cutMask->maskRect.bottom - cutMask->maskRect.top);
    // 「动图格式」：0 = GIF / 1 = WebP / 2 = APNG。
    // WebP 由内置编码器输出，不再依赖系统 WIC，无需降级
    int gifFmt = std::clamp(Setting::get()->getGifFormat(), 0, 2);
    static const wchar_t* kGifExt[]{ L"gif", L"webp", L"png" };
    gifParam->format = gifFmt;
    gifParam->path = recordTempPath(kGifExt[gifFmt]);
    // 「功能设置 → 录制 → 动图帧率」：10 / 15 / 24
    static const int kGifFps[]{ 10, 15, 24 };
    gifParam->fps = (UINT)kGifFps[std::clamp(Setting::get()->getGifFps(), 0, 2)];
    // 「动图分辨率」：480P / 720P / 1080P，只缩不放
    static const int kGifMaxH[]{ 480, 720, 1080 };
    const int gifMaxH = kGifMaxH[std::clamp(Setting::get()->getGifQuality(), 0, 2)];
    if (gifParam->h > gifMaxH) {
        const double f = (double)gifMaxH / gifParam->h;
        gifParam->outW = std::max(2, (int)(gifParam->w * f + 0.5) & ~1);
        gifParam->outH = gifMaxH & ~1;
        if (gifParam->outW > gifParam->w) gifParam->outW = gifParam->w;
        if (gifParam->outH > gifParam->h) gifParam->outH = gifParam->h;
    }
    auto param = gifParam;
    try {
        captureThread = std::make_shared<std::jthread>([param](std::stop_token st) {
            VideoGif::createGif(param.get());
        });
    } catch (...) {
        captureThread.reset();
        gifParam.reset();
        g_recordSessionActive.store(false, std::memory_order_release);
        RunLog::warn(L"record: failed to create capture thread");
        return false;
    }
    return true;
}

void CapVideo::requestStop()
{
    // 通知当前录制使用的后端结束采集，避免继续编码无效帧并延长 UI 等待。
    if (mp4Param) mp4Param->MustEnd = true;
    if (gifParam) gifParam->isFinish = true;
    RunLog::info(L"record: requestStop");
}

// 录制中选区被挪动：把「当前裁剪区左上角（虚拟桌面坐标）」交给采集线程。
// 采集线程据此平移裁剪框，落到别的显示器上还会换采集目标（见 VideoMp4 里的换屏跟随）。
// 只报原点、不报尺寸 —— 录制期间选区尺寸锁死，采集侧的输出分辨率在开录时也定死了。
void CapVideo::syncCaptureMove()
{
    auto& cm = win->cutMask;   // unique_ptr，取引用
    if (!cm) return;
    const long rawX = (long)std::lround((float)win->x + cm->maskRect.left);
    const long rawY = (long)std::lround((float)win->y + cm->maskRect.top);
    if (mp4Param) {
        // 与 startMp4 同一套取整口径（左上角往里取整），跟随开始那一下画面才不会整体跳几像素
        const long x = (rawX + 3) & ~3l;
        const long y = (rawY + 1) & ~1l;
        // 打包成一个原子值（高 32 位 x / 低 32 位 y）：跨线程读，不能分两次取
        const long long packed = ((long long)(int)x << 32) | (long long)(unsigned int)(int)y;
        mp4Param->wantOrigin.store(packed, std::memory_order_relaxed);
        mp4Param->followOn.store(true, std::memory_order_relaxed);
    }
    if (gifParam) {
        // 动图这条是 GDI 抓屏，天然支持整块虚拟桌面：直接给相对开录原点的平移量即可
        gifParam->followX.store((int)(rawX - capBaseX), std::memory_order_relaxed);
        gifParam->followY.store((int)(rawY - capBaseY), std::memory_order_relaxed);
    }
}

bool CapVideo::onSaveKey(bool toClipboard)
{
    return tool ? tool->onSaveKey(toClipboard) : false;
}

void CapVideo::stopAsync(RecordFinishCallback cb, bool hideHost, bool userAbort)
{
    if (simulated_)
    {
        simulated_ = false;
        g_recordSessionActive.store(false, std::memory_order_release);
        RecordFinishResult r{};
        r.simulated = !userAbort;
        RunLog::info(L"feature demo: simulated screen recording stopped");
        postResult(std::move(cb), r);
        return;
    }
    if (!mp4Param && !gifParam)
    {
        RecordFinishResult empty{};
        postResult(std::move(cb), empty);
        return;
    }
    RunLog::info(wfmt(L"record: stop async begin userAbort=%d", userAbort ? 1 : 0));
    // 先摘掉预览取景源（会等镜头线程正在取景的那一次返回），再收宿主：
    // 之后镜头回落到自己的抓屏兜底，不会去读一个正在销毁的采集帧。
    MagLens::get().setSceneProvider(nullptr);
    if (lensTap_) lensTap_->setLive(false);
    // 遮罩也别留在屏幕上，录完这一帧就该收工了（演示画布内录屏时不能隐藏宿主）
    if (hideHost) win->hide();
    if (mp4Param) {
        mp4Param->UserAbort = userAbort;
        mp4Param->MustEnd = true;
    }
    if (gifParam) gifParam->isFinish = true;

    // 把这次录制的全部运行期资源移交给后台收尾对象，成员立刻置空：
    // isRecording() 随即返回 false，16ms 轮询/鼠标跟随不会再碰正在收尾的参数。
    auto finisher = std::make_shared<RecordFinisher>();
    finisher->mp4Param = std::move(mp4Param);
    finisher->gifParam = std::move(gifParam);
    finisher->captureThread = std::move(captureThread);
    auto done = std::move(cb);
    finisher->cb = [done = std::move(done)](const RecordFinishResult& r) {
        if (done) done(r);
    };
    finisher->userAbort = userAbort;
    std::thread([finisher]() { finisher->run(); }).detach();
}
