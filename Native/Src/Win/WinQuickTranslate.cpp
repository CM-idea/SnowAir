#include "pch.h"
#include <algorithm>
#include <cmath>
#include <imm.h>
#include "WinQuickTranslate.h"
#include "WinSettingQuickTranslate.h"
#include "SettingTheme.h"
#include "SettingWidgets.h"
#include "../Lang.h"
#include "../Setting.h"
#include "../App.h"
#include "../Util.h"
#include "../Tool/DpiUtil.h"
#include "../Tool/IconCodes.h"
#include "../Tool/ToolbarChrome.h"

// 标题栏按钮的悬停气泡：与剪切板浮层同一套外壳（ToolbarChrome::paintPropBubble）。
// 做成独立置顶小窗（鼠标穿透、不抢焦点），提示才不会被 360 宽的浮层边界裁掉。
class QuickTipWindow : public Ling::WinBase
{
public:
	explicit QuickTipWindow(float ownerDpi)
	{
		dpi = ownerDpi > 0.f ? ownerDpi : 1.f;
		createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT,
			WS_POPUP);
	}
	~QuickTipWindow()
	{
		if (hwnd) { close(); hwnd = nullptr; }
	}

	void showTip(const std::wstring& text, const RECT& anchor)
	{
		if (!hwnd || !label_) return;
		const float d = dpi > 0.f ? dpi : 1.f;
		constexpr float padX = 12.f;
		constexpr float padY = 8.f;
		constexpr float maxW = 300.f;
		constexpr float gap = 4.f;
		const float caret = ToolbarTheme::caretSize;

		float textW = 1.f;
		float textH = SettingTheme::fontSm;
		if (auto natural = Ling::D2D::makeTextLayout(text, SettingTheme::fontSm * d))
		{
			DWRITE_TEXT_METRICS m{};
			if (SUCCEEDED(natural->GetMetrics(&m)))
				textW = (std::min)(maxW, (std::max)(1.f, m.width / d));
		}
		if (auto wrapped = Ling::D2D::makeTextLayout(text, SettingTheme::fontSm * d, maxW * d, 4000.f))
		{
			DWRITE_TEXT_METRICS m{};
			if (SUCCEEDED(wrapped->GetMetrics(&m)))
				textH = (std::max)(1.f, m.height / d);
		}
		const float boxW = std::ceil(textW + padX * 2.f);
		const float boxH = std::ceil(textH + padY * 2.f + caret);

		MONITORINFO mi{ sizeof(MONITORINFO) };
		const HMONITOR mon = MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST);
		if (mon) GetMonitorInfoW(mon, &mi);
		const float need = (gap + boxH) * d;
		const float spaceAbove = anchor.top - (float)mi.rcWork.top;
		const float spaceBelow = (float)mi.rcWork.bottom - anchor.bottom;
		const bool above = (spaceAbove >= need) || (spaceBelow < need && spaceAbove > spaceBelow);
		const bool below = !above;
		float x = (anchor.left + anchor.right) * 0.5f - boxW * d * 0.5f;
		const float minX = (float)mi.rcWork.left + 4.f;
		const float maxX = (float)mi.rcWork.right - 4.f - boxW * d;
		if (maxX > minX) x = std::clamp(x, minX, maxX);
		const float y = below ? (anchor.bottom + gap * d) : (anchor.top - gap * d - boxH * d);

		label_->setText(text);
		tipDown_ = !below;
		if (content_)
			content_->setPadding(padX, below ? padY + caret : padY, padX, below ? padY : padY + caret);
		setSize(boxW, boxH);
		setPosition((int)std::lround(x), (int)std::lround(y));
		layout();
		ShowWindow(hwnd, SW_SHOWNOACTIVATE);
		SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
	}

	void hideTip()
	{
		if (hwnd) ShowWindow(hwnd, SW_HIDE);
	}

protected:
	void onCreated() override
	{
		const uint32_t bg = SettingTheme::isDark() ? 0xE5E5E5FFu : 0x262626FFu;
		const uint32_t fg = SettingTheme::isDark() ? 0x262626FFu : 0xFFFFFFFFu;
		if (auto* d2d = Ling::D2D::get())
		{
			if (d2d->deviceContext)
				d2d->deviceContext->CreateSolidColorBrush(
					Ling::Color(bg).getD2DColor(), brushBg_.GetAddressOf());
		}
		body->setBg(0);
		canvas_ = body->makeChild<Ling::Canvas>();
		canvas_->setPositionType(Ling::Position::Absolute);
		canvas_->setSizePercent(100.f, 100.f);
		content_ = body->makeChild<Ling::Node>();
		content_->setPositionType(Ling::Position::Absolute);
		content_->setPosition(Ling::Edge::Left, 0.f);
		content_->setPosition(Ling::Edge::Right, 0.f);
		content_->setFlexDirection(Ling::FlexDirection::Column);
		content_->setAlignItems(Ling::Align::Center);
		content_->setJustifyContent(Ling::Justify::Center);
		content_->setPadding(12.f, 8.f, 12.f, 8.f);
		label_ = content_->makeChild<Ling::Label>();
		label_->setWidthPercent(100.f);
		label_->setFontSize(SettingTheme::fontSm);
		label_->setColor(Ling::Color(fg));
	}

	void layout() override
	{
		Ling::WinBase::layout();
		if (!canvas_ || !brushBg_) return;
		auto ctx = canvas_->startPaint();
		if (!ctx) return;
		ctx->Clear(0);
		ToolbarChrome::paintPropBubble(ctx, w, h, dpi, brushBg_.Get(), w * 0.5f, tipDown_, 0.f);
		canvas_->finishPaint();
	}

private:
	Ling::Canvas* canvas_{ nullptr };
	Ling::Node* content_{ nullptr };
	Ling::Label* label_{ nullptr };
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushBg_;
	bool tipDown_{ false };
};


