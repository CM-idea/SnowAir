#include "pch.h"
#include "HotkeyHook.h"
#include <atomic>

namespace
{
	constexpr const wchar_t* kHookClass{ L"SnowAirHotkeyHook" };
	constexpr UINT kMsgFire{ WM_APP + 0x422 };
	constexpr UINT kMsgCapture{ WM_APP + 0x423 };

	// 钩子线程独占的可变状态（mods/key/按键边沿）。回调不放这里 —— 回调由 UI 线程持有，
	// 避免钩子线程与 UI 线程同时碰同一个对象。
	struct HookBinding
	{
		UINT mods{ 0 };
		UINT key{ 0 };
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
	std::atomic<bool> g_winDeferredOn{ false }; // UI 线程写：是否启用延迟 Win
	bool g_winHeld{ false };      // 钩子线程：Win 目前被我们扣着（系统没看到它按下）
	bool g_winUsed{ false };      // 钩子线程：这次 Win 期间命中了我们的组合
	HHOOK g_hook{ nullptr };
	bool g_hookOk{ false };
	UINT g_liveMods{ 0 };             // 当前物理按下的修饰键
	std::vector<HookBinding> g_bindings;
	// 回调表：只在 UI 线程读（hookWndProc），setBindings 里一次性整体替换
	std::vector<std::function<void()>> g_callbacks;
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
		in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
		SendInput(1, &in, sizeof(INPUT));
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
		// 自己合成的按键不参与匹配（免得绕回来）
		if (kb->flags & LLKHF_INJECTED) return CallNextHookEx(nullptr, code, wp, lp);
		const bool up = (kb->flags & LLKHF_UP) != 0;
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
			// Win 的抬起：本次组合如果是本进程的 Win 热键，就连抬起一起吞掉，
			// 否则系统会在松手时弹出开始菜单（快捷功能生效了，菜单也弹了）。
			if (bit == MOD_WIN && g_winDeferredOn.load(std::memory_order_relaxed)) {
				if (up) {
					g_liveMods &= ~bit;
					const bool wasHeld = g_winHeld;
					const bool used = g_winUsed;
					g_winHeld = false;
					g_winUsed = false;
					// 扣着的时候松手：命中过组合 → 什么都不补（不弹菜单）；
					// 只是单独按了 Win → 补发按下+抬起，开始菜单照常出来
					if (wasHeld && !used) { injectWin(false); injectWin(true); }
					return 1;
				}
				g_liveMods |= bit;
				g_winHeld = true;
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
		if (!up && g_winHeld) {
			const UINT vk = kb->vkCode;
			bool match = false;
			for (const auto& b : g_bindings) {
				if (b.key == vk && (b.mods & MOD_WIN)) { match = true; break; }
			}
			if (!match) {
				injectWin(false);
				g_winHeld = false;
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
			if (!up) {
				// 按下：要求修饰键齐备
				if ((g_liveMods & b.mods) != b.mods) continue;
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
		return swallowed ? 1 : CallNextHookEx(nullptr, code, wp, lp);
	}

	DWORD WINAPI hookThread(LPVOID)
	{
		// 先把消息队列建出来，PostThreadMessage(WM_QUIT) 才不会失败
		MSG msg{};
		PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
		HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, hookProc, GetModuleHandleW(nullptr), 0);
		g_hook = hook;
		g_hookOk = hook != nullptr;
		// 本线程装的是哪一代：之后它 Post 的每一条 kMsgFire 都带这个代号
		t_gen = g_generation.load(std::memory_order_relaxed);
		if (g_ready) SetEvent(g_ready);
		if (!hook) return 0;
		while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		// 只卸载**自身安装的钩子**。此前这里写的是 UnhookWindowsHookEx(g_hook)：
		// 万一本线程退出慢了（WaitForSingleObject 超时后 UI 线程已经重建了新钩子），
		// 它会把新一轮的钩子一并拆除 —— 表现为热键突然全部失效，且 g_thread 仍然存在，
		// 再也不会重装。现在只卸载自身安装的钩子，不会影响其他钩子。
		UnhookWindowsHookEx(hook);
		if (g_hook == hook) g_hook = nullptr;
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
	std::vector<HotkeyHook::Binding> g_session;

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
		auto add = [&](const std::vector<HotkeyHook::Binding>& src) {
			for (const auto& b : src) {
				HookBinding hb;
				if (!parseChord(b.chord, hb.mods, hb.key)) continue;
				hb.doubleTap = hb.key == 0
					&& (hb.mods == MOD_CONTROL || hb.mods == MOD_ALT || hb.mods == MOD_SHIFT);
				parsed.push_back(hb);
				callbacks.push_back(b.onFire);
			}
		};
		// 会话绑定在前：录屏时的 F1 必须先归"开始/暂停录制"，不能被全局热键的"区域截图"截走
		add(g_session);
		add(g_main);
		if (parsed.empty()) return;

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

	void setSessionBindings(std::vector<Binding> bindings)
	{
		g_session = std::move(bindings);
		installMerged();
	}

	void setWinDeferred(bool on)
	{
		g_winDeferredOn.store(on, std::memory_order_relaxed);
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
		// 换代：把还压在消息队列里的旧 kMsgFire 全部作废
		g_generation.fetch_add(1, std::memory_order_relaxed);
		g_bindings.clear();
		g_callbacks.clear();
		if (g_wnd) {
			DestroyWindow(g_wnd);
			g_wnd = nullptr;
		}
	}

	bool installed()
	{
		return g_thread != nullptr;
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
		if (g_thread && g_bindings.empty()) uninstall();
	}

	bool capturing()
	{
		return g_capturing.load(std::memory_order_relaxed);
	}
}
