#pragma once
#include <Windows.h>
#include <functional>
#include <string>
#include <vector>

// 全局热键兜底：RegisterHotKey 是"先注册先独占"的语义，没有可调优先级 —— 启动时若目标
// 组合已被其他进程注册，本次注册会直接失败且不产生任何提示，表现为该热键暂不生效。
// 这里提供兜底：注册失败时改用低级键盘钩子。钩子先于常规热键与加速键取得按键事件，
// 命中后即消费该事件，效果等同于该组合由本进程持有。
// 一个钩子线程同时承载多条组合键：命中哪条就回调哪条。
namespace HotkeyHook
{
	// 一条绑定。chord 形如 "Ctrl+Shift+A"，键名口径与 Ling::App::regHotKey 一致。
	struct Binding
	{
		std::wstring chord;
		std::function<void()> onFire;
	};

	// 用一组绑定整体替换当前钩子；列表为空（或键名全部解析失败）= 等价于 uninstall。
	// 回调都在 UI 线程上跑（内部收在钩子线程的按键，PostMessage 回 UI 线程再调）。
	void setBindings(std::vector<Binding> bindings);
	// 会话期间**临时追加**的绑定（「系统按键」里 Scope::Global 的那三条：开始/暂停录制、
	// 鼠标穿透、隐藏/显示工具栏）。只在对应会话期间存在，会话结束传空表即撤。
	// 实现上是与主绑定**合并**后整体重装 —— 同一条钩子，不另起一个。
	// 会话绑定**优先**匹配：录屏时 F1 为"开始/暂停录制"，不应被全局热键的"区域截图"截获。
	// allow 在钩子线程执行，返回 false 时会话绑定不生效、也不吞键。
	// 用于属性栏 / 画布文字编辑期间临时把按键交还给输入法。
	void setSessionBindings(std::vector<Binding> bindings, std::function<bool()> allow = {});
	// 「窗口内按键」：会话窗口的**无修饰键**系统按键（`、1~9、W/Q/F…）。
	// 中文输入法会把这些键直接吃掉，窗口收不到 WM_KEYDOWN（切到英文就正常）——
	// 这类键只能在低级钩子上按**物理键位**判定。allow 在钩子线程执行，必须瞬时、无锁，
	// 返回 false 时当作没绑定（不吞键，按键照常交给前台程序）。
	void setWindowKeyBindings(std::vector<Binding> bindings, std::function<bool()> allow);
	void uninstall();
	bool installed();
	// 划词翻译/自动化工具用 SendInput/keybd_event 注入的 Ctrl+C 等按键也会进入前台窗口的
	// 普通 WM_KEYDOWN；SnowAir 自己的命令表只应响应物理按键。低级钩子看到注入按键时记下时间，
	// UI 线程按 vk 消费一次（250ms 内有效），避免外部工具把截图直接“完成”。
	bool consumeInjectedKey(UINT vk);

	// 有「Win + 键」形式的全局热键时设为 true：这类组合必须由钩子整条接管。
	// 原因：RegisterHotKey 吞不掉 Win 键本身，松手时开始菜单照弹；而**只吞 Win 的抬起**
	// 又会让系统以为 Win 一直按着（后续按 W 变成 Win+W）。所以改成"先扣住 Win"：
	//   · Win 按下：吞掉（系统与其它程序都看不到它按下）
	//   · 命中我们的组合：连主键一起吞，Win 抬起也吞 —— 开始菜单不会弹，也不留残留状态
	//   · 没命中（Win+E 这类）：先补发 Win down 再放行主键；松手时补发 Win up，物理抬起也放行
	//     （前台切到系统设置 / 截图工具后，补发的抬起可能不被认，只吞物理抬起会把 Win 卡住）
	//   · 只按 Win 就松手：补发一个 Win 按下+抬起，开始菜单照常弹出
	void setWinDeferred(bool on);

	// 注册型热键（RegisterHotKey）的输入法切换防护：这些组合的主键在系统热键分发阶段
	// 就被消费，低级钩子的「吞键」分支走不到；这里把它们交给钩子，在物理按下时补一个
	// 掩码键（不吞键、不派发），和兜底型热键、系统按键共用同一套逻辑。
	void setMaskBindings(std::vector<std::wstring> chords);

	// 防止 Ctrl+Shift / Alt+Shift 类热键误触发系统「切换输入法/键盘布局」。
	// 系统在修饰键松开时，若期间没有看到任何其它键，就会切换输入语言；而热键的主键被
	// 消费掉后系统恰好看不到它。这里补发一个无含义的掩码键（vkE8 按下+抬起）打断判断。
	// 只有当前确实按着 Shift 且按着 Ctrl 或 Alt 时才发；可在任意线程调用。
	void maskLangToggle();

	// Win 键此刻是否物理按着（由钩子线程按真实事件维护；带 Win 热键时 Win 的按下会被钩子吞掉，
	// 面板重装键盘钩子时用它恢复修饰键状态，不能靠 GetAsyncKeyState）。
	bool winHeld();

	// —— 按键录制模式（设置页等待用户按键时）——
	// 录制期间使用一个临时低级键盘钩子接管键盘输入：按键在进入系统热键分发之前即被消费，
	// 再异步转交给 UI 线程。这样即使目标组合已被其他进程注册，也能被正常录制。
	// 回调在 UI 线程执行；vk 已把左右修饰键归一成 VK_CONTROL / VK_SHIFT / VK_MENU。
	// mods 是**钩子线程在按键发生那一刻**记下的修饰键状态（MOD_CONTROL/MOD_ALT/MOD_SHIFT/MOD_WIN）：
	// 钩子会把这些物理按键吞掉，GetAsyncKeyState 事后已经查不到它们，只能随事件一起带过来。
	using CaptureCallback = std::function<void(UINT vk, bool up, UINT mods)>;
	void beginCapture(CaptureCallback cb);
	void endCapture();
	bool capturing();
}