namespace
{
	std::unique_ptr<WinQuickTranslate> gQuick;
	unsigned long long gQuickUid{ 0 };

	// 浮层尺寸（逻辑像素）：记录用户拖边/拖角后的值，关掉再呼出仍沿用
	float gChatW{ 360.f };
	float gChatH{ 520.f };
	constexpr float kChatMinW{ 320.f };
	constexpr float kChatMinH{ 300.f };

	// 与剪切板浮层同尺寸（逻辑像素，创建窗口时统一 × dpi）；可拖边/拖角放大
	constexpr float kTitleH{ 40.f };
	constexpr float kPad{ 12.f };
	constexpr float kTitleBtn{ 26.f };
	constexpr float kTitleBtnGap{ 6.f };
	// 浮层贴光标展开时的间距：放在光标右上方，别把刚选中的那段文字盖住
	constexpr float kCursorGap{ 12.f };
	constexpr uint32_t kBrandGreen{ 0x34C759FF };

	// 淡入淡出与剪切板浮层完全一致：2 步 × 8ms（WM_TIMER 实际约 15.6ms 一拍）
	constexpr UINT kFadeTimerId{ 0x5161 };
	constexpr UINT kFadeStepMs{ 8 };
	constexpr int kFadeSteps{ 2 };
	// 选区兜底：等热键修饰键松开 → 补一次 Ctrl+C → 读剪贴板
	constexpr UINT kCaptureTimerId{ 0x5162 };
	constexpr UINT kCapturePollMs{ 20 };
	constexpr UINT kCaptureClipWaitMs{ 90 };
	constexpr ULONGLONG kCaptureMaxWaitMs{ 700 };

	std::wstring Trim(std::wstring s)
	{
		const auto a = s.find_first_not_of(L" \t\r\n");
		if (a == std::wstring::npos) return {};
		const auto b = s.find_last_not_of(L" \t\r\n");
		return s.substr(a, b - a + 1);
	}

	bool AnyHotkeyModifierDown();

	// 给前台程序补一次 Ctrl+C：只在 UIA 读不到选区、且前台不是终端时用。
	// 注意：调用前必须确认没有任何修饰键按着 —— 否则 Alt+C 会变成 Ctrl+Alt+C，
	// 被某些把「长截图」绑在 Ctrl+Alt+C 上的聊天软件当成自己的全局热键。
	void SendCtrlC()
	{
		if (AnyHotkeyModifierDown()) return;
		INPUT inputs[4]{};
		inputs[0].type = INPUT_KEYBOARD;
		inputs[0].ki.wVk = VK_CONTROL;
		inputs[1].type = INPUT_KEYBOARD;
		inputs[1].ki.wVk = 'C';
		inputs[2].type = INPUT_KEYBOARD;
		inputs[2].ki.wVk = 'C';
		inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
		inputs[3].type = INPUT_KEYBOARD;
		inputs[3].ki.wVk = VK_CONTROL;
		inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
		SendInput(4, inputs, sizeof(INPUT));
	}

