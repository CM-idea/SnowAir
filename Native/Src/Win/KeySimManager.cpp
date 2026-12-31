#include "pch.h"
#include "KeySimManager.h"
#include "KeySimBadge.h"
#include "WinCap.h"
#include "../App.h"
#include "../Setting.h"
#include "../Tool/DpiUtil.h"
#include "../RunLog.h"

namespace
{
	constexpr UINT_PTR kTickTimerId{ 1 };
	constexpr UINT kTickMs{ 16 };
	constexpr wchar_t kHostClassName[]{ L"SnowAirMouseSimHost" };
}

KeySimManager& KeySimManager::get()
{
	static KeySimManager* inst = new KeySimManager();
	return *inst;
}

bool KeySimManager::wantActive() const
{
	auto* s = Setting::get();
	if (!s) return false;
	if (s->getKeySimulationMode() == Setting::kKeySimGlobal) return true;
	// 功能演示从绿框准备态起就把「场景」模式视为常开，覆盖整屏而不是仅录屏窗口。
	return s->getKeySimulationMode() == Setting::kKeySimScene
		&& (sceneActive_ || FeatureDemo::isBusy());
}

bool KeySimManager::ensureHost()
{
	if (host_ && IsWindow(host_)) return true;
	WNDCLASSEXW wc{ sizeof(wc) };
	wc.lpfnWndProc = &KeySimManager::hostProc;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = kHostClassName;
	RegisterClassExW(&wc);   // 已注册过时返回失败，不影响随后的建窗
	host_ = CreateWindowExW(0, kHostClassName, L"", 0, 0, 0, 0, 0,
		HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
	return host_ != nullptr;
}

void KeySimManager::resetState()
{
	memset(btnDown_, 0, sizeof(btnDown_));
	memset(btnDownAt_, 0, sizeof(btnDownAt_));
	scrollDir_ = 0;
	scrollAt_ = 0;
	lastMoveFollowMs_ = 0;
	hasAvoid_ = false;
	avoidRect_ = RECT{ 0, 0, 0, 0 };
	lastBadgePaintMs_ = 0;
	idleTrimDone_ = false;
}

void KeySimManager::init()
{
	if (!ensureHost()) return;
	// 只在前台窗口切换时把图标重新抬到 TOPMOST 顶部（见 foregroundProc）。
	// 打字/输入法候选弹出不切换前台，因此不会和候选窗来回抢 Z 序。
	if (!foregroundHook_) {
		foregroundHook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
			nullptr, &KeySimManager::foregroundProc, 0, 0, WINEVENT_OUTOFCONTEXT);
	}
	refreshRunning();
}

void KeySimManager::shutdown()
{
	if (timerRunning_ && host_) {
		KillTimer(host_, kTickTimerId);
		timerRunning_ = false;
	}
	if (mouseHook_) {
		UnhookWindowsHookEx(mouseHook_);
		mouseHook_ = nullptr;
	}
	resetState();
	sceneActive_ = false;
	badge_.reset();
	if (host_) {
		DestroyWindow(host_);
		host_ = nullptr;
	}
	if (foregroundHook_) {
		UnhookWinEvent(foregroundHook_);
		foregroundHook_ = nullptr;
	}
}

void KeySimManager::onModeChanged()
{
	if (!host_) return;
	refreshRunning();
}

void KeySimManager::setSceneActive(bool active)
{
	sceneActive_ = active;
	if (active && !host_) init();
	else refreshRunning();
}

bool KeySimManager::isOnlyBadgeWindow() const
{
	auto* app = Ling::App::get();
	if (!app || !badge_ || !badge_->hwnd || app->windows.size() != 1) return false;
	return app->windows.front() == static_cast<Ling::WinBase*>(badge_.get());
}

