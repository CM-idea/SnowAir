#include "pch.h"
#include <dwmapi.h>

// DWM 隐身开关（Win8+）：属性值为 TRUE 时窗口照常合成但不显示到屏幕上。
#ifndef DWMWA_CLOAK
#define DWMWA_CLOAK 13
#endif
#include <include/D2D.h>
#include "../App.h"
#include "../Lang.h"
#include "../Setting.h"
#include "../Plugin/PluginHost.h"
#include "../Update.h"
#include "../Util.h"
#include "../RunLog.h"
#include "WinSetting.h"
#include "KeySimManager.h"
#include "SettingTheme.h"
#include "SettingWidgets.h"
#include "WinClipboard.h"
#include "WinQuickTranslate.h"
#include "WinPin.h"        // applyPinAwareTopmost：判断当前有没有贴图
#include "ClipPin.h"       // 同上（贴屏）

// 子页面头文件（集中 include，避免 WinSetting.h 膨胀）
#include "WinSettingHotkeys.h"
#include "WinSettingSystemKeys.h"
#include "WinSettingQuickTranslate.h"
#include "WinSettingHistory.h"
#include "WinSettingPlugins.h"
#include "WinSettingAppearance.h"
#include "WinSettingFeatures.h"
#include "WinSettingAbout.h"
#include "../Tool/IconCodes.h"

// 说明：
//   设计 Token 已统一迁移到 SettingTheme.h（namespace SettingTheme）。
//   构件库统一在 SettingWidgets.h/cpp（namespace SettingUi）。
//   本文件不再保留任何本地命名空间，单一事实源 = SettingTheme。

std::unique_ptr<WinSetting> winSetting;

namespace {
	unsigned long long gSettingUid = 0;   // 每建一个设置窗 +1
}

WinSetting::WinSetting() : Ling::WinBase()
{
	uid = ++gSettingUid;
	// ★ 主题必须先套用：SettingTheme 的语义色是运行时变量，各子页在构建时就把它读进控件了，
	//   所以要在建窗（onCreated → loadPage）之前按设置重写一遍调色板。
	SettingTheme::apply(Setting::get()->getAppTheme());
	onDestroy.add([uid = uid]() {
		RunLog::info(L"settings: window destroyed");
		Ling::App::get()->dq.TryEnqueue([uid]() {
			// 关闭后可能已经开了新窗口，旧回调不能把新实例 reset 掉
			if (!winSetting || winSetting->uid != uid) return;
			winSetting.reset();
			// 设置页属于"用完即关"的窗口：关掉后若一个窗口都不剩，就把空闲的图形设备放掉，
			// 并把工作集里的闲页换出去。否则它会一直挂在二十几 MB 不回落 —— 截图会话收工
			// 是同一套处理（见 WinCap::onClosed）。
			auto* app = Ling::App::get();
			if (app && app->windows.empty()) {
				Ling::D2D::dispose();
				SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
			}
			else if (KeySimManager::get().isOnlyBadgeWindow()) {
				// 全局鼠标状态图标常驻时 D2D 设备还要留着画图标；但设置页关闭后仍应把
				// 工作集里的闲页换出去，避免“开启图标后关设置页内存不回落”。
				SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
			}
			});
		});
	setTitle(Lang::get(L"setting.title"));
	setSize(880, 600);
	setCenter();
	// ★ 使用 WS_OVERLAPPEDWINDOW：启用系统原生标题栏
	//   - 自带可拖动标题栏 + 最小/最大化/关闭 3 个系统按钮
	//   - 关闭按钮悬停自动使用 Windows 默认红色背景，无需自绘
	// 分层窗口走重定向表面，DirectComposition 的内容不会显示，不能用 WS_EX_LAYERED
	// 贴图 / 贴屏是 WS_EX_TOPMOST，普通设置页会被它们盖住（连同下拉 / 弹层）。
	// 设置页被激活时临时置顶、失去激活就退回普通层；用 WM_ACTIVATE 而不是
	// WM_SETFOCUS/WM_KILLFOCUS——焦点落到子控件（输入框/提示）时窗口并没有失去激活。
	onActivate.add([this](bool active) { applyPinAwareTopmost(active); });
	createNativeWindow(
		NULL,
		WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN
	);
}

WinSetting::~WinSetting()
{
	// 自绘取色器浮层挂在各子页的色块上：宿主销毁前先隐藏并延后释放，避免悬垂指针
	SettingUi::closeColorPicker(this);
	// 页内 Modal 挂在宿主节点上（Window 作用域才是独立置顶窗）；宿主销毁前先静默收掉，避免留下孤儿遮罩。
	SettingUi::Modal::dismissFor(this);
	// 注销「?」气泡：SettingUi 里存的是裸指针，窗口销毁后必须清掉，避免悬垂引用
	SettingUi::attachHelpTip(nullptr);
}