	// 热键回调发生在按键按下的瞬间：修饰键还按着时补 Ctrl+C，前台会收到 Alt+Ctrl+C。
	bool AnyHotkeyModifierDown()
	{
		return (GetAsyncKeyState(VK_MENU) & 0x8000) != 0
			|| (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0
			|| (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0
			|| (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0
			|| (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
	}

	// 终端里 Ctrl+C 是"中断"而不是复制：没有 UIA 选区时宁可什么都不做，也不能补这一下。
	bool IsTerminalWindow(HWND hwnd)
	{
		if (!hwnd) return false;
		HWND root = GetAncestor(hwnd, GA_ROOT);
		if (!root) root = hwnd;
		wchar_t cls[256]{};
		if (GetClassNameW(root, cls, 256) <= 0) return false;
		const wchar_t* terminals[] = {
			L"ConsoleWindowClass",
			L"CASCADIA_HOSTING_WINDOW_CLASS",   // Windows Terminal
			L"mintty",
			L"PuTTY",
		};
		for (const auto* t : terminals)
			if (_wcsicmp(cls, t) == 0) return true;
		return false;
	}
}

HHOOK WinQuickTranslate::keyHook_{ nullptr };
HHOOK WinQuickTranslate::mouseHook_{ nullptr };
WinQuickTranslate* WinQuickTranslate::hookOwner_{ nullptr };

// ========================================================================
//  生命周期
// ========================================================================

WinQuickTranslate::WinQuickTranslate() : Ling::WinBase()
{
	uid_ = ++gQuickUid;
	title = L"SnowAir " + Lang::get(L"setting.quick");
	// 默认每这次呼出回到 360×520；打开「记住浮窗尺寸」后沿用上次拖过的大小
	gChatW = 360.f;
	gChatH = 520.f;
	if (auto* st = Setting::get(); st && st->getRememberFloatSize()) {
		const int savedW = st->getQuickTranslateW();
		const int savedH = st->getQuickTranslateH();
		if (savedW > 0) gChatW = static_cast<float>(savedW);
		if (savedH > 0) gChatH = static_cast<float>(savedH);
	}
	gChatW = (std::max)(gChatW, kChatMinW);
	gChatH = (std::max)(gChatH, kChatMinH);
	POINT pt{};
	GetCursorPos(&pt);
	dpi = DpiUtil::dpiForPoint(pt);
	if (dpi <= 0.f) dpi = 1.f;
	SettingTheme::apply(Setting::get() ? Setting::get()->getAppTheme() : 0);
	// hwnd 还不存在：这里只把物理尺寸记下来，CreateWindowEx 直接用
	setSize(gChatW, gChatH);
	createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP);
	disableWinAnimation();
	disableBorderRadius();
}

WinQuickTranslate::~WinQuickTranslate()
{
	hideTip();
	tip_.reset();
	UninstallHooks();
	if (hwnd && IsWindow(hwnd))
	{
		DestroyWindow(hwnd);
		hwnd = nullptr;
	}
}

void WinQuickTranslate::onCreated()
{
	// 窗口本身透明：正文卡与（展开后的）历史卡各自是一张圆角卡片，中间留缝，
	// 缝里透出桌面 —— 与设置页「历史卡 + 正文卡」的观感一致，但两张卡是分开的。
	body->setFlexDirection(Ling::FlexDirection::Column);
	body->setBg(0);

	// —— 鼠标 / 键盘 / 定时器 ——
	// 订阅必须早于页面创建：TextBox 自己也订阅 onMouseDown 并在回调里 focus()，
	// 只有先把 WS_EX_NOACTIVATE 摘掉，它的 SetFocus 才能生效。
	onMouseDown.add([this](POINT pos, bool isRight)
	{
		if (closeQueued_ || isRight) return;
		hideTip();
		// 点击后先抑制气泡：必须等光标离开被点的按钮才允许再次显示，
		// 否则按下 / 松开 / 布局刷新这一串 mousemove 会让气泡 hide→show 闪一下。
		tipDismissed_ = true;
		tipSuppressUntil_ = GetTickCount64() + 600;
		tipDismissedBtn_ = (histBtn_ && histBtn_->isPosIn(pos)) ? histBtn_
			: (pinBtn_ && pinBtn_->isPosIn(pos)) ? pinBtn_
			: (closeBtn_ && closeBtn_->isPosIn(pos)) ? closeBtn_
			: nullptr;
		// 先判边缘/边角：拖边缩放优先于标题栏拖动与内容点击
		const int edge = EdgeAt(pos);
		if (edge) { StartResize(edge); return; }
		if ((histBtn_ && histBtn_->isPosIn(pos))
			|| (pinBtn_ && pinBtn_->isPosIn(pos))
			|| (closeBtn_ && closeBtn_->isPosIn(pos))) return;
		// 标题栏只属于正文卡：历史卡在右侧时点它的顶部也不算拖动
		const int extraPx = static_cast<int>(std::lround(extraLogical_ * dpi));
		const int chatOff = historyOnRight_ ? 0 : extraPx;
		const int chatWpx = static_cast<int>(std::lround(gChatW * dpi));
		if (pos.y < kTitleH * dpi && pos.x >= chatOff && pos.x < chatOff + chatWpx)
		{
			titleDragging_ = true;
			GetCursorPos(&titleDragStart_);
			titleDragWinX_ = x;
			titleDragWinY_ = y;
			SetCapture(hwnd);
			return;
		}
		if (!activated_) ActivateForInput(false);
	});

	onMouseMove.add([this](POINT pos)
	{
		if (resizing_) { UpdateResize(); return; }
		if (!titleDragging_) { updateTip(pos); return; }
		POINT now{};
		GetCursorPos(&now);
		setPosition(titleDragWinX_ + now.x - titleDragStart_.x,
			titleDragWinY_ + now.y - titleDragStart_.y);
		// 侧栏展开时窗口左边可能是历史卡：锚点要按正文卡的实际位置算
		const int extraPx = static_cast<int>(std::lround(extraLogical_ * dpi));
		baseX_ = historyOnRight_ ? x : x + extraPx;
		baseY_ = y;
	});

	onMouseUp.add([this](POINT, bool)
	{
		if (resizing_) { EndResize(); return; }
		if (!titleDragging_) return;
		titleDragging_ = false;
		ReleaseCapture();
	});

	onCaptureLost.add([this]()
	{
		titleDragging_ = false;
		resizing_ = false;
		resizeEdge_ = 0;
	});

	// 光标：窗口四边 / 四角显示缩放光标
	onCursor.add([this](bool* handled)
	{
		if (!hwnd) return;
		POINT p{};
		if (!GetCursorPos(&p)) return;
		ScreenToClient(hwnd, &p);
		const int e = resizing_ ? resizeEdge_ : EdgeAt(p);
		if (!e) return;
		const bool l = (e & 1) != 0, r = (e & 2) != 0, t = (e & 4) != 0, b = (e & 8) != 0;
		LPCWSTR cur = IDC_ARROW;
		if ((l && t) || (r && b)) cur = IDC_SIZENWSE;
		else if ((r && t) || (l && b)) cur = IDC_SIZENESW;
		else if (l || r) cur = IDC_SIZEWE;
		else if (t || b) cur = IDC_SIZENS;
		SetCursor(LoadCursorW(nullptr, cur));
		if (handled) *handled = true;
	});

	onKeyDown.add([this](UINT vk)
	{
		if (vk != VK_ESCAPE) return;
		// 语言栏下拉展开时 Esc 只收下拉，不要把整个面板一起关掉
		if (page_ && page_->hasOptionsPopup()) return;
		// 输入法正在组字：Esc 先取消组字，不要把面板关掉
		if (IsImeComposing()) return;
		RequestClose(true);
	});

	onBlur.add([this]()
	{
		activated_ = false;
		if (!pinned_ && !closeQueued_) RequestClose(false);
	});

	onTimer.add([this](UINT id)
	{
		if (id == kFadeTimerId)
		{
			killTimer(kFadeTimerId);
			const float step = 1.f / static_cast<float>(kFadeSteps);
			if (fadeIn_)
			{
				fadeValue_ = (std::min)(1.f, fadeValue_ + step);
				if (body && body->visual) body->visual.Opacity(fadeValue_);
				if (fadeValue_ < 1.f) setTimer(kFadeStepMs, kFadeTimerId);
				else fadeIn_ = false;
				return;
			}
			fadeValue_ = (std::max)(0.f, fadeValue_ - step);
			if (body && body->visual) body->visual.Opacity(fadeValue_);
			if (fadeValue_ > 0.f) setTimer(kFadeStepMs, kFadeTimerId);
			else DoClose(pendingRestoreFocus_);
			return;
		}
		if (id == kCaptureTimerId)
		{
			StepCaptureFallback();
			return;
		}
	});

	onDestroy.add([uid = uid_]()
	{
		if (auto* app = Ling::App::get())
		{
			app->dq.TryEnqueue([uid]()
			{
				if (gQuick && gQuick->uid_ == uid) gQuick.reset();
			});
		}
	});

	// —— 页面：与设置页同一份实现，compact 模式（正文卡 + 左侧独立历史卡）——
	page_ = new WinSettingQuickTranslate(this, true);
	SettingUi::adoptChild(body.get(), page_);
	page_->setWidthPercent(100.f);
	page_->setFlexGrow(1.f);
	page_->setFlexShrink(1.f);
	page_->setFlexDirection(Ling::FlexDirection::Column);
	YGNodeStyleSetMinHeight(page_->node, 0.f);
	YGNodeStyleSetMinWidth(page_->node, 0.f);
	// 语言栏左侧的展开按钮拉开翻译历史：页面只在开始/结束时通知一次，
	// 窗口一次性加宽到 550（历史卡 180 + 缝 10 + 正文卡 360），动画期间窗口不动。
	page_->onHistoryLayout = [this](bool expanded, float extra) { SetHistoryLayout(expanded, extra); };
	// 标题栏按钮的图标跟随历史卡状态（点按钮、选中会话后自动收起，都要同步）
	page_->onHistoryToggled = [this](bool open)
	{
		if (histBtn_) histBtn_->setText(open ? Icon::Collapse : Icon::Expand);
	};
	// 沿用上次拖边/拖角后的正文尺寸（同进程内记忆）
	page_->setChatWidth(gChatW);

	// —— 标题栏：LOGO +「SnowAir 快捷翻译」/ 固定 + 关闭 ——
	// 挂在正文卡顶部的 chromeSlot 里：历史卡从顶部就是独立的一张卡，没有标题栏。
	auto* titleBar = (page_->chromeSlot() ? page_->chromeSlot() : body.get())->makeChild<Ling::Node>();
	titleBar_ = titleBar;
	titleBar->setFlexDirection(Ling::FlexDirection::Row);
	titleBar->setWidthPercent(100.f);
	titleBar->setHeight(kTitleH);
	titleBar->setFlexShrink(0.f);
	titleBar->setPadding(kPad, 0.f, kPad, 0.f);
	titleBar->setAlignItems(Ling::Align::Center);

	auto* logo = titleBar->makeChild<Ling::Label>();
	logo->setText(Icon::Logo);
	logo->setFontFamily(Icon::Family);
	logo->setFontSize(16.f);
	logo->setColor(kBrandGreen);
	logo->setFlexShrink(0.f);

	auto* titleLab = titleBar->makeChild<Ling::Label>();
	titleLab->setText(L"SnowAir " + Lang::get(L"setting.quick"));
	titleLab->setFontSize(12.f);
	titleLab->setColor(SettingTheme::foreground);
	titleLab->setMarginLeft(6.f);
	titleLab->setFlexShrink(1.f);

	auto* spacer = titleBar->makeChild<Ling::Node>();
	spacer->setFlexGrow(1.f);
	spacer->setFlexShrink(1.f);

	// 翻译历史：放在「窗口固定」左边，点一下开/合左侧历史卡
	histBtn_ = titleBar->makeChild<Ling::Button>();
	histBtn_->setText(Icon::Expand);
	histBtn_->setFontFamily(Icon::Family);
	histBtn_->setFontSize(14.f);
	histBtn_->setWidth(kTitleBtn);
	histBtn_->setHeight(kTitleBtn);
	histBtn_->setMarginRight(kTitleBtnGap);
	histBtn_->setBorderRadius(7.f);
	histBtn_->setBg(0);
	histBtn_->setHoverBg(SettingTheme::accent);
	histBtn_->setColor(SettingTheme::textMuted);
	histBtn_->setHoverColor(SettingTheme::foreground);
	histBtn_->onClick.add([this](Ling::Button*)
	{
		hideTip();
		if (page_) page_->toggleHistoryFromHost();
	});

	pinBtn_ = titleBar->makeChild<Ling::Button>();
	pinBtn_->setText(Icon::Pin);
	pinBtn_->setFontFamily(Icon::Family);
	pinBtn_->setFontSize(14.f);
	pinBtn_->setWidth(kTitleBtn);
	pinBtn_->setHeight(kTitleBtn);
	pinBtn_->setBorderRadius(7.f);
	pinBtn_->setBg(0);
	pinBtn_->setHoverBg(SettingTheme::accent);
	pinBtn_->onClick.add([this](Ling::Button*) { hideTip(); TogglePin(); });

	closeBtn_ = titleBar->makeChild<Ling::Button>();
	closeBtn_->setText(Icon::Cancel);
	closeBtn_->setFontFamily(Icon::Family);
	closeBtn_->setFontSize(14.f);
	closeBtn_->setWidth(kTitleBtn);
	closeBtn_->setHeight(kTitleBtn);
	closeBtn_->setMarginLeft(kTitleBtnGap);
	closeBtn_->setBorderRadius(7.f);
	closeBtn_->setBg(0);
	closeBtn_->setHoverBg(SettingTheme::accent);
	closeBtn_->setColor(SettingTheme::textMuted);
	closeBtn_->setHoverColor(SettingTheme::foreground);
	closeBtn_->onClick.add([this](Ling::Button*) { hideTip(); RequestClose(true); });

	RefreshPinButton();
}

// ========================================================================
//  静态入口
// ========================================================================

bool WinQuickTranslate::isOpen()
{
	return gQuick && gQuick->hwnd;
}

void WinQuickTranslate::toggle()
{
	if (gQuick && gQuick->hwnd)
	{
		if (gQuick->closeQueued_) return;
		gQuick->RequestClose(true);
		return;
	}
	if (!gQuick)
	{
		gQuick = std::unique_ptr<WinQuickTranslate>(new WinQuickTranslate());
		if (!gQuick->hwnd) { gQuick.reset(); return; }
	}
	gQuick->OpenPanel();
}

void WinQuickTranslate::closeIfOpen()
{
	if (gQuick && gQuick->hwnd) gQuick->RequestClose(true);
}

void WinQuickTranslate::closeIfOpenUnlessPinned()
{
	if (gQuick && gQuick->hwnd && !gQuick->pinned_) gQuick->RequestClose(true);
}

void WinQuickTranslate::OpenPanel()
{
	if (!hwnd) return;
	pinned_ = Setting::get() ? Setting::get()->getQuickTranslatePinned() : false;
	closeQueued_ = false;
	activated_ = false;
	prevForeground_ = nullptr;
	captureStage_ = CaptureStage::None;
	RefreshPinButton();
	ShowNearCursor();
	StartFadeIn();
	InstallHooks();
	refresh();
	ProbeSelection();
}

void WinQuickTranslate::ShowNearCursor()
{
	if (!hwnd) return;
	POINT pt{};
	GetCursorPos(&pt);
	dpi = DpiUtil::dpiForPoint(pt);
	if (dpi <= 0.f) dpi = 1.f;
	int wpx = static_cast<int>(std::lround(gChatW * dpi));
	int hpx = static_cast<int>(std::lround(gChatH * dpi));
	const int gap = static_cast<int>(std::lround(kCursorGap * dpi));
	MONITORINFO mi{ sizeof(MONITORINFO) };
	if (GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi))
	{
		// 记住的尺寸比工作区还大时按工作区收，避免整块露出屏幕
		wpx = (std::min)(wpx, static_cast<int>(mi.rcWork.right - mi.rcWork.left));
		hpx = (std::min)(hpx, static_cast<int>(mi.rcWork.bottom - mi.rcWork.top));
		// 快捷翻译默认落在光标的**右上角**（面板底边在光标上方、左边在光标右侧）：
		// 与剪切板的"鼠标中心"区分开，同时不盖住刚选中的那段文字。
		int x = pt.x + gap;
		int y = pt.y - gap - hpx;
		if (x + wpx > static_cast<int>(mi.rcWork.right)) x = pt.x - wpx - gap;   // 右边放不下 → 左侧
		if (y < static_cast<int>(mi.rcWork.top)) y = pt.y + gap;                 // 上边放不下 → 下方
		const int maxX = (std::max)(static_cast<int>(mi.rcWork.left),
			static_cast<int>(mi.rcWork.right) - wpx);
		const int maxY = (std::max)(static_cast<int>(mi.rcWork.top),
			static_cast<int>(mi.rcWork.bottom) - hpx);
		x = std::clamp(x, static_cast<int>(mi.rcWork.left), maxX);
		y = std::clamp(y, static_cast<int>(mi.rcWork.top), maxY);
		baseX_ = x;
		baseY_ = y;
	}
	extraLogical_ = 0.f;
	setSize(static_cast<float>(wpx) / dpi, static_cast<float>(hpx) / dpi);
	setPosition(baseX_, baseY_);
	ShowWindow(hwnd, SW_SHOWNOACTIVATE);
}

// 历史侧栏展开/收起：窗口向左加长，正文（360 宽）的屏幕位置保持不变。
// extra 是页面报上来的"侧栏宽 + 与正文的间距"（逻辑像素，逐帧变化）。
// 历史卡展开/收起：**只在开始/结束时调一次**（页面动画期间不回调）。
// 默认从正文右侧弹出来（窗口向右加宽）；右边放不下时翻到左侧（窗口向左加宽）。
// 正文卡的屏幕位置始终不动；左边多出来的部分由页面里 flexGrow 的占位吃掉。
void WinQuickTranslate::SetHistoryLayout(bool expanded, float extraLogical)
{
	if (!hwnd) return;
	extraLogical = expanded ? (std::max)(0.f, extraLogical) : 0.f;
	extraLogical_ = extraLogical;

	const int extraPx = static_cast<int>(std::lround(extraLogical * dpi));
	const int chatWpx = static_cast<int>(std::lround(gChatW * dpi));
	const int wpx = static_cast<int>(std::lround((gChatW + extraLogical) * dpi));
	const int hpx = static_cast<int>(std::lround(gChatH * dpi));

	MONITORINFO mi{ sizeof(MONITORINFO) };
	const bool hasWork = GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi) != 0;
	if (expanded)
	{
		// 右侧剩余空间够放历史卡就右边；不够才翻到左边
		const int rightSpace = hasWork
			? static_cast<int>(mi.rcWork.right) - (baseX_ + chatWpx)
			: extraPx;
		historyOnRight_ = rightSpace >= extraPx;
		if (page_) page_->setHistoryOnRight(historyOnRight_);
	}

	int x = historyOnRight_ ? baseX_ : baseX_ - extraPx;
	if (hasWork)
	{
		const int maxX = (std::max)(static_cast<int>(mi.rcWork.left),
			static_cast<int>(mi.rcWork.right) - wpx);
		x = std::clamp(x, static_cast<int>(mi.rcWork.left), maxX);
	}
	// 位置和尺寸必须在**一次** SetWindowPos 里完成：分两次 setPosition/setSize 时，
	// 中间那一拍窗口会先单独移动或单独变宽，正文卡看起来就闪一下 / 抖一下。
	SetWindowPos(hwnd, nullptr, x, baseY_, wpx, hpx,
		SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
}

// ========================================================================
//  拖边 / 拖角缩放
// ========================================================================

int WinQuickTranslate::EdgeAt(POINT pos) const
{
	if (!hwnd || resizing_) return 0;
	const int band = (std::max)(4, static_cast<int>(std::lround(6.f * dpi)));
	int e = 0;
	if (pos.x < band) e |= 1;                                     // 左
	if (pos.x >= static_cast<int>(w) - band) e |= 2;              // 右
	if (pos.y < band) e |= 4;                                     // 上
	if (pos.y >= static_cast<int>(h) - band) e |= 8;              // 下
	return e;
}

void WinQuickTranslate::StartResize(int edge)
{
	if (!hwnd) return;
	resizing_ = true;
	resizeEdge_ = edge;
	GetCursorPos(&resizeStart_);
	RECT r{};
	GetWindowRect(hwnd, &r);
	resizeStartRect_ = r;
	SetCapture(hwnd);
}

void WinQuickTranslate::EndResize()
{
	if (!resizing_) return;
	resizing_ = false;
	resizeEdge_ = 0;
	ReleaseCapture();
	// 记住浮窗尺寸：拖完把这次的大小存下来，下次呼出沿用（开关关闭时不记）
	if (auto* st = Setting::get(); st && st->getRememberFloatSize())
		st->setQuickTranslateSize((int)std::lround(gChatW), (int)std::lround(gChatH));
}

void WinQuickTranslate::UpdateResize()
{
	if (!resizing_ || !hwnd) return;
	POINT now{};
	GetCursorPos(&now);
	const int dx = now.x - resizeStart_.x;
	const int dy = now.y - resizeStart_.y;
	const RECT r = resizeStartRect_;
	int nx = r.left, ny = r.top;
	int nw = r.right - r.left, nh = r.bottom - r.top;
	if (resizeEdge_ & 1) { nx += dx; nw -= dx; }
	if (resizeEdge_ & 2) { nw += dx; }
	if (resizeEdge_ & 4) { ny += dy; nh -= dy; }
	if (resizeEdge_ & 8) { nh += dy; }

	// 历史卡展开时窗口 = 正文 + 190；最小尺寸按正文算
	const float extra = extraLogical_;
	const int minW = static_cast<int>(std::lround((kChatMinW + extra) * dpi));
	const int minH = static_cast<int>(std::lround(kChatMinH * dpi));
	if (nw < minW) {
		if (resizeEdge_ & 1) nx = r.right - minW;
		nw = minW;
	}
	if (nh < minH) {
		if (resizeEdge_ & 4) ny = r.bottom - minH;
		nh = minH;
	}

	// 夹回工作区（四边都不许拖出屏幕）
	MONITORINFO mi{ sizeof(MONITORINFO) };
	if (GetMonitorInfoW(MonitorFromPoint(POINT{ nx, ny }, MONITOR_DEFAULTTONEAREST), &mi))
	{
		const int left = static_cast<int>(mi.rcWork.left);
		const int top = static_cast<int>(mi.rcWork.top);
		const int right = static_cast<int>(mi.rcWork.right);
		const int bottom = static_cast<int>(mi.rcWork.bottom);
		if (nx < left) { nw -= (left - nx); nx = left; }
		if (ny < top) { nh -= (top - ny); ny = top; }
		if (nx + nw > right) nw = right - nx;
		if (ny + nh > bottom) nh = bottom - ny;
		if (nw < minW) nw = minW;
		if (nh < minH) nh = minH;
	}

	const float chatW = static_cast<float>(nw) / dpi - extra;
	if (page_) page_->setChatWidth(chatW);
	gChatW = chatW;
	gChatH = static_cast<float>(nh) / dpi;
	SetWindowPos(hwnd, nullptr, nx, ny, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE);

	// 正文锚点：右侧历史卡时就是窗口左边；左侧时窗口左边 + 历史区
	const int extraPx = static_cast<int>(std::lround(extra * dpi));
	baseX_ = historyOnRight_ ? nx : nx + extraPx;
	baseY_ = ny;
}

void WinQuickTranslate::RequestClose(bool restoreFocus)
{
	if (!hwnd || closeQueued_) return;
	hideTip();
	if (captureStage_ != CaptureStage::None)
	{
		captureStage_ = CaptureStage::None;
		killTimer(kCaptureTimerId);
	}
	// 还在淡入就不要再演一遍淡出，直接收（避免"闪两下"）
	if (fadeValue_ < 0.999f)
	{
		DoClose(restoreFocus);
		return;
	}
	StartFadeOut(restoreFocus);
}

void WinQuickTranslate::StartFadeIn()
{
	if (!hwnd) return;
	fadeIn_ = true;
	fadeValue_ = 0.f;
	if (body && body->visual) body->visual.Opacity(0.f);
	setTimer(kFadeStepMs, kFadeTimerId);
}

void WinQuickTranslate::StartFadeOut(bool restoreFocus)
{
	if (!hwnd) return;
	fadeIn_ = false;
	pendingRestoreFocus_ = restoreFocus;
	fadeValue_ = 1.f;
	setTimer(kFadeStepMs, kFadeTimerId);
}

void WinQuickTranslate::DoClose(bool restoreFocus)
{
	if (!hwnd) return;
	UninstallHooks();
	if (restoreFocus) RestorePreviousFocus();
	closeQueued_ = true;
	// close() 之后不要再碰成员：onDestroy 会通过 DispatcherQueue 释放 gQuick
	close();
	hwnd = nullptr;
}

void WinQuickTranslate::ActivateForInput(bool focusInput)
{
	if (!hwnd) return;
	activated_ = true;
	if (!prevForeground_)
	{
		prevForeground_ = GetForegroundWindow();
		if (prevForeground_ == hwnd) prevForeground_ = nullptr;
	}
	LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex & ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE));
	SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE);
	SetForegroundWindow(hwnd);
	SetFocus(hwnd);
	if (focusInput && page_) page_->focusInput();
}