void KeySimManager::refreshRunning()
{
	if (!host_) return;
	const bool want = wantActive();
	if (!want) {
		if (timerRunning_) {
			KillTimer(host_, kTickTimerId);
			timerRunning_ = false;
		}
		if (mouseHook_) {
			UnhookWindowsHookEx(mouseHook_);
			mouseHook_ = nullptr;
		}
		resetState();
		// 关掉鼠标状态模拟（或离开场景）时连小窗和它的 D2D 资源一起释放，
		// 不能只 hide——隐藏的 Ling 窗口仍留在 Ling::App::windows 里，
		// 会让“设置页关闭 / 截图结束后内存回落”的 windows.empty() 判断永远不成立。
		badge_.reset();
		return;
	}
	if (!timerRunning_) {
		if (SetTimer(host_, kTickTimerId, kTickMs, nullptr)) timerRunning_ = true;
		else RunLog::warn(L"mouse-sim: SetTimer failed");
	}
	if (!mouseHook_) {
		mouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, &KeySimManager::mouseHookProc,
			GetModuleHandleW(nullptr), 0);
		if (!mouseHook_) RunLog::warn(L"mouse-sim: SetWindowsHookEx failed");
		else {
			// 刚挂上钩子时若已经按住某个键，不会再有按下事件；主动读一次当前状态。
			const int vks[3]{ VK_LBUTTON, VK_RBUTTON, VK_MBUTTON };
			const ULONGLONG now = GetTickCount64();
			for (int i = 0; i < 3; ++i) {
				const bool down = (GetAsyncKeyState(vks[i]) & 0x8000) != 0;
				btnDown_[i] = down;
				btnDownAt_[i] = down ? now : 0;
			}
		}
	}
	tick();   // 切模式/切场景时不必再等下一拍
}

void KeySimManager::onMouseMove(POINT pt)
{
	if (!host_ || !wantActive()) return;
	// 低级鼠标钩子的移动事件本来就比 16ms 定时器密得多；按 4ms 合并一次位置更新，
	// 拖动时光标旁图标贴着屏幕刷新节奏走，又不会为每个高回报率鼠标事件都 SetWindowPos。
	constexpr ULONGLONG kFollowIntervalMs{ 4 };
	const ULONGLONG now = GetTickCount64();
	if (lastMoveFollowMs_ && now - lastMoveFollowMs_ < kFollowIntervalMs) return;
	lastMoveFollowMs_ = now;
	tick(&pt);
}

void KeySimManager::onWheel(int delta)
{
	if (delta == 0 || !wantActive()) return;
	scrollDir_ = delta > 0 ? 1 : -1;
	scrollAt_ = GetTickCount64();
	tick();
}

void KeySimManager::onButton(int index, bool down)
{
	if (index < 0 || index >= 3) return;
	if (down) {
		if (!btnDown_[index]) btnDownAt_[index] = GetTickCount64();
		btnDown_[index] = true;
	}
	else {
		btnDown_[index] = false;
	}
	// 钩子回调就在 UI 线程上：立刻算一次新状态并失效小窗，按下/松开的同一拍就能重画，
	// 不再等下一拍定时器。长按由 btnDown_ 保持；松开立即回到常态（滚轮方向仍短暂保留）。
	tick();
}

void KeySimManager::refreshAvoidRect()
{
	RECT lens{};
	// 只做截图取景放大镜的避让。输入法候选窗和任务栏悬停预览属于正常的置顶/高带系统 UI：
	// 允许它们盖住图标，不去抢也不为它们挪位置。
	auto* cap = WinCap::get();
	hasAvoid_ = cap && cap->screenshotMagnifierScreenRect(lens);
	if (hasAvoid_) avoidRect_ = lens;
}

bool KeySimManager::currentBadgeOverlay(POINT& pos, int& w, int& h, std::vector<BYTE>& pixels)
{
	if (!badge_ || !badge_->hwnd || !badge_->isShown()) return false;
	// 老系统排除不掉图标窗口：桌面帧里本来就带着它，不能再补画第二份。
	if (!App::supportsCaptureExclusion()) return false;
	RECT wr{};
	if (!GetWindowRect(badge_->hwnd, &wr)) return false;
	int pw = 0, ph = 0;
	std::vector<BYTE> pix;
	if (!badge_->renderSnapshot(pix, pw, ph)) return false;
	pos = POINT{ wr.left, wr.top };
	w = pw;
	h = ph;
	pixels = std::move(pix);
	return true;
}