void WinSetting::init()
{
	init(0);
}

void WinSetting::init(int pageIndex)
{
	RunLog::info(wfmt(L"settings: window init page=%d existing=%d",
		pageIndex, (winSetting && winSetting->hwnd && IsWindow(winSetting->hwnd)) ? 1 : 0));
	// 未固定的剪切板浮层先收起；固定过的保留。
	WinClipboard::closeIfOpenUnlessPinned();
	// 快捷翻译是独立面板：用户点了「窗口固定」就让它留在设置窗上方，不再强制收起
	WinQuickTranslate::closeIfOpenUnlessPinned();
	if (!winSetting || !winSetting->hwnd || !IsWindow(winSetting->hwnd))
		winSetting.reset(new WinSetting());	// 建完窗按当前设置应用一次「历史记录」入口可见性。
	// 不能写在构造函数里：那时全局 winSetting 还没赋值，applyHistoryMenuVisibility 会直接返回，
	// 表现就是「停用历史记录开了，重开设置页那一项又冒出来」
	applyHistoryMenuVisibility();
	// 新建和已存在都抢一次前台焦点（不置顶）
	winSetting->bringToForeground();
	winSetting->showPage(pageIndex);
}

D2D1_RECT_F WinSetting::modalContentRect()
{
	if (!winSetting || !winSetting->body) return D2D1::RectF(0, 0, 0, 0);
	Ling::Node* anchor = winSetting->cardNode ? winSetting->cardNode : winSetting->content;
	if (!anchor) return D2D1::RectF(0, 0, 0, 0);
	// Node::layout 已经把祖先的 x/y 累加进 x/y（见 Ling::Node::layout），这里不能再沿
	// parent 链求和，否则会把 sideNav/rightArea 的偏移重复加一遍，遮罩整体右移。
	return D2D1::RectF(anchor->x, anchor->y, anchor->x + anchor->w, anchor->y + anchor->h);
}

Ling::Node* WinSetting::modalContentHost()
{
	if (!winSetting || !winSetting->body) return nullptr;
	return winSetting->cardNode ? winSetting->cardNode : winSetting->content;
}

void WinSetting::toggle()
{
	togglePage(0);
}

void WinSetting::togglePage(int pageIndex)
{
	if (winSetting && winSetting->hwnd && IsWindow(winSetting->hwnd)
		&& IsWindowVisible(winSetting->hwnd)
		&& !IsIconic(winSetting->hwnd)
		&& GetForegroundWindow() == winSetting->hwnd) {
		// 已在前台：就在这一页 → 关闭；在别的页 → 切过去
		if (winSetting->menuIndex == pageIndex) winSetting->close();
		else winSetting->showPage(pageIndex);
		return;
	}
	init(pageIndex);
}

