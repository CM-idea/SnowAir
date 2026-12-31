#include "pch.h"
#include "HotkeyHook.h"
#include <atomic>

namespace
{
	constexpr const wchar_t* kHookClass{ L"SnowAirHotkeyHook" };
	constexpr UINT kMsgFire{ WM_APP + 0x422 };
	constexpr UINT kMsgCapture{ WM_APP + 0x423 };
	constexpr UINT kMsgCopyAttempt{ WM_APP + 0x424 };
	constexpr UINT kModifierMask{ MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN };
	// 低级钩子重装的节奏。Windows 按「最后安装的先调用」排序，所以前台切换后的一小段时间
	// 要高频重装（和抢占型工具在焦点落定后补装钩子的窗口对齐），其余时间低频兜底即可。
	constexpr UINT kRearmPeriodMs{ 100 };
	constexpr UINT kRearmSettleMs{ 25 };
	constexpr ULONGLONG kRearmSettleWindowMs{ 800 };

	// 钩子线程独占的可变状态（mods/key/按键边沿）。回调不放这里 —— 回调由 UI 线程持有，
	// 避免钩子线程与 UI 线程同时碰同一个对象。
	struct HookBinding
	{
		UINT mods{ 0 };
		UINT key{ 0 };
		// 「窗口内按键」：命中后还要问一次 g_windowAllow，为假就当没绑（不吞键）
		bool scoped{ false };
		// 「会话临时绑定」（Scope::Global 的系统按键）：命中后问一次 g_sessionAllow
		bool sessionScoped{ false };
		// 全局热键与 RegisterHotKey 口径一致：修饰键必须完全一致（多按一个不算命中）。
		// 会话 / 窗口绑定沿用「修饰键齐备即可」的旧语义。
		bool exactMods{ false };
		bool keyDown{ false };    // 主键已按下：长按只触发一次
		bool swallowUp{ false };  // 这一次抬起也需要消费
		// 纯修饰键绑定：连续按两次才触发（不吞键，避免破坏 Ctrl+C 等组合）
		bool doubleTap{ false };
		bool tapArmed{ false };
		ULONGLONG lastTap{ 0 };
	};

	HWND g_wnd{ nullptr };            // UI 线程上的隐藏窗口：钩子线程 Post 到这里，回调在 UI 线程跑
	HANDLE g_thread{ nullptr };
	DWORD  g_tid{ 0 };
	HANDLE g_ready{ nullptr };
	// 下面这些只被钩子线程读写（setBindings/uninstall 在起停前后设置，天然有先后）
	// —— 延迟 Win（有 Win 组合热键时整条接管）——
	// Win 键有两份状态：物理上的（用户手指）和系统眼里的（SendInput 之后的键状态）。
	// 不变量：**每次由我们补发的 Win 按下，必须恰好对应一次补发的 Win 抬起**。
	// 之前用两个 bool（扣着 / 是否命中）表达，漏掉了"已经替系统按下去了"这一态 ——
	// 非本程序的 Win 组合（Win+E / Win+R）放行后系统按着 Win，松手却不再补抬起，
	// 于是 Win 卡在按下：之后按任何键都触发 Win 快捷键，直到再点一下 Win 才恢复（议题 #191）。
	// 用一个显式状态机把这份状态收拢，任何路径都只能从一处改状态。
	enum class WinKeyState
	{
		Idle,       // 物理与系统都认为 Win 没按下
		Deferred,   // 物理按下被我们扣住，系统还不知道（命中本程序的 Win 组合时整条吞掉）
		Forwarded,  // 已经替系统补发过 Win 按下（放行 Win+E 这类别人的组合）→ 松手必须补抬起
	};
	std::atomic<bool> g_winDeferredOn{ false }; // UI 线程写：是否启用延迟 Win
	std::atomic<bool> g_winDown{ false };       // Win 真实物理按下（面板重装钩子时恢复修饰键用）
	WinKeyState g_winState{ WinKeyState::Idle };
	bool g_winUsed{ false };      // 只在 Deferred 下有意义：这次 Win 期间命中了我们的组合
	HHOOK g_hook{ nullptr };
	bool g_hookOk{ false };
	// 钩子线程独占：重装定时器与「高频落定窗口」的截止时刻（GetTickCount64）。
	UINT_PTR g_rearmTimer{ 0 };
	ULONGLONG g_settleUntil{ 0 };
	UINT g_liveMods{ 0 };             // 当前物理按下的修饰键
	std::vector<HookBinding> g_bindings;
	// 回调表：只在 UI 线程读（hookWndProc），setBindings 里一次性整体替换
	std::vector<std::function<void()>> g_callbacks;
	// 「窗口内按键」：会话窗口的无修饰键命令键（`、1~9、W/Q/F…）。中文输入法直接吃掉这些键，
	// 窗口拿不到 WM_KEYDOWN，只能回到钩子上按物理键位判定；g_windowAllow 决定这一刻让不让吞。
	std::vector<HotkeyHook::Binding> g_window;
	std::function<bool()> g_windowAllow;
	std::vector<HotkeyHook::Binding> g_session;
	std::function<bool()> g_sessionAllow;
	// 低位级钩子看到的注入按键（按下）时间：vk -> GetTickCount64。供前台窗口丢弃被其他程序
	// 注入且路由到 SnowAir 的命令键；只要够 UI 线程取一次消息即可，250ms 是保守上限。
	std::atomic<ULONGLONG> g_injectedKeyDown[256]{};
	// 绑定换代号：换代前 Post 出去、换代后才到 UI 线程的旧 kMsgFire 一律丢弃
	std::atomic<unsigned> g_generation{ 0 };
	// 本钩子线程**装钩子那一刻**的代号。thread_local：hookProc 与 hookThread 跑的同一个线程。
	// 它有两个用处：① 换代后仍活着的旧线程能发现自己过期了，自卸自退，不会按新一轮的绑定索引
	// 把动作派发错；② 它 Post 出去的 kMsgFire 带着旧代号，UI 线程那边天然丢弃。
	thread_local unsigned t_gen{ 0 };