void WinQuickTranslate::RestorePreviousFocus()
{
	const bool wasActivated = activated_;
	activated_ = false;
	if (!wasActivated) return;
	if (hwnd && GetForegroundWindow() == hwnd && prevForeground_ && IsWindow(prevForeground_))
		SetForegroundWindow(prevForeground_);
	prevForeground_ = nullptr;
}

void WinQuickTranslate::TogglePin()
{
	pinned_ = !pinned_;
	if (auto* s = Setting::get()) s->setQuickTranslatePinned(pinned_);
	RefreshPinButton();
}

void WinQuickTranslate::RefreshPinButton()
{
	if (!pinBtn_) return;
	if (pinned_)
	{
		pinBtn_->setBg(kBrandGreen);
		pinBtn_->setHoverBg(kBrandGreen);
		pinBtn_->setColor(0xFFFFFFFF);
		pinBtn_->setHoverColor(0xFFFFFFFF);
	}
	else
	{
		pinBtn_->setBg(0);
		pinBtn_->setHoverBg(SettingTheme::accent);
		pinBtn_->setColor(SettingTheme::textMuted);
		pinBtn_->setHoverColor(SettingTheme::foreground);
	}
}

// 标题栏三个按钮的悬停提示。文字按当前状态取（历史是否展开 / 是否已固定），
// 锚点用按钮的窗口坐标转屏幕坐标；同一句话 + 同一个锚点不重复搬气泡窗口。
void WinQuickTranslate::updateTip(POINT pos)
{
	if (!hwnd || closeQueued_) { hideTip(); return; }
	// 静默期：不碰 tipDismissed_ / tipDismissedBtn_，等布局刷新那串假 move 过去再说
	if (GetTickCount64() < tipSuppressUntil_) { hideTip(); return; }

	std::wstring text;
	Ling::Button* btn = nullptr;
	if (histBtn_ && histBtn_->isPosIn(pos))
	{
		btn = histBtn_;
		text = Lang::get(L"quick.history");
	}
	else if (pinBtn_ && pinBtn_->isPosIn(pos))
	{
		btn = pinBtn_;
		text = Lang::get(L"clip.pinWindow");
	}
	else if (closeBtn_ && closeBtn_->isPosIn(pos))
	{
		btn = closeBtn_;
		text = Lang::get(L"clip.close");
	}
	if (!btn || text.empty())
	{
		// 光标已经不在三个标题栏按钮上了：解除「点击后暂时不弹」的状态
		tipDismissed_ = false;
		tipDismissedBtn_ = nullptr;
		hideTip();
		return;
	}
	if (tipDismissed_)
	{
		if (btn == tipDismissedBtn_) { hideTip(); return; }
		// 直接移到另一个标题栏按钮：算离开上一个，正常显示新提示
		tipDismissed_ = false;
		tipDismissedBtn_ = nullptr;
	}

	RECT anchor{
		(LONG)std::lround(btn->x), (LONG)std::lround(btn->y),
		(LONG)std::lround(btn->x + btn->w), (LONG)std::lround(btn->y + btn->h)
	};
	POINT pts[2]{ { anchor.left, anchor.top }, { anchor.right, anchor.bottom } };
	ClientToScreen(hwnd, &pts[0]);
	ClientToScreen(hwnd, &pts[1]);
	anchor = RECT{ pts[0].x, pts[0].y, pts[1].x, pts[1].y };

	if (tip_ && text == tipText_
		&& anchor.left == tipAnchor_.left && anchor.top == tipAnchor_.top
		&& anchor.right == tipAnchor_.right && anchor.bottom == tipAnchor_.bottom)
		return;

	tipText_ = text;
	tipAnchor_ = anchor;
	if (!tip_) tip_ = std::make_unique<QuickTipWindow>(dpi);
	tip_->showTip(text, anchor);
}

