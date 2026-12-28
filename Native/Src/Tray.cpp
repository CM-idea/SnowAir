#include "pch.h"
#include <uxtheme.h>
#include <vssym32.h>
#include "Tray.h"
#include "TrayIcon.h"
#include "App.h"
#include "Lang.h"
#include "Win/WinCap.h"
#include "Win/WinSetting.h"
#include "Win/KeySimManager.h"
#include "Win/WinImageEdit.h"
#include "Win/WinClipboard.h"
#include "Win/WinQuickTranslate.h"
#include "Setting.h"
#include "Win/SettingTheme.h"
#include "Win/MenuTheme.h"
#include "Tool/DpiUtil.h"
#include "Tool/ToolbarChrome.h"
#include "Util.h"
#include "RunLog.h"
#include <cmath>
#include <string>
#include <vector>

namespace {
	static std::unique_ptr<Tray> trayIns;

	// 托盘菜单：用户要 180 宽 + 圆角 + 原间距/配色 + 右侧显示已设热键。
	// 系统 HMENU 宽度不可控，自绘 HMENU 又拿不到 Win11 圆角，故自建圆角弹层；
	// 配色/字体全部取自菜单主题（GetThemeColor），行高按系统菜单（30）。不抢前台，鼠标钩子点外关闭。
	enum MenuCmd : UINT {
		kCmdCapture = 1, kCmdCaptureFullscreen, kCmdRecord, kCmdDemoCanvas,
		kCmdMakeCollage, kCmdHistory, kCmdOpenDir, kCmdSettings, kCmdExit,
	};

	struct MenuRow { UINT id; const wchar_t* langKey; const wchar_t* shortcutId; };

	const MenuRow kMenuRows[] = {
		{ kCmdCapture,           L"tray.capture",           L"capture" },
		{ kCmdCaptureFullscreen, L"tray.captureFullscreen", L"capture_fullscreen" },
		{ kCmdRecord,            L"tray.record",            L"record" },
		{ kCmdDemoCanvas,        L"tray.demoCanvas",        L"fullscreen_canvas" },
		{ 0,                     nullptr,                   nullptr },
		{ kCmdMakeCollage,       L"tray.makeCollage",       L"make_collage" },
		{ 0,                     nullptr,                   nullptr },
		{ kCmdHistory,           L"tray.history",           L"open_history" },
		{ kCmdOpenDir,           L"tray.openDir",           L"open_screenshot_dir" },
		{ 0,                     nullptr,                   nullptr },
		{ kCmdSettings,          L"tray.setting",           L"show_main" },
		{ kCmdExit,              L"tray.exit",              nullptr },
	};

	// 「停用截图历史」开启时，托盘里不显示「截图历史」这一项（隐私用途，只隐藏入口）
	bool trayRowVisible(UINT cmd)
	{
		return !(cmd == kCmdHistory && Setting::get()->getDisableCaptureHistory());
	}

	// 菜单外观（配色/尺寸）统一由 Win/MenuTheme.h 提供，托盘与贴图右键菜单共用。
	using MenuPalette = MenuTheme::Palette;
	using namespace MenuTheme;
	inline MenuPalette menuPalette() { return MenuTheme::palette(); }

	void runTrayCommand(UINT cmd);
	void closeTrayMenu();
	void trimIdleGraphics();

	class TrayMenuWindow : public Ling::WinBase
	{
	public:
		TrayMenuWindow() : Ling::WinBase()
		{
			// 构造时的 dpi 仅作为初始值；实际值在 openAt 中按光标所在显示器确定。
			// GetDpiForSystem 返回登录时主显示器的 DPI，热插拔后可能不更新，不能用于布局。
			createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP);
		}
		~TrayMenuWindow() { if (hwnd) close(); }

		float logicalHeight() const
		{
			float h = kMenuPadY * 2.f;
			for (const auto& row : kMenuRows) {
				if (row.id != 0 && !trayRowVisible(row.id)) continue;
				h += (row.id == 0 ? (float)kSepH : (float)kRowH);
			}
			return h;
		}