	// —— 录制模式 ——
	// g_capturing 同时被钩子线程（读）和 UI 线程（写）访问；g_captureCb 只在 UI 线程读写。
	// g_captureGen 用来丢弃"上一次录制残留"的按键消息。
	std::atomic<bool> g_capturing{ false };
	std::atomic<unsigned> g_captureGen{ 0 };
	HotkeyHook::CaptureCallback g_captureCb;
	// Ctrl+C 观察（资源管理器选区兜底）：只观察不吞键。回调只在 UI 线程跑。
	HotkeyHook::CopyAttemptCallback g_copyAttemptCb;
	std::atomic<bool> g_copyAttemptOn{ false };
	bool g_copyKeyDown{ false };   // 钩子线程独占：按住 Ctrl+C 的自动重复只报一次

	// 与 Ling::App::regHotKey 同一套键名解析口径，且**不要求带修饰键**：
	// 只挡 keyCode == 0。F1、` 等裸键（三条临时全局键即为此形态）必须能被装进钩子，
	// 否则会话绑定整条失效。
	bool parseChord(const std::wstring& s, UINT& mods, UINT& key)
	{
		mods = 0;
		key = 0;
		std::wstring lower = s;
		std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
		for (auto& part : Ling::Util::splitStr(lower, L'+')) {
			if (part == L"ctrl") mods |= MOD_CONTROL;
			else if (part == L"alt") mods |= MOD_ALT;
			else if (part == L"shift") mods |= MOD_SHIFT;
			else if (part == L"win" || part == L"lwin" || part == L"rwin") mods |= MOD_WIN;
			else key = Ling::Util::strToKey(part);
		}
		// 纯修饰键（Ctrl / Alt / Shift）也允许：作为"连按两次"的观察式绑定
		return key != 0 || mods != 0;
	}

	UINT modBit(DWORD vk)
	{
		switch (vk) {
		case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: return MOD_CONTROL;
		case VK_MENU: case VK_LMENU: case VK_RMENU: return MOD_ALT;
		case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: return MOD_SHIFT;
		case VK_LWIN: case VK_RWIN: return MOD_WIN;
		default: return 0;
		}
	}

	// 低级钩子报的是左右键码（VK_LCONTROL / VK_RCONTROL…），录制回调统一成通用修饰键，
	// 与设置页 keyToStr 的口径对齐
	UINT normMod(DWORD vk)
	{
		switch (vk) {
		case VK_LCONTROL: case VK_RCONTROL: return VK_CONTROL;
		case VK_LMENU: case VK_RMENU: return VK_MENU;
		case VK_LSHIFT: case VK_RSHIFT: return VK_SHIFT;
		default: return (UINT)vk;
		}
	}