// 设置页在被使用时要压在贴图（含贴屏）上面，否则贴图会盖住内容、下拉和弹层。
// 只在真的有贴图时才升置顶：不开贴图的用户，设置页保持普通窗口（不额外压别的软件）。
void WinSetting::applyPinAwareTopmost(bool on)
{
	if (!hwnd) return;
	if (on && !WinPin::hasWindow() && !ClipPin::hasAny()) return;
	SetWindowPos(hwnd, on ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

// 打开设置时切到前台并获得焦点：最小化则还原；SetForegroundWindow 被前台锁拒绝时，
// 借"临时置顶再取消置顶"把它顶到前台（只是拿焦点的兜底，不留置顶状态）。
void WinSetting::bringToForeground()
{
	if (!hwnd) return;
	ShowWindow(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_SHOW);
	SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
	if (!SetForegroundWindow(hwnd)) {
		SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
		SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
		SetForegroundWindow(hwnd);
	}
	SetFocus(hwnd);
}

// 侧栏「截图历史」菜单（索引 5）按开关显隐：关掉历史后设置里不再出现这一项
void WinSetting::applyHistoryMenuVisibility()
{
	if (!winSetting || winSetting->menus.size() <= 5) return;
	auto* item = winSetting->menus[5];
	if (!item) return;
	if (Setting::get()->getDisableCaptureHistory()) item->hide();
	else item->show();
}

void WinSetting::dispose()
{
	// 先真正 DestroyWindow 再释放对象：~WinBase 不会销毁 HWND，而退出时消息循环已经结束，
	// 若只 reset()，窗口会留下一块"内容已拆、窗口还在"的白板，一直挂到进程退出（期间显示未响应）。
	// 这里先关窗，白板就根本不会出现，后面的子页析构都在屏幕外完成。
	if (winSetting && winSetting->hwnd) winSetting->close();
	winSetting.reset();
}

// 菜单项附属数据：图标 + 文字标签，用于在 hover/选中时同步更新颜色
struct MenuItemData {
	Ling::Label* icon{ nullptr };
	Ling::Label* lab{ nullptr };
	winrt::event_token enterTok{};
	winrt::event_token leaveTok{};
};
static std::vector<MenuItemData> gMenuData;

// 菜单视觉：根据选中/未选中应用风格
//   选中 = sidebarSelected 底 + sidebarSelectedFg 字（浅色=浅灰底深字；深色=深灰底浅字）
//   未选中 = 透明底 + mutedForeground 字，悬停→sidebarAccent + foreground
static void ApplyMenuItemStyle(Ling::Button* item, bool selected, MenuItemData& data)
{
	using namespace SettingTheme;
	item->setBorderRadius(radiusMd);
	item->setHeight(menuItemH);
	item->setFlexDirection(Ling::FlexDirection::Row);
	item->setAlignItems(Ling::Align::Center);
	item->setJustifyContent(Ling::Justify::Start);
	item->setMarginBottom(menuGap);
	item->setPadding(sp2, sp3, sp2, sp3);

	// 移除旧的 hover 订阅，避免重复累积
	item->onEnter.remove(data.enterTok);
	item->onLeave.remove(data.leaveTok);

	auto setFg = [item, &data](uint32_t c) {
		item->setColor(c);
		if (data.lab)  data.lab->setColor(c);
		if (data.icon) data.icon->setColor(c);
	};

	if (selected) {
		item->setBg(sideSelected);
		item->setHoverBg(sideSelected);
		setFg(sidebarSelectedFg);
	}
	else {
		item->setBg(0);                           // 透明（露出窗口最外层的底）
		item->setHoverBg(sideHover);
		setFg(textSecondary);
		data.enterTok = item->onEnter.add([&data, item](Ling::Button*) {
			item->setColor(SettingTheme::textPrimary);
			if (data.lab)  data.lab->setColor(SettingTheme::textPrimary);
			if (data.icon) data.icon->setColor(SettingTheme::textPrimary);
		});
		data.leaveTok = item->onLeave.add([&data, item](Ling::Button*) {
			item->setColor(SettingTheme::textSecondary);
			if (data.lab)  data.lab->setColor(SettingTheme::textSecondary);
			if (data.icon) data.icon->setColor(SettingTheme::textSecondary);
		});
	}
}

void WinSetting::onCreated()
{
	enableShadow();

	// 深色主题：连系统标题栏一起切成深色（Win10 1809+，属性 20 = DWMWA_USE_IMMERSIVE_DARK_MODE）
	if (SettingTheme::isDark() && hwnd) {
		BOOL dark = TRUE;
		DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
	}

	// 「?」说明气泡（工具栏停悬气泡那套外壳）：需要宿主 hwnd，只能在窗口创建后构造。
	// 必须在 loadPage 之前注册 —— 子页构建时 optionRow/groupLabel 会据此生成问号。
	helpTip_ = std::make_unique<SettingUi::HoverTip>(this);
	SettingUi::attachHelpTip(helpTip_.get());

	// 整体背景：画布浅灰（右侧白色内容卡片悬浮其上）
	body->setBg(SettingTheme::canvas);
	body->setFlexDirection(Ling::FlexDirection::Row);

	// ===================== 左侧导航栏（透明悬浮于画布上，菜单项直接落在浅灰底） =====================
	auto sideNav = body->makeChild<Ling::Node>();
	sideNav->setWidth(SettingTheme::sideWidth);
	sideNav->setHeightPercent(100.f);
	sideNav->setFlexDirection(Ling::FlexDirection::Column);
	sideNav->setJustifyContent(Ling::Justify::SpaceBetween);
	sideNav->setBg(0);   // 透明 → 露出画布浅灰底
	// (left, top, right, bottom)：左右用 sidePadX，上下用 sidePadY
	// 菜单项右边缘 = sideWidth - sidePadX，其到白色卡片左边缘的间隙 = sidePadX，
	// 正好等于菜单项左边缘到窗口的间距（sidePadX），实现左右对称留白。
	sideNav->setPadding(SettingTheme::sidePadX, SettingTheme::sidePadY,
		SettingTheme::sidePadX, SettingTheme::sidePadY);

	{
		auto brandTop = sideNav->makeChild<Ling::Node>();
		brandTop->setFlexDirection(Ling::FlexDirection::Row);
		brandTop->setAlignItems(Ling::Align::Center);
		brandTop->setMarginBottom(SettingTheme::sp6);

		// LOGO：直接用图标字体里的 LOGO 字形（放大 + 换成应用图标那支绿），不套深色方块
		auto logoBox = brandTop->makeChild<Ling::Node>();
		logoBox->setSize(44.f, 44.f);
		logoBox->setMarginRight(SettingTheme::sp2);   // LOGO 与右侧文字之间的间距（收窄）

		auto logoLabel = logoBox->makeChild<Ling::Label>();
		logoLabel->setText(Icon::Logo);
		logoLabel->setFontFamily(Icon::Family);
		logoLabel->setFlexGrow(1.0);
		logoLabel->setHeightPercent(100.f);
		logoLabel->setAlignItems(Ling::Align::Center);
		logoLabel->setJustifyContent(Ling::Justify::Center);
		logoLabel->setColor(0x34C759FF);             // #34C759
		logoLabel->setFontSize(40.f);

		// 软件名两行
		auto brandText = brandTop->makeChild<Ling::Node>();
		brandText->setFlexDirection(Ling::FlexDirection::Column);
		brandText->setFlexGrow(1.0);

		auto appLabel = brandText->makeChild<Ling::Label>();
		appLabel->setText(L"SnowAir");
		appLabel->setFontSize(SettingTheme::fontXl);
		appLabel->setColor(SettingTheme::textPrimary);

		auto subLabel = brandText->makeChild<Ling::Label>();
		subLabel->setText(L"设置中心");
		subLabel->setFontSize(SettingTheme::fontSm);
		subLabel->setColor(SettingTheme::textSecondary);
	}

	initMenuItems(sideNav);

	// 底部版本号取自 exe 的版本资源，与关于页同源。
	auto versionLabel = sideNav->makeChild<Ling::Label>();
	const auto appVer = Util::getAppVersion();
	versionLabel->setText(wfmt(L"V%d.%d.%d%s", appVer[0], appVer[1], appVer[2], SettingUi::kEditionTag));
	versionLabel->setFontSize(SettingTheme::fontXs);
	versionLabel->setColor(SettingTheme::textTertiary);

	// ===================== 右侧内容区：浅灰画布 + 白色固定尺寸圆角卡片 =====================
	// 白色卡片固定铺满右侧可用高度（不随内容多少伸缩 —— 解决"内容少时卡片拉短/内容多时
	// 卡片拉长"的问题）；滚动发生在卡片内部，滚动条绘制在卡片右缘内部，不再落到窗口最右
	// 边缘的浅灰画布上。
	auto rightArea = body->makeChild<Ling::Node>();
	rightArea->setFlexGrow(1.0);
	// 右内容区是 body(Row) 的 flex 项：Yoga 默认 flexShrink=0 且 min-width:auto，
	// 会被内容中最宽单行文字的 min-content 撑开，导致卡片/内容区整体溢出窗口右缘。
	// 显式允许水平收缩 + min-width:0，让它收缩到窗口可用宽度（配合下方层层 min-width:0 与 Text 折行）。
	rightArea->setFlexShrink(1.f);
	YGNodeStyleSetMinWidth(rightArea->node, 0.f);
	rightArea->setHeightPercent(100.f);
	rightArea->setPadding(0.f, SettingTheme::cardOutset,
		SettingTheme::cardOutset, SettingTheme::cardOutset);
	rightArea->setBg(0);   // 透出画布浅灰

	// 白色圆角卡片本体：固定铺满 rightArea（flexGrow 撑满高度），卡片高度恒定。
	auto card = rightArea->makeChild<Ling::Node>();
	card->setWidthPercent(100.f);
	card->setHeightPercent(100.f);
	card->setFlexGrow(1.0);
	card->setFlexShrink(1.0);
	// 关键：解除 flex 项目默认的 min-width:auto。
	//   Yoga 计算 min-content 时用"无约束"测量（单行整宽），若不禁用，长文本会把
	//   卡片下限锁在"单行整宽"，即使底层 Text 已支持折行也无法把卡片收缩回可用宽度。
	//   min-width:0 允许卡片水平收缩到可用宽度，配合 Text 折行才能真正让内容不被撑宽。
	YGNodeStyleSetMinWidth(card->node, 0.f);
	card->setFlexDirection(Ling::FlexDirection::Column);
	card->setBg(SettingTheme::card);
	// 内容卡不画 1px 描边：描边沿 16px 圆弧逐段抗锯齿，在深色底上会呈现为颗粒。
	// 卡片边界改由底色差 + 圆角本身表达。
	card->setBorderRadius(SettingTheme::contentCardRadius);
	cardNode = card;   // 视口容器：QuickFeatures 页直接挂这（不包外层滚动）

	// 卡片内部滚动容器：滚动条绘制在卡片右缘内部
	contentScroll = card->makeChild<Ling::ScrollerBox>();
	contentScroll->setFlexGrow(1.0);
	contentScroll->setHeightPercent(100.f);
	// 普通内容页默认不显示滚动条；全局热键 / 系统按键在 loadPage 中单独启用。
	contentScroll->setScrollBarVisible(false);
	contentScroll->setScrollBarWidth(4.f);
	contentScroll->setScrollBarInset(10.f, 10.f);
	contentScroll->setScrollBarColors(Ling::Color(SettingTheme::contentBorder),
		Ling::Color(SettingTheme::contentBorderHover));
	YGNodeStyleSetMinWidth(contentScroll->node, 0.f);
	contentScroll->content->setFlexDirection(Ling::FlexDirection::Column);
	contentScroll->content->setPadding(SettingTheme::contentPadX, SettingTheme::contentPadY,
		SettingTheme::contentPadX, SettingTheme::contentPadY);
	// 注意：不允许把 content 高度撑满视口（不要 setMinHeightPercent(100%)）。
	// 普通内容页高度必须纯由内容驱动 —— 视口相关高度在「拉高→缩回」后容易残留：
	// content->h 卡在拉高时的峰值，导致底部多余空白 + 假滚动条。
	// 本容器（contentScroll）只服务普通内容页；Quick 页已直接挂 cardNode，不信赖此容器。

	// 子页挂接到此（内容 padding 由 contentScroll->content 提供）
	content = contentScroll->makeChild<Ling::Node>();
	content->setWidthPercent(100.f);
	content->setFlexGrow(1.f);   // 撑满 contentScroll->content（扣除 padding 后的内容区），子页才能贴底
	// 关键：允许 content 被父容器（contentScroll->content）压缩。
	//   Yoga 默认 flexShrink=0，且 min-height:auto / min-content 会把 content 的下限锁在
	//   "子页内容高度"。这只在父容器为 definite height 时才体现（Quick 页 case 1 把
	//   contentScroll->content 锁 100% 视口高）：若不解除，消息越高 content 越高，整个页面
	//   被内容撑出视口、外层 contentScroll 出现滚动条、把固定高度的输入区顶到折叠区之下
	//   —— 正是"拉高再缩矮被裁剪"的根因（composer 固定高度 + 消息流 stretch=1）。
	//   对普通内容页无副作用：那种场景 contentScroll->content 是 auto 高度，容器高度本由
	//   content 驱动，flexShrink=1 在 auto 容器里不会触发收缩，整页滚动照常。
	content->setFlexShrink(1.f);
	YGNodeStyleSetMinHeight(content->node, 0.f);
	YGNodeSetMinContentHeight(content->node, 0.f);
	YGNodeStyleSetMinWidth(content->node, 0.f);
	content->setFlexDirection(Ling::FlexDirection::Column);

	// 加载默认页（热键页 index=0）
	loadPage(menuIndex);

	// 按周期进行的静默版本检查：应用长期不退出时，靠「打开设置」补上到期检查；
	// 周期以本地上午 10 点为界，未到 10 点则只安排等待。
	Update::checkLater();

	// onCreated 早于 createNativeWindow 的 layout()，先手动排版，避免首帧节点都在 (0,0)
	layout();

	// cloak 期间窗口照常合成但不可见；首帧内容上屏后再解除，避免只露出边框/投影
	BOOL cloak = TRUE;
	DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
	SetWindowPos(hwnd, nullptr, x, y, (int)w, (int)h,
		SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
	show();
	UpdateWindow(hwnd);
	DwmFlush();
	cloak = FALSE;
	DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
}

// 8 菜单：按键顺序 Hotkeys → Quick → SystemKeys → Appearance → Features → History → Plugins → About
void WinSetting::initMenuItems(Ling::Node* sideNav)
{
	const std::wstring keys[8] = {
		L"setting.hotkeys",
		L"setting.quick",
		L"setting.systemKeys",
		L"setting.appearance",
		L"setting.function",
		L"setting.history",
		L"setting.plugins",
		L"setting.about",
	};
	const wchar_t* icons[8] = {
		Icon::Hotkey,      // 全局热键
		Icon::Quick,       // 快捷翻译
		Icon::SystemKeys,  // 系统按键
		Icon::Appearance,  // 外观设置
		Icon::Function,    // 功能设置
		Icon::Folder,      // 截图历史
		Icon::Plugin,      // 插件集成
		Icon::Logo,        // 关于
	};
	menus.clear();
	gMenuData.assign(8, MenuItemData{});

	auto menuBox = sideNav->makeChild<Ling::Node>();
	menuBox->setFlexGrow(1.0);
	menuBox->setFlexDirection(Ling::FlexDirection::Column);
	menuBox->setJustifyContent(Ling::Justify::Start);

	for (int i = 0; i < 8; ++i) {
		auto menuItem = menuBox->makeChild<Ling::Button>();
		menuItem->setWidthPercent(100.f);
		menuItem->setText(L""); // 内部 Text 置空，由手动 Label 控制
		menuItem->setFlexDirection(Ling::FlexDirection::Row);
		menuItem->setAlignItems(Ling::Align::Center);
		menuItem->setJustifyContent(Ling::Justify::Start);

		auto& d = gMenuData[i];
		d.icon = menuItem->makeChild<Ling::Label>();
		d.icon->setText(icons[i]);
		d.icon->setFontFamily(Icon::Family);
		d.icon->setFontSize(18.f);
		d.icon->setMarginRight(SettingTheme::sp3);
		d.icon->setFlexShrink(0.f);

		d.lab = menuItem->makeChild<Ling::Label>();
		d.lab->setText(Lang::get(keys[i]));
		d.lab->setFontSize(SettingTheme::fontLg);
		d.lab->setFlexShrink(1.f);

		ApplyMenuItemStyle(menuItem, i == menuIndex, d);
		menuItem->onClick.add([this](auto mi) { onMenuItemClick(mi); });
		menus.push_back(menuItem);
	}
	// 「停用截图历史」开启时隐藏该菜单项
	applyHistoryMenuVisibility();
}

void WinSetting::onMenuItemClick(Ling::Button* menuItem)
{
	auto index = Ling::Util::getIndex(menus, menuItem);
	if (index < 0) return;
	if (index == menuIndex) {
		// 已在该页：关于页的绿色「立即更新」按钮在这里恢复默认（不重建整页）
		if (index == 7 && pageAbout) pageAbout->resetCheckButton();
		return;
	}

	// 切换选中样式
	ApplyMenuItemStyle(menus[menuIndex], false, gMenuData[menuIndex]);
	menuIndex = index;
	ApplyMenuItemStyle(menuItem, true, gMenuData[menuIndex]);

	// 点击回调运行在 win->onMouseUp 派发中，同步销毁旧页会留下悬空回调，故延后切页
	scheduleLoadPage(menuIndex);
}

void WinSetting::scheduleLoadPage(int index)
{
	pendingPage = index;
	if (pageQueued) return;   // 已排队：只更新目标页，避免连点堆积
	pageQueued = true;
	if (auto* app = Ling::App::get()) {
		const auto id = uid;
		app->dq.TryEnqueue([id]() {
			// 排队期间窗口可能已被关掉并重开，旧回调不能落到新实例上
			if (!winSetting || winSetting->uid != id) return;
			winSetting->pageQueued = false;
			const int idx = winSetting->pendingPage;
			winSetting->pendingPage = -1;
			if (idx >= 0) winSetting->loadPage(idx);
		});
		return;
	}
	pageQueued = false;   // 无调度队列时兜底：同步切页
	loadPage(index);
}

// 切到指定菜单页（托盘菜单「快捷翻译 / 截图历史 / 设置」用）。已打开时也生效；
// 与 onMenuItemClick 的区别是"目标页就是当前页"时直接返回，不重建页面。
void WinSetting::showPage(int index)
{
	PluginHost::instance().setRackPreview(false);
	if (menus.empty() || gMenuData.empty()) return;
	if (index < 0) index = 0;
	if (index > (int)menus.size() - 1) index = (int)menus.size() - 1;
	if (index == menuIndex) return;
	ApplyMenuItemStyle(menus[menuIndex], false, gMenuData[menuIndex]);
	menuIndex = index;
	ApplyMenuItemStyle(menus[menuIndex], true, gMenuData[menuIndex]);
	loadPage(menuIndex);
}

// 按 index 构建对应子页面。
// 约定：子页继承 Ling::Node。此处采用与 Ling::Node::makeChild 等价的手动挂接
// （个别 VS 版本在复杂派生链路中对 `std::derived_from<T, Node>` requires 子句
// 的判定偶有失败，因此直接 new 并 setChild，避免模板约束的编译器误差）。
void WinSetting::loadPage(int index)
{
	if (!content) return;

	// 切页前先静默收掉页内 Modal（自定义标签 / 回溯次数等）：它挂在旧页的状态上，
	// 不能跟着旧页一起被销毁；菜单点击切页时也走这里。
	SettingUi::Modal::dismissFor(this);

	// 若上一页是「直挂视口容器」的页（QuickTranslate / History / Plugins / About）：它们不经 contentScroll，
	// 切走前必须先把 contentScroll 恢复显示、并把页面从 cardNode 摘除，
	// 否则页面残留为 cardNode 子节点、contentScroll 被 display:none 钉死。
	// 热键页的延时秒数框会在悬停时接管滚轮；切页前恢复，避免新页面无法滚动。
	contentScroll->setWheelEnabled(true);
	contentScroll->show();
	// 只给内容较长的全局热键、系统按键页显示右侧滚动条；其他普通页保持原来的隐藏样式。
	contentScroll->setScrollBarVisible(index == 0 || index == 2);
	// 内容卡默认用背景色；快捷翻译页会把它改成画布色（见 case 1）
	if (cardNode) cardNode->setBg(SettingTheme::card);
	if (pageQuick) {
		cardNode->removeChild(pageQuick);   // 立即销毁 pageQuick（返回值丢弃 == 解构）
		pageQuick = nullptr;
	}
	if (pageHistory) {
		cardNode->removeChild(pageHistory);
		pageHistory = nullptr;
	}
	if (pageAbout) {
		cardNode->removeChild(pageAbout);
		pageAbout = nullptr;
	}
	if (pagePlugins) {
		cardNode->removeChild(pagePlugins);
		pagePlugins = nullptr;
	}

	// 清理旧子页：先手动置空指针（避免访问悬空），再清空 content 的所有子节点
	pageHotkeys    = nullptr;
	pageQuick      = nullptr;
	pageSysKeys    = nullptr;
	pageHistory    = nullptr;
	pagePlugins    = nullptr;
	pageAppearance = nullptr;
	pageFeatures   = nullptr;
	pageAbout      = nullptr;
	content->removeAllChildren();

	// 恢复外层 content 为「内容驱动 + 允许整页滚动」的默认态，供普通内容页使用。
	// 高度保持 Auto：完全由子页内容决定。绝不 setMinHeightPercent(100%) 撑满视口 ——
	// 视口相关高度在「拉高→缩回」后可能残留，导致底部多余空白 + 假滚动条。
	YGNodeStyleSetHeightAuto(contentScroll->content->node);

	// 让子页占满 content
	auto makeFullFill = [](Ling::Node* n) {
		n->setWidthPercent(100.f);
		n->setFlexGrow(1.0);
		n->setFlexShrink(1.0);
		// 关键：解除 flex 项目默认的 min-content 下限（min-height:auto / min-width:auto），
		// 并允许被 content 压缩。否则子页会因内容高度撑满而拒绝被压缩，
		// 内部 ScrollerBox 拿不到受限高度、不出现溢出、无法滚动。
		// min-width:0 则让长文本在水平方向也能收缩（配合 Text 折行），避免把卡片撑宽。
		// 与 ScrollerBox 构造函数同策略（绝对 min-*:0 更可靠）。
		YGNodeStyleSetMinHeight(n->node, 0.f);
		YGNodeStyleSetMinWidth(n->node, 0.f);
		n->setFlexDirection(Ling::FlexDirection::Column);
	};

	// 等价于 makeChild<T>(this)：new → adoptChild 挂接 + 所有权转移（SettingUi 友元模板访问 protected setChild）
	auto adopt = [this](Ling::Node* child) {
		SettingUi::adoptChild(content, child);
	};

	// 菜单顺序：0=Hotkeys 1=Quick 2=SystemKeys 3=Appearance 4=Features 5=History 6=Plugins 7=About
	switch (index) {
	case 0:
		pageHotkeys = new WinSettingHotkeys(this);
		adopt(pageHotkeys); makeFullFill(pageHotkeys);
		break;
	case 1:
		// 快捷翻译页自管理布局（仅页内 msgScroll/histScroll 滚动），
		// 直接把该页塞进视口容器、不包外层整页滚动面板。
		// 做法：隐藏整页滚动的 contentScroll，把 pageQuick 直接挂到 cardNode（=视口容器）。
		// 于是页面高度恒等于视口高度（definite height），Yoga 以受限高度测量子页；
		// 子页内 topBar(固定32) + msgWrap(flexGrow) + inputArea(底部输入区) 在受限高度内排布，
		// 记录流占满剩余空间并内部滚动、固定高度的输入区始终贴底完整可见。
		// 从结构上彻底移除外层 ScrollBox —— 杜绝 "内容把外层撑出视口 → 整页滚动条 → 输入区被
		// 折叠在滚动区之下" 这一"拉高再缩矮被裁剪"的根因。
		contentScroll->hide();
		pageQuick = new WinSettingQuickTranslate(this);
		SettingUi::adoptChild(cardNode, pageQuick);
		makeFullFill(pageQuick);
		// 快捷翻译页自行铺画布底色并占满内容区，
		// 因此这里不再加 contentPad，否则画布铺不满、边缘会露出卡片底色。
		pageQuick->setPadding(0.f, 0.f, 0.f, 0.f);
		// 让内容卡自己也用画布色：页面画布铺满后，圆角处的抗锯齿两侧同色，不再出现颗粒
		cardNode->setBg(SettingTheme::canvas);
		break;
	case 2:
		// 系统按键：命令表内容铺出来（见 CommandKeys / WinSettingSystemKeys）
		pageSysKeys = new WinSettingSystemKeys(this);
		adopt(pageSysKeys); makeFullFill(pageSysKeys);
		break;
	case 3:
		pageAppearance = new WinSettingAppearance(this);
		adopt(pageAppearance); makeFullFill(pageAppearance);
		break;
	case 4:
		pageFeatures = new WinSettingFeatures(this);
		adopt(pageFeatures); makeFullFill(pageFeatures);
		break;
	case 5:
		// 截图历史页：底部一行（打开目录 / 清空历史 / 当前条目）需始终贴住视口底部 →
		// 与快捷翻译页同策略，直接把该页塞进视口容器 cardNode（页面高度恒等于视口高度），
		// 页内只让中部缩略图网格自建滚动，底行因此恒贴底、不随网格滚走。
		contentScroll->hide();
		pageHistory = new WinSettingHistory(this);
		SettingUi::adoptChild(cardNode, pageHistory);
		makeFullFill(pageHistory);
		// 页面自带内容内边距（原先由 contentScroll->content 提供）
		pageHistory->setPadding(SettingTheme::contentPadX, SettingTheme::contentPadY,
			SettingTheme::contentPadX, SettingTheme::contentPadY);
		break;
	case 6:
		// 插件集成页：底部工具栏需始终贴住视口底部，与截图历史页同策略。
		// 切走时由 loadPage 开头的 pagePlugins 清理分支摘除。
		contentScroll->hide();
		pagePlugins = new WinSettingPlugins(this);
		SettingUi::adoptChild(cardNode, pagePlugins);
		makeFullFill(pagePlugins);
		pagePlugins->setPadding(SettingTheme::contentPadX, SettingTheme::contentPadY,
			SettingTheme::contentPadX, SettingTheme::contentPadY);
		break;
	case 7:
		// 关于页要让分隔线与目录信息贴住卡片底，页面高度必须恒等于卡片高度。
		// 与「快捷翻译 / 截图历史」同策略：隐藏整页滚动容器，页面直接挂到视口容器 cardNode，
		// 页面再用 margin-top:auto 把按钮组顶到底部、目录信息压在最下面。
		contentScroll->hide();
		pageAbout = new WinSettingAbout(this);
		SettingUi::adoptChild(cardNode, pageAbout);
		makeFullFill(pageAbout);
		pageAbout->setPadding(SettingTheme::contentPadX, SettingTheme::contentPadY,
			SettingTheme::contentPadX, SettingTheme::contentPadY);
		break;
	}
}

LRESULT WinSetting::onHitTest(const POINT pos)
{
	POINT pt = pos;
	ScreenToClient(hwnd, &pt);
	// ★ 使用 WS_OVERLAPPEDWINDOW 后，系统原生标题栏自带：
	//    拖动、双击最大化、最小/最大化/关闭按钮（含关闭按钮悬停红底）
	// 这里仅保留 client 区的边缘 resize hit-test（非最大化时）
	if (!isMaximized) {
		// 原生标题栏下方是客户区上边界，不是窗口外边界：不能把它当成 HTTOP，
		// 否则鼠标停在标题栏与内容的交界处会显示上下调整大小光标（红线段位置）。
		// 上边交给原生 sizing border；交界处仅在左右边缘保留横向 resize。
		const int border = static_cast<int>(4 * dpi);
		if (pt.y >= 0 && pt.y < border) {
			if (pt.x >= 0 && pt.x < border) return HTLEFT;
			if (pt.x <= (int)w && pt.x >= (int)w - border) return HTRIGHT;
			return HTCLIENT;
		}
		auto result = borderHitTest(pt);
		if (result != HTCLIENT) return result;
	}
	return HTCLIENT;
}
