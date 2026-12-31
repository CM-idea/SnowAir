#pragma once
#include <include/Ling.h>
#include <vector>

class App
{
	public:
		~App();
		static void init();
		// App 构造（托盘/热键/ready）完成后调用：把环境快照与 Setting 的清理/迁移/备份
		// 移出启动关键路径，改由后台线程/事件循环延后执行。
		static void startDeferredStartup();
		// 消息循环退出后、Ling::dispose 之前调用：单例和窗口对象里存着 WinRT / D2D 对象
		//（配置和语言为 JsonObject，贴图窗口持有位图与画刷）。进程退出后执行静态析构时
		// CoUninitialize 已执行完毕，析构中的 Release 调用作用于已销毁的对象 ——
		// 表现为读取访问权限冲突
		static void dispose();
		static App* get();
		// 以管理员身份重新启动（runas 拉起提权新实例，本进程退出）。
		// 用户取消 UAC 时返回 false 且不退出。
		static bool restartAsAdmin();
		// 以当前权限重新启动（导入配置后使用）：先拉起新实例，本进程随即退出
		static bool restart();
		void takeScreenShot(int x, int y, int w, int h,ID2D1Bitmap1** img);
		// 由 BGRA 缓冲（top-down，w*4*h）在 **UI 线程**建 D2D 位图。
		// 抓屏的 GDI 部分（BitBlt+GetDIBits，整屏分辨率下要几十~几百毫秒）可放到工作线程做，
		// 只有这一步的 CreateBitmap 必须在 UI 线程执行，以避免在热键回调中长时间阻塞 UI 线程
		//（否则系统会短暂显示"忙"光标）。
		static void createBitmapFromBGRA(int w, int h, const std::vector<BYTE>& data, ID2D1Bitmap1** img);
		std::tuple<int, int, int, int> getScreenArea();
		// 把窗口从屏幕捕获里摘出去：它在屏幕上照常显示、照常能点，但录屏和抓屏都拿不到它。
		// 录屏工具条压在录制区内部时（全屏录制必然如此）靠这个才不会被录进去。
		// MP4 走的 DXGI 桌面复制和 GIF 走的 BitBlt 抓屏都认这个标记（后者实测验证过）。
		// 需要 Windows 10 2004（build 19041）及以上；更早的系统由实现自行判断并跳过，退回"仍会被录进画面"的行为。该调用在旧系统上不会失败，详见实现处的说明。
		// 只适合小窗口：铺满整屏的窗口一旦被涂黑（老系统）就是整段录像全黑，
		// 这类窗口的正确做法是"不在录制区域内绘制内容"，而不是依赖该标记
		static void excludeFromCapture(HWND hwnd);
		// 当前系统是否支持 WDA_EXCLUDEFROMCAPTURE（抓图前据此决定要不要退回 hide/show）
		static bool supportsCaptureExclusion();
		// 取消 excludeFromCapture（长截图结束后恢复）
		static void clearCaptureExclusion(HWND hwnd);
		// 静默整屏截图（托盘「截取全屏」）：不建任何窗口，抓整个虚拟桌面 →
		// 按「全屏截图文件名格式」存到 图片\SnowAir → 复制到剪贴板（勾了"以文件形式复制"就复制文件）
		// → 记一条截图历史。全程无 UI，失败时什么也不做。
	void captureFullScreenSilent(bool simulated = false);
	// 静默截取「当前前台窗口」（全局热键「截取焦点窗口」）：取前台窗口的扩展边框抓图 →
	// 打开「保存窗口名」时按固定的「焦点窗口_<时间>」、否则按「手动保存文件名格式」
	// 存到 图片\SnowAir → 复制到剪贴板 → 记一条截图历史。全程无 UI。
	void captureFocusedWindowSilent(bool simulated = false);
	// 静默「重复截图」（全局热键）：按上次记住的选区（屏幕坐标）再抓一次 →
	// 复制到剪贴板 + 记一条历史。没有记录时什么都不做。
	void captureLastRegionSilent(bool simulated = false);
	// 所有贴图 / 贴屏都关掉之后调用：延迟一小会儿把只服务它们的资源（OCR / 离线翻译
	// 引擎、D2D 设备、已空闲的工作集）还给系统；这期间又贴了新东西就取消这次回收。
	// delayMs<=0 时使用实现里的默认 1200ms；剪贴板浮层刚关时用更长的“热”时间。
	static void scheduleIdleRelease(int delayMs = 0);
private:
		App();
};