	// 把 Win 的按下/抬起补发给系统（注入事件带 LLKHF_INJECTED，本钩子会忽略它们）
	void injectWin(bool up)
	{
		INPUT in{};
		in.type = INPUT_KEYBOARD;
		in.ki.wVk = VK_LWIN;
		// 同时带扫描码：只填 wVk 时部分系统组合/Shell 的 Win 状态跟踪会认不出这是一次
		// 真正的 Win 事件（录音/截图类的 Win 组合尤其明显），抬起后 Win 可能还卡着。
		in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(VK_LWIN, MAPVK_VK_TO_VSC));
		in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
		SendInput(1, &in, sizeof(INPUT));
	}

	// 补发一个无含义的掩码键：0xE8 未分配，前台程序不会对它做任何事，但足以让系统
	// 认为「Ctrl/Alt + Shift 之间按过别的键」，松手时不再切换输入法/键盘布局。
	// 注入事件带 LLKHF_INJECTED，本钩子会跳过它，不会绕回来。
	void injectMaskKey()
	{
		INPUT in[2]{};
		in[0].type = INPUT_KEYBOARD;
		in[0].ki.wVk = 0xE8;
		in[1].type = INPUT_KEYBOARD;
		in[1].ki.wVk = 0xE8;
		in[1].ki.dwFlags = KEYEVENTF_KEYUP;
		SendInput(2, in, sizeof(INPUT));
	}

	// 收尾：如果系统那边正按着我们补发的 Win，补回抬起并把状态归零。
	// 幂等 —— 只有 Forwarded 才发事件，任何路径都可以放心调用（钩子重建 / 卸载 / 重新按下）。
	void releaseForwardedWin()
	{
		if (g_winState != WinKeyState::Forwarded) return;
		injectWin(true);
		g_winState = WinKeyState::Idle;
	}

	LRESULT CALLBACK hookProc(int code, WPARAM wp, LPARAM lp)
	{
		if (code != HC_ACTION) return CallNextHookEx(nullptr, code, wp, lp);
		// 自己这一代已经作废（上一轮没退干净的钩子线程）：
		// 先把自己卸掉再退出，绝不留着继续吞按键 —— 否则会出现「按键被吃掉、但什么动作都没有」，
		// 而且它会拿新一轮的绑定表按旧索引派发，动作会串。
		if (t_gen != g_generation.load(std::memory_order_relaxed)) {
			PostThreadMessageW(GetCurrentThreadId(), WM_QUIT, 0, 0);
			return CallNextHookEx(nullptr, code, wp, lp);
		}
		auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);
		const bool up = (kb->flags & LLKHF_UP) != 0;
		if (kb->flags & LLKHF_INJECTED) {
			// 不参与 SnowAir 的全局热键匹配（免得绕回来），但记下按下时间：
			// 注入的 Ctrl+C/Enter 仍会作为普通 WM_KEYDOWN 到达前台截图窗口，
			// WinCap::onKey 用 consumeInjectedKey 把它们和真实用户按键区分开。
			if (!up && kb->vkCode < 256)
				g_injectedKeyDown[kb->vkCode].store(GetTickCount64(), std::memory_order_relaxed);
			return CallNextHookEx(nullptr, code, wp, lp);
		}
		// 录制模式：消费所有按键，包括已被其他进程注册的全局热键。
		// 否则设置页等待按键时，该组合会在系统热键分发阶段被消费，设置窗口收不到 WM_KEYDOWN。
		if (g_capturing.load(std::memory_order_relaxed)) {
			if (const UINT bit = modBit(kb->vkCode)) {
				if (up) g_liveMods &= ~bit; else g_liveMods |= bit;
			}
			// 修饰键状态必须随消息一起带过去：这些键被钩子吞掉后，UI 线程再查
			// GetAsyncKeyState 已经查不到（物理按键的状态更新在钩子返回之后）。
			// vk 放低 16 位，mods 放高 16 位。
			if (g_wnd) PostMessageW(g_wnd, kMsgCapture,
				(WPARAM)(normMod(kb->vkCode) | (g_liveMods << 16)), up ? 1 : 0);
			return 1;
		}
		if (const UINT bit = modBit(kb->vkCode)) {
			// 记录 Win 的真实物理状态（给面板重装钩子时恢复修饰键用）
			if (bit == MOD_WIN) g_winDown.store(!up, std::memory_order_relaxed);
			// Win 的抬起：本进程的 Win 热键（Deferred + g_winUsed）仍然连抬起一起吞掉，
			// 否则系统会在松手时弹出开始菜单；已经放行给系统的组合（Forwarded）则
			// 把物理抬起也交出去，避免补发抬起失败/被忽略时 Win 卡在按下。
			if (bit == MOD_WIN && g_winDeferredOn.load(std::memory_order_relaxed)) {
				g_liveMods &= ~bit;
				if (up) {
					// 松手：按状态决定补什么。不变量在这里兑现 ——
					// Forwarded 一定要补回抬起（系统按着），Deferred 只有"单按 Win"才补一对。
					switch (g_winState) {
					case WinKeyState::Forwarded:
						releaseForwardedWin();
						// 系统已经通过补发的 Win down 看到了这次组合；物理抬起也放过去。
						// 补发抬起如果被新前台 / Shell 忽略，只吞物理抬起会把 Win 卡在按下
						// （Win+I 打开设置、Win+Shift+S 打开截图工具后最容易复现）。
						g_winUsed = false;
						return CallNextHookEx(nullptr, code, wp, lp);
					case WinKeyState::Deferred:
						// 命中过组合 → 什么都不补（不弹菜单）；只按了 Win → 补发按下+抬起，开始菜单照常
						if (!g_winUsed) { injectWin(false); injectWin(true); }
						g_winState = WinKeyState::Idle;
						g_winUsed = false;
						return 1;
					case WinKeyState::Idle:
					default:
						// 没见过这次按下（钩子刚重建 / 上一次抬起丢了）：维持原来的吞掉逻辑。
						// 这里不能随便放行：如果系统在钩子重建前看到过 Win 按下，会把抬起
						// 当成一次普通 Win 松手而弹出开始菜单。
						g_winUsed = false;
						return 1;
					}
				}
				// 按下：上一次的 Forwarded 还没等到抬起就把状态弄丢了，先补抬起再重新扣住
				releaseForwardedWin();
				g_liveMods |= bit;
				g_winState = WinKeyState::Deferred;
				g_winUsed = false;
				return 1;
			}
			else if (up) g_liveMods &= ~bit;
			else g_liveMods |= bit;
			// 纯修饰键双击绑定：只观察，不吞键。任何普通键按下都会清掉"第一下"，
			// 这样 Ctrl+C、Ctrl+V 这类组合不会误判成双击 Ctrl。
			const unsigned gen = t_gen;
			for (size_t i = 0; i < g_bindings.size(); ++i) {
				auto& b = g_bindings[i];
				if (!b.doubleTap || b.mods != bit) continue;
				if (up) { b.keyDown = false; continue; }
				if (b.keyDown) continue;   // 长按重复
				b.keyDown = true;
				const ULONGLONG now = GetTickCount64();
				if (b.tapArmed && now - b.lastTap <= 450) {
					b.tapArmed = false;
					if (g_wnd && PostMessageW(g_wnd, kMsgFire, (WPARAM)i, (LPARAM)gen))
						b.tapArmed = false;
				}
				else {
					b.tapArmed = true;
					b.lastTap = now;
				}
			}
			return CallNextHookEx(nullptr, code, wp, lp);
		}
		// 普通键打断"双击修饰键"的第一下
		if (!up) {
			for (auto& b : g_bindings) if (b.doubleTap) b.tapArmed = false;
		}
		// 扣着 Win 时来了别的键：先看它是不是我们的 Win 组合。
		// 命中 → 交给下面的绑定匹配（它会吞主键），并标记"这次 Win 已用掉"；
		// 没命中 → 立刻把 Win 补发回去再放行，Win+E 这类系统组合不受影响。
		// 注意这里只从 Deferred 迁移一次：一旦 Forwarded，后面的键直接交给系统，
		// 不再重复补发按下（重复补发只会让"按下/抬起"配不成对）。
		if (!up && g_winState == WinKeyState::Deferred) {
			const UINT vk = kb->vkCode;
			bool match = false;
			for (const auto& b : g_bindings) {
				if (b.key == vk && (b.mods & MOD_WIN)) { match = true; break; }
			}
			if (!match) {
				injectWin(false);                 // 替系统按下，这个组合照常生效
				g_winState = WinKeyState::Forwarded;
				g_winUsed = false;
			}
			else {
				g_winUsed = true;
			}
		}
		// 代号取本线程装钩子那一刻的快照。读全局的话，一个没退干净的旧线程会冒充成
		// 新一代去派发，动作就串了（按 F1 却去录音、按贴图却去截图）。
		const unsigned gen = t_gen;
		bool swallowed = false;
		for (size_t i = 0; i < g_bindings.size(); ++i) {
			auto& b = g_bindings[i];
			if (b.key != kb->vkCode) continue;
			if (b.sessionScoped && g_sessionAllow && !g_sessionAllow()) continue;
			// 窗口内按键：会话窗口不在前台、或正在输入文字时当作没有这条绑定 —— 按键原样放行
			if (b.scoped && !(g_windowAllow && g_windowAllow())) continue;
			if (!up) {
				// 按下：全局热键要求修饰键与注册口径完全一致（F1 不能把 Shift+F1 也吞掉），
				// 会话 / 窗口绑定沿用「mods 齐备即可」。
				const UINT mods = g_liveMods & kModifierMask;
				if (b.exactMods ? mods != b.mods : (mods & b.mods) != b.mods) continue;
				// 按住不放：这一次只吞掉重复，不再触发（长按一次只算一次）
				if (b.keyDown) { swallowed = true; break; }
				// 没人接这一枪（消息窗已销毁 / 投递失败）：**别吞键**。
				// 吞了就是"按了没反应、连前台程序都收不到"，比不触发更难查。
				if (!g_wnd || !PostMessageW(g_wnd, kMsgFire, (WPARAM)i, (LPARAM)gen)) {
					b.keyDown = false;
					b.swallowUp = false;
					break;
				}
				b.keyDown = true;
				b.swallowUp = true;
				swallowed = true;
				// 主键被吞后，系统只看到 Ctrl+Shift（或 Alt+Shift）按下又松开 → 会切输入法。
				// 补一个掩码键，打断系统的「没有其它按键」判断。
				if ((g_liveMods & MOD_SHIFT) && (g_liveMods & (MOD_CONTROL | MOD_ALT)))
					injectMaskKey();
			}
			else {
				// 抬起：只按主键匹配 —— 用户先松修饰键再松主键时，此刻 g_liveMods 已经变了，
				// 再拿组合去匹配会匹配不到，于是"该吞的抬起"漏出去
				if (!b.keyDown) continue;
				b.keyDown = false;
				if (b.swallowUp) {
					b.swallowUp = false;
					swallowed = true;
				}
			}
			break;
		}
		// 资源管理器/桌面在选区含「此电脑」等虚拟项时会禁用复制，Ctrl+C 不写剪贴板。
		// 这里只把按下的时刻和按键前的剪贴板序号交给 UI 线程，由它读选区决定是否兜底；
		// 不消费 Ctrl+C，所有能正常复制的场景仍由资源管理器自己完成。
		if (kb->vkCode == 'C') {
			if (up) {
				g_copyKeyDown = false;
			}
			else if (!swallowed && !g_copyKeyDown
				&& (g_liveMods & kModifierMask) == MOD_CONTROL
				&& g_copyAttemptOn.load(std::memory_order_relaxed) && g_wnd) {
				g_copyKeyDown = true;
				PostMessageW(g_wnd, kMsgCopyAttempt,
					static_cast<WPARAM>(GetClipboardSequenceNumber()), 0);
			}
		}
		return swallowed ? 1 : CallNextHookEx(nullptr, code, wp, lp);
	}

	// 装一个新钩子、再卸掉旧的：新钩子成功后才动旧的，安装失败时原钩子仍在。
	// 两次调用都在钩子线程内，期间线程不在消息泵里，不会有按键回调插进来。
	bool renewHook()
	{
		HHOOK next = SetWindowsHookExW(WH_KEYBOARD_LL, hookProc, GetModuleHandleW(nullptr), 0);
		if (!next) return false;
		HHOOK old = g_hook;
		g_hook = next;
		g_hookOk = true;
		if (old) UnhookWindowsHookEx(old);
		return true;
	}

	void setRearmTimer(UINT ms)
	{
		if (g_rearmTimer) {
			KillTimer(nullptr, g_rearmTimer);
			g_rearmTimer = 0;
		}
		g_rearmTimer = SetTimer(nullptr, 0, ms, nullptr);
	}

	// 前台切换事件由钩子线程自己的消息泵分发过来：立刻重装一次，并把节奏切到高频。
	// 抢占型工具通常会在焦点落定后补装钩子，这段时间我们跟着重装才能排回链头。
	void CALLBACK onForegroundRearm(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD)
	{
		g_settleUntil = GetTickCount64() + kRearmSettleWindowMs;
		renewHook();
		setRearmTimer(kRearmSettleMs);
	}

	DWORD WINAPI hookThread(LPVOID)
	{
		// 先把消息队列建出来，PostThreadMessage(WM_QUIT) 才不会失败
		MSG msg{};
		PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
		// 本线程装的是哪一代：之后它 Post 的每一条 kMsgFire 都带这个代号
		t_gen = g_generation.load(std::memory_order_relaxed);
		g_hook = nullptr;
		g_hookOk = false;
		g_copyKeyDown = false;
		if (!renewHook()) {
			if (g_ready) SetEvent(g_ready);
			return 0;
		}
		// 前台切换通知：用来在别人重装钩子之后及时把我们的钩子再排到链头。
		// 自己进程的窗口激活也要算（会话窗口前置时别的工具同样会重装钩子来抢链头）。
		const HWINEVENTHOOK fgEvent = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
			nullptr, onForegroundRearm, 0, 0, WINEVENT_OUTOFCONTEXT);
		// 启动后也先高频落定一小会儿：同机另一个工具可能恰好在这时后启动
		g_settleUntil = GetTickCount64() + kRearmSettleWindowMs;
		setRearmTimer(kRearmSettleMs);
		if (g_ready) SetEvent(g_ready);
		while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
			if (msg.message == WM_TIMER && msg.hwnd == nullptr && (UINT_PTR)msg.wParam == g_rearmTimer) {
				renewHook();
				const bool settling = GetTickCount64() < g_settleUntil;
				setRearmTimer(settling ? kRearmSettleMs : kRearmPeriodMs);
				continue;
			}
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		if (g_rearmTimer) {
			KillTimer(nullptr, g_rearmTimer);
			g_rearmTimer = 0;
		}
		if (fgEvent) UnhookWinEvent(fgEvent);
		// 只卸载**自身安装的钩子**。此前这里写的是 UnhookWindowsHookEx(g_hook)：
		// 万一本线程退出慢了（WaitForSingleObject 超时后 UI 线程已经重建了新钩子），
		// 它会把新一轮的钩子一并拆除 —— 表现为热键突然全部失效，且 g_thread 仍然存在，
		// 再也不会重装。现在只卸载自身安装的钩子，不会影响其他钩子。
		if (g_hook) {
			UnhookWindowsHookEx(g_hook);
			g_hook = nullptr;
		}
		g_hookOk = false;
		return 0;
	}

	LRESULT CALLBACK hookWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
	{
		if (msg == kMsgCapture) {
			const unsigned gen = g_captureGen.load(std::memory_order_relaxed);
			auto cb = g_captureCb;
			const UINT vk = (UINT)wp & 0xFFFF;
			const UINT mods = (UINT)wp >> 16;
			const bool up = lp != 0;
			// 延后一拍再回调：回调里会 endCapture()（可能拆掉本窗口和钩子线程），
			// 不能在窗口过程里同步拆自己。
			if (auto* app = Ling::App::get()) {
				app->dq.TryEnqueue([cb, vk, up, mods, gen]() {
					if (!g_capturing.load(std::memory_order_relaxed)) return;
					if (gen != g_captureGen.load(std::memory_order_relaxed)) return;
					if (cb) cb(vk, up, mods);
				});
			}
			else if (cb) {
				cb(vk, up, mods);
			}
			return 0;
		}
		if (msg == kMsgFire) {
			// 换代前的旧消息直接丢；否则按索引回调（索引在 setBindings 时与回调表一起换）
			if ((unsigned)lp == g_generation.load(std::memory_order_relaxed)) {
				const size_t idx = (size_t)wp;
				// 必须先把闭包**拷贝**出来再调用：回调内部可能触发钩子重装（例如「开始/暂停录制」
				// 经 startRecord → syncGlobalCommandKeys → setSessionBindings），那一步会整体替换
				// g_callbacks —— 若直接写 g_callbacks[idx]()，等于在执行期间析构该闭包自身
				//（其捕获的 wstring 随之释放），构成 use-after-free。
				std::function<void()> cb;
				if (idx < g_callbacks.size()) cb = g_callbacks[idx];
				if (cb) cb();
			}
			return 0;
		}
		if (msg == kMsgCopyAttempt) {
			auto cb = g_copyAttemptCb;
			if (cb) cb(static_cast<DWORD>(wp));
			return 0;
		}
		return DefWindowProcW(hwnd, msg, wp, lp);
	}

	bool ensureWindow()
	{
		if (g_wnd) return true;
		static bool registered = false;
		if (!registered) {
			WNDCLASSEXW wc{ sizeof(wc) };
			wc.lpfnWndProc = hookWndProc;
			wc.hInstance = GetModuleHandleW(nullptr);
			wc.lpszClassName = kHookClass;
			registered = RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
			if (!registered) return false;
		}
		g_wnd = CreateWindowExW(0, kHookClass, L"", 0, 0, 0, 0, 0,
			HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
		return g_wnd != nullptr;
	}
	// 主绑定（全局热键那侧给的）与会话临时绑定：只在 UI 线程读写。
	// uninstall() 只清"已装进钩子的"那份，这两份列表要留着，好在下一次 installMerged() 里合并。
	std::vector<HotkeyHook::Binding> g_main;

	// 起钩子线程（已起则直接返回）；返回钩子是否真的装上
	bool startHookThread()
	{
		if (g_thread) return g_hookOk;
		if (!ensureWindow()) return false;
		g_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		g_thread = CreateThread(nullptr, 0, hookThread, nullptr, 0, &g_tid);
		if (!g_thread) {
			if (g_ready) { CloseHandle(g_ready); g_ready = nullptr; }
			return false;
		}
		if (g_ready) {
			WaitForSingleObject(g_ready, 500);
			CloseHandle(g_ready);
			g_ready = nullptr;
		}
		return g_hookOk;
	}

	void installMerged()
	{
		HotkeyHook::uninstall();
		std::vector<HookBinding> parsed;
		std::vector<std::function<void()>> callbacks;
		auto add = [&](const std::vector<HotkeyHook::Binding>& src, bool scoped,
			bool sessionScoped = false, bool exactMods = false) {
			for (const auto& b : src) {
				HookBinding hb;
				if (!parseChord(b.chord, hb.mods, hb.key)) continue;
				hb.exactMods = exactMods;
				hb.doubleTap = hb.key == 0
					&& (hb.mods == MOD_CONTROL || hb.mods == MOD_ALT || hb.mods == MOD_SHIFT);
				hb.scoped = scoped;
				hb.sessionScoped = sessionScoped;
				parsed.push_back(hb);
				callbacks.push_back(b.onFire);
			}
		};
		// 窗口内按键最前：它们只在会话窗口聚焦时生效，且带 allow 闸门，不会抢别人的键
		add(g_window, true);
		// 会话绑定在前：录屏时的 F1 必须先归"开始/暂停录制"，不能被全局热键的"区域截图"截走
		add(g_session, false, true);
		add(g_main, false, false, true);
		if (parsed.empty() && !g_copyAttemptOn.load(std::memory_order_relaxed)) return;

		g_liveMods = 0;
		// 先换代、再换表：这时若上一轮的钩子线程还活着，它下一次按键就会看到代号不符、
		// 自己卸钩退出；否则它可能正按旧索引读这张表，读到一半被换掉（UB）。
		g_generation.fetch_add(1, std::memory_order_relaxed);
		g_bindings = std::move(parsed);
		g_callbacks = std::move(callbacks);

		// 钩子未安装成功：不留"看似已安装但无效"的状态（重试定时器仍在运行，会继续尝试 RegisterHotKey）
		if (!startHookThread()) HotkeyHook::uninstall();
	}
}