void WinQuickTranslate::hideTip()
{
	tipText_.clear();
	tipAnchor_ = RECT{};
	if (tip_) tip_->hideTip();
}

// ========================================================================
//  呼出时的选区读取
// ========================================================================

void WinQuickTranslate::ProbeSelection()
{
	bool hasTextPattern = false;
	std::wstring selected;
	if (auto* s = Setting::get())
		selected = Trim(s->getForegroundSelectedText(&hasTextPattern));
	if (!selected.empty())
	{
		// 有选中文字：保持前台程序不动，直接把这句送进对话
		SubmitCaptured(selected);
		return;
	}
	// 前台元素支持 TextPattern 却读不到选区 = 真没选文字，不用再补 Ctrl+C。
	// 呼出时**不激活、不聚焦输入框**：让输入框的占位文字（以及中间的空态提示）可见，
	// 用户点一下内容区才进入编辑态 —— 与剪切板浮层"点搜索框才激活"一致。
	if (hasTextPattern || IsTerminalWindow(GetForegroundWindow()))
	{
		return;
	}
	// 读不到（老程序 / 部分 Electron）：等热键修饰键松开后补一次 Ctrl+C
	captureStage_ = CaptureStage::WaitModifiers;
	captureStart_ = GetTickCount64();
	modsUpAt_ = 0;
	setTimer(kCapturePollMs, kCaptureTimerId);
}