void KeySimManager::tick(const POINT* hookCursor)
{
	if (!wantActive()) {
		badge_.reset();
		resetState();
		return;
	}
	POINT cur{};
	if (hookCursor) cur = *hookCursor;
	else if (!GetCursorPos(&cur)) {
		if (badge_) badge_->hideNow();
		return;
	}
	constexpr ULONGLONG kWheelKeepMs{ 300 };
	const ULONGLONG now = GetTickCount64();
	if (!mouseHook_) {
		// 低级鼠标钩子没装上才退回轮询，避免连续快速点击完全无响应。
		const int vks[3]{ VK_LBUTTON, VK_RBUTTON, VK_MBUTTON };
		for (int i = 0; i < 3; ++i) {
			const bool down = (GetAsyncKeyState(vks[i]) & 0x8000) != 0;
			if (down && !btnDown_[i]) btnDownAt_[i] = now;
			btnDown_[i] = down;
		}
	}
	int shownButton = -1;
	ULONGLONG shownAt = 0;
	for (int i = 0; i < 3; ++i) {
		if (btnDown_[i]) {
			if (shownButton < 0 || btnDownAt_[i] >= shownAt) {
				shownButton = i;
				shownAt = btnDownAt_[i];
			}
		}
	}

	KeySimBadge::State state = KeySimBadge::State::Idle;
	if (shownButton == 0) state = KeySimBadge::State::Left;
	else if (shownButton == 1) state = KeySimBadge::State::Right;
	else if (shownButton == 2) state = KeySimBadge::State::Middle;
	else if (scrollDir_ != 0 && now - scrollAt_ < kWheelKeepMs) {
		state = scrollDir_ > 0 ? KeySimBadge::State::ScrollUp : KeySimBadge::State::ScrollDown;
	}

	// 高频的鼠标移动节拍复用上一次避让矩形；16ms 定时节拍重新读取放大镜矩形。
	if (!hookCursor) refreshAvoidRect();

	if (!badge_) badge_ = std::make_unique<KeySimBadge>();
	if (!badge_) return;
	const bool repaint = badge_->update(cur, DpiUtil::dpiForPoint(cur), state,
		hasAvoid_ ? &avoidRect_ : nullptr);
	if (repaint) {
		lastBadgePaintMs_ = now;
		idleTrimDone_ = false;
	}
	// 绘制活动结束、只剩图标窗口并静置一段时间后，把空闲工作集换出去。
	// 与关闭设置页触发的回收一致；D2D 设备仍保留给图标继续绘制。
	constexpr ULONGLONG kIdleTrimMs{ 1500 };
	if (!hookCursor && !idleTrimDone_ && lastBadgePaintMs_
		&& now - lastBadgePaintMs_ >= kIdleTrimMs && isOnlyBadgeWindow()) {
		SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
		idleTrimDone_ = true;
	}
}

LRESULT CALLBACK KeySimManager::hostProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_TIMER && wp == kTickTimerId) {
		auto& self = KeySimManager::get();
		if (self.host_ == hwnd) self.tick();
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

void CALLBACK KeySimManager::foregroundProc(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD)
{
	auto& self = KeySimManager::get();
	if (!self.wantActive() || !self.badge_ || !self.badge_->hwnd) return;
	// 只在系统前台窗口切换时重新抬到 TOPMOST 顶部。
	// 输入法候选框弹出/更新不会触发这个事件，所以打字时图标保持原样，不参与 Z 序争抢。
	SetWindowPos(self.badge_->hwnd, HWND_TOPMOST, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

LRESULT CALLBACK KeySimManager::mouseHookProc(int code, WPARAM wp, LPARAM lp)
{
	if (code == HC_ACTION && wp == WM_MOUSEWHEEL) {
		auto* ms = reinterpret_cast<MSLLHOOKSTRUCT*>(lp);
		if (ms && !(ms->flags & LLMHF_INJECTED))
			KeySimManager::get().onWheel((short)HIWORD(ms->mouseData));
	}
	else if (code == HC_ACTION) {
		switch (wp) {
		case WM_MOUSEMOVE: {
			auto* ms = reinterpret_cast<MSLLHOOKSTRUCT*>(lp);
			if (ms) KeySimManager::get().onMouseMove(ms->pt);
			break;
		}
		case WM_LBUTTONDOWN: KeySimManager::get().onButton(0, true); break;
		case WM_LBUTTONUP: KeySimManager::get().onButton(0, false); break;
		case WM_RBUTTONDOWN: KeySimManager::get().onButton(1, true); break;
		case WM_RBUTTONUP: KeySimManager::get().onButton(1, false); break;
		case WM_MBUTTONDOWN: KeySimManager::get().onButton(2, true); break;
		case WM_MBUTTONUP: KeySimManager::get().onButton(2, false); break;
		default: break;
		}
	}
	return CallNextHookEx(KeySimManager::get().mouseHook_, code, wp, lp);
}
