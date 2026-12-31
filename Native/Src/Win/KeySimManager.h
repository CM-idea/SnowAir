#pragma once
#include <windows.h>
#include <memory>
#include <vector>

class KeySimBadge;

// 「鼠标状态模拟」的常驻控制器。
// 它用一个消息专用窗口的 16ms 定时器和独立低级鼠标钩子驱动光标旁图标：
//   · 全局开启：不需要 WinCap 会话也一直显示；
//   · 场景开启：由 WinCap 在进入演示画布 / 录屏模式时通过 setSceneActive(true) 打开；
//   · 关闭：停表、摘钩并销毁图标窗口。
class KeySimManager
{
public:
	static KeySimManager& get();
	void init();
	void shutdown();
	void onModeChanged();
	void setSceneActive(bool active);
	// 当前是否只剩光标旁的鼠标状态小窗（没有设置/截图等其它界面）：
	// 供关闭窗口后的空闲回收判断：此时 D2D 设备还要留给图标用，但工作集闲页仍可回收。
	bool isOnlyBadgeWindow() const;
	// 把当前鼠标状态图标预渲染成 BGRA（top-down，直通 alpha）快照及屏幕位置，
	// 供 CapVideo 填进与鼠标单击效果共用的 ClickOverlayFrame，在镜头之后按 1:1 补画。
	// 图标窗口本身始终排除在桌面抓屏之外，所以不会被放大镜取景放大。
	bool currentBadgeOverlay(POINT& pos, int& w, int& h, std::vector<BYTE>& pixels);

private:
	KeySimManager() = default;
	~KeySimManager() = default;
	KeySimManager(const KeySimManager&) = delete;
	KeySimManager& operator=(const KeySimManager&) = delete;

	bool wantActive() const;
	bool ensureHost();
	void refreshRunning();
	void tick(const POINT* hookCursor = nullptr);
	void refreshAvoidRect();
	void onMouseMove(POINT pt);
	void onWheel(int delta);
	void onButton(int index, bool down);
	void resetState();
	static LRESULT CALLBACK hostProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
	static LRESULT CALLBACK mouseHookProc(int code, WPARAM wp, LPARAM lp);
	static void CALLBACK foregroundProc(HWINEVENTHOOK hook, DWORD event, HWND hwnd,
		LONG object, LONG child, DWORD thread, DWORD time);

private:
	HWND host_{ nullptr };
	HHOOK mouseHook_{ nullptr };
	HWINEVENTHOOK foregroundHook_{ nullptr };
	bool timerRunning_{ false };
	bool sceneActive_{ false };
	std::unique_ptr<KeySimBadge> badge_;
	bool btnDown_[3]{ false, false, false };
	ULONGLONG btnDownAt_[3]{ 0, 0, 0 };
	int scrollDir_{ 0 };
	ULONGLONG scrollAt_{ 0 };
	ULONGLONG lastMoveFollowMs_{ 0 };
	RECT avoidRect_{ 0, 0, 0, 0 };
	bool hasAvoid_{ false };
	ULONGLONG lastBadgePaintMs_{ 0 };
	bool idleTrimDone_{ false };
};