void WinQuickTranslate::StepCaptureFallback()
{
	if (!hwnd || captureStage_ == CaptureStage::None)
	{
		killTimer(kCaptureTimerId);
		return;
	}
	const ULONGLONG now = GetTickCount64();
	if (captureStage_ == CaptureStage::WaitModifiers)
	{
		if (AnyHotkeyModifierDown())
		{
			modsUpAt_ = 0;
			// 用户一直按着 Alt/Ctrl：宁可放弃本次兜底，也绝不能在修饰键还按着时补 Ctrl+C，
			// 否则 Alt+C 会变成 Ctrl+Alt+C —— 正好撞上聊天软件「长截图」的全局热键。
			if (now - captureStart_ > kCaptureMaxWaitMs)
			{
				captureStage_ = CaptureStage::None;
				killTimer(kCaptureTimerId);
				return;
			}
			setTimer(kCapturePollMs, kCaptureTimerId);
			return;
		}
		// 修饰键刚松开：再等 40ms，让前台程序的键盘状态真正回到"无修饰键"
		if (modsUpAt_ == 0)
		{
			modsUpAt_ = now;
			setTimer(40, kCaptureTimerId);
			return;
		}
		if (now - modsUpAt_ < 40)
		{
			setTimer(kCapturePollMs, kCaptureTimerId);
			return;
		}
		// 稳定窗口结束时再确认一次；期间又按下修饰键就重新等
		if (AnyHotkeyModifierDown())
		{
			modsUpAt_ = 0;
			setTimer(kCapturePollMs, kCaptureTimerId);
			return;
		}
		captureSeq_ = GetClipboardSequenceNumber();
		SendCtrlC();
		captureStage_ = CaptureStage::WaitClipboard;
		captureStart_ = now;
		setTimer(kCaptureClipWaitMs, kCaptureTimerId);
		return;
	}

	// WaitClipboard：等剪贴板序号变化后读文本。
	// 只读一次不够：复制是异步的，序号先变、内容随后才写完的情况很常见（Notepad 实测），
	// 读空时不能立刻放弃，继续轮询到超时再进入输入态。
	const DWORD seq = GetClipboardSequenceNumber();
	if (seq != captureSeq_)
	{
		// 这次复制是本软件为了读选区做的：立刻记下序号，避免剪贴板历史再记一条。
		// 放在读文本之前 —— 即便这一拍没读到内容，下一次序号再变也不会重复抑制。
		if (auto* s = Setting::get()) s->markOwnClipboardWrite();
		std::wstring text = Trim(Ling::Util::getTextFromClipboard());
		if (!text.empty())
		{
			captureStage_ = CaptureStage::None;
			killTimer(kCaptureTimerId);
			SubmitCaptured(text);
			return;
		}
	}
	if (now - captureStart_ > kCaptureMaxWaitMs)
	{
		captureStage_ = CaptureStage::None;
		killTimer(kCaptureTimerId);
		// 复制失败 / 没有可复制的文本：保持不激活，占位文字与空态提示继续显示
		return;
	}
	setTimer(kCapturePollMs, kCaptureTimerId);
}