namespace HotkeyHook
{
	void setBindings(std::vector<Binding> bindings)
	{
		g_main = std::move(bindings);
		installMerged();
	}

	void setCopyAttemptObserver(CopyAttemptCallback cb)
	{
		g_copyAttemptCb = std::move(cb);
		const bool on = static_cast<bool>(g_copyAttemptCb);
		g_copyAttemptOn.store(on, std::memory_order_relaxed);
		if (g_thread) {
			if (!on && g_bindings.empty()) uninstall();
		}
		else if (on) {
			installMerged();
		}
	}

	void setSessionBindings(std::vector<Binding> bindings, std::function<bool()> allow)
	{
		g_session = std::move(bindings);
		g_sessionAllow = std::move(allow);
		installMerged();
	}

	void setWindowKeyBindings(std::vector<Binding> bindings, std::function<bool()> allow)
	{
		g_window = std::move(bindings);
		g_windowAllow = std::move(allow);
		installMerged();
	}

	void setWinDeferred(bool on)
	{
		g_winDeferredOn.store(on, std::memory_order_relaxed);
	}

	// 备用路径：钩子不可用时由系统 RegisterHotKey 直接分发 WM_HOTKEY，主键在钩子看到之前
	// 就被系统消费了。收到 WM_HOTKEY 时修饰键通常还按着，这里补一个掩码键，避免松手切输入法。
	// 可在任意线程调用；只有 Shift + Ctrl/Alt 同时按着才发。
	void maskLangToggle()
	{
		const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
		const bool ctrlAlt = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0
			|| (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
		if (shift && ctrlAlt) injectMaskKey();
	}

	bool winHeld()
	{
		return g_winDown.load(std::memory_order_relaxed);
	}

	void uninstall()
	{
		// 录制状态随钩子一起撤销：否则钩子下次重装后会一直处于消费所有按键的状态
		g_capturing.store(false, std::memory_order_relaxed);
		g_captureGen.fetch_add(1, std::memory_order_relaxed);
		g_captureCb = nullptr;
		if (g_thread) {
			if (g_tid) PostThreadMessageW(g_tid, WM_QUIT, 0, 0);
			WaitForSingleObject(g_thread, 1500);
			CloseHandle(g_thread);
			g_thread = nullptr;
			g_tid = 0;
		}
		// 钩子线程已退出：把「延迟 Win」状态收干净。
		// 若停在 Forwarded，系统那边还按着我们补发的 Win，必须先补回抬起；
		// 否则钩子重建后状态丢失，Win 就永远卡在按下（之后按任何键都触发 Win 快捷键）。
		releaseForwardedWin();
		// Deferred 也要归零：它表示"系统还没看到 Win 按下"，钩子线程退出后这个
		// 中间态没有意义；留着它，重建后按任意键会凭空补发一个 Win down（没有对应的
		// Win up），同样会把 Win 卡住。
		g_winState = WinKeyState::Idle;
		g_winUsed = false;
		g_winDown.store(false, std::memory_order_relaxed);
		// 换代：把还压在消息队列里的旧 kMsgFire 全部作废
		g_generation.fetch_add(1, std::memory_order_relaxed);
		g_bindings.clear();
		g_callbacks.clear();
		if (g_wnd) {
			DestroyWindow(g_wnd);
			g_wnd = nullptr;
		}
	}

	bool consumeInjectedKey(UINT vk)
	{
		if (vk >= 256) return false;
		const ULONGLONG tick = g_injectedKeyDown[vk].exchange(0, std::memory_order_relaxed);
		return tick != 0 && GetTickCount64() - tick <= 250;
	}

	void beginCapture(CaptureCallback cb)
	{
		g_captureCb = std::move(cb);
		g_captureGen.fetch_add(1, std::memory_order_relaxed);
		g_capturing.store(true, std::memory_order_relaxed);
		// 录制开始时全局热键刚被 suspendShortcutKeys() 摘掉，钩子线程通常停着，这里重新拉起；
		// 如果已有常驻绑定在兜底，直接复用同一条钩子（它一直在跟踪键状态，不能清零）。
		if (!g_thread) g_liveMods = 0;
		if (!startHookThread()) {
			g_capturing.store(false, std::memory_order_relaxed);
			g_captureCb = nullptr;
			uninstall();
		}
	}

	void endCapture()
	{
		if (!g_capturing.exchange(false, std::memory_order_relaxed)) return;
		g_captureGen.fetch_add(1, std::memory_order_relaxed);
		g_captureCb = nullptr;
		// 没有常驻绑定就把临时钩子线程一并收掉；有绑定则留着（录制结束后马上会重装）
		if (g_thread && g_bindings.empty()
			&& !g_copyAttemptOn.load(std::memory_order_relaxed)) uninstall();
	}

}