		void openAt(POINT pt)
		{
			// 先移到光标所在显示器并处理 WM_DPICHANGED，再按最终 DPI 算尺寸；
			// 顺序反了会被系统按建议矩形二次缩放。
			ToolbarChrome::settleDpiAt(this, pt.x, pt.y);
			const float targetDpi = DpiUtil::dpiForPoint(pt);
			if (targetDpi > 0.f && std::fabs(targetDpi - dpi) > 0.01f) {
				dpi = targetDpi;
				// 仅修改 dpi 不会重新计算已创建节点的行高、字号与内边距，需要让 body 重新应用一次。
				body->applyDpiChange();
			}

			setSize((float)kMenuW, logicalHeight());
			const int mw = (int)(w + 0.5f);
			const int mh = (int)(h + 0.5f);

			// 菜单左下角贴光标、底边在光标上方 2px。
			// ★ 钳制要用【整屏 rcMonitor】而不是【工作区 rcWork】：托盘图标在任务栏里、光标落在
			//   任务栏上，用 rcWork（不含任务栏）钳制会把菜单顶到任务栏上沿之上，右键时菜单与
			//   光标之间就凭空多出一整条任务栏的高度 —— 看起来"没在鼠标位置弹出"。
			MONITORINFO mi{ sizeof(MONITORINFO) };
			GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi);
			const RECT& sg = mi.rcMonitor;

			constexpr int kGap{ 2 };
			int mx = pt.x;                  // 左边缘 = 光标 x
			int my = pt.y - mh - kGap;      // 底边缘 = 光标上方 2px
			if (mx + mw > sg.right) mx = pt.x - mw;   // 右边放不下 → 翻到光标左侧
			if (my < sg.top) my = pt.y + kGap;        // 上面放不下 → 翻到光标下方
			if (mx < sg.left) mx = sg.left;
			if (mx + mw > sg.right) mx = sg.right - mw;   // 菜单比屏还宽时贴右
			if (my < sg.top) my = sg.top;
			if (my + mh > sg.bottom) my = sg.bottom - mh;
			setPosition(mx, my);
			show();
			refresh();
		}
	protected:
		void onCreated() override
		{
			const MenuPalette p = menuPalette();
			body->setBg(0);
			auto* shell = body->makeChild<Ling::Node>();
			shell->setWidthPercent(100.f);
			shell->setFlexDirection(Ling::FlexDirection::Column);
			shell->setJustifyContent(Ling::Justify::Start);
			// 交叉轴拉伸：条目/分隔线靠 stretch 拿到「菜单宽 − 左右外边距」，
			// 不能再用 width:100%（百分比不含 margin，会往右溢出被窗口裁掉 → 左右不对称）
			shell->setAlignItems(Ling::Align::Stretch);
			shell->setPadding(0.f, (float)kMenuPadY, 0.f, (float)kMenuPadY);
			shell->setBg(p.bg);
			shell->setBorder(1.f, p.border);
			shell->setBorderRadius((float)kMenuRadius);

			for (const auto& row : kMenuRows) {
				if (row.id != 0 && !trayRowVisible(row.id)) continue;
				if (row.id == 0) {
					auto* line = shell->makeChild<Ling::Node>();
					line->setHeight(1.f);
					line->setMargin((float)kSepMarginX, (float)((kSepH - 1) / 2),
						(float)kSepMarginX, (float)((kSepH - 1) / 2));
					line->setBg(p.sep);
					continue;
				}
				auto* btn = shell->makeChild<Ling::Button>();
				btn->setText(L"");
				btn->setHeight((float)kRowH);
				btn->setFlexDirection(Ling::FlexDirection::Row);
				btn->setJustifyContent(Ling::Justify::Start);
				btn->setAlignItems(Ling::Align::Center);
				btn->setPadding((float)kItemPadX, 0.f, (float)kItemPadX, 0.f);
				btn->setMargin((float)kItemMarginX, 0.f, (float)kItemMarginX, 0.f);
				btn->setBorderRadius((float)kItemRadius);
				btn->setBg(0);
				btn->setHoverBg(p.hover);

				auto* title = btn->makeChild<Ling::Label>();
				title->setText(Lang::get(row.langKey));
				title->setFontSize(12.f);
				title->setColor(p.fg);
				title->setFlexShrink(0.f);

				auto* grow = btn->makeChild<Ling::Node>();
				grow->setFlexGrow(1.f);

				if (row.shortcutId) {
					std::wstring chord = Setting::get()->getShortcutKey(row.shortcutId);
					if (!chord.empty()) {
						auto* key = btn->makeChild<Ling::Label>();
						key->setText(chord);
						key->setFontSize(12.f);
						key->setColor(p.fg);
						key->setFlexShrink(0.f);
					}
				}

				// 行 → 命令记下来；按下/抬起由窗口级处理（见下面 onMouseDown/onMouseUp）
				rows.push_back({ btn, row.id });
			}

		// 菜单「抬起才派发」：Ling 的按钮是在**按下**时就派发 onClick 的，那样命令一执行菜单
		// 就被关掉，紧接着的抬起不再被菜单吃掉，可能落到托盘图标上，再触发一次托盘单击动作
		//（默认就是「截图」）—— 表现就是"点了设置又弹截图"。所以按下只记行，抬起才执行。
		onMouseDown.add([this](POINT pos, bool isRight) {
			pressedRow = nullptr;
			pressedCmd = 0;
			if (isRight) return;
			for (auto& r : rows) {
				if (r.btn && r.btn->isPosIn(pos)) { pressedRow = r.btn; pressedCmd = r.cmd; break; }
			}
			});
		onMouseUp.add([this](POINT pos, bool isRight) {
			auto* row = pressedRow;
			const UINT cmd = pressedCmd;
			pressedRow = nullptr;
			pressedCmd = 0;
			if (!row || isRight || !row->isPosIn(pos)) return;   // 按下与抬起不在同一行：不派发
			Ling::App::get()->dq.TryEnqueue([cmd]() {
				closeTrayMenu();
				// 这里**不** trim：命令可能只是异步拉起一个窗口（比如截图会话先抓屏），
				// 此刻 app->windows 还算空，提前放掉图形设备会把刚起的会话搞坏。
				// 那个窗口自己关闭时会按同一套逻辑回收（见 WinSetting::onDestroy / WinCap::onClosed）。
				runTrayCommand(cmd);
				});
			});
	}