void WinQuickTranslate::SubmitCaptured(const std::wstring& text)
{
	if (text.empty() || !page_) return;
	page_->submitText(text);
}

bool WinQuickTranslate::IsImeComposing() const
{
	if (!hwnd) return false;
	HIMC himc = ImmGetContext(hwnd);
	if (!himc) return false;
	const LONG length = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
	ImmReleaseContext(hwnd, himc);
	return length > 0;
}

// ========================================================================
//  钩子
// ========================================================================

void WinQuickTranslate::InstallHooks()
{
	if (!hwnd) return;
	hookOwner_ = this;
	auto mod = GetModuleHandleW(nullptr);
	if (!mouseHook_) mouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, MouseHookProc, mod, 0);
	if (!keyHook_) keyHook_ = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHookProc, mod, 0);
}

void WinQuickTranslate::UninstallHooks()
{
	if (hookOwner_ != this) return;
	if (keyHook_) { UnhookWindowsHookEx(keyHook_); keyHook_ = nullptr; }
	if (mouseHook_) { UnhookWindowsHookEx(mouseHook_); mouseHook_ = nullptr; }
	hookOwner_ = nullptr;
}

LRESULT CALLBACK WinQuickTranslate::KeyboardHookProc(int code, WPARAM wParam, LPARAM lParam)
{
	auto* self = hookOwner_;
	if (code == HC_ACTION && self && self->hwnd && !self->pinned_ && !self->activated_)
	{
		if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)
		{
			auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);
			// 忽略注入键（选区兜底自己补的 Ctrl+C 会经过这里）
			if (kb->vkCode == VK_ESCAPE && (kb->flags & LLKHF_INJECTED) == 0)
			{
				self->RequestClose(false);
				return 1;
			}
		}
	}
	return CallNextHookEx(nullptr, code, wParam, lParam);
}

