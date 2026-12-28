#pragma once
#include <windows.h>
#include <memory>

class KeySimBadge;

// 「鼠标状态模拟」的常驻控制器。
// 它用一个消息专用窗口的 16ms 定时器和独立低级鼠标钩子驱动光标旁图标：
//   · 全局开启：不需要 WinCap 会话也一直显示；
//   · 场景开启：由 WinCap 在进入演示画布 / 录屏模式时通过 setSceneActive(true) 打开；
//   · 关闭：停表、摘钩并销毁图标窗口。
// 全局模式同时查询 WinCap 当前的截图放大镜矩形，让图标换到不会挡镜头的角落。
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
	// 录屏采集线程真正在取帧时为 true：图标窗口切回普通可捕获，由系统合成自然录进成片。
	// 暂停、录完、关闭后为 false，恢复“截图完全不可见”。
	void setRecordingCapture(bool active);
	// 截图取像素期间强制排除图标（包括正在录屏时触发的截图）。只改显示亲和性，不隐藏窗口，
	// UI 线程调用；可嵌套，全部结束后恢复为录屏所要求的状态。
	void beginCaptureExclusion();
	void endCaptureExclusion();

private:
	KeySimManager() = default;
	~KeySimManager() = default;
	KeySimManager(const KeySimManager&) = delete;
	KeySimManager& operator=(const KeySimManager&) = delete;

	bool wantActive() const;
	bool ensureHost();
	void refreshRunning();
	void tick(const POINT* hookCursor = nullptr);
	void applyCaptureAffinity();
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
	bool recordingCapture_{ false };
	int captureRefs_{ 0 };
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

// 截图抓屏（全屏 / 焦点窗口 / 重复截图 / 长截图 / 截图底图）用的 RAII 守卫：
// 只改变图标的捕获亲和性，不改变其可见性；作用域结束恢复为录屏所需状态或排除状态。
class KeySimCaptureGuard
{
public:
	KeySimCaptureGuard() { KeySimManager::get().beginCaptureExclusion(); }
	~KeySimCaptureGuard() { KeySimManager::get().endCaptureExclusion(); }
	KeySimCaptureGuard(const KeySimCaptureGuard&) = delete;
	KeySimCaptureGuard& operator=(const KeySimCaptureGuard&) = delete;
};