private:
	struct RowHit { Ling::Button* btn; UINT cmd; };
	std::vector<RowHit> rows;
	Ling::Button* pressedRow{ nullptr };
	UINT pressedCmd{ 0 };
};

	std::unique_ptr<TrayMenuWindow> g_trayMenu;
	HHOOK g_menuMouseHook{ nullptr };
	// 「吞一次点击」：菜单打开时，点在菜单外的那一下（含配对的抬起）不再往下传。用于关菜单，
	// 同时保证它不会落到托盘图标上再触发一次托盘单击动作（默认就是「截图」）。
	bool g_swallowUp{ false };

	void closeTrayMenu()
	{
		if (g_menuMouseHook) { UnhookWindowsHookEx(g_menuMouseHook); g_menuMouseHook = nullptr; }
		if (g_trayMenu) { g_trayMenu->close(); g_trayMenu.reset(); }
		g_swallowUp = false;
	}

	// 托盘菜单也是「用完即关」的窗口：它一展开就会把 D2D/D3D 设备带起来（二十几 MB 常驻），
	// 关掉后如果已经没有别的窗口，就按设置页 / 截图会话收工那套处理 —— 放掉空闲的图形设备，
	// 再把工作集里的闲页换出去。少了这一步，反复右键会把内存抬到高位就再也不回落
	//（用户可感知到的现象是：点击菜单后内存占用升上去，只有打开设置页再关闭才回落）。
	void trimIdleGraphics()
	{
		auto* app = Ling::App::get();
		if (!app) return;
		if (!app->windows.empty()) {
			if (!KeySimManager::get().isOnlyBadgeWindow()) return;
			// 只有常驻的鼠标状态图标：设备要留着显示图标，但闲页可以回收。
			SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
			return;
		}
		Ling::D2D::dispose();
		SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
	}

	LRESULT CALLBACK menuMouseProc(int code, WPARAM wp, LPARAM lp)
	{
		if (code != HC_ACTION) return CallNextHookEx(nullptr, code, wp, lp);
		const bool down = (wp == WM_LBUTTONDOWN || wp == WM_RBUTTONDOWN || wp == WM_MBUTTONDOWN);
		const bool up = (wp == WM_LBUTTONUP || wp == WM_RBUTTONUP || wp == WM_MBUTTONUP);
		if (!down && !up) return CallNextHookEx(nullptr, code, wp, lp);
		// 关菜单那一下配对的抬起：吃掉，别漏给下面
		if (up && g_swallowUp) { g_swallowUp = false; return 1; }
		if (!g_trayMenu) return CallNextHookEx(nullptr, code, wp, lp);

		auto* ms = reinterpret_cast<MSLLHOOKSTRUCT*>(lp);
		if (!ms) return CallNextHookEx(nullptr, code, wp, lp);
		RECT rc{};
		GetWindowRect(g_trayMenu->hwnd, &rc);
		// 菜单内：交给菜单自己处理（行按钮的按下/抬起在 TrayMenuWindow 里派发）
		if (PtInRect(&rc, ms->pt)) return CallNextHookEx(nullptr, code, wp, lp);

		// 菜单外：这一下只用来关菜单，吞掉不往下传（按下时连配对的抬起一起吞）
		Ling::App::get()->dq.TryEnqueue([]() {
			closeTrayMenu();
			trimIdleGraphics();
			});
		if (down) g_swallowUp = true;
		return 1;
	}

	void openOutputDir()
	{
		const auto dir = Util::outputDir();
		if (dir.empty()) return;
		// outputDir 不再顺手建目录（见 Util::outputDir 注释），打开前在这里补建
		std::error_code ec;
		if (!std::filesystem::exists(dir, ec)) std::filesystem::create_directories(dir, ec);
		ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	}

	void runTrayCommand(UINT cmd)
	{
		RunLog::info(wfmt(L"tray: command=%u", cmd));
		// 托盘动作会建截图窗口 / 抓屏：未固定的剪切板浮层先收起，避免被截进画面。
		// 用户固定过的浮层保留 —— 固定就是"别乱收"，即使截图/录屏也不强制关闭。
		WinClipboard::closeIfOpenUnlessPinned();
		// 快捷翻译浮层：抓屏类动作必须收（否则会被截进画面）；打开设置 / 历史 / 目录时，
		// 用户固定过的面板保留 —— 固定就是"别乱收"。
		if (cmd == kCmdSettings || cmd == kCmdHistory || cmd == kCmdOpenDir) {
			WinQuickTranslate::closeIfOpenUnlessPinned();
		} else {
			WinQuickTranslate::closeIfOpen();
		}
		switch (cmd) {
		case kCmdCapture:            WinCap::init(); break;
		case kCmdCaptureFullscreen:  if (auto* app = App::get()) app->captureFullScreenSilent(); break;
		case kCmdRecord:             WinCap::beginRecordPick(); break;
		case kCmdDemoCanvas:         WinCap::beginDemoCanvas(); break;
		case kCmdMakeCollage:        WinImageEdit::init(); break;
		case kCmdHistory:            if (trayRowVisible(kCmdHistory)) WinSetting::init(5); break;
		case kCmdOpenDir:            openOutputDir(); break;
		case kCmdSettings:           WinSetting::init(0); break;
		case kCmdExit:               if (auto* app = Ling::App::get()) app->quit(0); break;
		default: break;
		}
	}
}