LRESULT CALLBACK WinQuickTranslate::MouseHookProc(int code, WPARAM wParam, LPARAM lParam)
{
	auto* self = hookOwner_;
	if (code == HC_ACTION && self && self->hwnd)
	{
		auto* ms = reinterpret_cast<MSLLHOOKSTRUCT*>(lParam);
		// 未激活时收不到 WM_MOUSEWHEEL（它只发给焦点窗）：鼠标停在面板上滚动长译文，
		// 不转发的话会把后面的网页/程序滚走。这里把滚轮按原坐标送回面板自己。
		if (wParam == WM_MOUSEWHEEL && GetForegroundWindow() != self->hwnd)
		{
			const HWND target = WindowFromPoint(ms->pt);
			if (GetAncestor(target, GA_ROOT) == self->hwnd)
			{
				const int delta = static_cast<short>(HIWORD(ms->mouseData));
				PostMessage(self->hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, delta),
					MAKELPARAM(ms->pt.x, ms->pt.y));
				return 1;
			}
			return CallNextHookEx(nullptr, code, wParam, lParam);
		}
		// 已激活（用户正在输入 / 读结果）时靠窗口失焦收起；未激活时没有任何焦点事件，
		// 只能靠这里的"点面板外"。固定后两种都不收。
		if (self->pinned_ || self->activated_) return CallNextHookEx(nullptr, code, wParam, lParam);
		if (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN)
		{
			const HWND target = WindowFromPoint(ms->pt);
			const HWND root = GetAncestor(target, GA_ROOT);
			if (root == self->hwnd) return CallNextHookEx(nullptr, code, wParam, lParam);
			self->RequestClose(false);
		}
	}
	return CallNextHookEx(nullptr, code, wParam, lParam);
}