Tray::Tray()
{
	auto lingApp = Ling::App::get();
	lingApp->initTray(100, L"SnowAir 轻雪");
	// 按用户设置应用托盘图标样式（内置=Logo 字形上色 / 自定义=图片文件）+ 显隐
	TrayIcon::apply();
	Setting::get()->initShortcutKeys();
	mouseTok = lingApp->onTrayMouseEvent.add([this](bool isDown, bool isRight) {
		if (isDown) return;
		if (isRight) { this->onTrayRightClick(); return; }
		const int action = Setting::get()->getTrayClickAction();
		RunLog::info(wfmt(L"tray: click action=%d", action));
		if (action == 2) return;
		// 关键：不要在托盘消息回调里同步建/关窗口。
		// 设置窗刚关掉时，它的 onDestroy 里还有一个 winSetting.reset() 排在
		// DispatcherQueue 里；这里同步 WinSetting::init() 会先 reset 掉旧实例，
		// 在旧窗口的销毁/切页回调还没走完时创建新窗口，偶发悬空回调闪退。
		// 右键菜单命令本来就是 dq.TryEnqueue 的，左键这里保持一致。
		auto run = [action]() {
			if (action == 1) WinSetting::init();
			else WinCap::init();
		};
		if (auto* app = Ling::App::get(); app && app->dq.TryEnqueue(run)) return;
		run();
	});
}

Tray::~Tray()
{
	// 先摘事件：否则托盘点击可能在对象销毁后回调到已失效的 this
	if (auto* app = Ling::App::get()) app->onTrayMouseEvent.remove(mouseTok);
	closeTrayMenu();
	TrayIcon::dispose();
}

void Tray::init()
{
	auto ptr = new Tray();
	trayIns.reset(ptr);
}

void Tray::dispose()
{
	if (trayIns) trayIns.reset();
	// 图标句柄缓存放在这里释放：等进程静态析构时，TrayIcon 里的 g_cache 可能已经先被销毁
	TrayIcon::dispose();
}

Tray* Tray::get() { return trayIns.get(); }

void Tray::onTrayRightClick()
{
	if (g_trayMenu) return;
	POINT pt{};
	if (!GetCursorPos(&pt)) return;
	g_trayMenu = std::make_unique<TrayMenuWindow>();
	if (!g_trayMenu->hwnd) { g_trayMenu.reset(); return; }
	g_trayMenu->openAt(pt);
	g_swallowUp = false;
	g_menuMouseHook = SetWindowsHookExW(WH_MOUSE_LL, menuMouseProc, GetModuleHandleW(nullptr), 0);
}
