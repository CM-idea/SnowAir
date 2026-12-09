#include "pch.h"
#include "DesignKeys.h"
#include <commdlg.h>
#include <cstdlib>
#include <cwctype>
#include "../App.h"
#include "../Win/AnnotHost.h"
#include "../Win/WinCap.h"
#include "../Win/CutMask.h"
#include "../Lang.h"
#include "../Setting.h"
#include "../Tip.h"
#include "ToolSub.h"
#include "ToolCap.h"
#include "ToolInitialDefs.h"
#include "ToolColorPanel.h"
#include "ToolNestedPanel.h"
#include "IconCodes.h"
#include "ToolbarChrome.h"
#include "ToolbarTheme.h"
#include "PropSlider.h"
#include "SerialEmoji.h"
#include "../Shape/ShapeBase.h"
#include "../Shape/ShapeLine.h"
#include "../Shape/ShapeNumber.h"
#include "../Shape/ShapeRect.h"
#include "../History.h"

using namespace Microsoft::WRL;

namespace {
	std::vector<ToolSub*> g_toolSubs;
	// —— 演示画布：快照缩略图网格 ——
	// 快照缩略图：60×45，间距 12，圆角 5；一行最多 5 个，最多显示 3 行
	constexpr float kSnapCellW{ 60.f };
	constexpr float kSnapCellH{ 45.f };
	constexpr float kSnapGap{ 12.f };
	constexpr float kSnapRadius{ 5.f };
	constexpr int kSnapCols{ 5 };
	constexpr int kSnapRows{ 3 };   // 可见 3 行，超出滚动
	// 卡片下边距：卡片到属性栏底边 12
	constexpr float kSnapPadBottom{ 12.f };
	struct SliderCfg {
		const wchar_t* key;
		float min, max, def;
	};
	const std::pair<const wchar_t*, SliderCfg> sliderCfgs[]{
		{ L"rect",      { L"width",     1.f, 64.f,  4.f } },
		{ L"arrow",     { L"width",     1.f, 64.f,  4.f } },
		{ L"pen",       { L"width",     1.f, 64.f,  4.f } },
		{ L"number",    { L"radius",    6.f, 200.f, 24.f } },
		{ L"text",      { L"fontSize", 8.f, 333.f, 24.f } },
		{ L"mosaic",    { L"width",     0.f, 100.f, 30.f } },
		{ L"patina",    { L"width",     0.f, 100.f, 15.f } },
		{ L"watermark", { L"fontSize", 12.f, 200.f, 25.f } },
		{ L"highlight", { L"width",     1.f, 64.f,  4.f } },
		{ L"opacity",   { L"percent",  10.f, 100.f, 100.f } },
	};
	const SliderCfg* findSliderCfg(const std::wstring& tool)
	{
		for (auto& [id, cfg] : sliderCfgs) {
			if (tool == id) return &cfg;
		}
		return nullptr;
	}

	// 初始属性（外观 > 工具栏外观 > 初始属性）里存过的整型项；没存过返回 def
	int designInt(const wchar_t* tool, const wchar_t* key, int def)
	{
		auto* s = Setting::get();
		return s ? s->getToolDesignInt(tool, key, def) : def;
	}

	// 初始属性里该工具存过的默认数值（粗细 / 字号 / 大小），夹到当前滑条量程。
	// 没存过返回 false —— 调用点继续沿用滑条记忆 / 全局默认。
	bool designSliderValue(const wchar_t* tool, const wchar_t* key, float mn, float mx, float& out)
	{
		const int v = designInt(tool, key, -1);
		if (v < 0) return false;
		out = std::clamp((float)v, mn, mx);
		return true;
	}

	// —— 记忆工具样式（按工具记「上一次的形态 + 粗细」）——
	// 开关开启时优先用上次实际用过的值；关闭时行为与以前一致（初始属性 > 会话记忆）
	constexpr int kNoLast{ -999999 };
	bool rememberToolStyle()
	{
		auto* s = Setting::get();
		return s && s->getRememberToolStyle();
	}
	int rememberInt(const wchar_t* tool, const wchar_t* key, int def)
	{
		auto* s = Setting::get();
		// 开启「记忆工具样式」且存过 → 上次实际用过的值优先。
		if (s && s->getRememberToolStyle()) {
			const int v = s->getToolLastInt(tool, key, kNoLast);
			if (v != kNoLast) return v;
		}
		// 没开启记忆 / 记忆里没存过 → 回落到「初始属性」，都没配才用内置默认。
		// （只回落 def 会让「初始属性」在记忆关闭时彻底失效：图标按初始属性换，
		//   落笔却还是内置默认，两者对不上。）
		return designInt(tool, key, def);
	}
	void saveLastInt(const wchar_t* tool, const wchar_t* key, int v)
	{
		auto* s = Setting::get();
		if (s && s->getRememberToolStyle()) s->setToolLastInt(tool, key, v);
	}
	// 上次数值：开关开启且存过 → 用它；否则回落到初始属性。
	// memKey 是记忆里用的键（滑条键名），designKey 是「初始属性」里用的键（两者通常相同）。
	bool rememberedToolValue(const wchar_t* tool, const wchar_t* memKey, const wchar_t* designKey,
		float mn, float mx, float& out)
	{
		auto* s = Setting::get();
		if (s && s->getRememberToolStyle()) {
			const int v = s->getToolLastInt(tool, memKey, kNoLast);
			if (v != kNoLast) {
				out = std::clamp((float)v, mn, mx);
				return true;
			}
		}
		return designSliderValue(tool, designKey, mn, mx, out);
	}

	// 属性栏要显示的形态：按「初始属性」里配置的顺序排，并去掉被设为工具栏默认的那一款
	// （默认形态已经在工具栏按钮上，属性栏里不再重复）
	std::vector<ToolInitial::InitialChoice> orderedFormsFor(const wchar_t* defId, int defaultForm)
	{
		std::vector<ToolInitial::InitialChoice> out;
		const auto* def = ToolInitial::find(defId);
		if (!def || !def->forms) return out;
		out = *def->forms;
		auto* s = Setting::get();
		const std::wstring order = s ? s->getToolDesignStr(def->designId, L"order", L"") : L"";
		if (!order.empty()) {
			std::vector<ToolInitial::InitialChoice> sorted;
			std::vector<bool> used(out.size(), false);
			size_t pos = 0;
			while (pos < order.size()) {
				const size_t comma = order.find(L',', pos);
				const std::wstring tok = order.substr(pos, comma == std::wstring::npos ? std::wstring::npos : comma - pos);
				const int v = tok.empty() ? -1 : _wtoi(tok.c_str());
				for (size_t i = 0; i < out.size(); ++i) {
					if (!used[i] && out[i].value == v) { used[i] = true; sorted.push_back(out[i]); break; }
				}
				if (comma == std::wstring::npos) break;
				pos = comma + 1;
			}
			for (size_t i = 0; i < out.size(); ++i) if (!used[i]) sorted.push_back(out[i]);
			out.swap(sorted);
		}
		std::vector<ToolInitial::InitialChoice> shown;
		shown.reserve(out.size());
		for (const auto& c : out) if (c.value != defaultForm) shown.push_back(c);
		return shown;
	}

	// 属性栏里一组形态按钮的公共交互：点未选中的形态 = 切换；再点当前形态 = 回到默认形态。
	// 矩形 / 序号 / 标注三套形态共用这一条规则，避免某组漏做"再次点击取消"。
	int toggledForm(int current, int clicked, int defaultForm)
	{
		return current == clicked ? defaultForm : clicked;
	}

	// 线迹标注类工具的默认宽度由设置项 toolDefaultWidth 决定（默认 4）
	float strokeDefaultWidth(const std::wstring& tool, float fallback)
	{
		if (tool != L"rect" && tool != L"arrow" && tool != L"pen" && tool != L"highlight")
			return fallback;
		auto* s = Setting::get();
		return s ? (float)s->getToolDefaultWidth() : fallback;
	}
}

ToolSub::ToolSub(AnnotHost* win) : ToolbarWindow(), win(win)
{
	dpi = win->dpi;
	const int sizeMode = Setting::get() ? Setting::get()->getToolbarSize() : 1;
	btnSize = (sizeMode == 0) ? 48.f : (sizeMode == 2 ? 38.f : 42.f);
	iconInner = btnSize - 8.f;
	ToolbarTheme::propBtnSize = btnSize;
	ToolbarTheme::propIconInner = iconInner;
	ToolbarTheme::iconSize = btnSize * 0.5f;
	ToolbarTheme::propPad = (sizeMode == 0) ? 12.f : (sizeMode == 2 ? 9.f : 10.f);
	ToolbarTheme::propGap = (sizeMode == 0) ? 18.f : (sizeMode == 2 ? 14.f : 16.f);
	g_toolSubs.push_back(this);
	static bool sizeHookInstalled = false;
	if (!sizeHookInstalled && Setting::get()) {
		sizeHookInstalled = true;
		Setting::get()->addToolbarSizeListener([] {
			for (auto* sub : g_toolSubs) sub->applyToolbarSize();
		});
	}
	onDpiChanged.add([this]() { dpiChanged = true; });
	onSizeChanged.add([this]() {
		if (!dpiChanged) return;
		dpiChanged = false;
		refreshSize();
		this->win->layoutTools();
	});
	onKeyDown.add([this](UINT key) {
		// 属性栏输入框编辑中：键盘只给输入框，不能再转发成删除标注/全局快捷键。
		// Esc 例外：它是全局行为（退出截图等），小编辑框不为它让路。
		const bool wmEditing = wmTextBox && wmTextBox->isFocused();
		const bool numberEditing = numberInput && numberInput->isFocused();
		if (wmEditing || numberEditing) {
			if (key == VK_ESCAPE) this->win->forwardKey(key);
			return;
		}
		this->win->forwardKey(key);
	});
	createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP);
	colorPanel = std::make_unique<ToolColorPanel>(this);
	nestedPanel = std::make_unique<ToolNestedPanel>(this);
}

ToolSub::~ToolSub()
{
	flushRememberedSize();   // 会话直接结束时也把当前工具的粗细/字号落盘
	g_toolSubs.erase(std::remove(g_toolSubs.begin(), g_toolSubs.end(), this), g_toolSubs.end());
	// WinBase 析构不销毁 HWND：正常路径由 WinCap::onClosed 先 close，
	// 这里是兜底 —— 漏了就会留下"幽灵窗"，系统发 WM_DPICHANGED 时重入已释放对象
	if (hwnd) { close(); hwnd = nullptr; }
}

void ToolSub::onCreated()
{
	auto pad = ToolbarChrome::propBubbleContentPad(false);
	initChrome(ToolbarTheme::propPad, ToolbarTheme::propPad, pad.top, pad.bottom,
		Ling::FlexDirection::Row);
	onMouseMove.add([this](POINT pos) {
		// 当前形态不支持边数/角数时（矩形/椭圆/另一种形态）：置灰，悬停也不出提示/预览
		const bool onSides = sidesSliderActive()
			&& (sidesSlider->isPosIn(pos) || (sidesValue && sidesValue->isPosIn(pos)));
		// 荧光笔始终不是当前形态时：透明度滑条置灰，悬停无提示/预览
		const bool onMarker = markerOpacityActive()
			&& (markerOpacitySlider->isPosIn(pos)
				|| (markerOpacityValue && markerOpacityValue->isPosIn(pos)));
		const bool onWidth = slider
			&& (slider->isPosIn(pos) || (sliderValue && sliderValue->isPosIn(pos)));
		const bool wasHovering = sidesHover || sliderHover || markerOpacityHover;
		if (onSides != sidesHover) {
			sidesHover = onSides;
			if (onSides) {
				tip->showAbove(sidesSlider,
					Lang::get(sidesSliderStar ? L"tool.starPoints" : L"tool.polygonSides"));
				// 边数/角数改的是形状本身：画布上显示形状预览
				if (!win->sizePreviewSuppressed()) win->setSizePreviewHold(true, true);
			}
		}
		if (onMarker != markerOpacityHover) {
			markerOpacityHover = onMarker;
			if (onMarker) {
				tip->showAbove(markerOpacitySlider, Lang::get(L"tool.markerOpacity"));
				setPenOpacityPreview(true);
			}
			else {
				setPenOpacityPreview(false);
			}
		}
		if (onWidth != sliderHover) {
			sliderHover = onWidth;
			if (onWidth) {
				tip->showAbove(slider, Lang::get(getSliderTipKey()));
				// 二次选中本工具的标注时，改的就是它本身，不再画独立的画布预览
				if (!win->sizePreviewSuppressed()) win->setSizePreviewHold(true, false);
			}
		}
		if (wasHovering && !onSides && !onWidth && !onMarker) {
			tip->hide();
			win->setSizePreviewHold(false);
			setPenOpacityPreview(false);
		}
	});
	// 属性栏自己拿到滚轮时（它可能持有键盘焦点）：停在序号输入框上就加减序号
	onMouseWheel.add([this](POINT, float space) {
		if (space == 0.f) return;
		wheelNumberAt(space > 0.f ? 1 : -1);
	});
	// —— 快照缩略图：点击选中 / 拖拽换序（与图片编辑器图层拖拽同一套交互）——
	onMouseDown.add([this](POINT pos, bool isRight) {
		if (isRight || !demoSnapToolsBuilt()) return;
		snapDragFrom = snapIndexAt(pos);
		if (snapDragFrom < 0) return;
		// 点在缩略图上：先收悬停提示，别让「创建快照」之类的气泡跟着冒出来
		if (tip) tip->hide();
		snapDragging = true;
		snapDragMoved = false;
		snapDropSlot = -1;
		snapPressPos = pos;
		// 捕获鼠标：拖出属性栏时仍能收到 move/up，不会卡在拖拽态
		SetCapture(hwnd);
	});
	onMouseMove.add([this](POINT pos) {
		if (!snapDragging || !snapScroll) return;
		auto* cap = castAs<WinCap>(win);
		if (!cap) return;
		// 超过 4px 才算拖动，否则仍按点击处理
		const int dx = std::abs(pos.x - snapPressPos.x);
		const int dy = std::abs(pos.y - snapPressPos.y);
		if (!snapDragMoved && (std::max)(dx, dy) < (int)toPx(4.f)) return;
		const bool firstMove = !snapDragMoved;
		snapDragMoved = true;
		// 拖到网格上下边缘时自动滚一格，方便把缩略图挪到当前看不到的位置
		const float edge = toPx(8.f);
		const float top = snapScroll->y;
		const float bottom = snapScroll->y + snapScroll->h;
		if (pos.y < top + edge) snapScroll->scrollBy(-toPx(kSnapCellH));
		else if (pos.y > bottom - edge) snapScroll->scrollBy(toPx(kSnapCellH));

		snapDropSlot = snapSlotAt(pos);

		// 跟手预览：半透明卡片贴在鼠标上（body 坐标 = 窗口物理像素 / dpi）
		if (snapGhost) {
			if (firstMove) snapGhost->show();
			snapGhost->setPosition(Ling::Edge::Left, ((float)pos.x - toPx(kSnapCellW) * 0.5f) / dpi);
			snapGhost->setPosition(Ling::Edge::Top, ((float)pos.y - toPx(kSnapCellH) * 0.5f) / dpi);
		}
		refresh();   // 每帧刷新，保证预览跟手、插入光标位置实时更新
	});
	onMouseUp.add([this](POINT pos, bool isRight) {
		if (!snapDragging) return;
		const int idx = snapDragFrom;
		const bool moved = snapDragMoved;
		const int slot = snapDropSlot;
		snapDragging = false;
		snapDragFrom = -1;
		snapDragMoved = false;
		snapDropSlot = -1;
		if (snapGhost) snapGhost->hide();
		ReleaseCapture();
		auto* cap = castAs<WinCap>(win);
		if (isRight || idx < 0 || !cap) { refresh(); return; }
		if (moved && slot >= 0) {
			// 插入位置 → 目标下标：从前往后拖要减去自身占位
			const int n = cap->demoSnapshotCount();
			int to = slot > idx ? slot - 1 : slot;
			to = std::clamp(to, 0, (std::max)(0, n - 1));
			if (to != idx) cap->moveDemoSnapshot(idx, to);
			refresh();
			return;
		}
		// 未拖动 = 单击：必须仍落在同一张上
		if (snapIndexAt(pos) == idx) cap->selectDemoSnapshot(idx);
		refresh();
	});
}

void ToolSub::beginTool(const std::wstring& id)
{
	flushRememberedSize();   // 换工具前把上一个工具的粗细/字号按「记忆工具样式」落盘
	endMultiStyle();
	closeColorPanel();
	closeNestedPanel();
	tip->hide();
	win->setMainBarAnchorId(L"");   // 默认跟随当前工具（白板栏会再单独指定）
	contentNode->removeAllChildren();
	colorTrigger = nullptr;
	colorTriggerRing = nullptr;
	colorTriggerSwatch = nullptr;
	strokeBtn = nullptr;
	slider = nullptr;
	sliderValue = nullptr;
	sidesSlider = nullptr;
	sidesValue = nullptr;
	sidesSliderStar = false;
	sidesHover = false;
	suppressSidesSlider = false;
	hasSidesSliderBar = false;
	markerOpacitySlider = nullptr;
	markerOpacityValue = nullptr;
	markerOpacityHover = false;
	suppressMarkerOpacity = false;
	hasMarkerOpacityBar = false;
	wmTextBox = nullptr;
	numberInput = nullptr;
	noTailBtn = nullptr;
	numberShowsSelected_ = false;
	selectedNumberLabel_.clear();
	fillBtn = nullptr;
	dashBtn = nullptr;
	softBtn = nullptr;
	boldBtn = nullptr;
	italicBtn = nullptr;
	hiEllipseBtn = nullptr;
	hiRectBtn = nullptr;
	hiBorderBtn = nullptr;
	arrowDashBtn = nullptr;
	arrowRoundBtn = nullptr;
	lineBtn = nullptr;
	markerBtn = nullptr;
	roundBtn = nullptr;
	ellipseBtn = nullptr;
	polyBtn = nullptr;
	starBtn = nullptr;
	rectOpacityBtn = nullptr;
	angleBtn = nullptr;
	wmOpacityBtn = nullptr;
	patinaWmBtn = nullptr;
	emojiTrigger = nullptr;
	boardSwatches.clear();
	boardRings.clear();
	boardAdjustBtn = nullptr;
	boardPickBtn = nullptr;
	boardNoColorBtn = nullptr;
	boardCustomCanvas = nullptr;
	boardOpacityBtn = nullptr;
	recPlayBtn = nullptr;
	recAudioBtn = nullptr;
	recMicBtn = nullptr;
	recGifBtn = nullptr;
	recSaveBtn = nullptr;
	recCancelBtn = nullptr;
	recDoneBtn = nullptr;
	recTimerLabel = nullptr;
	overlayBtn = nullptr;
	overlayBaseLabel = nullptr;
	overlayTopLabel = nullptr;
	overlayFlag = nullptr;
	styleToggles.clear();
	sizeExtraW = 0.f;
	sizeExtraH = 0.f;
	// 快照属性栏：切到别的工具时整套指针作废
	snapRow = nullptr;
	snapDeleteBtn = nullptr;
	snapSaveBtn = nullptr;
	snapScroll = nullptr;
	snapCanvas = nullptr;
	snapBadges.clear();
	snapDragFrom = -1;
	snapDragging = false;
	snapDragMoved = false;
	snapDropSlot = -1;
	if (snapGhost) snapGhost->hide();
	contentNode->setFlexDirection(Ling::FlexDirection::Row);
	numberStyleBtns.clear();
	arrowHeadBtns.clear();
	arrowHeadStyles.clear();
	lineKindBtns.clear();
	// 形态按钮每栏重建：先清空旧指针，避免某形态被设为默认后不再创建却留下悬空引用
	dashBtn = nullptr;
	softBtn = nullptr;
	markerBtn = nullptr;
	penBaseBtn = nullptr;
	ellipseBtn = nullptr;
	rectBtn = nullptr;
	polyBtn = nullptr;
	starBtn = nullptr;
	rectOpacityBtn = nullptr;
	bubbleKindBtn = nullptr;
	angleKindBtn = nullptr;
	waveKindBtn = nullptr;
	dimKindBtn = nullptr;
	curToolId = id;
	auto cfg = findSliderCfg(id);
	if (!cfg) return;
	curSliderKey = cfg->key;
	sliderMin = cfg->min;
	sliderMax = cfg->max;
	// 会话内记忆；新截图会话 ToolSub 重建后回到默认
	sliderVal = rememberedSlider(id, strokeDefaultWidth(id, cfg->def), cfg->min, cfg->max);
	// 开启「记忆工具样式」时用上次的粗细；否则沿用初始属性 > 会话记忆。
	// 键名跟着滑条配置走（text/watermark 是 fontSize，number 是 radius），不能写死 width
	float designVal = 0.f;
	if (rememberedToolValue(id.c_str(), cfg->key, cfg->key, sliderMin, sliderMax, designVal))
		sliderVal = designVal;
	auto cit = colorIndexMem.find(id);
	selectColorIndex = (cit != colorIndexMem.end() && cit->second < colors.size()) ? cit->second : 0;
	colors[customColorIndex] = sessionCustomColor;
}

float ToolSub::rememberedSlider(const std::wstring& key, float def, float mn, float mx) const
{
	auto it = sliderMem.find(key);
	if (it == sliderMem.end()) return std::clamp(def, mn, mx);
	return std::clamp(it->second, mn, mx);
}

void ToolSub::rememberSlider(const std::wstring& key, float val)
{
	sliderMem[key] = val;   // 会话内记忆；要落盘的「记忆工具样式」在换工具/收栏时统一写（见 flushRememberedSize）
}

void ToolSub::rememberShapeSides(bool star, int v)
{
	saveLastInt(ToolKey::Rect, star ? DesignKey::Points : DesignKey::Sides, v);
}

void ToolSub::rememberOpacity(int percent)
{
	if (!rememberToolStyle() || curToolId.empty()) return;
	opacityMem_[curToolId] = std::clamp(percent, 10, 100);
}

void ToolSub::rememberCornerRadius(float radius)
{
	if (!rememberToolStyle() || curToolId.empty()) return;
	cornerMem_[curToolId] = std::clamp(radius, 0.f, 100.f);
}

void ToolSub::flushRememberedSize()
{
	if (!hasTools || curToolId.empty() || curSliderKey.empty()) return;
	auto* s = Setting::get();
	if (!s || !s->getRememberToolStyle()) return;
	s->setToolLastInt(curToolId, curSliderKey, (int)std::lround(sliderVal));
}

void ToolSub::showRectTools()
{
	if (curToolId == L"rect" && hasTools) return;
	beginTool(L"rect");
	// 记忆工具样式（会话内）：透明度 / 圆角回到本次截图里上次用过的值
	if (rememberToolStyle()) {
		if (auto it = opacityMem_.find(curToolId); it != opacityMem_.end())
			rectOpacity = std::clamp(it->second, 10, 100);
		if (auto it = cornerMem_.find(curToolId); it != cornerMem_.end()) {
			cornerRadius = std::clamp(it->second, 0.f, 100.f);
			if (cornerRadius > 0.f) lastCornerRadius = cornerRadius;
		}
	}
	// 初始属性：默认形态（0 矩形 / 1 椭圆 / 2 多边形 / 3 星形）+ 边数 / 角数。
	// defaultForm 只认「初始属性」：它决定工具栏图标、属性栏形态顺序、以及属性栏里
	// 哪一款不再重复。「记忆工具样式」不参与默认形态/顺序，只决定下面默认选中哪一款。
	const int defaultForm = std::clamp(designInt(ToolKey::Rect, DesignKey::Form, 0), 0, 3);
	{
		// 当前形态：记忆 > 初始属性。落在属性栏里的那款按钮会亮起/选中
		const int form = rememberInt(ToolKey::Rect, DesignKey::Form, defaultForm);
		if (form >= 0 && form <= 3) {
			isEllipse = (form == 1);
			rectKind = (form == 2) ? PolygonShape : (form == 3) ? StarShape : RectShape;
		}
		const int sides = rememberInt(ToolKey::Rect, DesignKey::Sides, -1);
		if (sides >= 0) polygonSides = std::clamp(sides, 3, 20);
		const int pts = rememberInt(ToolKey::Rect, DesignKey::Points, -1);
		if (pts >= 0) starPoints = std::clamp(pts, 3, 20);
	}
	// 默认形态是多边形（2）/星形（3）时：它的按钮不会出现在属性栏里，
	// 主栏要额外放一条「边数/角数」滑条，否则没有入口调边数/角数。
	hasSidesSliderBar = (defaultForm == 2 || defaultForm == 3);
	if (isRectFill && isRectDash) isRectDash = false;
	initSize(7, true);   // 三个形态 + 透明度 | 填充 | 虚线 | 圆角
	// 右键「取消当前形态」或形态按钮再点一次：回到初始属性里的默认形态，并写回记忆，
	// 这样取消后下一次打开工具也停在默认形态（记忆只影响默认选中，不参与取消目标）
	auto resetRectFormToDefault = [this, defaultForm] {
		isEllipse = (defaultForm == 1);
		rectKind = (defaultForm == 2) ? PolygonShape : (defaultForm == 3) ? StarShape : RectShape;
		saveLastInt(ToolKey::Rect, DesignKey::Form, defaultForm);
	};
	// 形态复位时连它的「边数/角数」二级栏一起收：右键层级退出只重置了形态，
	// 二级栏还挂着的话要再按一次右键才消失（第二次是"退出工具"顺带收掉的）。
	auto resetRectFormAndPanel = [this, resetRectFormToDefault] {
		resetRectFormToDefault();
		if (nestedPanel && nestedPanel->isOpen()
			&& nestedPanel->kind() == ToolNestedPanel::Kind::ShapeSides)
			closeNestedPanel();
	};
	// 多边形 / 星形：点开 = 选中并弹出"边数/角数"滑条；再点同一个 = 回默认形态
	auto mkShapeKindBtn = [this, resetRectFormToDefault, resetRectFormAndPanel](const wchar_t* icon, const wchar_t* tipKey, int kind) {
		auto b = contentNode->makeChild<Ling::Button>();
		b->setText(icon);
		styleToolbarBtn(b);
		b->setFontFamily(Icon::Family);
		b->setFontSize(ToolbarTheme::iconSize);
		applyToggleStyle(b, rectKind == kind && !isEllipse);
		tip->bind(b, Lang::get(tipKey));
		b->onClick.add([this, kind, resetRectFormToDefault](Ling::Button* btn) {
			closeColorPanel();
			const bool star = (kind == StarShape);
			// 再点同一个形态：收起它自己的二级栏并取消该形态，回到初始属性的默认形态；
			// 点的是另一个已选形态（或当前开着别的二级栏）：切回该形态并打开它的二级栏。
			if (nestedPanel && nestedPanel->shapeSidesFor(star)) {
				closeNestedPanel();
				resetRectFormToDefault();
				refreshRectKindBtns();
				win->onToolStyleChanged();
				return;
			}
			isEllipse = false;
			if (ellipseBtn) applyToggleStyle(ellipseBtn, false);
			rectKind = kind;
			// 记忆工具样式：记住这次的矩形形态（多边形 / 星形）
			saveLastInt(ToolKey::Rect, DesignKey::Form,
				rectKind == PolygonShape ? 2 : rectKind == StarShape ? 3 : 0);
			refreshRectKindBtns();
			nestedPanel->openShapeSides(workAreaRect(), btn, star);
			win->onToolStyleChanged();
		});
		registerStyleToggle([this, kind] { return !isEllipse && rectKind == kind; },
			[resetRectFormAndPanel] { resetRectFormAndPanel(); });
		return b;
	};
	// 形态顺序跟随「初始属性」；默认形态已在工具栏，属性栏里不再重复
	for (const auto& c : orderedFormsFor(L"rect", defaultForm)) {
		if (c.value == 1) {
			ellipseBtn = makeToggleBtn(c.glyph ? c.glyph : Icon::Ellipse,
				&isEllipse, c.tipKey ? c.tipKey : L"tool.ellipse", L"ellipse");
			ellipseBtn->onClick.add([this, resetRectFormToDefault](Ling::Button*) {
				if (isEllipse) {
					// 刚打开椭圆：与多边形/星形互斥
					rectKind = RectShape;
					if (nestedPanel && nestedPanel->isOpen()
						&& nestedPanel->kind() == ToolNestedPanel::Kind::ShapeSides)
						closeNestedPanel();
				}
				else {
					// 再点一次椭圆 = 取消，回到初始属性的默认形态
					resetRectFormToDefault();
				}
				// 记忆工具样式：记住当前形态
				saveLastInt(ToolKey::Rect, DesignKey::Form,
					isEllipse ? 1 : (rectKind == PolygonShape ? 2 : rectKind == StarShape ? 3 : 0));
				refreshRectKindBtns();
				refreshNestedTrigger();
			});
			registerStyleToggle([this] { return isEllipse; },
				[resetRectFormAndPanel] { resetRectFormAndPanel(); });
		}
		else if (c.value == 2 || c.value == 3) {
			auto* b = mkShapeKindBtn(c.glyph ? c.glyph : Icon::Polygon,
				c.tipKey ? c.tipKey : L"tool.polygon", c.value == 2 ? PolygonShape : StarShape);
			if (c.value == 2) polyBtn = b; else starBtn = b;
		}
		else {
			// 形态默认不是矩形时，栏里保留「矩形」入口，点一下回到基础形态
			rectBtn = contentNode->makeChild<Ling::Button>();
			rectBtn->setText(c.glyph ? c.glyph : Icon::Rect);
			styleToolbarBtn(rectBtn);
			rectBtn->setFontFamily(Icon::Family);
			rectBtn->setFontSize(ToolbarTheme::iconSize);
			applyToggleStyle(rectBtn, !isEllipse && rectKind == RectShape);
			tip->bind(rectBtn, Lang::get(c.tipKey ? c.tipKey : L"tool.rectDefault"));
			rectBtn->onClick.add([this, resetRectFormToDefault](Ling::Button*) {
				closeColorPanel();
				// 再点一次矩形 = 取消，回到初始属性的默认形态
				if (!isEllipse && rectKind == RectShape) {
					resetRectFormToDefault();
				}
				else {
					isEllipse = false;
					rectKind = RectShape;
				}
				saveLastInt(ToolKey::Rect, DesignKey::Form,
					isEllipse ? 1 : (rectKind == PolygonShape ? 2 : rectKind == StarShape ? 3 : 0));
				refreshRectKindBtns();
				refreshNestedTrigger();
				if (nestedPanel && nestedPanel->isOpen()
					&& nestedPanel->kind() == ToolNestedPanel::Kind::ShapeSides)
					closeNestedPanel();
				win->onToolStyleChanged();
			});
			registerStyleToggle([this] { return !isEllipse && rectKind == RectShape; },
				[resetRectFormAndPanel] { resetRectFormAndPanel(); });
		}
	}
	// 星形右侧：整体不透明度（与贴图/水印同一套滑条气泡）
	rectOpacityBtn = contentNode->makeChild<Ling::Button>();
	rectOpacityBtn->setText(Icon::Opacity);
	styleToolbarBtn(rectOpacityBtn);
	rectOpacityBtn->setFontFamily(Icon::Family);
	rectOpacityBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(rectOpacityBtn, false);
	tip->bind(rectOpacityBtn, Lang::get(L"tool.opacity"));
	rectOpacityBtn->onClick.add([this](Ling::Button*) {
		closeColorPanel();
		nestedPanel->openRectOpacity(workAreaRect(), rectOpacityBtn);
	});
	makeRectStyleBtns();
	initColorTrigger();
	// 先挂「边数/角数」，再挂「粗细」：属性栏里从左到右是边数/角数 → 粗细
	if (hasSidesSliderBar) initSidesSlider(defaultForm == 3);
	initSlider();
}

void ToolSub::refreshRectKindBtns()
{
	if (rectBtn) applyToggleStyle(rectBtn, !isEllipse && rectKind == RectShape);
	if (polyBtn) applyToggleStyle(polyBtn, rectKind == PolygonShape && !isEllipse);
	if (starBtn) applyToggleStyle(starBtn, rectKind == StarShape && !isEllipse);
	refreshRoundBtnStyle();
	refreshSidesSliderStyle();   // 切到不支持边数/角数的形态时，主栏滑条置灰
}

// 圆角按钮：椭圆没有圆角 → 置灰（点了也不响应）；矩形/多边形/星形按是否开着圆角高亮
void ToolSub::refreshRoundBtnStyle()
{
	if (!roundBtn) return;
	if (isEllipse) {
		roundBtn->setBg(0);
		roundBtn->setHoverBg(0);
		roundBtn->setColor(Icon::ColorDisabled);
		roundBtn->setHoverColor(Icon::ColorDisabled);
		return;
	}
	applyToggleStyle(roundBtn, cornerRadius > 0.f);
}

// 滑条实时作用于：优先当前选中的同形态标注，否则作用于刚画完的标注
void ToolSub::applyShapeSidesLive(bool star, int sides)
{
	auto* r = castAs<ShapeRect>(win->liveStyleShape());
	if (!r) return;
	if (r->kind() != (star ? ShapeRect::Star : ShapeRect::Polygon)) return;
	r->setSides(sides);
}

// 圆角滑条：实时作用于选中的或刚画完的矩形/多边形/星形
void ToolSub::applyCornerRadiusLive()
{
	auto* r = castAs<ShapeRect>(win->liveStyleShape());
	if (!r) return;
	r->setCornerRadius(cornerRadius);   // 0–100
}

void ToolSub::setShapePreviewHold(bool hold)
{
	// 边数/角数/圆角：预览形状本身；二次选中同工具标注时由 AnnotHost 统一抑制
	if (win) win->setSizePreviewHold(hold && !win->sizePreviewSuppressed(), true);
}

void ToolSub::pulseShapePreview()
{
	if (win) win->pulseSizePreview(true);
}

void ToolSub::applyLiveHighlighterStyle()
{
	if (!win || win->shapeHover) return;
	// 只补「刚画完、还没选中」的那条：让拖透明度时上一笔荧光笔当场跟着变（最直观的预览）。
	// 有选中的标注时一律走 onToolStyleChanged，避免顺手改到旁边那条旧荧光笔。
	auto* live = castAs<ShapeLine>(win->liveStyleShape());
	if (!live || !live->isHighlighter()) return;
	live->applyStyle();
}

void ToolSub::setPenOpacityPreview(bool on)
{
	if (!win) return;
	// 有本体（选中/刚画完的荧光笔）时，变化直接出现在本体上，不再叠一条独立的笔迹预览
	auto* live = castAs<ShapeLine>(win->liveStyleShape());
	const bool liveHighlighter = live && live->isHighlighter();
	win->setSizePreviewHold(on && !liveHighlighter, false);
}

void ToolSub::showArrowTools()
{
	beginTool(L"arrow");
	isArrowFill = true;
	isLine = false;   // 默认画箭头；需要线段时点属性栏的「线段」临时开关
	if (arrowHead < ArrowDefault || arrowHead > ArrowFun) arrowHead = ArrowDefault;
	// 初始属性（外观 > 工具栏外观）：存过默认形态就优先用它；
	// 开启「记忆工具样式」时，上次实际用过的箭头形态优先
	arrowHead = std::clamp(rememberInt(ToolKey::Arrow, DesignKey::Head, arrowHead),
		(int)ArrowDefault, (int)ArrowFun);
	auto* designSetting = Setting::get();
	const bool arrowDesign = designSetting && designSetting->hasToolDesign(L"arrow");
	// 各种箭头共用 arrow 滑条，不因切子样式改量程
	loadStrokeSlider(L"arrow");
	// 初始属性里的默认粗细（没存过就沿用滑条记忆 / 全局默认）；开关开启时已由记忆接管
	if (arrowDesign && !rememberToolStyle()) {
		const int dw = designSetting->getToolDesignInt(ToolKey::Arrow, DesignKey::Width, -1);
		if (dw > 0) sliderVal = std::clamp((float)dw, sliderMin, sliderMax);
	}
	// 被提为工具栏默认形态的那一款已从属性栏移走（工具栏按钮就是它），其余形态按
	// 「初始属性」里配置的顺序排列；基础箭头不在默认位时自然留在属性栏里。
	// defaultHead 只认初始属性：记忆只决定当前选中哪一款箭头（arrowHead），不改默认形态/顺序
	const int defaultHead = std::clamp(designInt(ToolKey::Arrow, DesignKey::Head, (int)ArrowDefault),
		(int)ArrowDefault, (int)ArrowFun);
	initSize(7, true); // 4 个箭头样式 + 线段 + 虚线 + 圆头，再加色块与滑条
	// 线段：临时开关（与箭头样式互斥；切走工具后回到箭头）
	lineBtn = contentNode->makeChild<Ling::Button>();
	lineBtn->setText(Icon::Line);
	styleToolbarBtn(lineBtn);
	lineBtn->setFontFamily(Icon::Family);
	lineBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(lineBtn, isLine);
	tip->bind(lineBtn, Lang::get(L"tool.lineDefault"));
	lineBtn->onClick.add([this](Ling::Button*) {
		isLine = !isLine;
		if (isLine) lineKind = LineStraight;
		refreshArrowHeadBtns();
		win->onToolStyleChanged();
	});
	for (const auto& c : orderedFormsFor(L"arrow", defaultHead)) {
		makeArrowHeadBtn(c.glyph ? c.glyph : Icon::Arrow, c.value,
			c.tipKey ? c.tipKey : L"tool.arrowDefault");
	}
	refreshArrowHeadBtns();
	arrowDashBtn = makeToggleBtn(Icon::Dash, &isArrowDash, L"tool.dash", L"dash");
	registerStyleToggle([this] { return isArrowDash; }, [this] { isArrowDash = false; });
	arrowRoundBtn = makeToggleBtn(Icon::RoundCap, &isArrowRound, L"tool.roundCap", L"round");
	registerStyleToggle([this] { return isArrowRound; }, [this] { isArrowRound = false; });
	initColorTrigger();
	initSlider();
}

// 荧光笔 / 软笔不支持虚线：把虚线按钮置灰并强制关掉
void ToolSub::updateDashAvailability()
{
	// 只服务画笔属性栏：其它工具的 dashBtn 是各自独立的按钮，不能被 isPenDash 覆盖
	if (curToolId != L"pen" || !dashBtn) return;
	const bool disabled = isPenMarker || isPenSoft;
	if (disabled) isPenDash = false;
	if (disabled) {
		dashBtn->setBg(0);
		dashBtn->setHoverBg(0);
		dashBtn->setColor(Icon::ColorDisabled);
		dashBtn->setHoverColor(Icon::ColorDisabled);
	}
	else {
		applyToggleStyle(dashBtn, isPenDash);
	}
}

void ToolSub::applyPenMarkerState(bool on)
{
	if (isPenMarker == on) return;
	isPenMarker = on;
	if (markerBtn) applyToggleStyle(markerBtn, on);
	if (on) {
		// 荧光笔与软笔 / 虚线 / 渐隐互斥；粗细沿用画笔滑条（绘制时按倍数加宽）
		isPenFade = false;
		isPenSoft = false;
		isPenDash = false;
		if (softBtn) applyToggleStyle(softBtn, false);
		if (dashBtn) applyToggleStyle(dashBtn, false);
		// 初始属性：荧光笔自己的默认不透明度 / 默认粗细。
		// 正在展示选中荧光笔的属性时不能用初始属性顶掉它的值（否则会当场改掉那条标注）。
		if (!stylePreviewActive_) {
			int op = designInt(ToolKey::Marker, DesignKey::Opacity, -1);
			if (rememberToolStyle()) {
				if (auto it = opacityMem_.find(curToolId); it != opacityMem_.end()) op = it->second;
			}
			if (op >= 0) penMarkerOpacity = std::clamp(op, 10, 100);
			const int mw = designInt(ToolKey::Marker, DesignKey::Width, -1);
			if (mw >= 0) {
				sliderVal = std::clamp((float)mw, sliderMin, sliderMax);
				updateSliderValueLabel();
				if (slider) {
					suppressSliderStyleNotify = true;
					slider->setValue(sliderVal);
					suppressSliderStyleNotify = false;
				}
			}
		}
	}
	else {
		closeNestedPanel();
	}
	updateDashAvailability();
}

void ToolSub::showLineTools(int forceKind)
{
	// 标注 = 只有轴线：形态（尺寸 / 气泡 / 角度 / 波浪线）+ 虚线 / 圆头 / 颜色 / 粗细。
	// 直线（线段）不在这里：它是箭头属性栏的临时开关（见 showArrowTools）。
	beginTool(L"arrow");
	isArrowFill = true;
	isLine = true;
	loadStrokeSlider(L"arrow");
	// 初始属性：标注默认形态是「尺寸」；旧配置里的 0（直线）按尺寸处理。
	// defaultLine 只认初始属性（决定工具栏图标、属性栏顺序、属性栏里不重复的那款）；
	// 记忆只决定打开工具时默认选中哪一个形态。
	int defaultLine = LineDimension;
	{
		const int d = designInt(ToolKey::Line, DesignKey::Form, LineDimension);
		if (d == LineBubble || d == LineBurst || d == LineAngle || d == LineWave || d == LineDimension)
			defaultLine = d;
	}
	lineKind = defaultLine;
	if (forceKind >= 0) {
		// 独立「尺寸」主按钮：形态固定为尺寸，不受上次记忆影响
		lineKind = forceKind;
		defaultLine = forceKind;
	}
	else {
		const int form = rememberInt(ToolKey::Line, DesignKey::Form, defaultLine);
		if (form == LineBubble || form == LineBurst || form == LineAngle
			|| form == LineWave || form == LineDimension) {
			lineKind = form;
		}
		const int lw = designInt(ToolKey::Line, DesignKey::Width, -1);
		if (lw >= 0 && !rememberToolStyle()) sliderVal = std::clamp((float)lw, sliderMin, sliderMax);
	}
	initSize(6, true);   // 4 个非默认形态 + 虚线 + 圆头，再加色块与滑条
	lineKindBtns.clear();
	bubbleKindBtn = nullptr;
	angleKindBtn = nullptr;
	waveKindBtn = nullptr;
	dimKindBtn = nullptr;
	auto addKindBtn = [this, defaultLine](const wchar_t* icon, int kind, const wchar_t* tipKey) {
		auto b = contentNode->makeChild<Ling::Button>();
		b->setText(icon);
		styleToolbarBtn(b);
		b->setFontFamily(Icon::Family);
		b->setFontSize(ToolbarTheme::iconSize);
		applyToggleStyle(b, lineKind == kind);
		tip->bind(b, Lang::get(tipKey));
		b->onClick.add([this, kind, defaultLine](Ling::Button*) {
			// 再点同一个形态 = 回到初始属性里的默认形态（与矩形/序号形态同一套交互）
			lineKind = toggledForm(lineKind, kind, defaultLine);
			saveLastInt(ToolKey::Line, DesignKey::Form, lineKind);   // 记忆工具样式：上次的线段形态
			refreshLineKindBtns();
			win->onToolStyleChanged();
		});
		lineKindBtns.push_back({ b, kind });
		registerStyleToggle([this, kind] { return lineKind == kind; }, [this, defaultLine] {
			lineKind = defaultLine;
			saveLastInt(ToolKey::Line, DesignKey::Form, lineKind);
		});
		return b;
	};
	// 形态顺序跟随「初始属性」；默认形态已在工具栏，属性栏里不再重复
	for (const auto& c : orderedFormsFor(L"line", defaultLine)) {
		auto* b = addKindBtn(c.glyph ? c.glyph : Icon::Line, c.value,
			c.tipKey ? c.tipKey : L"tool.lineDefault");
		if (c.value == LineBubble) bubbleKindBtn = b;
		else if (c.value == LineAngle) angleKindBtn = b;
		else if (c.value == LineWave) waveKindBtn = b;
		else if (c.value == LineDimension) dimKindBtn = b;
	}
	arrowDashBtn = makeToggleBtn(Icon::Dash, &isArrowDash, L"tool.dash", L"dash");
	registerStyleToggle([this] { return isArrowDash; }, [this] { isArrowDash = false; });
	arrowRoundBtn = makeToggleBtn(Icon::RoundCap, &isArrowRound, L"tool.roundCap", L"round");
	registerStyleToggle([this] { return isArrowRound; }, [this] { isArrowRound = false; });
	refreshLineKindBtns();
	initColorTrigger();
	initSlider();
}

// 标注形态按钮的选中态
void ToolSub::refreshLineKindBtns()
{
	for (auto& [btn, k] : lineKindBtns) {
		applyToggleStyle(btn, lineKind == k);
	}
}

void ToolSub::setPenSlotMode(const std::wstring& slotId)
{
	if (slotId == L"laser") {
		isPenFade = true;
		isPenSoft = false;
		isPenDash = false;
		isPenMarker = false;
	}
	else if (slotId == L"pen") {
		isPenFade = false;
	}
}

void ToolSub::showPenTools()
{
	const bool fresh = (curToolId != L"pen" || !hasTools);
	beginTool(L"pen");
	// 记忆工具样式（会话内）：荧光笔不透明度回到本次截图里上次用过的值
	if (rememberToolStyle()) {
		if (auto it = opacityMem_.find(curToolId); it != opacityMem_.end())
			penMarkerOpacity = std::clamp(it->second, 10, 100);
	}
	auto currentPenForm = [this]() {
		// 虚线是独立开关，不算画笔形态；记忆只记常规 / 软笔 / 荧光笔
		if (isPenMarker) return 3;
		if (isPenSoft) return 1;
		return 0;
	};
	auto savePenForm = [this, currentPenForm]() {
		if (!isPenFade) saveLastInt(ToolKey::Pen, DesignKey::Form, currentPenForm());
	};
	// 初始属性：0 普通 / 1 软笔 / 2 虚线 / 3 荧光笔（渐隐画笔不参与）
	int defaultPen = 0;
	if (!isPenFade) {
		const int designForm = designInt(ToolKey::Pen, DesignKey::Form, -1);
		if (designForm == 0 || designForm == 1 || designForm == 3) defaultPen = designForm;
		// 只在「重新打开工具」时套用记忆；同一栏内切形态后刷新不能把刚选的形态顶回去
		if (fresh) {
			const int form = rememberInt(ToolKey::Pen, DesignKey::Form, designForm);
			const int f = (form >= 0 && form <= 3) ? form : 0;
			isPenMarker = (f == 3);
			isPenSoft = (f == 1);
			isPenDash = (f == 2);
		}
	}
	if (isPenSoft && isPenDash) isPenDash = false;
	if (isPenFade && (isPenSoft || isPenDash)) {
		isPenSoft = false;
		isPenDash = false;
	}
	// 渐隐画笔属性栏只有「颜色 + 粗细滑条 + 数值」；渐隐画笔是全屏画布的
	// 专属工具，截图/贴图工具栏不再提供入口，所以画笔属性栏也不放渐隐开关。
	// 默认形态是荧光笔时：不重复它的形态按钮，改为在粗细滑条前加一条「颜色透明度」滑条。
	hasMarkerOpacityBar = (!isPenFade && defaultPen == 3);
	initSize(isPenFade ? 0 : 3, true);

	if (!isPenFade) {
	auto refreshPenForms = [this]() {
		if (penBaseBtn) applyToggleStyle(penBaseBtn, !isPenMarker && !isPenSoft);
		if (markerBtn) applyToggleStyle(markerBtn, isPenMarker);
		if (softBtn) applyToggleStyle(softBtn, isPenSoft);
		refreshMarkerOpacityStyle();
		syncMarkerOpacitySlider();
	};
	// 回到「初始属性」里配置的默认画笔形态（常规 / 软笔 / 荧光笔）
	auto applyDefaultPenForm = [this, defaultPen, savePenForm]() {
		isPenFade = false;
		isPenDash = false;
		if (defaultPen == 3) { applyPenMarkerState(true); savePenForm(); return; }
		isPenMarker = false;
		isPenSoft = (defaultPen == 1);
		savePenForm();
	};
	// 形态顺序跟随「初始属性」；默认形态已在工具栏，属性栏里不再重复
	auto penForms = orderedFormsFor(L"pen", defaultPen);
	for (const auto& c : penForms) {
		if (c.value == 3) {
			// 荧光笔：与普通画笔一致，只是更宽、半透明；单击打开「颜色透明度」二级气泡
			markerBtn = contentNode->makeChild<Ling::Button>();
			markerBtn->setText(c.glyph ? c.glyph : Icon::Marker);
			styleToolbarBtn(markerBtn);
			markerBtn->setFontFamily(Icon::Family);
			markerBtn->setFontSize(ToolbarTheme::iconSize);
			applyToggleStyle(markerBtn, isPenMarker);
			tip->bind(markerBtn, Lang::get(c.tipKey ? c.tipKey : L"tool.marker"));
			markerBtn->onClick.add([this, refreshPenForms, savePenForm](Ling::Button* b) {
				const bool panelOn = nestedPanel && nestedPanel->isOpen()
					&& nestedPanel->kind() == ToolNestedPanel::Kind::PenOpacity;
				const bool colorOn = colorPanel && colorPanel->isOpen();
				// 荧光笔已开启、透明度气泡正开着、上面没有颜色面板：再点一次 = 关闭荧光笔
				if (isPenMarker && panelOn && !colorOn) {
					applyPenMarkerState(false);
					refreshPenForms();
					updateDashAvailability();
					savePenForm();
					win->onToolStyleChanged();
					return;
				}
				// 其余情况：确保荧光笔开启，并打开（或保持）透明度气泡
				if (!isPenMarker) applyPenMarkerState(true);
				closeColorPopup();
				refreshPenForms();
				if (!panelOn) nestedPanel->openPenOpacity(workAreaRect(), b);
				savePenForm();
				win->onToolStyleChanged();
			});
			registerStyleToggle([this] { return isPenMarker; }, [this] { applyPenMarkerState(false); });
		}
		else if (c.value == 1) {
			softBtn = contentNode->makeChild<Ling::Button>();
			softBtn->setText(c.glyph ? c.glyph : Icon::SoftPen);
			styleToolbarBtn(softBtn);
			softBtn->setFontFamily(Icon::Family);
			softBtn->setFontSize(ToolbarTheme::iconSize);
			applyToggleStyle(softBtn, isPenSoft);
			tip->bind(softBtn, Lang::get(c.tipKey ? c.tipKey : L"tool.softPen"));
			softBtn->onClick.add([this, refreshPenForms, applyDefaultPenForm, savePenForm](Ling::Button*) {
				if (isPenSoft) {
					// 再点一次 = 回到初始属性里的默认形态（默认是荧光笔时回到荧光笔）
					applyDefaultPenForm();
				}
				else {
					isPenSoft = true;
					isPenFade = false;
					isPenDash = false;
					if (dashBtn) applyToggleStyle(dashBtn, false);
					applyPenMarkerState(false);
				}
				refreshPenForms();
				updateDashAvailability();
				savePenForm();
				win->onToolStyleChanged();
			});
			registerStyleToggle([this] { return isPenSoft; }, [this] { isPenSoft = false; });
		}
		else {
			// 形态默认不是常规笔时，栏里保留「常规画笔」入口
			penBaseBtn = contentNode->makeChild<Ling::Button>();
			penBaseBtn->setText(c.glyph ? c.glyph : Icon::Pen);
			styleToolbarBtn(penBaseBtn);
			penBaseBtn->setFontFamily(Icon::Family);
			penBaseBtn->setFontSize(ToolbarTheme::iconSize);
			applyToggleStyle(penBaseBtn, !isPenMarker && !isPenSoft);
			tip->bind(penBaseBtn, Lang::get(c.tipKey ? c.tipKey : L"tool.penDefault"));
			penBaseBtn->onClick.add([this, refreshPenForms, applyDefaultPenForm, savePenForm](Ling::Button*) {
				if (!isPenMarker && !isPenSoft) {
					// 已经是常规画笔：再点一次回到初始属性里的默认形态
					applyDefaultPenForm();
				}
				else {
					isPenFade = false;
					isPenMarker = false;
					isPenSoft = false;
					isPenDash = false;
					if (dashBtn) applyToggleStyle(dashBtn, false);
					applyPenMarkerState(false);
				}
				refreshPenForms();
				updateDashAvailability();
				if (nestedPanel && nestedPanel->isOpen()
					&& nestedPanel->kind() == ToolNestedPanel::Kind::PenOpacity)
					closeNestedPanel();
				savePenForm();
				win->onToolStyleChanged();
			});
		}
	}
	refreshPenForms();

	dashBtn = contentNode->makeChild<Ling::Button>();
	dashBtn->setText(Icon::Dash);
	styleToolbarBtn(dashBtn);
	dashBtn->setFontFamily(Icon::Family);
	dashBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(dashBtn, isPenDash);
	tip->bind(dashBtn, Lang::get(L"tool.dash"));
	dashBtn->onClick.add([this, savePenForm](Ling::Button*) {
		if (isPenMarker || isPenSoft) return;   // 荧光笔/软笔不支持虚线
		isPenDash = !isPenDash;
		if (isPenDash) {
			isPenFade = false;
			isPenSoft = false;
			if (softBtn) applyToggleStyle(softBtn, false);
			applyPenMarkerState(false);
		}
		applyToggleStyle(dashBtn, isPenDash);
		updateDashAvailability();
		savePenForm();
		win->onToolStyleChanged();
	});
	registerStyleToggle([this] { return isPenDash; }, [this] { isPenDash = false; });
	updateDashAvailability();
	}   // !isPenFade

	initColorTrigger();
	// 荧光笔默认：先挂「颜色透明度」，再挂「粗细」
	if (hasMarkerOpacityBar) initMarkerOpacitySlider();
	initSlider();
}

void ToolSub::showNumberTools()
{
	// 同一栏因点击重建时不要再套用初始属性，否则刚选的样式会被默认形态顶回去
	const bool fresh = (curToolId != L"number" || !hasTools);
	beginTool(L"number");
	isNumberFill = true;
	// 初始属性：默认序号类型（0 数字 / 1 字母 / 2 Emoji）。
	// defaultNum 只认初始属性（决定工具栏图标、属性栏顺序、属性栏里不重复的那款）；
	// 「记忆工具样式」只决定打开工具时默认选中哪一种。
	int defaultNum = NumberDigit;
	{
		const int form = designInt(ToolKey::Number, DesignKey::Form, NumberDigit);
		if (form >= NumberDigit && form <= NumberEmoji) defaultNum = form;
	}
	if (fresh) {
		const int last = rememberInt(ToolKey::Number, DesignKey::Form, defaultNum);
		numberStyle = (last >= NumberDigit && last <= NumberEmoji) ? last : defaultNum;
	}
	if (numberStyle < NumberDigit || numberStyle > NumberEmoji) numberStyle = NumberDigit;
	if (serialEmoji.empty()) serialEmoji = SerialEmoji::Default;

	const bool emojiMode = numberStyle == NumberEmoji;
	if (emojiMode) {
		curSliderKey = L"emojiSize";
		sliderMin = 20.f;
		sliderMax = 240.f;
		sliderVal = rememberedSlider(L"numberEmoji", 40.f, sliderMin, sliderMax);
		// Emoji 序号同样吃「初始属性」/ 记忆里的默认大小（量程 20–240，按此夹紧）
		float designVal = 0.f;
		if (rememberedToolValue(ToolKey::Number, L"emojiSize", L"radius", sliderMin, sliderMax, designVal))
			sliderVal = designVal;
		initSize(4, false); // 字母 / Emoji开关 / 当前表情 / 停用尾巴
	}
	else {
		loadStrokeSlider(L"number");
		// 字母序号右边带「当前序号」输入框 + 「停用尾巴」开关：都要算进属性栏宽度
		const float inputW = measureNumberInputW(numberInputDisplay());
		initSize(3, true, false, inputW + 8.f);
	}
	makeNumberStyleBtns();
	if (!emojiMode) initColorTrigger();
	initSlider();
}

void ToolSub::showTextTools()
{
	const bool newBar = (curToolId != L"text" || !hasTools);
	beginTool(L"text");
	// 初始属性：0 常规 / 1 粗体 / 2 斜体 / 3 粗斜体
	{
		const int form = designInt(ToolKey::Text, DesignKey::Form, -1);
		if (form >= 0) {
			isTextBold = (form & 1) != 0;
			isTextItalic = (form & 2) != 0;
		}
	}
	if (newBar) {
		isTextStroke = false;
		textStrokeWidth = 2.f;
		strokeColorIndex = 5;   // 默认白色
	}
	initSize(3, true);
	boldBtn = makeToggleBtn(Icon::Bold, &isTextBold, L"tool.bold", L"bold");
	italicBtn = makeToggleBtn(Icon::Italic, &isTextItalic, L"tool.italic", L"italic");
	// 描边按钮自己处理切换：开启时弹出二级属性栏，关闭时收起来。
	// 不能拆成 makeToggleBtn + 第二个 onClick —— 事件触发顺序不保证，面板会时开时不开。
	strokeBtn = contentNode->makeChild<Ling::Button>();
	strokeBtn->setText(Icon::Stroke);
	styleToolbarBtn(strokeBtn);
	strokeBtn->setFontFamily(Icon::Family);
	strokeBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(strokeBtn, isTextStroke);
	tip->bind(strokeBtn, Lang::get(L"tool.textStroke"));
	strokeBtn->onClick.add([this, b = strokeBtn](Ling::Button*) {
		const bool strokePanelOn = nestedPanel && nestedPanel->isOpen()
			&& nestedPanel->kind() == ToolNestedPanel::Kind::TextStroke;
		const bool colorPopupOn = colorPanel && colorPanel->isOpen();
		const bool otherSecondaryOn = nestedPanel && nestedPanel->isOpen()
			&& nestedPanel->kind() != ToolNestedPanel::Kind::TextStroke;

		// 描边已开启且描边二级栏就是当前栏、又没有三级颜色面板压在上面：
		// 这才算“再次点按描边”，关闭描边。
		if (isTextStroke && strokePanelOn && !colorPopupOn && !otherSecondaryOn) {
			isTextStroke = false;
			applyToggleStyle(b, false);
			closeNestedPanel();
			closeColorPopup();
			win->onToolStyleChanged();
			return;
		}

		// 其余情况都是“继续打开描边属性栏”：
		// 例如二级栏里点开颜色后，描边仍高亮，再点描边只收起颜色面板，不关闭描边。
		isTextStroke = true;
		applyToggleStyle(b, true);
		closeColorPopup();
		if (!strokePanelOn && nestedPanel)
			nestedPanel->openTextStroke(workAreaRect(), b);
		win->onToolStyleChanged();
	});
	registerStyleToggle([this] { return isTextBold; }, [this] { isTextBold = false; });
	registerStyleToggle([this] { return isTextItalic; }, [this] { isTextItalic = false; });
	registerStyleToggle([this] { return isTextStroke; }, [this] {
		isTextStroke = false;
		updateTextStrokeControls();
		});
	initColorTrigger();
	initSlider();
	updateTextStrokeControls();
}

void ToolSub::showMosaicTools()
{
	beginTool(L"mosaic");
	// 初始属性：0 马赛克 / 1 模糊
	int defaultMosaic = 0;
	{
		const int form = designInt(ToolKey::Mosaic, DesignKey::Form, -1);
		if (form >= 0) {
			defaultMosaic = (form == 1) ? 1 : 0;
			isMosaicBlur = (defaultMosaic == 1);
		}
	}
	initSize(1, false, true);
	// 属性栏只放非默认形态；默认形态已经在工具栏按钮上
	for (const auto& c : orderedFormsFor(L"mosaic", defaultMosaic)) {		if (c.value == 1) {
			// 模糊：复合图标 = 模糊2 全不透明 + 模糊1 @25%
			overlayBtn = makeOverlayToggleBtn(Icon::Blur2, Icon::Blur, 0.25f, &isMosaicBlur, L"tool.blur");
		}
		else {
			overlayBtn = contentNode->makeChild<Ling::Button>();
			overlayBtn->setText(c.glyph ? c.glyph : Icon::Mosaic);
			styleToolbarBtn(overlayBtn);
			overlayBtn->setFontFamily(Icon::Family);
			overlayBtn->setFontSize(ToolbarTheme::iconSize);
			applyToggleStyle(overlayBtn, !isMosaicBlur);
			tip->bind(overlayBtn, Lang::get(c.tipKey ? c.tipKey : L"tool.mosaic"));
			overlayBtn->onClick.add([this](Ling::Button*) {
				isMosaicBlur = false;
				if (overlayBtn) applyToggleStyle(overlayBtn, true);
				win->onToolStyleChanged();
			});
		}
	}
	registerStyleToggle([this] { return isMosaicBlur != (designInt(ToolKey::Mosaic, DesignKey::Form, 0) == 1); },
		[this] { isMosaicBlur = designInt(ToolKey::Mosaic, DesignKey::Form, 0) == 1; });
	initSlider();
}

void ToolSub::showPatinaTools()
{
	beginTool(L"patina");
	// 初始属性：按屏幕放置方案（0 右下 / 1 右下角 / 2 中下）
	{
		const int form = designInt(ToolKey::Patina, DesignKey::Form, -1);
		if (form >= 0) patinaPlan = std::clamp(form, 0, 2);
	}
	if (patinaPlan < 0 || patinaPlan > 2) patinaPlan = 0;
	if (patinaWmSize < 8) patinaWmSize = 8;
	initSize(2, false, true);
	makeToggleBtn(Icon::GreenScreen, &isPatinaGreen, L"tool.patinaGreen", L"green");
	patinaWmBtn = contentNode->makeChild<Ling::Button>();
	patinaWmBtn->setText(Icon::PatinaWatermark);
	styleToolbarBtn(patinaWmBtn);
	patinaWmBtn->setFontFamily(Icon::Family);
	patinaWmBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(patinaWmBtn, isPatinaWatermark);
	tip->bind(patinaWmBtn, Lang::get(L"tool.patinaWm"));
	patinaWmBtn->onClick.add([this](Ling::Button*) {
		closeColorPanel();
		nestedPanel->openPatinaWm(workAreaRect(), patinaWmBtn);
	});
	initSlider();
}

void ToolSub::showWatermarkTools()
{
	beginTool(L"watermark");
	// 初始属性：默认倾斜角度
	{
		const int angle = designInt(ToolKey::Watermark, DesignKey::Angle, -1);
		if (angle >= 0) watermarkAngle = (float)std::clamp(angle, 0, 360);
	}
	constexpr float wmInputMinW{ 96.f };
	constexpr float wmInputMaxW{ 280.f }; // 约 20 个汉字 + 左右 padding
	constexpr size_t wmMaxChars{ 20 };

	auto measureWmW = [this, wmInputMinW, wmInputMaxW](const std::wstring& text) -> float {
		const std::wstring sample = text.empty() ? L"请输入文字..." : text;
		auto layout = Ling::D2D::get()->makeTextLayout(sample, 12.f * dpi);
		float tw = 0.f;
		if (layout) {
			DWRITE_TEXT_METRICS m{};
			layout->GetMetrics(&m);
			tw = m.widthIncludingTrailingWhitespace / dpi;
		}
		return std::clamp(tw + 16.f, wmInputMinW, wmInputMaxW);
	};

	const float slot = ToolbarTheme::iconSize + ToolbarTheme::propGap;
	const float marginH = (slot - iconInner) * 0.5f;

	auto syncWmWidth = [this, measureWmW, marginH]() {
		if (!wmTextBox) return;
		const float w = measureWmW(watermarkText);
		wmTextBox->setWidth(w);
		sizeExtraW = w + marginH * 2.f;
		refreshSize();
		win->layoutTools();
	};

	if (watermarkText.size() > wmMaxChars)
		watermarkText.resize(wmMaxChars);
	// 初始属性里的「水印文字」：本次会话还没输入过文字时用它作默认内容
	if (watermarkText.empty()) {
		if (auto* st = Setting::get()) {
			const std::wstring dt = st->getToolDesignStr(ToolKey::Watermark, DesignKey::Text, L"");
			if (!dt.empty()) watermarkText = dt.size() > wmMaxChars ? dt.substr(0, wmMaxChars) : dt;
		}
	}
	const float wmInputW = measureWmW(watermarkText);
	initSize(1, true, true, wmInputW + marginH * 2.f);

	angleBtn = contentNode->makeChild<Ling::Button>();
	angleBtn->setText(Icon::Angle);
	styleToolbarBtn(angleBtn);
	angleBtn->setFontFamily(Icon::Family);
	angleBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(angleBtn, false);
	tip->bind(angleBtn, Lang::get(L"tool.wmAngle"));
	angleBtn->onClick.add([this](Ling::Button*) {
		closeColorPanel();
		nestedPanel->openWmAngle(workAreaRect(), angleBtn);
	});

	// 角度右侧：水印不透明度（复用二级滑条气泡，与角度同一套样式）
	wmOpacityBtn = contentNode->makeChild<Ling::Button>();
	wmOpacityBtn->setText(Icon::Opacity);
	styleToolbarBtn(wmOpacityBtn);
	wmOpacityBtn->setFontFamily(Icon::Family);
	wmOpacityBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(wmOpacityBtn, false);
	tip->bind(wmOpacityBtn, Lang::get(L"tool.opacity"));
	wmOpacityBtn->onClick.add([this](Ling::Button*) {
		closeColorPanel();
		nestedPanel->openWmOpacity(workAreaRect(), wmOpacityBtn);
	});

	// autoSize：单行不折行 → 无滚动条；宽度再钳到 min/max
	wmTextBox = contentNode->makeChild<Ling::TextBox>();
	wmTextBox->setMargin(marginH, 0.f, marginH, 0.f);
	wmTextBox->setFlexGrow(0.f);
	wmTextBox->setFlexShrink(0.f);
	stylePropInput(wmTextBox);
	wmTextBox->setPlaceholder(L"请输入文字...");
	wmTextBox->setPlaceholderColor(Ling::Color(0x999999FFu));
	wmTextBox->setText(watermarkText);
	wmTextBox->setWidth(wmInputW); // 空文本时保住占位宽，之后按内容调整
	wmTextBox->onTextChanged.add([this, syncWmWidth, wmMaxChars](Ling::TextBox*, const std::wstring& val) {
		auto t = val.size() > wmMaxChars ? val.substr(0, wmMaxChars) : val;
		if (t.size() != val.size() && wmTextBox) {
			wmTextBox->setText(t);
			return;
		}
		if (t == watermarkText) return;
		watermarkText = t;
		syncWmWidth();
		win->onToolStyleChanged();
	});
	initColorTrigger();
	initSlider();
}

void ToolSub::showHighlightTools()
{
	const bool fresh = (curToolId != L"highlight" || !hasTools);
	beginTool(L"highlight");
	// 初始属性：0 矩形 / 1 椭圆；边框开关单独存
	int defaultHi = 0;
	{
		const int form = designInt(ToolKey::Highlight, DesignKey::Form, -1);
		if (form >= 0) defaultHi = (form == 1) ? 1 : 0;
		// 记忆工具样式：只在重新打开工具时恢复上次形态
		if (fresh) {
			const int last = rememberInt(ToolKey::Highlight, DesignKey::Form, defaultHi);
			isHighlightEllipse = (last == 1);
		}
		const int border = designInt(ToolKey::Highlight, DesignKey::Border, -1);
		if (border >= 0) isHighlightBorder = (border == 1);
	}
	initSize(2, true, true);
	// 属性栏只放非默认形态；默认形态已经在工具栏按钮上
	for (const auto& c : orderedFormsFor(L"highlight", defaultHi)) {
		if (c.value == 1) {
			hiEllipseBtn = makeToggleBtn(c.glyph ? c.glyph : Icon::Ellipse, &isHighlightEllipse,
				c.tipKey ? c.tipKey : L"tool.highlightEllipse", L"ellipse");
			hiEllipseBtn->onClick.add([this](Ling::Button*) {
				saveLastInt(ToolKey::Highlight, DesignKey::Form, isHighlightEllipse ? 1 : 0);
			});
		}
		else {
			auto* b = contentNode->makeChild<Ling::Button>();
			hiRectBtn = b;
			b->setText(c.glyph ? c.glyph : Icon::Rect);
			styleToolbarBtn(b);
			b->setFontFamily(Icon::Family);
			b->setFontSize(ToolbarTheme::iconSize);
			applyToggleStyle(b, !isHighlightEllipse);
			tip->bind(b, Lang::get(c.tipKey ? c.tipKey : L"tool.highlightRect"));
			b->onClick.add([this, b](Ling::Button*) {
				isHighlightEllipse = false;
				applyToggleStyle(b, true);
				saveLastInt(ToolKey::Highlight, DesignKey::Form, 0);
				win->onToolStyleChanged();
			});
		}
	}
	registerStyleToggle([this] { return isHighlightEllipse != (designInt(ToolKey::Highlight, DesignKey::Form, 0) == 1); },
		[this] { isHighlightEllipse = designInt(ToolKey::Highlight, DesignKey::Form, 0) == 1; });
	hiBorderBtn = makeToggleBtn(Icon::DashRect, &isHighlightBorder, L"tool.highlightBorder", L"border");
	registerStyleToggle([this] { return isHighlightBorder; }, [this] { isHighlightBorder = false; });
	initColorTrigger();
	initSlider();
}

void ToolSub::showEraserTools()
{
	win->shapeHover = nullptr;
	hideTools();
}

void ToolSub::showOpacityTools()
{
	if (curToolId == L"opacity" && hasTools) return;
	beginTool(L"opacity");
	// 初始值取当前贴图画面不透明度（而不是会话记忆值），保证与右键菜单/持久化设置一致
	sliderVal = std::clamp((float)win->pinOpacityPercent(), sliderMin, sliderMax);
	initSize(0, false, true);   // 只有滑条：无图标、无色板
	initSlider();
}

// 演示画布「白板」属性栏：无色 / 调整背景 / 选择背景 + 6 个预设 + 自定义
void ToolSub::showBoardTools()
{
	if (curToolId == L"board" && hasTools) { refreshBoardState(); return; }
	beginTool(L"board");
	// 4 个动作 + 7 个常驻色块；没有滑条，宽度把 initSize 预留给滑条的那段扣掉
	initSize(4 + 7, false, false, -PropSlider::rowLogicW());
	auto* cap = castAs<WinCap>(win);

	auto makeIcon = [&](const wchar_t* code, const std::wstring& text,
		std::function<void()> act) {
		auto* b = contentNode->makeChild<Ling::Button>();
		b->setText(code);
		b->setFontFamily(Icon::Family);
		b->setFontSize(ToolbarTheme::iconSize);
		styleToolbarBtn(b);
		applyToggleStyle(b, false);
		tip->bind(b, text);
		b->onClick.add([act](Ling::Button*) { act(); });
		return b;
	};
	boardNoColorBtn = makeIcon(Icon::NoColor, Lang::get(L"board.noColor"), [cap]() {
		if (cap) cap->demoBoardClear();
	});
	boardAdjustBtn = makeIcon(Icon::AdjustBackground, Lang::get(L"board.adjust"), [this, cap]() {
		if (cap) { cap->demoBoardToggleAdjust(); refreshBoardState(); }
	});
	boardPickBtn = makeIcon(Icon::ImageBackground, Lang::get(L"board.pick"), [cap]() {
		if (cap) cap->demoBoardPickBackground();
	});
	// 透明度：点开二级属性（滑条）；放在图片背景后面，紧挨着色块。图片/PPT 背景时不可用
	boardOpacityBtn = makeIcon(Icon::Opacity, Lang::get(L"board.opacity"), [this, cap]() {
		if (!cap) return;
		if (cap->demoBoardImages() || cap->demoBoardPpt()) return;   // 仅纯色背景可调
		if (nestedPanel && nestedPanel->isOpen()
			&& nestedPanel->kind() == ToolNestedPanel::Kind::BoardOpacity) {
			nestedPanel->closePanel();
			refreshBoardState();
			return;
		}
		closeColorPanel();
		if (nestedPanel) nestedPanel->openBoardOpacity(workAreaRect(), boardOpacityBtn,
			(float)cap->demoBoardOpacity());
		refreshBoardState();
	});

	// 7 个常驻色块：白 / 黑 / 274C43 / EC221F / 34C759 / 1677FF / 自定义
	// 结构与二级色板一致：按钮内一层环，选中时环描边，内侧才是色块
	boardSwatches.clear();
	boardRings.clear();
	auto makeSwatch = [&](UINT32 color, const std::wstring& tipText, bool custom) {
		auto* b = contentNode->makeChild<Ling::Button>();
		const float slot = ToolbarTheme::iconSize + ToolbarTheme::propGap;
		b->setSize(iconInner, iconInner);
		b->setMargin((slot - iconInner) * 0.5f, (btnSize - iconInner) * 0.5f,
			(slot - iconInner) * 0.5f, (btnSize - iconInner) * 0.5f);
		b->setFlexGrow(0.f);
		b->setFlexShrink(0.f);
		b->setBorderRadius(ToolbarTheme::hoverRadius);
		b->setHoverBg(ToolbarTheme::hoverBg);
		b->setAlignItems(Ling::Align::Center);
		b->setJustifyContent(Ling::Justify::Center);
		tip->bind(b, tipText);
		b->onClick.add([this, cap, color, custom](Ling::Button*) {
			if (!cap) return;
			if (custom) cap->demoBoardPickColor();
			else cap->demoBoardSetColor(color);
			refreshBoardState();
		});
		auto* ring = b->makeChild<Ling::Node>();
		ring->setSize(ToolbarTheme::swatchRing, ToolbarTheme::swatchRing);
		ring->setBorderRadius(ToolbarTheme::swatchRadius + 1.f);
		ring->setAlignItems(Ling::Align::Center);
		ring->setJustifyContent(Ling::Justify::Center);
		if (custom) {
			// 自定义沿用颜色面板那颗七彩渐变块（同一份绘制）
			auto* wheel = ring->makeChild<Ling::Canvas>();
			wheel->setSize(ToolbarTheme::swatchSize, ToolbarTheme::swatchSize);
			wheel->setBorderRadius(ToolbarTheme::swatchRadius);
			boardCustomCanvas = wheel;
		}
		else {
			auto* dot = ring->makeChild<Ling::Label>();
			dot->setSize(ToolbarTheme::swatchSize, ToolbarTheme::swatchSize);
			dot->setBorderRadius(ToolbarTheme::swatchRadius);
			dot->setBg(color);
			if (color == 0xFFFFFFFF) dot->setBorder(1.f, 0xA8A8A8FF);
		}
		boardSwatches.push_back(b);
		boardRings.push_back(ring);
		return b;
	};
	makeSwatch(0xFFFFFFFFu, Lang::get(L"color.white"), false);
	makeSwatch(0x000000FFu, Lang::get(L"color.black"), false);
	makeSwatch(0x274C43FFu, Lang::get(L"color.darkGreen"), false);
	makeSwatch(0xEC221FFFu, Lang::get(L"color.red"), false);
	makeSwatch(0x34C759FFu, Lang::get(L"color.green"), false);
	makeSwatch(0x1677FFFFu, Lang::get(L"color.blue"), false);
	makeSwatch(0u, Lang::get(L"color.custom"), true);
	// 属性栏居中在白板按钮下方（白板不是"当前工具"，不能用画笔的位置）
	win->setMainBarAnchorId(L"whiteboard");
	refreshBoardState();
}

// 演示画布「屏幕录制」属性栏：开始/暂停 · 时间 · 系统声音 · 麦克风 · 动图 · 另存为 · 取消 · 完成
void ToolSub::showDemoRecTools()
{
	if (curToolId == L"demo-rec" && hasTools) { refreshDemoRecState(); return; }
	beginTool(L"demo-rec");
	const float timerW = 62.f;
	// 7 个图标按钮 + 一个定宽时间标签（把 initSize 预留的滑条宽度扣掉再补标签宽）
	initSize(7, false, false, timerW - PropSlider::rowLogicW());
	win->setMainBarAnchorId(L"extra");
	auto* cap = castAs<WinCap>(win);

	auto makeIcon = [&](const wchar_t* code, const std::wstring& text,
		std::function<void()> act) {
		auto* b = contentNode->makeChild<Ling::Button>();
		b->setText(code);
		b->setFontFamily(Icon::Family);
		b->setFontSize(ToolbarTheme::iconSize);
		styleToolbarBtn(b);
		applyToggleStyle(b, false);
		tip->bind(b, text);
		b->onClick.add([act](Ling::Button*) { act(); });
		return b;
	};

	recPlayBtn = makeIcon(Icon::Play, Lang::get(L"video.recordToggle"),
		[cap]() { if (cap) cap->demoRecToggle(); });
	// 时间轴：只读显示，1 秒一跳（由 WinCap 的计时器驱动刷新）
	{
		auto* slot = contentNode->makeChild<Ling::Node>();
		slot->setSize(timerW, btnSize);
		slot->setFlexGrow(0.f);
		slot->setFlexShrink(0.f);
		slot->setAlignItems(Ling::Align::Center);
		slot->setJustifyContent(Ling::Justify::Center);
		recTimerLabel = slot->makeChild<Ling::Label>();
		recTimerLabel->setFontSize(14.f);
		recTimerLabel->setColor(Icon::ColorNormal);
		recTimerLabel->setText(L"00:00");
	}
	recAudioBtn = makeIcon(Icon::Audio, Lang::get(L"video.recordSystem"),
		[cap]() { if (cap) cap->demoRecToggleAudio(); });
	recMicBtn = makeIcon(Icon::MicOn, Lang::get(L"video.recordMic"),
		[cap]() { if (cap) cap->demoRecToggleMic(); });
	recGifBtn = makeIcon(Icon::Gif, Lang::get(L"video.outputGif"),
		[cap]() { if (cap) cap->demoRecToggleGif(); });
	recSaveBtn = makeIcon(Icon::Save, Lang::get(L"video.saveAs"),
		[cap]() { if (cap) cap->demoRecSaveAs(); });
	recCancelBtn = makeIcon(Icon::Cancel, Lang::get(L"video.cancelRecord"),
		[cap]() { if (cap) cap->demoRecCancel(); });
	recDoneBtn = makeIcon(Icon::Done, Lang::get(L"video.doneRecord"),
		[cap]() { if (cap) cap->demoRecFinish(); });
	if (recCancelBtn) {
		recCancelBtn->setColor(Icon::ColorCancel);
		recCancelBtn->setHoverColor(Icon::ColorCancel);
	}
	if (recDoneBtn) {
		recDoneBtn->setColor(Icon::ColorDone);
		recDoneBtn->setHoverColor(Icon::ColorDone);
	}
	refreshDemoRecState();
}

void ToolSub::refreshDemoRecState()
{
	if (curToolId != L"demo-rec" || !hasTools) return;
	auto* cap = castAs<WinCap>(win);
	if (!cap) return;
	const bool running = cap->demoRecRunning();
	const bool paused = cap->demoRecPaused();
	const bool gif = cap->demoRecGifMode();

	auto setDisabled = [](Ling::Button* b, bool disabled) {
		if (!b) return;
		if (disabled) {
			b->setBg(0);
			b->setHoverBg(0);
			b->setColor(Icon::ColorDisabled);
			b->setHoverColor(Icon::ColorDisabled);
		}
	};

	// 播放/暂停：录到一半显示暂停图标 + 选中态
	if (recPlayBtn) {
		recPlayBtn->setText((running && !paused) ? Icon::Pause : Icon::Play);
		applyToggleStyle(recPlayBtn, running && !paused);
	}
	if (recTimerLabel) {
		const int sec = running ? cap->demoRecElapsed() : 0;
		recTimerLabel->setText(wfmt(L"%02d:%02d", (int)(sec / 60), (int)(sec % 60)));
	}
	// 音频 / 麦克风：动图模式与录制中都不可改（GIF 无音轨）
	if (recAudioBtn) {
		applyToggleStyle(recAudioBtn, cap->demoRecAudioOn());
		setDisabled(recAudioBtn, running || gif);
	}
	if (recMicBtn) {
		applyToggleStyle(recMicBtn, cap->demoRecMicOn());
		setDisabled(recMicBtn, running || gif);
	}
	// 动图：开录后锁定
	if (recGifBtn) {
		applyToggleStyle(recGifBtn, gif);
		setDisabled(recGifBtn, running);
	}
	// 未录制时另存为/取消/完成没有意义，置灰（点击仍由 WinCap 拦下）
	const bool idle = !running;
	setDisabled(recSaveBtn, idle);
	setDisabled(recCancelBtn, idle);
	setDisabled(recDoneBtn, idle);
	if (!idle) {
		if (recSaveBtn) {
			recSaveBtn->setColor(Icon::ColorNormal);
			recSaveBtn->setHoverColor(Icon::ColorNormal);
		}
		if (recCancelBtn) {
			recCancelBtn->setColor(Icon::ColorCancel);
			recCancelBtn->setHoverColor(Icon::ColorCancel);
		}
		if (recDoneBtn) {
			recDoneBtn->setColor(Icon::ColorDone);
			recDoneBtn->setHoverColor(Icon::ColorDone);
		}
	}
}

void ToolSub::setBoardOpacity(int percent)
{
	if (auto* cap = castAs<WinCap>(win)) cap->demoBoardSetOpacity(percent);
	refreshBoardState();
}

// ---------------- 演示画布：快照属性栏 ----------------
void ToolSub::showDemoSnapshotTools()
{
	auto* cap = castAs<WinCap>(win);
	if (!cap) return;
	beginTool(L"demo-snapshot");
	curToolId = L"demo-snapshot";
	win->setMainBarAnchorId(L"snapshot");   // 贴着工具栏上的快照按钮
	contentNode->setFlexDirection(Ling::FlexDirection::Column);
	contentNode->setAlignItems(Ling::Align::Center);
	contentNode->setJustifyContent(Ling::Justify::Start);
	initSize(3, false);
	// 宽高按缩略图数量自适应，统一在 refreshDemoSnapshot() 里重算

	auto* row = contentNode->makeChild<Ling::Node>();
	snapRow = row;
	row->setHeight(btnSize);
	row->setFlexDirection(Ling::FlexDirection::Row);
	row->setAlignItems(Ling::Align::Center);
	row->setJustifyContent(Ling::Justify::Start);

	auto mk = [this, row](const wchar_t* icon, const wchar_t* tipKey) {
		auto b = row->makeChild<Ling::Button>();
		b->setText(icon);
		styleToolbarBtn(b);
		b->setFontFamily(Icon::Family);
		b->setFontSize(ToolbarTheme::iconSize);
		applyToggleStyle(b, false);
		tip->bind(b, Lang::get(tipKey));
		return b;
	};
	auto* createBtn = mk(Icon::CreateSnapshot, L"snapshot.create");
	createBtn->onClick.add([this](Ling::Button*) {
		if (auto* c = castAs<WinCap>(win)) c->createDemoSnapshot();
	});
	auto* spacer = row->makeChild<Ling::Node>();
	spacer->setFlexGrow(1.f);
	spacer->setHeight(btnSize);
	snapDeleteBtn = mk(Icon::Remove, L"snapshot.delete");
	snapDeleteBtn->onClick.add([this](Ling::Button*) {
		auto* c = castAs<WinCap>(win);
		if (c && c->demoSnapshotSelected() >= 0) c->deleteDemoSnapshot();
	});
	snapSaveBtn = mk(Icon::Save, L"snapshot.saveAs");
	snapSaveBtn->onClick.add([this](Ling::Button*) {
		auto* c = castAs<WinCap>(win);
		if (c && c->demoSnapshotCount() > 0) c->saveDemoSnapshots();
	});

	snapScroll = contentNode->makeChild<Ling::ScrollerBox>();
	// 按钮行与卡片之间不再额外留 12：卡片紧跟在行下方（行内按钮自带 4px 内缩）
	snapScroll->setMarginTop(0.f);
	snapScroll->content->setFlexDirection(Ling::FlexDirection::Column);
	snapScroll->setScrollBarVisible(false);
	// 没有快照时默认只有三个按钮：网格整体不占位
	snapScroll->hide();

	// 拖拽跟手预览：挂在窗口 body 上，拖出网格也不会被滚动区裁掉
	if (!snapGhost) {
		snapGhost = body->makeChild<Ling::Canvas>();
		snapGhost->setPositionType(Ling::Position::Absolute);
		snapGhost->setSize(kSnapCellW, kSnapCellH);
		snapGhost->hide();
	}

	refreshDemoSnapshot();
	// 显示与定位交给宿主 layoutTools()（与白板/录屏属性栏一致），这里只保证内容重画
	refresh();
	layout();
}

void ToolSub::refreshDemoSnapshot()
{
	if (!demoSnapToolsBuilt() || !snapScroll || !snapRow) return;
	// refreshSize() → refreshDemoSnapshot() 的回环：重排尺寸过程中再次进入直接返回
	if (snapRefreshing_) return;
	snapRefreshing_ = true;
	struct Guard { bool& f; ~Guard() { f = false; } } guard{ snapRefreshing_ };
	auto* cap = castAs<WinCap>(win);
	if (!cap) return;
	// 重建网格等于换掉鼠标下的控件：先收掉悬停提示，否则点缩略图时会冒出「创建快照」
	if (tip) tip->hide();

	const int n = cap->demoSnapshotCount();
	// 数量变多 = 刚创建了一张：等布局完成后滚到底部（见 layout()），
	// 超过一屏（15 张）时新卡片不会藏在可视区外
	if (n > snapLastCount_) snapScrollToEnd_ = true;
	snapLastCount_ = n;
	// 一行最多 5 个，宽度随数量增长；高度最多显示 3 行，超出滚动
	const int cols = std::min(n, kSnapCols);
	const float gridW = cols > 0 ? cols * kSnapCellW + (cols - 1) * kSnapGap : 0.f;
	const int rows = (n + kSnapCols - 1) / kSnapCols;
	const int visRows = std::min(rows, kSnapRows);
	const float gridH = visRows > 0 ? visRows * kSnapCellH + (visRows - 1) * kSnapGap : 0.f;
	// 第一行三个动作按钮的最小宽度；快照多于此宽度时属性栏按网格加宽
	const float btnRowW = 3.f * (ToolbarTheme::iconSize + ToolbarTheme::propGap);
	const float contentW = std::max(btnRowW, gridW);
	snapRow->setWidth(contentW);

	if (n > 0) {
		const float allH = rows * kSnapCellH + (rows - 1) * kSnapGap;
		snapScroll->show();
		snapScroll->setSize(contentW, gridH);
		// 画布与徽章都是复用：只改尺寸/文字/位置，不重建子节点（重建会让属性栏闪一帧）
		if (!snapCanvas) {
			snapCanvas = snapScroll->content->makeChild<Ling::Canvas>();
			snapCanvas->setPositionType(Ling::Position::Absolute);
			snapCanvas->setPosition(Ling::Edge::Left, 0.f);
			snapCanvas->setPosition(Ling::Edge::Top, 0.f);
		}
		snapCanvas->show();
		snapCanvas->setSize(contentW, allH);
		// 画布/徽章都是绝对定位，不参与 content 的高度计算 —— 必须显式告诉滚动区
		// 内容总高，否则 content->h 恒为 0，滚轮会被当成"没溢出"直接忽略
		snapScroll->content->setHeight(allH);
		while ((int)snapBadges.size() < n) {
			auto* badge = snapScroll->content->makeChild<Ling::Label>();
			badge->setFontSize(9.f);
			badge->setColor(Ling::Color(0xFFFFFFFFu));
			// 固定尺寸 + 居中：不设尺寸时 Label 只包住文字，数字会贴着左上角
			badge->setSize(18.f, 13.f);
			badge->setAlignItems(Ling::Align::Center);
			badge->setJustifyContent(Ling::Justify::Center);
			// 绝对定位叠在缩略图左上角；不脱离布局的话会排到画布下方把内容撑高
			badge->setPositionType(Ling::Position::Absolute);
			snapBadges.push_back(badge);
		}
		for (size_t i = 0; i < snapBadges.size(); ++i) {
			auto* badge = snapBadges[i];
			if ((int)i >= n) { badge->hide(); continue; }
			const int col = (int)i % kSnapCols;
			const int rowIdx = (int)i / kSnapCols;
			badge->setText(std::to_wstring(i + 1));
			badge->setPosition(Ling::Edge::Left, col * (kSnapCellW + kSnapGap) + 3.f);
			badge->setPosition(Ling::Edge::Top, rowIdx * (kSnapCellH + kSnapGap) + 3.f);
			badge->show();
		}
		snapScroll->setScrollBarVisible(false);   // 网格不显示滚动条，滚轮/拖拽到边缘仍可滚动
		sizeExtraH = gridH + kSnapPadBottom;
	}
	else {
		// 没有快照：不显示提示文案，也不留网格高度，属性栏只剩三个按钮
		for (auto* badge : snapBadges) badge->hide();
		if (snapCanvas) snapCanvas->hide();
		snapScroll->hide();
		sizeExtraH = 0.f;
	}

	const float needW = ToolbarTheme::propPad * 2.f + contentW + ToolbarTheme::shadowPad * 2.f;
	setSize(needW, getDesiredHeight() / dpi);
	updateSnapshotButtons();
	// 宽度随数量变化，重新贴回快照按钮下方
	if (isVisible) updatePosition(workAreaRect());
	refresh();
	layout();
}

void ToolSub::updateSnapshotButtons()
{
	auto* cap = castAs<WinCap>(win);
	if (!cap) return;
	const bool hasSel = cap->demoSnapshotSelected() >= 0;
	const bool hasAny = cap->demoSnapshotCount() > 0;
	if (snapDeleteBtn) {
		snapDeleteBtn->setColor(hasSel ? Icon::ColorNormal : Icon::ColorDisabled);
		snapDeleteBtn->setHoverColor(hasSel ? Icon::ColorActive : Icon::ColorDisabled);
	}
	if (snapSaveBtn) {
		snapSaveBtn->setColor(hasAny ? Icon::ColorNormal : Icon::ColorDisabled);
		snapSaveBtn->setHoverColor(hasAny ? Icon::ColorActive : Icon::ColorDisabled);
	}
}

void ToolSub::paintSnapshotThumbs()
{
	auto* cap = castAs<WinCap>(win);
	if (!cap || !snapCanvas || !snapCanvas->visual.IsVisible()) return;
	auto ctx = snapCanvas->startPaint();
	if (!ctx) return;
	ctx->Clear(D2D1::ColorF(0, 0.f));
	auto* d2d = Ling::D2D::get();
	ComPtr<ID2D1SolidColorBrush> border;
	ctx->CreateSolidColorBrush(D2D1::ColorF(0.204f, 0.780f, 0.349f, 1.f), border.GetAddressOf());
	ComPtr<ID2D1SolidColorBrush> badgeBg;
	ctx->CreateSolidColorBrush(D2D1::ColorF(0.f, 0.f, 0.f, 0.55f), badgeBg.GetAddressOf());
	// 卡片底：深色主题 #333333、浅色主题 #E5E5E5（与属性栏背景拉开一档，能看出卡片边界）
	ComPtr<ID2D1SolidColorBrush> cardBg;
	const uint32_t themeBg = ToolbarTheme::background;
	const float lum = (0.299f * ((themeBg >> 24) & 0xFF)
		+ 0.587f * ((themeBg >> 16) & 0xFF)
		+ 0.114f * ((themeBg >> 8) & 0xFF)) / 255.f;
	const uint32_t cardColor = lum < 0.5f ? 0x333333FFu : 0xE5E5E5FFu;
	ctx->CreateSolidColorBrush(Ling::Color(cardColor).getD2DColor(), cardBg.GetAddressOf());
	// 缩略图圆角裁剪：图层几何遮罩（圆角几何没有 Set 接口，每格按需重建）
	ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
	const float rad = toPx(kSnapRadius);
	const int n = cap->demoSnapshotCount();
	const int sel = cap->demoSnapshotSelected();
	for (int i = 0; i < n; ++i) {
		const int col = i % kSnapCols;
		const int row = i / kSnapCols;
		const float l = toPx(col * (kSnapCellW + kSnapGap));
		const float t = toPx(row * (kSnapCellH + kSnapGap));
		const float r = l + toPx(kSnapCellW);
		const float b = t + toPx(kSnapCellH);
		const D2D1_RECT_F rc = D2D1::RectF(l, t, r, b);
		// 卡片本体：不管画面内容多黑，都是同一个圆角卡片
		const auto card = D2D1::RoundedRect(rc, rad, rad);
		if (cardBg) ctx->FillRoundedRectangle(card, cardBg.Get());
		auto bmp = cap->demoSnapshotBitmap(i);
		if (bmp) {
			// 等比缩放居中（contain），像图层缩略图那样留边，不拉伸填充
			const auto sz = bmp->GetSize();
			if (sz.width > 0.f && sz.height > 0.f) {
				const float cardW = r - l, cardH = b - t;
				const float s = std::min(cardW / sz.width, cardH / sz.height);
				const float dw = sz.width * s, dh = sz.height * s;
				const D2D1_RECT_F dst = D2D1::RectF(
					l + (cardW - dw) * 0.5f, t + (cardH - dh) * 0.5f,
					l + (cardW + dw) * 0.5f, t + (cardH + dh) * 0.5f);
				clipGeo.Reset();
				const bool masked = d2d && d2d->d2dFactory
					&& SUCCEEDED(d2d->d2dFactory->CreateRoundedRectangleGeometry(card, clipGeo.GetAddressOf()));
				if (masked)
					ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clipGeo.Get()), nullptr);
				ctx->DrawBitmap(bmp.Get(), dst, 1.f, D2D1_INTERPOLATION_MODE_LINEAR);
				if (masked) ctx->PopLayer();
			}
		}
		if (badgeBg)
			ctx->FillRoundedRectangle(D2D1::RoundedRect(
				D2D1::RectF(l + toPx(3.f), t + toPx(3.f), l + toPx(21.f), t + toPx(16.f)),
				toPx(3.f), toPx(3.f)), badgeBg.Get());
		if (i == sel && border) {
			// 选中：贴着卡片内沿的绿色描边（不再往外扩）
			const float inset = toPx(1.f);
			ctx->DrawRoundedRectangle(
				D2D1::RoundedRect(D2D1::RectF(l + inset, t + inset, r - inset, b - inset),
					rad - inset, rad - inset),
				border.Get(), toPx(2.f));
		}
	}
	// 拖拽排序的插入光标：落点前的竖线（行首贴左边，末尾贴最后一张右侧）
	if (snapDragging && snapDragMoved && snapDropSlot >= 0 && border) {
		const int slot = std::clamp(snapDropSlot, 0, n);
		float cx = 1.f, top = 0.f;
		if (slot < n) {
			const int col = slot % kSnapCols;
			const int row = slot / kSnapCols;
			cx = toPx(col * (kSnapCellW + kSnapGap)) - toPx(6.f);
			top = toPx(row * (kSnapCellH + kSnapGap));
		}
		else if (n > 0) {
			const int col = (n - 1) % kSnapCols;
			const int row = (n - 1) / kSnapCols;
			cx = toPx(col * (kSnapCellW + kSnapGap) + kSnapCellW) + toPx(3.f);
			top = toPx(row * (kSnapCellH + kSnapGap));
		}
		if (cx < 1.f) cx = 1.f;
		ctx->FillRoundedRectangle(
			D2D1::RoundedRect(D2D1::RectF(cx, top, cx + toPx(2.f), top + toPx(kSnapCellH)), 1.f, 1.f),
			border.Get());
	}
	snapCanvas->finishPaint();
}

void ToolSub::paintSnapshotGhost()
{
	auto* cap = castAs<WinCap>(win);
	if (!cap || !snapGhost || !snapGhost->visual.IsVisible()) return;
	auto ctx = snapGhost->startPaint();
	if (!ctx) return;
	ctx->Clear(D2D1::ColorF(0, 0.f));
	const float rad = toPx(kSnapRadius);
	const float gw = snapGhost->w, gh = snapGhost->h;
	const auto card = D2D1::RoundedRect(D2D1::RectF(0.f, 0.f, gw, gh), rad, rad);
	ComPtr<ID2D1SolidColorBrush> bg;
	ctx->CreateSolidColorBrush(D2D1::ColorF(0.f, 0.f, 0.f, 0.35f), bg.GetAddressOf());
	ComPtr<ID2D1SolidColorBrush> accent;
	ctx->CreateSolidColorBrush(D2D1::ColorF(0.204f, 0.780f, 0.349f, 1.f), accent.GetAddressOf());
	if (bg) ctx->FillRoundedRectangle(card, bg.Get());
	auto bmp = cap->demoSnapshotBitmap(snapDragFrom);
	if (bmp) {
		const auto sz = bmp->GetSize();
		if (sz.width > 0.f && sz.height > 0.f) {
			const float s = std::min(gw / sz.width, gh / sz.height);
			const float dw = sz.width * s, dh = sz.height * s;
			const D2D1_RECT_F dst = D2D1::RectF(
				(gw - dw) * 0.5f, (gh - dh) * 0.5f, (gw + dw) * 0.5f, (gh + dh) * 0.5f);
			ComPtr<ID2D1RoundedRectangleGeometry> geo;
			auto* d2d = Ling::D2D::get();
			const bool masked = d2d && d2d->d2dFactory
				&& SUCCEEDED(d2d->d2dFactory->CreateRoundedRectangleGeometry(card, geo.GetAddressOf()));
			if (masked)
				ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), geo.Get()), nullptr);
			ctx->DrawBitmap(bmp.Get(), dst, 0.85f, D2D1_INTERPOLATION_MODE_LINEAR);
			if (masked) ctx->PopLayer();
		}
	}
	if (accent)
		ctx->DrawRoundedRectangle(
			D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, gw - 0.5f, gh - 0.5f), rad, rad),
			accent.Get(), toPx(1.f));
	snapGhost->finishPaint();
}

int ToolSub::snapSlotAt(POINT pos) const
{
	auto* cap = castAs<WinCap>(win);
	if (!cap || !snapCanvas || !snapScroll) return -1;
	const int n = cap->demoSnapshotCount();
	if (n <= 0) return 0;
	const float d = dpi > 0.f ? dpi : 1.f;
	const float lx = ((float)pos.x - snapCanvas->x) / d;
	const float ly = ((float)pos.y - snapCanvas->y + snapScroll->getScrollY()) / d;
	const int totalRows = (n + kSnapCols - 1) / kSnapCols;
	int row = (int)std::floor(ly / (kSnapCellH + kSnapGap));
	row = std::clamp(row, 0, totalRows - 1);
	const int rowStart = row * kSnapCols;
	const int rowEnd = std::min(n, rowStart + kSnapCols);
	int slot = rowEnd;
	for (int i = rowStart; i < rowEnd; ++i) {
		const float left = (i % kSnapCols) * (kSnapCellW + kSnapGap);
		if (lx < left + kSnapCellW * 0.5f) { slot = i; break; }
	}
	return slot;
}

int ToolSub::snapIndexAt(POINT pos) const
{
	auto* cap = castAs<WinCap>(win);
	if (!cap || !snapScroll || !snapCanvas) return -1;
	if (!snapScroll->isPosIn(pos)) return -1;
	// 节点坐标是窗口绝对物理像素（Node::layout 逐层累加），滚动只平移视觉、不改布局，
	// 所以从画布坐标补回 scrollY；格子尺寸则要把逻辑值换成物理像素再比。
	const float lx = (float)pos.x - snapCanvas->x;
	const float ly = (float)pos.y - snapCanvas->y + snapScroll->getScrollY();
	if (lx < 0.f || ly < 0.f) return -1;
	const float cellW = toPx(kSnapCellW), cellH = toPx(kSnapCellH), gap = toPx(kSnapGap);
	const int col = (int)std::floor(lx / (cellW + gap));
	const int row = (int)std::floor(ly / (cellH + gap));
	if (col < 0 || col >= kSnapCols || row < 0) return -1;
	// 格子之间的间隙不算命中
	const float cx = lx - col * (cellW + gap);
	const float cy = ly - row * (cellH + gap);
	if (cx > cellW || cy > cellH) return -1;
	const int idx = row * kSnapCols + col;
	if (idx >= cap->demoSnapshotCount()) return -1;
	return idx;
}

void ToolSub::refreshBoardState()
{
	auto* cap = castAs<WinCap>(win);
	if (!cap) return;
	const bool ppt = cap->demoBoardPpt();
	// 当前背景是图片/PPT 时：「选择背景」按钮保持选中，7 个色块全部取消选中
	const bool media = ppt || cap->demoBoardImages();
	if (boardPickBtn) applyToggleStyle(boardPickBtn, media);
	// 透明度：100 时取消选中，小于 100 显示选中态；图片/PPT 时置灰不可用
	if (boardOpacityBtn) {
		const bool opacityOn = !media && cap->demoBoardOpacity() < 100;
		applyToggleStyle(boardOpacityBtn, opacityOn);
		if (media) boardOpacityBtn->setColor(Icon::ColorDisabled);
	}
	if (media && nestedPanel && nestedPanel->isOpen()
		&& nestedPanel->kind() == ToolNestedPanel::Kind::BoardOpacity)
		nestedPanel->closePanel();
	if (boardAdjustBtn) {
		applyToggleStyle(boardAdjustBtn, !ppt && cap->demoBoardAdjusting());
		// PPT 放映时调背景不可用：置灰（点击仍会被 WinCap 拦下）
		if (ppt) boardAdjustBtn->setColor(Icon::ColorDisabled);
	}
	static constexpr UINT32 kPresets[6] = {
		0xFFFFFFFFu, 0x000000FFu, 0x274C43FFu, 0xEC221FFFu, 0x34C759FFu, 0x1677FFFFu
	};
	int sel = -1;
	if (!media) {
		const UINT32 cur = cap->demoBoardColor();
		for (int i = 0; i < 6; ++i) {
			if (kPresets[i] == cur) { sel = i; break; }
		}
		if (sel < 0) sel = 6;   // 非预设色算作自定义（色块本身是七彩渐变，不跟色变化）
	}
	for (size_t i = 0; i < boardRings.size(); ++i) {
		if (!boardRings[i]) continue;
		const bool active = ((int)i == sel);
		boardRings[i]->setBorder(active ? 1.f : 0.f, active ? Icon::ColorActive : 0);
	}
}

float ToolSub::setShapeSliderVal(const std::wstring& tool, float px)
{
	if (tool == L"number" && numberStyle == NumberEmoji) {
		auto logical = std::clamp(px / dpi, 20.f, 240.f);
		rememberSlider(L"numberEmoji", logical);
		if (curToolId == tool) {
			sliderVal = logical;
			updateSliderValueLabel();
			if (slider) {
				suppressSliderStyleNotify = true;
				slider->setValue(logical);
				suppressSliderStyleNotify = false;
			}
		}
		return logical * dpi;
	}
	auto cfg = findSliderCfg(tool);
	if (!cfg) return px;
	auto logical = std::clamp(px / dpi, cfg->min, cfg->max);
	rememberSlider(tool, logical);
	if (curToolId == tool) {
		sliderVal = logical;
		updateSliderValueLabel();
		if (slider) {
			suppressSliderStyleNotify = true;
			slider->setValue(logical);
			suppressSliderStyleNotify = false;
		}
	}
	return logical * dpi;
}

void ToolSub::drawChrome(ID2D1DeviceContext* ctx)
{
	if (flatPopup_) {
		// 平底板：只画圆角底，不带边框/尖角
		ToolbarChrome::paintRoundBar(ctx,
			D2D1::RectF(0.f, 0.f, std::floor(w), std::floor(h)),
			ToolbarTheme::borderRadius * dpi, brushBg.Get(), 0.f);
		return;
	}
	ToolbarChrome::paintPropBubble(ctx, w, h, dpi, brushBg.Get(), arrowX, tipDown_,
		bubbleBorderless_ ? 0.f : ToolbarTheme::borderWidth);
}

void ToolSub::layout()
{
	ToolbarWindow::layout();
	// 自定义色块的七彩渐变：与颜色面板共用同一份绘制，尺寸按当前布局重画
	PaintCustomColorSwatch(boardCustomCanvas, dpi);
	// 快照缩略图（直接画在网格 Canvas 上，位图由演示画布提供）
	paintSnapshotThumbs();
	// 刚创建了新快照：布局完成后滚到底部（不超过一屏时 maxScroll=0，等于不滚），
	// 让用户马上看到新增的那张，确认创建成功
	if (snapScrollToEnd_ && snapScroll && snapScroll->visual.IsVisible()) {
		snapScrollToEnd_ = false;
		snapScroll->scrollTo(snapScroll->getMaxScrollY());
	}
	// 拖拽跟手预览（挂在 body 上，单独一块画布）
	paintSnapshotGhost();
}

void ToolSub::applyTipDirection(bool tipDown)
{
	if (flatPopup_) {
		// 固定平底板：没有尖角，上下内边距对称
		tipDown_ = true;
		if (contentNode) {
			const float pad = ToolbarTheme::shadowPad * dpi;
			contentNode->setPosition(Ling::Edge::Top, pad);
			contentNode->setPosition(Ling::Edge::Bottom, pad);
		}
		return;
	}
	tipDown_ = tipDown;
	ToolbarChrome::applyPropBubbleContentPad(contentNode, tipDown_);
}

ToolSub::ColorTriggerUi ToolSub::makeColorTrigger(Ling::Node* parent)
{
	ColorTriggerUi ui;
	if (!parent) return ui;
	ui.btn = parent->makeChild<Ling::Button>();
	styleToolbarBtn(ui.btn);
	ui.ring = ui.btn->makeChild<Ling::Node>();
	ui.ring->setSize(swatchRing, swatchRing);
	ui.ring->setBorderRadius(swatchRadius + 1.f);
	ui.ring->setAlignItems(Ling::Align::Center);
	ui.ring->setJustifyContent(Ling::Justify::Center);
	ui.swatch = ui.ring->makeChild<Ling::Label>();
	ui.swatch->setSize(swatchSize, swatchSize);
	ui.swatch->setBorderRadius(swatchRadius);
	return ui;
}

void ToolSub::initColorTrigger()
{
	auto ui = makeColorTrigger(contentNode);
	colorTrigger = ui.btn;
	colorTriggerRing = ui.ring;
	colorTriggerSwatch = ui.swatch;
	tip->bind(colorTrigger, L"颜色");
	colorTrigger->onClick.add([this](Ling::Button*) {
		// 多选且颜色不一致：色块置灰，点开也没有"共同颜色"可改
		if (multiStyleActive_ && multiMixed_.color) return;
		toggleColorPanel(false);
	});
	updateColorTriggerSwatch();
}

void ToolSub::updateColorTriggerSwatch()
{
	if (!colorTriggerSwatch) return;
	const auto c = colors[selectColorIndex];
	colorTriggerSwatch->setBg(c);
	if (selectColorIndex == 5 || c == 0xFFFFFFFF) {
		colorTriggerSwatch->setBorder(1.f, 0xA8A8A8FF);
	}
	else {
		colorTriggerSwatch->setBorder(0.f, 0);
	}
}

void ToolSub::openStrokeColorPanel(float screenCenterX, float screenBottom, const RECT& parentRect)
{
	if (!colorPanel) return;
	// 同一个描边色块再次点击 = 收起颜色面板
	if (colorPanel->isOpen() && colorPanelForStroke_) {
		closeColorPanel();
		return;
	}
	colorPanelForStroke_ = true;
	colorAnchorCX_ = screenCenterX;
	colorAnchorBottom_ = screenBottom;
	colorParentOverride_ = true;
	colorParentRect_ = parentRect;
	if (colorPanel->isOpen()) colorPanel->closePanel();
	colorPanel->open(workAreaRect());
}

RECT ToolSub::bodyRectForChildPopup(const RECT& parent, bool parentAbove) const
{
	RECT r = parent;
	const int caret = static_cast<int>(std::lround(ToolbarTheme::caretSize * dpi));
	if (parentAbove) r.bottom -= caret;
	else r.top += caret;
	return r;
}

RECT ToolSub::popupParentBodyRect() const
{
	return bodyRectForChildPopup(
		RECT{ x, y, x + static_cast<int>(w), y + static_cast<int>(h) }, tipDown());
}

RECT ToolSub::colorPanelParentBodyRect() const
{
	const RECT parent = colorParentOverride_
		? colorParentRect_
		: RECT{ x, y, x + static_cast<int>(w), y + static_cast<int>(h) };
	const bool parentAbove = colorParentOverride_ && nestedPanel
		? nestedPanel->tipDown() : tipDown();
	return bodyRectForChildPopup(parent, parentAbove);
}

bool ToolSub::colorPanelPreferBelow() const
{
	// 颜色面板往父栏的外侧展开：父栏在上就继续上弹，在下就下弹
	if (colorParentOverride_ && nestedPanel) return !nestedPanel->tipDown();
	return !tipDown();
}

void ToolSub::toggleColorPanel(bool stroke)
{
	if (!colorPanel) return;
	closeNestedPanel();
	if (colorPanel->isOpen() && colorPanelForStroke_ == stroke) {
		closeColorPanel();
		return;
	}
	// 切换目标色块：先清掉旧高亮，再以新目标重建色板
	colorPanelForStroke_ = stroke;
	colorPanel->closePanel();
	if (colorTriggerRing) colorTriggerRing->setBorder(0.f, 0);
	colorPanel->open(workAreaRect());
	if (!stroke && colorTriggerRing)
		colorTriggerRing->setBorder(1.f, Icon::ColorActive);
}

void ToolSub::closeColorPanel()
{
	if (colorPanel) colorPanel->closePanel();
	if (colorTriggerRing) {
		colorTriggerRing->setBorder(0.f, 0);
	}
	colorPanelForStroke_ = false;
	colorAnchorCX_ = -1.f;
	colorAnchorBottom_ = -1.f;
	colorParentOverride_ = false;
	if (nestedPanel && nestedPanel->kind() == ToolNestedPanel::Kind::TextStroke)
		nestedPanel->refreshTextStrokeSwatch();
}

void ToolSub::closeColorPopup()
{
	closeColorPanel();
}

void ToolSub::closeNestedPopup()
{
	closeNestedPanel();
}

void ToolSub::updateTextStrokeControls()
{
	if (curToolId != L"text" || !hasTools) return;
	if (strokeBtn) applyToggleStyle(strokeBtn, isTextStroke);
	// 关闭描边时同步收起二级属性栏与描边颜色面板
	if (!isTextStroke) {
		if (nestedPanel && nestedPanel->kind() == ToolNestedPanel::Kind::TextStroke)
			closeNestedPanel();
		if (colorPanelForStroke_) closeColorPanel();
	}
}

void ToolSub::closeNestedPanel()
{
	if (nestedPanel) nestedPanel->closePanel();
	refreshNestedTrigger();
}

void ToolSub::notifyStyleChanged()
{
	win->onToolStyleChanged();
}

void ToolSub::resetStyleToDefaults()
{
	// 关掉工具再打开 = 属性栏回到「初始属性」，不沿用上一次的选择；
	// 开启「记忆工具样式」时，形态仍取上次用过的（数值由 rememberedToolValue 负责）
	const int rf = rememberInt(ToolKey::Rect, DesignKey::Form, 0);
	isEllipse = (rf == 1);
	rectKind = (rf == 2) ? PolygonShape : (rf == 3 ? StarShape : RectShape);
	isRectFill = false;
	isRectDash = false;
	cornerRadius = 0.f;
	lastCornerRadius = 0.f;
	rectOpacity = 100;
	isArrowDash = false;
	isArrowRound = false;
	arrowHead = rememberInt(ToolKey::Arrow, DesignKey::Head, ArrowDefault);
	isLine = false;
	lineKind = rememberInt(ToolKey::Line, DesignKey::Form, LineDimension);
	// 画笔形态与形状/箭头同一套：记忆开启时取上次用过的形态，关闭时回初始属性
	const int pf = rememberInt(ToolKey::Pen, DesignKey::Form, 0);
	isPenMarker = (pf == 3);
	isPenSoft = (pf == 1);
	isPenDash = (pf == 2);
	// 荧光笔透明度也要回到「初始属性」，否则关闭工具再打开会沿用上一次的临时值
	{
		const int markerOp = designInt(ToolKey::Marker, DesignKey::Opacity, -1);
		penMarkerOpacity = markerOp >= 0 ? std::clamp(markerOp, 10, 100) : 30;
	}
	const int tf = designInt(ToolKey::Text, DesignKey::Form, 0);
	isTextBold = (tf & 1) != 0;
	isTextItalic = (tf & 2) != 0;
	isTextStroke = false;
	textStrokeWidth = 2.f;
	strokeColorIndex = 5;
	isHighlightBorder = designInt(ToolKey::Highlight, DesignKey::Border, 0) != 0;
	isHighlightEllipse = rememberInt(ToolKey::Highlight, DesignKey::Form,
		designInt(ToolKey::Highlight, DesignKey::Form, 0)) == 1;
	isMosaicBlur = designInt(ToolKey::Mosaic, DesignKey::Form, 0) == 1;
	numberStyle = rememberInt(ToolKey::Number, DesignKey::Form, NumberDigit);
	isNumberNoTail = false;
	// 关掉「记忆工具样式」才会话记忆也清掉；开启时颜色/粗细/透明度/圆角要在
	// 本次截图里跨工具沿用（新一次截图 ToolSub 重建，自然回到初始属性）。
	if (!rememberToolStyle()) {
		selectColorIndex = 0;
		sliderMem.clear();
		colorIndexMem.clear();
		opacityMem_.clear();
		cornerMem_.clear();
	}
	updateDashAvailability();
}

void ToolSub::capturePreviewSnapshot(StylePreviewSnapshot& s) const
{
	s.isEllipse = isEllipse; s.isRectFill = isRectFill; s.isRectDash = isRectDash;
	s.isNumberNoTail = isNumberNoTail;
	s.isArrowDash = isArrowDash; s.isArrowRound = isArrowRound; s.isLine = isLine;
	s.isPenDash = isPenDash; s.isPenSoft = isPenSoft; s.isPenMarker = isPenMarker;
	s.isTextBold = isTextBold; s.isTextItalic = isTextItalic; s.isTextStroke = isTextStroke;
	s.textStrokeWidth = textStrokeWidth; s.strokeColorIndex = strokeColorIndex;
	s.isHighlightBorder = isHighlightBorder; s.isHighlightEllipse = isHighlightEllipse;
	s.isMosaicBlur = isMosaicBlur;
	s.rectKind = rectKind; s.polygonSides = polygonSides; s.starPoints = starPoints;
	s.arrowHead = arrowHead; s.lineKind = lineKind; s.numberStyle = numberStyle;
	s.rectOpacity = rectOpacity; s.penMarkerOpacity = penMarkerOpacity;
	s.cornerRadius = cornerRadius; s.lastCornerRadius = lastCornerRadius;
	s.sliderVal = sliderVal; s.sliderMin = sliderMin; s.sliderMax = sliderMax;
	s.curSliderKey = curSliderKey;
	s.selectColorIndex = selectColorIndex;
	s.sessionCustomColor = sessionCustomColor;
	s.customColor = colors[customColorIndex];
	s.sliderMem = sliderMem;
	s.colorIndexMem = colorIndexMem;
}

void ToolSub::beginShapeStylePreview()
{
	if (stylePreviewActive_) return;
	capturePreviewSnapshot(stylePreview_);
	shapeSyncedValid_ = false;
	stylePreviewActive_ = true;
}

void ToolSub::markShapeStyleSynced()
{
	// 选中标注后 syncToolFromShape() 会把它的样式载入工具：此刻的值就是「没改过」的基准。
	if (!stylePreviewActive_) return;
	capturePreviewSnapshot(shapeSynced_);
	shapeSyncedValid_ = true;
}

void ToolSub::restorePreviewSnapshot()
{
	auto& s = stylePreview_;
	isEllipse = s.isEllipse; isRectFill = s.isRectFill; isRectDash = s.isRectDash;
	isNumberNoTail = s.isNumberNoTail;
	isArrowDash = s.isArrowDash; isArrowRound = s.isArrowRound; isLine = s.isLine;
	isPenDash = s.isPenDash; isPenSoft = s.isPenSoft; isPenMarker = s.isPenMarker;
	isTextBold = s.isTextBold; isTextItalic = s.isTextItalic; isTextStroke = s.isTextStroke;
	textStrokeWidth = s.textStrokeWidth; strokeColorIndex = s.strokeColorIndex;
	isHighlightBorder = s.isHighlightBorder; isHighlightEllipse = s.isHighlightEllipse;
	isMosaicBlur = s.isMosaicBlur;
	rectKind = s.rectKind; polygonSides = s.polygonSides; starPoints = s.starPoints;
	arrowHead = s.arrowHead; lineKind = s.lineKind; numberStyle = s.numberStyle;
	rectOpacity = s.rectOpacity; penMarkerOpacity = s.penMarkerOpacity;
	cornerRadius = s.cornerRadius; lastCornerRadius = s.lastCornerRadius;
	sliderVal = s.sliderVal; sliderMin = s.sliderMin; sliderMax = s.sliderMax;
	curSliderKey = s.curSliderKey;
	selectColorIndex = s.selectColorIndex;
	sessionCustomColor = s.sessionCustomColor;
	colors[customColorIndex] = s.customColor;
	sliderMem = s.sliderMem;
	colorIndexMem = s.colorIndexMem;
}

// 「记忆工具样式」打开时：收栏/取消选中不整体还原，而是逐项比较
//「载入选中标注时的值」和「现在的值」—— 用户改过的项留着，没动过的还回工具原来的默认。
// 这样改完颜色/粗细/边数/透明度，下一条新标注直接用新值，但随手点一下旧标注不会
// 把它的整套样式沾到后面的新标注上。
void ToolSub::mergePreviewSnapshot()
{
	if (!shapeSyncedValid_) { restorePreviewSnapshot(); return; }
	auto& b = stylePreview_;
	const auto& s = shapeSynced_;
	auto pickB = [](bool cur, bool syn, bool base) { return cur != syn ? cur : base; };
	auto pickI = [](int cur, int syn, int base) { return cur != syn ? cur : base; };
	auto pickF = [](float cur, float syn, float base) {
		return std::fabs(cur - syn) > 0.01f ? cur : base;
	};
	auto pickU = [](UINT cur, UINT syn, UINT base) { return cur != syn ? cur : base; };
	isEllipse = pickB(isEllipse, s.isEllipse, b.isEllipse);
	isRectFill = pickB(isRectFill, s.isRectFill, b.isRectFill);
	isRectDash = pickB(isRectDash, s.isRectDash, b.isRectDash);
	isNumberNoTail = pickB(isNumberNoTail, s.isNumberNoTail, b.isNumberNoTail);
	isArrowDash = pickB(isArrowDash, s.isArrowDash, b.isArrowDash);
	isArrowRound = pickB(isArrowRound, s.isArrowRound, b.isArrowRound);
	isLine = pickB(isLine, s.isLine, b.isLine);
	isPenDash = pickB(isPenDash, s.isPenDash, b.isPenDash);
	isPenSoft = pickB(isPenSoft, s.isPenSoft, b.isPenSoft);
	isPenMarker = pickB(isPenMarker, s.isPenMarker, b.isPenMarker);
	isTextBold = pickB(isTextBold, s.isTextBold, b.isTextBold);
	isTextItalic = pickB(isTextItalic, s.isTextItalic, b.isTextItalic);
	isTextStroke = pickB(isTextStroke, s.isTextStroke, b.isTextStroke);
	isHighlightBorder = pickB(isHighlightBorder, s.isHighlightBorder, b.isHighlightBorder);
	isHighlightEllipse = pickB(isHighlightEllipse, s.isHighlightEllipse, b.isHighlightEllipse);
	isMosaicBlur = pickB(isMosaicBlur, s.isMosaicBlur, b.isMosaicBlur);
	rectKind = pickI(rectKind, s.rectKind, b.rectKind);
	polygonSides = pickI(polygonSides, s.polygonSides, b.polygonSides);
	starPoints = pickI(starPoints, s.starPoints, b.starPoints);
	arrowHead = pickI(arrowHead, s.arrowHead, b.arrowHead);
	lineKind = pickI(lineKind, s.lineKind, b.lineKind);
	numberStyle = pickI(numberStyle, s.numberStyle, b.numberStyle);
	rectOpacity = pickI(rectOpacity, s.rectOpacity, b.rectOpacity);
	penMarkerOpacity = pickI(penMarkerOpacity, s.penMarkerOpacity, b.penMarkerOpacity);
	cornerRadius = pickF(cornerRadius, s.cornerRadius, b.cornerRadius);
	lastCornerRadius = pickF(lastCornerRadius, s.lastCornerRadius, b.lastCornerRadius);
	sliderVal = pickF(sliderVal, s.sliderVal, b.sliderVal);
	sliderMin = b.sliderMin; sliderMax = b.sliderMax; curSliderKey = b.curSliderKey;
	textStrokeWidth = pickF(textStrokeWidth, s.textStrokeWidth, b.textStrokeWidth);
	strokeColorIndex = pickU(strokeColorIndex, s.strokeColorIndex, b.strokeColorIndex);
	selectColorIndex = pickU(selectColorIndex, s.selectColorIndex, b.selectColorIndex);
	if (sessionCustomColor == s.sessionCustomColor) sessionCustomColor = b.sessionCustomColor;
	colors[customColorIndex] = sessionCustomColor;
	// 颜色/粗细的会话记忆本身就是“用户改了什么记什么”，不还原
}

void ToolSub::endShapeStylePreview()
{
	if (!stylePreviewActive_) return;
	stylePreviewActive_ = false;
	// 记忆工具样式：只保留用户改过的项；否则整体还原成选中前的工具默认值。
	const bool keepChanges = rememberToolStyle() && shapeSyncedValid_;
	shapeSyncedValid_ = false;
	endMultiStyle();
	if (keepChanges) mergePreviewSnapshot();
	else restorePreviewSnapshot();
	refreshStyleToggles();
	updateSliderValueLabel();
	if (slider) {
		suppressSliderStyleNotify = true;
		slider->setValue(sliderVal);
		suppressSliderStyleNotify = false;
	}
	updateColorTriggerSwatch();
	updateTextStrokeControls();
	refreshNestedTrigger();
	if (curToolId == L"number") syncNumberInput();
}

void ToolSub::commitShapeStylePreview()
{
	if (!stylePreviewActive_) return;
	stylePreviewActive_ = false;
	shapeSyncedValid_ = false;
}

ToolSub::StyleState ToolSub::captureStyleState() const
{
	StyleState s;
	s.isEllipse = isEllipse;
	s.isRectFill = isRectFill;
	s.isRectDash = isRectDash;
	s.isArrowDash = isArrowDash;
	s.isArrowRound = isArrowRound;
	s.isLine = isLine;
	s.isPenDash = isPenDash;
	s.isPenSoft = isPenSoft;
	s.isPenMarker = isPenMarker;
	s.isPenFade = isPenFade;
	s.isTextBold = isTextBold;
	s.isTextItalic = isTextItalic;
	s.isTextStroke = isTextStroke;
	s.isHighlightBorder = isHighlightBorder;
	s.isHighlightEllipse = isHighlightEllipse;
	s.isMosaicBlur = isMosaicBlur;
	s.isArrowFill = isArrowFill;
	s.isNumberFill = isNumberFill;
	s.isNumberNoTail = isNumberNoTail;
	s.rectKind = rectKind;
	s.polygonSides = polygonSides;
	s.starPoints = starPoints;
	s.arrowHead = arrowHead;
	s.lineKind = lineKind;
	s.numberStyle = numberStyle;
	s.cornerRadius = cornerRadius;
	s.lastCornerRadius = lastCornerRadius;
	s.rectOpacity = rectOpacity;
	s.penMarkerOpacity = penMarkerOpacity;
	s.sliderVal = sliderVal;
	s.sliderMin = sliderMin;
	s.sliderMax = sliderMax;
	s.curSliderKey = curSliderKey;
	s.selectColorIndex = selectColorIndex;
	s.sessionCustomColor = sessionCustomColor;
	s.customColor = colors[customColorIndex];
	s.textStrokeWidth = textStrokeWidth;
	s.strokeColorIndex = strokeColorIndex;
	s.sliderMem = sliderMem;
	s.colorIndexMem = colorIndexMem;
	return s;
}

void ToolSub::restoreStyleState(const StyleState& s)
{
	isEllipse = s.isEllipse;
	isRectFill = s.isRectFill;
	isRectDash = s.isRectDash;
	isArrowDash = s.isArrowDash;
	isArrowRound = s.isArrowRound;
	isLine = s.isLine;
	isPenDash = s.isPenDash;
	isPenSoft = s.isPenSoft;
	isPenMarker = s.isPenMarker;
	isPenFade = s.isPenFade;
	isTextBold = s.isTextBold;
	isTextItalic = s.isTextItalic;
	isTextStroke = s.isTextStroke;
	isHighlightBorder = s.isHighlightBorder;
	isHighlightEllipse = s.isHighlightEllipse;
	isMosaicBlur = s.isMosaicBlur;
	isArrowFill = s.isArrowFill;
	isNumberFill = s.isNumberFill;
	isNumberNoTail = s.isNumberNoTail;
	rectKind = s.rectKind;
	polygonSides = s.polygonSides;
	starPoints = s.starPoints;
	arrowHead = s.arrowHead;
	lineKind = s.lineKind;
	numberStyle = s.numberStyle;
	cornerRadius = s.cornerRadius;
	lastCornerRadius = s.lastCornerRadius;
	rectOpacity = s.rectOpacity;
	penMarkerOpacity = s.penMarkerOpacity;
	sliderVal = s.sliderVal;
	sliderMin = s.sliderMin;
	sliderMax = s.sliderMax;
	curSliderKey = s.curSliderKey;
	selectColorIndex = s.selectColorIndex;
	sessionCustomColor = s.sessionCustomColor;
	colors[customColorIndex] = s.customColor;
	textStrokeWidth = s.textStrokeWidth;
	strokeColorIndex = s.strokeColorIndex;
	sliderMem = s.sliderMem;
	colorIndexMem = s.colorIndexMem;
}

int ToolSub::multiFormKey() const
{
	if (curToolId == L"arrow") {
		if (isLine) return 1000 + lineKind;
		return 2000 + arrowHead;
	}
	if (curToolId == L"rect") {
		if (isEllipse) return 3000;
		return 4000 + rectKind;
	}
	if (curToolId == L"pen") {
		return 5000 + (isPenMarker ? 1 : 0) + (isPenSoft ? 2 : 0) + (isPenFade ? 4 : 0);
	}
	if (curToolId == L"number") return 6000 + numberStyle;
	return 0;
}

bool ToolSub::styleToggleMixed(const std::wstring& key) const
{
	if (!multiStyleActive_) return false;
	if (key == L"dash") return multiMixed_.dash;
	if (key == L"round") return multiMixed_.round;
	if (key == L"fill") return multiMixed_.fill;
	if (key == L"bold") return multiMixed_.bold;
	if (key == L"italic") return multiMixed_.italic;
	if (key == L"stroke") return multiMixed_.textStroke;
	if (key == L"corner") return multiMixed_.corner;
	if (key == L"sides") return multiMixed_.sides;
	if (key == L"blur") return multiMixed_.blur;
	if (key == L"border") return multiMixed_.border;
	if (key == L"ellipse") return multiMixed_.ellipse;
	return false;
}

void ToolSub::beginMultiStyle(const std::vector<ShapeBase*>& targets)
{
	const auto saved = captureStyleState();
	std::vector<StyleState> states;
	std::vector<UINT32> cols;
	states.reserve(targets.size());
	cols.reserve(targets.size());
	for (auto* t : targets) {
		if (!t) continue;
		t->syncToolFromShape();
		states.push_back(captureStyleState());
		cols.push_back(t->styleColorValue());
	}
	restoreStyleState(saved);
	multiMixed_ = {};
	if (states.empty()) {
		multiStyleActive_ = false;
		multiMixed_ = {};
		refreshStyleToggles();
		applyMultiStyleUi();
		return;
	}
	multiStyleActive_ = true;
	multiFormKey_ = multiFormKey();
	const auto& c = states[0];
	auto fdiff = [](float a, float b) { return std::fabs(a - b) > 0.01f; };
	for (size_t i = 1; i < states.size(); ++i) {
		const auto& s = states[i];
		if (fdiff(s.sliderVal, c.sliderVal) || s.curSliderKey != c.curSliderKey) multiMixed_.size = true;
		if (cols[i] != cols[0]) multiMixed_.color = true;
		if (curToolId == L"arrow") {
			if (s.isArrowDash != c.isArrowDash) multiMixed_.dash = true;
			if (s.isArrowRound != c.isArrowRound) multiMixed_.round = true;
			if (isLine) {
				if (s.lineKind != c.lineKind) multiMixed_.form = true;
			}
			else if (s.arrowHead != c.arrowHead) {
				multiMixed_.form = true;
			}
		}
		else if (curToolId == L"rect") {
			if (s.isRectFill != c.isRectFill) multiMixed_.fill = true;
			if (s.isRectDash != c.isRectDash) multiMixed_.dash = true;
			if (s.isEllipse != c.isEllipse || s.rectKind != c.rectKind) multiMixed_.form = true;
			if (s.polygonSides != c.polygonSides || s.starPoints != c.starPoints) multiMixed_.sides = true;
			if (fdiff(s.cornerRadius, c.cornerRadius)) multiMixed_.corner = true;
		}
		else if (curToolId == L"text") {
			if (s.isTextBold != c.isTextBold) multiMixed_.bold = true;
			if (s.isTextItalic != c.isTextItalic) multiMixed_.italic = true;
			if (s.isTextStroke != c.isTextStroke || fdiff(s.textStrokeWidth, c.textStrokeWidth))
				multiMixed_.textStroke = true;
		}
		else if (curToolId == L"pen") {
			if (s.isPenDash != c.isPenDash) multiMixed_.dash = true;
			if (s.isPenMarker != c.isPenMarker || s.isPenSoft != c.isPenSoft || s.isPenFade != c.isPenFade)
				multiMixed_.form = true;
		}
		else if (curToolId == L"number") {
			if (s.isNumberFill != c.isNumberFill) multiMixed_.fill = true;
			if (s.numberStyle != c.numberStyle) multiMixed_.numberStyle = true;
			if (s.isNumberNoTail != c.isNumberNoTail) multiMixed_.numberNoTail = true;
		}
		else if (curToolId == L"mosaic") {
			if (s.isMosaicBlur != c.isMosaicBlur) multiMixed_.blur = true;
		}
		else if (curToolId == L"highlight") {
			if (s.isHighlightEllipse != c.isHighlightEllipse) multiMixed_.ellipse = true;
			if (s.isHighlightBorder != c.isHighlightBorder) multiMixed_.border = true;
		}
	}
	restoreStyleState(c);
	if (slider) {
		suppressSliderStyleNotify = true;
		slider->setValue(sliderVal);
		suppressSliderStyleNotify = false;
	}
	refreshStyleToggles();
	updateSliderValueLabel();
	updateColorTriggerSwatch();
	updateTextStrokeControls();
	refreshNestedTrigger();
	applyMultiStyleUi();
	win->refresh();
}

void ToolSub::endMultiStyle()
{
	if (!multiStyleActive_) return;
	multiStyleActive_ = false;
	multiMixed_ = {};
	refreshStyleToggles();
	applyMultiStyleUi();
	updateSliderValueLabel();
	updateColorTriggerSwatch();
}

void ToolSub::applyUniformStyle(const StyleState& d)
{
	if (!multiMixed_.size) {
		sliderVal = d.sliderVal;
		sliderMin = d.sliderMin;
		sliderMax = d.sliderMax;
		curSliderKey = d.curSliderKey;
	}
	if (!multiMixed_.dash) {
		isArrowDash = d.isArrowDash;
		isRectDash = d.isRectDash;
		isPenDash = d.isPenDash;
	}
	if (!multiMixed_.round) isArrowRound = d.isArrowRound;
	if (!multiMixed_.fill) {
		isRectFill = d.isRectFill;
		isArrowFill = d.isArrowFill;
		isNumberFill = d.isNumberFill;
	}
	if (!multiMixed_.bold) isTextBold = d.isTextBold;
	if (!multiMixed_.italic) isTextItalic = d.isTextItalic;
	if (!multiMixed_.textStroke) {
		isTextStroke = d.isTextStroke;
		textStrokeWidth = d.textStrokeWidth;
		strokeColorIndex = d.strokeColorIndex;
	}
	if (!multiMixed_.blur) isMosaicBlur = d.isMosaicBlur;
	if (!multiMixed_.border) isHighlightBorder = d.isHighlightBorder;
	if (!multiMixed_.ellipse) isHighlightEllipse = d.isHighlightEllipse;
	if (!multiMixed_.form) {
		arrowHead = d.arrowHead;
		lineKind = d.lineKind;
		isLine = d.isLine;
		isPenMarker = d.isPenMarker;
		isPenSoft = d.isPenSoft;
		isPenFade = d.isPenFade;
	}
	if (!multiMixed_.numberStyle) numberStyle = d.numberStyle;
	if (!multiMixed_.numberNoTail) isNumberNoTail = d.isNumberNoTail;
	if (!multiMixed_.corner) cornerRadius = d.cornerRadius;
	rectOpacity = d.rectOpacity;
	penMarkerOpacity = d.penMarkerOpacity;
	if (!multiMixed_.sides) {
		polygonSides = d.polygonSides;
		starPoints = d.starPoints;
	}
}

void ToolSub::applyMultiStyle()
{
	if (!multiStyleActive_ || !win) return;
	const auto targets = win->selectedShapesForTool(curToolId);
	if (targets.empty()) {
		// 形态切到"当前选择里没有的类"：重算成空目标，属性栏回默认但不再套旧值
		beginMultiStyle(targets);
		return;
	}
	// 形态按钮切换了目标集合：重新比较/展示，不要把上一个形态的值套到新形态上
	if (multiFormKey() != multiFormKey_) {
		beginMultiStyle(targets);
		return;
	}
	const auto desired = captureStyleState();
	const UINT32 desiredColor = getSelectedColorValue();
	for (auto* t : targets) {
		if (!t) continue;
		t->syncToolFromShape();
		applyUniformStyle(desired);
		selectColorByValue(multiMixed_.color ? t->styleColorValue() : desiredColor);
		t->applyStyle();
	}
	restoreStyleState(desired);
	refreshStyleToggles();
	updateSliderValueLabel();
	updateColorTriggerSwatch();
	updateTextStrokeControls();
	refreshNestedTrigger();
	applyMultiStyleUi();
	win->refresh();
}

void ToolSub::applyMultiStyleUi()
{
	auto gray = [](Ling::Button* b) {
		if (!b) return;
		b->setBg(0);
		b->setHoverBg(0);
		b->setColor(Icon::ColorDisabled);
		b->setHoverColor(Icon::ColorDisabled);
	};
	const bool mixedSize = multiStyleActive_ && multiMixed_.size;
	if (slider) {
		slider->setTrackColor(mixedSize ? 0xE5E5E5FFu : ToolbarTheme::sliderTrack);
		slider->setFillColor(mixedSize ? 0xE5E5E5FFu : ToolbarTheme::sliderFill);
		slider->setThumbColor(mixedSize ? 0xBDBDBDFFu : ToolbarTheme::sliderThumb);
		slider->setHoverThumbColor(mixedSize ? 0xBDBDBDFFu : ToolbarTheme::sliderThumb);
	}
	if (sliderValue) {
		sliderValue->setColor(mixedSize ? Icon::ColorDisabled : Icon::ColorNormal);
		if (mixedSize) sliderValue->setText(L"\u2014");
	}
	if (!multiStyleActive_) return;
	if (multiMixed_.dash) { gray(arrowDashBtn); gray(dashBtn); }
	if (multiMixed_.round) gray(arrowRoundBtn);
	if (multiMixed_.fill) gray(fillBtn);
	if (multiMixed_.bold) gray(boldBtn);
	if (multiMixed_.italic) gray(italicBtn);
	if (multiMixed_.textStroke) gray(strokeBtn);
	if (multiMixed_.corner) gray(roundBtn);
	if (multiMixed_.sides) { gray(polyBtn); gray(starBtn); }
	if (multiMixed_.blur) gray(overlayBtn);
	if (multiMixed_.border) gray(hiBorderBtn);
	if (multiMixed_.ellipse) { gray(ellipseBtn); gray(hiEllipseBtn); }
	if (multiMixed_.numberStyle) {
		for (auto* b : numberStyleBtns) gray(b);
	}
	if (multiMixed_.numberNoTail) gray(noTailBtn);
	if (multiMixed_.color) {
		if (colorTriggerSwatch) {
			colorTriggerSwatch->setBg(0x9A9A9AFFu);
			colorTriggerSwatch->setBorder(1.f, 0xC0C0C0FFu);
		}
		if (colorTrigger) {
			colorTrigger->setColor(Icon::ColorDisabled);
			colorTrigger->setHoverColor(Icon::ColorDisabled);
		}
	}
	else if (multiStyleActive_) {
		updateColorTriggerSwatch();
	}
}

void ToolSub::registerStyleToggle(std::function<bool()> active, std::function<void()> reset)
{
	styleToggles.push_back({ std::move(active), std::move(reset) });
}

// 属性栏里是否有开着的选项：右键分层回退时先清这些，再退工具
bool ToolSub::hasActiveStyleOption() const
{
	for (const auto& t : styleToggles) {
		if (t.active && t.active()) return true;
	}
	return false;
}

// 从右到左关闭一个：按登记顺序（即属性栏按钮创建顺序，左到右）倒序查找第一个仍开启的选项。
// 不按工具硬编码顺序；属性栏调整顺序或去掉某个按钮时，此处行为自动一致。
bool ToolSub::resetStyleOptions()
{
	for (auto it = styleToggles.rbegin(); it != styleToggles.rend(); ++it) {
		if (!it->active || !it->active()) continue;
		if (it->reset) it->reset();
		refreshStyleToggles();
		if (curToolId == L"number") syncNumberInput();
		win->onToolStyleChanged();
		return true;
	}
	return false;
}

// 二次选中并把标注属性写回工具状态后，刷新区间里所有开关按钮的选中态
void ToolSub::refreshStyleToggles()
{
	if (!hasTools) return;
	if (fillBtn) applyToggleStyle(fillBtn, isRectFill);
	if (dashBtn) {
		bool on = isArrowDash;
		if (curToolId == L"rect") on = isRectDash;
		else if (curToolId == L"pen") on = isPenDash;
		applyToggleStyle(dashBtn, on);
	}
	if (roundBtn) applyToggleStyle(roundBtn, cornerRadius > 0.f);
	if (ellipseBtn) applyToggleStyle(ellipseBtn, isEllipse);
	if (lineBtn) applyToggleStyle(lineBtn, isLine);
	if (softBtn) applyToggleStyle(softBtn, isPenSoft);
	if (markerBtn) applyToggleStyle(markerBtn, isPenMarker);
	if (penBaseBtn) applyToggleStyle(penBaseBtn, !isPenMarker && !isPenSoft);
	if (boldBtn) applyToggleStyle(boldBtn, isTextBold);
	if (italicBtn) applyToggleStyle(italicBtn, isTextItalic);
	if (strokeBtn) applyToggleStyle(strokeBtn, isTextStroke);
	if (hiEllipseBtn) applyToggleStyle(hiEllipseBtn, isHighlightEllipse);
	if (hiRectBtn) applyToggleStyle(hiRectBtn, !isHighlightEllipse);
	if (hiBorderBtn) applyToggleStyle(hiBorderBtn, isHighlightBorder);
	if (arrowDashBtn) applyToggleStyle(arrowDashBtn, isArrowDash);
	if (arrowRoundBtn) applyToggleStyle(arrowRoundBtn, isArrowRound);
	if (overlayBtn) {
		if (overlayFlag) applyOverlayToggleStyle(*overlayFlag);
		else applyToggleStyle(overlayBtn, !isMosaicBlur);
	}
	refreshRectKindBtns();
	refreshLineKindBtns();
	refreshArrowHeadBtns();
	refreshNumberStyleBtns();
	refreshNestedTrigger();
	syncSidesSlider();   // 二次选中标注 / 样式回退后，边数/角数滑条跟着当前状态
	refreshMarkerOpacityStyle();
	syncMarkerOpacitySlider();   // 荧光笔透明度滑条跟着当前状态
	updateDashAvailability();
}

void ToolSub::refreshNestedTrigger()
{
	refreshRoundBtnStyle();
	if (angleBtn) {
		const bool on = nestedPanel && nestedPanel->isOpen()
			&& nestedPanel->kind() == ToolNestedPanel::Kind::WmAngle;
		applyToggleStyle(angleBtn, on);
	}
	if (wmOpacityBtn) {
		const bool on = nestedPanel && nestedPanel->isOpen()
			&& nestedPanel->kind() == ToolNestedPanel::Kind::WmOpacity;
		applyToggleStyle(wmOpacityBtn, on);
	}
	if (rectOpacityBtn) {
		const bool on = nestedPanel && nestedPanel->isOpen()
			&& nestedPanel->kind() == ToolNestedPanel::Kind::RectOpacity;
		applyToggleStyle(rectOpacityBtn, on);
	}
	if (patinaWmBtn) applyToggleStyle(patinaWmBtn, isPatinaWatermark);
	if (markerBtn) applyToggleStyle(markerBtn, isPenMarker);
	refreshNumberStyleBtns();
}

RECT ToolSub::workAreaRect() const
{
	RECT winRect{ x, y, x + static_cast<int>(w), y + static_cast<int>(h) };
	return ToolbarChrome::workAreaNear(winRect);
}

// 将色板指向指定颜色（0xRRGGBBAA）：二次选中标注时展示其自身颜色。
void ToolSub::selectColorByValue(UINT32 rgba)
{
	if (rgba == 0) return;
	UINT idx = static_cast<UINT>(customColorIndex);
	bool found = false;
	for (size_t i = 0; i < colors.size(); ++i) {
		if (colors[i] == rgba) { idx = static_cast<UINT>(i); found = true; break; }
	}
	if (!found) {
		sessionCustomColor = rgba;
		colors[customColorIndex] = rgba;
	}
	if (!curToolId.empty()) colorIndexMem[curToolId] = idx;
	if (selectColorIndex != idx) {
		selectColorIndex = idx;
		if (colorPanel && colorPanel->isOpen()) colorPanel->refreshSelection();
	}
	updateColorTriggerSwatch();
}

void ToolSub::setStrokeColorIndex(size_t index)
{
	if (index >= colors.size()) return;
	strokeColorIndex = static_cast<UINT>(index);
	if (nestedPanel && nestedPanel->kind() == ToolNestedPanel::Kind::TextStroke)
		nestedPanel->refreshTextStrokeSwatch();
	win->onToolStyleChanged();
}

void ToolSub::selectStrokeColorByValue(UINT32 rgba)
{
	if (rgba == 0) return;
	UINT idx = static_cast<UINT>(customColorIndex);
	bool found = false;
	for (size_t i = 0; i < colors.size(); ++i) {
		if (colors[i] == rgba) { idx = static_cast<UINT>(i); found = true; break; }
	}
	if (!found) {
		sessionCustomColor = rgba;
		colors[customColorIndex] = rgba;
	}
	if (strokeColorIndex != idx) {
		strokeColorIndex = idx;
		if (colorPanel && colorPanel->isOpen() && colorPanelForStroke_)
			colorPanel->refreshSelection();
	}
	if (nestedPanel && nestedPanel->kind() == ToolNestedPanel::Kind::TextStroke)
		nestedPanel->refreshTextStrokeSwatch();
}

void ToolSub::onColorPicked(size_t index)
{
	if (index >= colors.size()) return;
	const bool forStroke = colorPanelForStroke_;
	if (index == customColorIndex) {
		if (!pickCustomColor()) return;
	}
	else if (index == (forStroke ? strokeColorIndex : selectColorIndex)) {
		closeColorPanel();
		return;
	}
	if (forStroke) {
		strokeColorIndex = static_cast<UINT>(index);
		if (nestedPanel && nestedPanel->kind() == ToolNestedPanel::Kind::TextStroke)
			nestedPanel->refreshTextStrokeSwatch();
	}
	else {
		selectColorIndex = static_cast<UINT>(index);
		if (!curToolId.empty())
			colorIndexMem[curToolId] = selectColorIndex;
		updateColorTriggerSwatch();
	}
	if (index == customColorIndex) {
		if (colorPanel && colorPanel->isOpen())
			colorPanel->refreshSelection();
	}
	else {
		closeColorPanel();
	}
	win->onToolStyleChanged();
}

void ToolSub::getColorTriggerAnchor(float& screenCenterX, float& screenBottom) const
{
	if (colorPanelForStroke_ && colorAnchorCX_ >= 0.f) {
		screenCenterX = colorAnchorCX_;
		screenBottom = colorAnchorBottom_;
		return;
	}
	if (colorTrigger) {
		screenCenterX = static_cast<float>(x) + colorTrigger->x + colorTrigger->w * 0.5f;
		screenBottom = static_cast<float>(y) + colorTrigger->y + colorTrigger->h;
	}
	else {
		screenCenterX = static_cast<float>(x) + w * 0.5f;
		screenBottom = static_cast<float>(y) + h - ToolbarTheme::shadowPad * dpi;
	}
}

bool ToolSub::pickCustomColor()
{
	Ling::Color cur{ colors[customColorIndex] };
	COLORREF rgb = RGB(cur.r, cur.g, cur.b);
	static COLORREF custColors[16]{};
	CHOOSECOLOR cc{};
	cc.lStructSize = sizeof(cc);
	cc.hwndOwner = hwnd;
	cc.lpCustColors = custColors;
	cc.rgbResult = rgb;
	cc.Flags = CC_FULLOPEN | CC_RGBINIT;
	if (!ChooseColorW(&cc)) return false;
	auto r = GetRValue(cc.rgbResult);
	auto g = GetGValue(cc.rgbResult);
	auto b = GetBValue(cc.rgbResult);
	colors[customColorIndex] = (static_cast<UINT32>(r) << 24)
		| (static_cast<UINT32>(g) << 16)
		| (static_cast<UINT32>(b) << 8)
		| 0xFFu;
	sessionCustomColor = colors[customColorIndex];
	return true;
}

void ToolSub::styleToolbarBtn(Ling::Button* btn)
{
	// propGap=16：槽宽 = 字形 + 间距
	const float slot = ToolbarTheme::iconSize + ToolbarTheme::propGap;
	const float marginH{ (slot - iconInner) * 0.5f };
	const float marginV{ (btnSize - iconInner) * 0.5f };
	btn->setSize(iconInner, iconInner);
	btn->setMargin(marginH, marginV, marginH, marginV);
	btn->setFlexGrow(0.f);
	btn->setFlexShrink(0.f);
	btn->setBorderRadius(hoverRadius);
	btn->setHoverBg(ToolbarTheme::hoverBg);
	btn->setAlignItems(Ling::Align::Center);
	btn->setJustifyContent(Ling::Justify::Center);
}

void ToolSub::applyToggleStyle(Ling::Button* btn, bool selected)
{
	btn->setBg(0);
	btn->setHoverBg(ToolbarTheme::hoverBg);
	if (selected) {
		btn->setColor(Icon::ColorActive);
		btn->setHoverColor(Icon::ColorActive);
	}
	else {
		btn->setColor(Icon::ColorNormal);
		btn->setHoverColor(Icon::ColorNormal);
	}
}

Ling::Button* ToolSub::makeToggleBtn(const std::wstring& text, bool* flag, const std::wstring& tipKey, const std::wstring& cfgKey)
{
	(void)cfgKey;
	auto btn = contentNode->makeChild<Ling::Button>();
	btn->setText(text);
	styleToolbarBtn(btn);
	btn->setFontFamily(Icon::Family);
	btn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(btn, *flag);
	tip->bind(btn, Lang::get(tipKey));
	btn->onClick.add([this, flag](Ling::Button* b) {
		*flag = !*flag;
		applyToggleStyle(b, *flag);
		win->onToolStyleChanged();
	});
	return btn;
}

// 复合图标：一个 Node 里叠两个字形的 Label（双字形叠加）。
// 按钮自带的 Text 留空，命中/悬停仍走 Button 自身矩形。
Ling::Button* ToolSub::makeOverlayToggleBtn(const std::wstring& baseGlyph, const std::wstring& overlayGlyph,
	float alpha, bool* flag, const std::wstring& tipKey)
{
	auto btn = contentNode->makeChild<Ling::Button>();
	styleToolbarBtn(btn);

	auto stack = btn->makeChild<Ling::Node>();
	stack->setPositionType(Ling::Position::Absolute);
	stack->setPosition(Ling::Edge::Left, 0.f);
	stack->setPosition(Ling::Edge::Right, 0.f);
	stack->setPosition(Ling::Edge::Top, 0.f);
	stack->setPosition(Ling::Edge::Bottom, 0.f);

	auto addGlyph = [&](const std::wstring& code) {
		auto label = stack->makeChild<Ling::Label>();
		label->setText(code);
		label->setFontFamily(Icon::Family);
		label->setFontSize(ToolbarTheme::iconSize);
		// 铺满叠层 + 居中：两个字形的中心必然重合
		label->setPositionType(Ling::Position::Absolute);
		label->setPosition(Ling::Edge::Left, 0.f);
		label->setPosition(Ling::Edge::Right, 0.f);
		label->setPosition(Ling::Edge::Top, 0.f);
		label->setPosition(Ling::Edge::Bottom, 0.f);
		label->setJustifyContent(Ling::Justify::Center);
		label->setAlignItems(Ling::Align::Center);
		return label;
	};

	overlayBtn = btn;
	overlayBaseLabel = addGlyph(baseGlyph);
	overlayTopLabel = addGlyph(overlayGlyph);
	overlayAlpha = std::clamp(alpha, 0.f, 1.f);
	overlayFlag = flag;
	applyOverlayToggleStyle(*flag);
	tip->bind(btn, Lang::get(tipKey));
	btn->onClick.add([this](Ling::Button*) {
		if (!overlayFlag) return;
		*overlayFlag = !*overlayFlag;
		applyOverlayToggleStyle(*overlayFlag);
		win->onToolStyleChanged();
	});
	return btn;
}

void ToolSub::applyOverlayToggleStyle(bool selected)
{
	const UINT32 base = selected ? Icon::ColorActive : Icon::ColorNormal;
	if (overlayBaseLabel) overlayBaseLabel->setColor(base);
	if (overlayTopLabel) {
		// 颜色按 RRGGBBAA 打包：叠字形只改 alpha
		const UINT32 a = (UINT32)(overlayAlpha * 255.f + 0.5f);
		overlayTopLabel->setColor((base & 0xFFFFFF00u) | (a & 0xFFu));
	}
}

void ToolSub::makeNumberStyleBtns()
{
	numberStyleBtns.clear();
	numberStyleVals.clear();
	emojiTrigger = nullptr;
	numberInput = nullptr;
	int defaultNum = NumberDigit;
	{
		// 默认形态只认初始属性；记忆只决定当前选中（numberStyle 由 showNumberTools 载入）
		const int form = designInt(ToolKey::Number, DesignKey::Form, NumberDigit);
		if (form >= NumberDigit && form <= NumberEmoji) defaultNum = form;
	}
	// 再点同一项回到默认形态
	auto addStyleBtn = [this, defaultNum](const wchar_t* icon, int style, const wchar_t* tipKey) {
		auto btn = contentNode->makeChild<Ling::Button>();
		btn->setText(icon);
		styleToolbarBtn(btn);
		btn->setFontFamily(Icon::Family);
		btn->setFontSize(ToolbarTheme::iconSize);
		tip->bind(btn, Lang::get(tipKey));
		btn->onClick.add([this, style, defaultNum](Ling::Button*) {
			numberStyle = toggledForm(numberStyle, style, defaultNum);
			saveLastInt(ToolKey::Number, DesignKey::Form, numberStyle);   // 记忆工具样式：序号类型
			showNumberTools(); // 重建：Emoji 模式多出表情入口 / 滑条范围
			win->onToolStyleChanged();
		});
		numberStyleBtns.push_back(btn);
		numberStyleVals.push_back(style);
		registerStyleToggle([this, style] { return numberStyle == style; },
			[this, defaultNum] {
				numberStyle = defaultNum;
				saveLastInt(ToolKey::Number, DesignKey::Form, numberStyle);
			});
	};

	// 形态顺序跟随「初始属性」；默认形态已在工具栏，属性栏里不再重复
	for (const auto& c : orderedFormsFor(L"number", defaultNum)) {
		addStyleBtn(c.glyph ? c.glyph : Icon::Number, c.value,
			c.tipKey ? c.tipKey : L"tool.numberDefault");
	}
	if (numberStyle == NumberEmoji) {
		emojiTrigger = contentNode->makeChild<Ling::Button>();
		styleToolbarBtn(emojiTrigger);
		emojiTrigger->setFontFamily(L"Segoe UI Emoji");
		emojiTrigger->setFontSize(22.f);
		emojiTrigger->setColor(0x000000FFu);
		emojiTrigger->setHoverColor(0x000000FFu);
		updateEmojiTriggerGlyph();
		auto tipText = Lang::get(L"tool.numberEmojiPick");
		if (tipText.empty() || tipText == L"tool.numberEmojiPick") tipText = L"选择表情";
		tip->bind(emojiTrigger, tipText);
		emojiTrigger->onClick.add([this](Ling::Button*) {
			closeColorPanel();
			nestedPanel->openEmoji(workAreaRect(), emojiTrigger);
		});
		// 「停用尾巴」放在选择表情右边；Emoji 形态下置灰不可用
		makeNumberNoTailBtn();
	}
	else {
		buildNumberInput();
		makeNumberNoTailBtn();
	}
	refreshNumberStyleBtns();
}

void ToolSub::makeNumberNoTailBtn()
{
	noTailBtn = contentNode->makeChild<Ling::Button>();
	noTailBtn->setText(Icon::NoTail);
	styleToolbarBtn(noTailBtn);
	noTailBtn->setFontFamily(Icon::Family);
	noTailBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(noTailBtn, isNumberNoTail);
	tip->bind(noTailBtn, Lang::get(L"tool.numberNoTail"));
	noTailBtn->onClick.add([this](Ling::Button*) {
		// 尾巴是属性、表情是工具：Emoji 形态下尾巴属性不可用
		if (numberStyle == NumberEmoji) return;
		isNumberNoTail = !isNumberNoTail;
		applyToggleStyle(noTailBtn, isNumberNoTail);
		win->onToolStyleChanged();
	});
	registerStyleToggle([this] { return isNumberNoTail; },
		[this] { isNumberNoTail = false; });
}

// 序号文案：数字 → 1/2/3，字母 → A/B/…/Z/AA（与 ShapeNumber::formatLabel 一致）
std::wstring ToolSub::formatNumberLabel(int style, int val)
{
	if (style == NumberLetter) {
		std::wstring s;
		int n = val;
		while (n > 0) {
			n -= 1;
			s.insert(s.begin(), (wchar_t)(L'A' + (n % 26)));
			n /= 26;
		}
		return s.empty() ? L"A" : s;
	}
	return std::to_wstring(val);
}

// 按已有形状推算下一个序号（与 ShapeNumber::getNextVal 同一规则）
int ToolSub::autoNextNumber(int style) const
{
	int maxVal{ 0 };
	if (!win->history) return 1;
	for (auto& shape : win->history->shapes) {
		auto* number = castAs<ShapeNumber>(shape.get());
		if (number && !number->isUndo && number->style() == style && number->numberVal() > maxVal)
			maxVal = number->numberVal();
	}
	return maxVal + 1;
}

std::wstring ToolSub::numberInputDisplay() const
{
	if (numberShowsSelected_) return selectedNumberLabel_;
	// 手动输入的文字优先（中文等）；否则显示下一个自然序号
	if (!numberCustomLabel.empty()) return numberCustomLabel;
	const int val = numberStartVal > 0 ? numberStartVal : autoNextNumber(numberStyle);
	return formatNumberLabel(numberStyle, val);
}

void ToolSub::showSelectedNumberValue(const std::wstring& text)
{
	numberShowsSelected_ = true;
	selectedNumberLabel_ = text;
	if (!numberInput) return;
	numberInputSyncing = true;
	numberInput->setText(text);
	numberInputSyncing = false;
	numberInput->setWidth(measureNumberInputW(text));
	sizeExtraW = measureNumberInputW(text) + 8.f;
	refreshSize();
	win->layoutTools();
}

void ToolSub::clearSelectedNumberValue()
{
	if (!numberShowsSelected_) return;
	numberShowsSelected_ = false;
	selectedNumberLabel_.clear();
	syncNumberInput();
	refreshSize();
	win->layoutTools();
}

void ToolSub::blurInputs()
{
	// 序号输入框编辑中：整段跳过 —— 既不结束编辑，也不抢它正在用的鼠标捕获
	// （拖选数字时鼠标划出属性栏，ReleaseCapture 会把选区打断）
	if (numberInput && numberInput->isFocused()) return;
	if (wmTextBox && wmTextBox->isFocused()) wmTextBox->blur();
	// 输入框偶发残留鼠标捕获：鼠标已经回到画布，捕获还挂在属性栏上会导致画布点不动
	HWND cap = GetCapture();
	if (cap && hwnd && (cap == hwnd || IsChild(hwnd, cap))) ReleaseCapture();
}

bool ToolSub::numberEditActive() const
{
	return numberInput && numberInput->isFocused();
}

void ToolSub::endNumberEdit()
{
	if (!numberInput) return;
	if (numberInput->isFocused()) numberInput->blur();
	syncNumberInput();   // 空文本 / 非规范输入 → 回写成当前序号
}

bool ToolSub::wheelNumberAt(int dir)
{
	if (!numberInput || !hwnd || dir == 0) return false;
	if (numberInput->isFocused()) return false;   // 编辑中不抢滚轮
	if (!isVisible) return false;
	POINT p{};
	GetCursorPos(&p);
	ScreenToClient(hwnd, &p);
	if (!numberInput->isPosIn(p)) return false;
	stepNumber(dir);
	return true;
}

void ToolSub::stepNumber(int delta)
{
	if (!numberInput || delta == 0) return;
	const std::wstring text = numberInput->getText();
	// 只有内容是纯数字时才滚轮加减（字母 / Emoji / 自定义文字不动）
	if (text.empty() || text.find_first_not_of(L"0123456789") != std::wstring::npos) return;
	const int cur = _wtoi(text.c_str());
	const int next = std::clamp(cur + delta, 1, 9999);
	if (next == cur) return;
	// 走 TextBox 的 setText → onTextChanged → applyNumberInputEdited，
	// 与手动输入同一套规则（二次选中时改的是那个标注，否则改下一次落笔的序号）
	numberInput->setText(std::to_wstring(next));
}

float ToolSub::measureNumberInputW(const std::wstring& text) const
{
	const std::wstring sample = text.empty() ? L"1" : text;
	auto layout = Ling::D2D::get()->makeTextLayout(sample, 12.f * dpi);
	float tw = 0.f;
	if (layout) {
		DWRITE_TEXT_METRICS m{};
		layout->GetMetrics(&m);
		tw = m.widthIncludingTrailingWhitespace / dpi;
	}
	return std::clamp(tw + 16.f, 34.f, 160.f);
}

void ToolSub::stylePropInput(Ling::TextBox* box)
{
	if (!box) return;
	box->setBg(Ling::Color(ToolbarTheme::hoverBg));
	box->setBorder(0.f, 0);
	box->setBorderRadius(6.f);
	box->setPadding(6.f, 2.f, 6.f, 2.f);
	box->setFontSize(12.f);
	// 字色/光标色跟随工具栏主题（深色主题下用浅色，避免深底深字看不见）
	box->setColor(Ling::Color(ToolbarTheme::iconNormal));
	box->setCaretColor(Ling::Color(ToolbarTheme::iconNormal));
	box->setSelectionBgColor(Ling::Color(0x34C75966u));
	// 固定 24 高：宽度由调用方按内容 setWidth，文字在内容区上下居中
	box->setAutoSize(false);
	box->setHeight(24.f);
	box->setVerticalCenter(true);
}

void ToolSub::buildNumberInput()
{
	constexpr float marginH{ 4.f };
	numberInput = contentNode->makeChild<Ling::TextBox>();
	numberInput->setMargin(marginH, 0.f, marginH, 0.f);
	numberInput->setFlexGrow(0.f);
	numberInput->setFlexShrink(0.f);
	stylePropInput(numberInput);
	numberInput->setTextAlignCenter(true);   // 序号在输入框里居中
	// 常态编辑：属性栏是 NOACTIVATE 气泡，宿主窗口焦点变化不该结束这里的编辑
	numberInput->setKeepFocusOnWindowBlur(true);
	numberInputSyncing = true;
	numberInput->setText(numberInputDisplay());
	numberInputSyncing = false;
	numberInput->setWidth(measureNumberInputW(numberInputDisplay()));
	// 点进来就全选：直接输入新的数字或文字即可替换掉当前序号
	numberInput->onFocusChanged.add([this](Ling::TextBox*, bool focused) {
		if (!numberInput) return;
		if (focused) numberInput->selectAll();
		else syncNumberInput();   // 空文本 / 非规范输入 → 失焦时回写成当前序号
	});
	numberInput->onTextChanged.add([this](Ling::TextBox*, const std::wstring&) {
		applyNumberInputEdited();
	});
	// 回车结束编辑由 TextBox 自身处理（singleLine）；这里不要再挂 onEnter ——
	// 那是"鼠标进入控件"事件，会让鼠标一划进输入框就退出编辑。
}

void ToolSub::applyNumberInputEdited()
{
	if (numberInputSyncing || numberApplying_ || !numberInput) return;
	struct ApplyGuard {
		bool& applying;
		~ApplyGuard() { applying = false; }
	} guard{ numberApplying_ };
	numberApplying_ = true;
	std::wstring text = numberInput->getText();
	const auto isSpace = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; };
	while (!text.empty() && isSpace(text.front())) text.erase(text.begin());
	while (!text.empty() && isSpace(text.back())) text.pop_back();

	// 二次选中序号标注：输入框改的是这个标注本身，不改变"下一次落笔"的序号
	if (numberShowsSelected_) {
		if (auto* num = castAs<ShapeNumber>(win->shapeHover)) {
			num->setDisplayLabel(text);
			selectedNumberLabel_ = num->displayLabel();
			numberInput->setWidth(measureNumberInputW(selectedNumberLabel_));
			sizeExtraW = measureNumberInputW(selectedNumberLabel_) + 8.f;
			// 文本框正在派发 onTextChanged：把属性栏重排推迟到本次输入事件之后，
			// 避免在 TextBox 内部再次布局自身导致卡住。
			if (auto* app = Ling::App::get()) {
				auto* sub = this;
				auto* w = win;
				app->dq.TryEnqueue([sub, w]() {
					sub->refreshSize();
					w->layoutTools();
				});
			}
			return;
		}
		numberShowsSelected_ = false;
	}

	bool digits = !text.empty();
	for (auto c : text) if (c < L'0' || c > L'9') { digits = false; break; }

	if (text.empty()) {
		// 清空 = 回到自动序号（失焦时再把显示补回来，避免打字过程被顶掉）
		numberStartVal = 0;
		numberCustomLabel.clear();
	}
	else if (digits) {
		numberStartVal = std::clamp(_wtoi(text.c_str()), 1, 9999);
		numberCustomLabel.clear();
	}
	else if (numberStyle == NumberLetter && text.size() == 1
		&& ((text[0] >= L'A' && text[0] <= L'Z') || (text[0] >= L'a' && text[0] <= L'z'))) {
		numberStartVal = towupper(text[0]) - L'A' + 1;
		numberCustomLabel.clear();
	}
	else {
		// 非数字（例如中文）：作为下一次落笔的字面序号
		numberStartVal = 0;
		numberCustomLabel = text;
	}
	numberInput->setWidth(measureNumberInputW(text));
	sizeExtraW = measureNumberInputW(text) + 8.f;
	refreshSize();
	win->layoutTools();
}

void ToolSub::syncNumberInput()
{
	if (!numberInput) return;
	numberInputSyncing = true;
	numberInput->setText(numberInputDisplay());
	numberInputSyncing = false;
	numberInput->setWidth(measureNumberInputW(numberInputDisplay()));
}

int ToolSub::takeNumberValue(int style, int autoVal, std::wstring& label)
{
	// 开始落新的序号：退出"显示选中标注"状态，输入框回到下一个自然序号
	numberShowsSelected_ = false;
	selectedNumberLabel_.clear();
	if (style == NumberEmoji) return autoVal;
	int val = numberStartVal > 0 ? numberStartVal : autoVal;
	if (!numberCustomLabel.empty()) {
		label = numberCustomLabel;
		numberCustomLabel.clear();
	}
	// 手动指定过起始值：落笔后自增，输入框随之显示下一个
	if (numberStartVal > 0) numberStartVal = val + 1;
	syncNumberInput();
	return val;
}

void ToolSub::updateEmojiTriggerGlyph()
{
	if (!emojiTrigger) return;
	emojiTrigger->setText(serialEmoji.empty() ? SerialEmoji::Default : serialEmoji);
}

void ToolSub::refreshNumberStyleBtns()
{
	for (size_t i = 0; i < numberStyleBtns.size() && i < numberStyleVals.size(); i++)
		applyToggleStyle(numberStyleBtns[i], numberStyle == numberStyleVals[i]);
	// 尾巴是属性、表情是工具：Emoji 形态下「停用尾巴」置灰不可用
	if (noTailBtn) {
		if (numberStyle == NumberEmoji) {
			noTailBtn->setBg(0);
			noTailBtn->setHoverBg(0);
			noTailBtn->setColor(Icon::ColorDisabled);
			noTailBtn->setHoverColor(Icon::ColorDisabled);
		}
		else {
			applyToggleStyle(noTailBtn, isNumberNoTail);
		}
	}
	if (emojiTrigger) {
		const bool on = nestedPanel && nestedPanel->isOpen()
			&& nestedPanel->kind() == ToolNestedPanel::Kind::Emoji;
		emojiTrigger->setBg(on ? ToolbarTheme::hoverBg : 0);
	}
}

void ToolSub::makeRectStyleBtns()
{
	fillBtn = contentNode->makeChild<Ling::Button>();
	fillBtn->setText(Icon::Fill);
	styleToolbarBtn(fillBtn);
	fillBtn->setFontFamily(Icon::Family);
	fillBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(fillBtn, isRectFill);
	tip->bind(fillBtn, Lang::get(L"tool.rectFill"));
	fillBtn->onClick.add([this](Ling::Button*) {
		isRectFill = !isRectFill;
		if (isRectFill) {
			isRectDash = false;
			if (dashBtn) applyToggleStyle(dashBtn, false);
		}
		applyToggleStyle(fillBtn, isRectFill);
		win->onToolStyleChanged();
	});
	registerStyleToggle([this] { return isRectFill; }, [this] { isRectFill = false; });

	dashBtn = contentNode->makeChild<Ling::Button>();
	dashBtn->setText(Icon::DashRect);
	styleToolbarBtn(dashBtn);
	dashBtn->setFontFamily(Icon::Family);
	dashBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(dashBtn, isRectDash);
	tip->bind(dashBtn, Lang::get(L"tool.dash"));
	dashBtn->onClick.add([this](Ling::Button*) {
		isRectDash = !isRectDash;
		if (isRectDash) {
			isRectFill = false;
			if (fillBtn) applyToggleStyle(fillBtn, false);
		}
		applyToggleStyle(dashBtn, isRectDash);
		win->onToolStyleChanged();
	});
	registerStyleToggle([this] { return isRectDash; }, [this] { isRectDash = false; });

	roundBtn = contentNode->makeChild<Ling::Button>();
	roundBtn->setText(Icon::RoundCorner);
	styleToolbarBtn(roundBtn);
	roundBtn->setFontFamily(Icon::Family);
	roundBtn->setFontSize(ToolbarTheme::iconSize);
	refreshRoundBtnStyle();
	tip->bind(roundBtn, Lang::get(isEllipse ? L"tool.roundCornerEllipse" : L"tool.roundCorner"));
	roundBtn->onClick.add([this](Ling::Button*) {
		if (isEllipse) return;
		closeColorPanel();
		// 二级已开再点 → 关圆角；否则保证 >0 并弹出滑条
		if (nestedPanel && nestedPanel->isOpen()
			&& nestedPanel->kind() == ToolNestedPanel::Kind::Corner) {
			closeNestedPanel();
			cornerRadius = 0.f;
			refreshNestedTrigger();
			win->onToolStyleChanged();
			return;
		}
		if (cornerRadius <= 0.f)
			cornerRadius = lastCornerRadius > 0.f ? lastCornerRadius : 10.f;
		refreshNestedTrigger();
		nestedPanel->openCorner(workAreaRect(), roundBtn);
		win->onToolStyleChanged();
	});
	registerStyleToggle([this] { return cornerRadius > 0.f; }, [this] {
		lastCornerRadius = cornerRadius;
		cornerRadius = 0.f;
		closeNestedPanel();
	});
}

void ToolSub::makeArrowHeadBtn(const wchar_t* icon, int style, const wchar_t* tipKey)
{
	auto btn = contentNode->makeChild<Ling::Button>();
	btn->setText(icon);
	styleToolbarBtn(btn);
	btn->setFontFamily(Icon::Family);
	btn->setFontSize(ToolbarTheme::iconSize);
	tip->bind(btn, Lang::get(tipKey));
	btn->onClick.add([this, style](Ling::Button*) {
		// 再点同一个箭头 = 取消，回到初始属性里的默认箭头形态
		const int defaultHead = std::clamp(designInt(ToolKey::Arrow, DesignKey::Head, (int)ArrowDefault),
			(int)ArrowDefault, (int)ArrowFun);
		arrowHead = (arrowHead == style) ? defaultHead : style;
		isLine = false;   // 选任一箭头样式 = 退出「线段」模式
		// 记忆工具样式：记住这次选的箭头形态（工具栏与「记忆工具样式」共用一份）
		if (Setting::get()->getRememberToolStyle()) {
			Setting::get()->setLastArrowHead(arrowHead);
			saveLastInt(ToolKey::Arrow, DesignKey::Head, arrowHead);
		}
		refreshArrowHeadBtns();
		win->onToolStyleChanged();
	});
	registerStyleToggle([this, style] { return !isLine && arrowHead == style; }, [this] {
		const int head = std::clamp(designInt(ToolKey::Arrow, DesignKey::Head, (int)ArrowDefault),
			(int)ArrowDefault, (int)ArrowFun);
		arrowHead = head;
		// 取消后写回记忆：下一次打开工具仍停在默认箭头
		if (auto* s = Setting::get(); s && s->getRememberToolStyle()) s->setLastArrowHead(head);
		saveLastInt(ToolKey::Arrow, DesignKey::Head, head);
	});
	arrowHeadBtns.push_back(btn);
	arrowHeadStyles.push_back(style);
}

void ToolSub::makeArrowHeadBtns()
{
	arrowHeadBtns.clear();
	arrowHeadStyles.clear();
	makeArrowHeadBtn(Icon::ArrowBig, ArrowBig, L"tool.arrowBig");
	makeArrowHeadBtn(Icon::FunArrow, ArrowFun, L"tool.arrowFun");
	makeArrowHeadBtn(Icon::ArrowBoth, ArrowBoth, L"tool.arrowBoth");
	makeArrowHeadBtn(Icon::AnnotBoth, ArrowAnnot, L"tool.arrowAnnot");
	refreshArrowHeadBtns();
}

void ToolSub::refreshArrowHeadBtns()
{
	for (size_t i = 0; i < arrowHeadBtns.size() && i < arrowHeadStyles.size(); i++)
		applyToggleStyle(arrowHeadBtns[i], !isLine && arrowHead == arrowHeadStyles[i]);
	if (lineBtn) applyToggleStyle(lineBtn, isLine);
}

void ToolSub::loadStrokeSlider(const std::wstring& toolId)
{
	auto cfg = findSliderCfg(toolId);
	if (!cfg) return;
	curSliderKey = cfg->key;
	sliderMin = cfg->min;
	sliderMax = cfg->max;
	sliderVal = rememberedSlider(toolId, strokeDefaultWidth(toolId, cfg->def), cfg->min, cfg->max);
	// 重新载入滑条会覆盖 beginTool 已经套好的默认值，这里按各自键名再套一次：
	// 序号是 radius、文字/水印是 fontSize，只有线迹类是 width。
	float designVal = 0.f;
	if (rememberedToolValue(toolId.c_str(), cfg->key, cfg->key, sliderMin, sliderMax, designVal))
		sliderVal = designVal;
}

void ToolSub::initSlider()
{
	// 与二级属性栏共用 PropSlider（尺寸 / 间距同一套）
	auto pair = PropSlider::mount(contentNode, sliderMin, sliderMax, sliderVal,
		[this](float val) {
			// 多选且粗细/字号不一致：滑条置灰、拖动不生效（回到共同值，数值显示"—"）
			if (multiStyleActive_ && multiMixed_.size) {
				if (!resettingMultiSlider_) {
					resettingMultiSlider_ = true;
					if (slider) slider->setValue(sliderVal);
					resettingMultiSlider_ = false;
				}
				if (sliderValue) sliderValue->setText(L"\u2014");
				return;
			}
			sliderVal = val;
			// 贴图「透明度」：直接改画面不透明度（pin 级属性），不走形状样式管线
			if (curToolId == L"opacity") {
				if (!suppressSliderStyleNotify) win->setPinOpacityPercent((int)std::lround(val));
				return;
			}
			const auto key = (curToolId == L"number" && numberStyle == NumberEmoji)
				? L"numberEmoji" : curToolId;
			rememberSlider(key, val);
			if (suppressSliderStyleNotify) return; // 程序化同步（如拖文字角点）不重刷样式
			win->onToolStyleChanged();
		});
	slider = pair.slider;
	sliderValue = pair.value;
}

// 默认形态是多边形/星形时，主栏里的第二条滑条：边数 / 角数。
// 默认形态的按钮不在属性栏里，没有它就没有入口改边数/角数。
void ToolSub::initSidesSlider(bool star)
{
	auto pair = PropSlider::mount(contentNode, 3.f, 20.f,
		star ? (float)starPoints : (float)polygonSides,
		[this, star](float nv) {
			if (suppressSidesSlider) return;
			// 当前形态不支持边数/角数（矩形/椭圆/另一种多边形）：不生效，滑块弹回原位
			if (!sidesSliderActive()) { syncSidesSlider(); return; }
			const int v = std::clamp((int)std::lround(nv), 3, 20);
			if (star) starPoints = v;
			else polygonSides = v;
			rememberShapeSides(star, v);   // 记忆工具样式：边数 / 角数
			applyShapeSidesLive(star, v);  // 选中的同形态形状实时变
			notifyStyleChanged();
			pulseShapePreview();           // 画布上的形状预览也跟着刷新
		});
	sidesSlider = pair.slider;
	sidesValue = pair.value;
	sidesSliderStar = star;
	refreshSidesSliderStyle();
}

// 边数/角数只属于默认形态本身：切到矩形 / 椭圆 / 另一个多边形形态时都不支持
bool ToolSub::sidesSliderActive() const
{
	if (!sidesSlider || isEllipse) return false;
	return sidesSliderStar ? (rectKind == StarShape) : (rectKind == PolygonShape);
}

void ToolSub::refreshSidesSliderStyle()
{
	if (!sidesSlider) return;
	const bool on = sidesSliderActive();
	const UINT32 disabled = Icon::ColorDisabled;
	const UINT32 disabledTrack = (disabled & 0xFFFFFF00u) | 0x33u;   // 更淡的底轨，滑块仍可辨认
	sidesSlider->setTrackColor(on ? ToolbarTheme::sliderTrack : disabledTrack);
	sidesSlider->setFillColor(on ? ToolbarTheme::sliderFill : disabledTrack);
	sidesSlider->setThumbColor(on ? ToolbarTheme::sliderThumb : disabled);
	sidesSlider->setHoverThumbColor(on ? ToolbarTheme::sliderThumb : disabled);
	if (sidesValue) sidesValue->setColor(on ? Icon::ColorNormal : disabled);
	// 置灰时如果提示/预览正开着（例如刚切形态），一并收掉
	if (!on && sidesHover) {
		sidesHover = false;
		tip->hide();
		win->setSizePreviewHold(false);
	}
}

// 二次选中标注 / 样式回退后，把主栏的边数/角数滑条拉回当前工具状态
void ToolSub::syncSidesSlider()
{
	if (!sidesSlider) return;
	suppressSidesSlider = true;
	sidesSlider->setValue((float)(sidesSliderStar ? starPoints : polygonSides));
	suppressSidesSlider = false;
}

// 荧光笔是默认形态时，主栏里的「颜色透明度」滑条：替代被省略的荧光笔形态按钮
void ToolSub::initMarkerOpacitySlider()
{
	auto pair = PropSlider::mount(contentNode, 10.f, 100.f, (float)penMarkerOpacity,
		[this](float nv) {
			if (suppressMarkerOpacity) return;
			// 当前不是荧光笔：滑条已置灰，拖动不生效
			if (!markerOpacityActive()) { syncMarkerOpacitySlider(); return; }
			penMarkerOpacity = std::clamp((int)std::lround(nv), 10, 100);
			rememberOpacity(penMarkerOpacity);
			// 选中/刚画完的荧光笔本体立即跟着变；没有本体时画一条半透明笔迹预览
			applyLiveHighlighterStyle();
			notifyStyleChanged();
			setPenOpacityPreview(true);
		});
	markerOpacitySlider = pair.slider;
	markerOpacityValue = pair.value;
	refreshMarkerOpacityStyle();
}

bool ToolSub::markerOpacityActive() const
{
	return markerOpacitySlider && isPenMarker && !isPenSoft;
}

void ToolSub::refreshMarkerOpacityStyle()
{
	if (!markerOpacitySlider) return;
	const bool on = markerOpacityActive();
	const UINT32 disabled = Icon::ColorDisabled;
	const UINT32 disabledTrack = (disabled & 0xFFFFFF00u) | 0x33u;
	markerOpacitySlider->setTrackColor(on ? ToolbarTheme::sliderTrack : disabledTrack);
	markerOpacitySlider->setFillColor(on ? ToolbarTheme::sliderFill : disabledTrack);
	markerOpacitySlider->setThumbColor(on ? ToolbarTheme::sliderThumb : disabled);
	markerOpacitySlider->setHoverThumbColor(on ? ToolbarTheme::sliderThumb : disabled);
	if (markerOpacityValue) markerOpacityValue->setColor(on ? Icon::ColorNormal : disabled);
	if (!on && markerOpacityHover) {
		markerOpacityHover = false;
		tip->hide();
		setPenOpacityPreview(false);
	}
}

void ToolSub::syncMarkerOpacitySlider()
{
	if (!markerOpacitySlider) return;
	suppressMarkerOpacity = true;
	markerOpacitySlider->setValue((float)penMarkerOpacity);
	suppressMarkerOpacity = false;
}

bool ToolSub::adjustPrimarySize(int dir)
{
	if (multiStyleActive_ && multiMixed_.size) return true;   // 多选粗细不一致：滚轮也不改
	if (curToolId.empty() || dir == 0) return false;
	auto cfg = findSliderCfg(curToolId);
	float mn = sliderMin, mx = sliderMax;
	if (curToolId == L"number" && numberStyle == NumberEmoji) {
		mn = 20.f; mx = 240.f;
	}
	else if (cfg) {
		mn = cfg->min; mx = cfg->max;
	}
	else return false;
	// 滚轮步进固定为 1（逻辑值）。按量程的 1/40 计算会产生 4.6、5.2 等小数，
	// 标签取整后呈跳跃变化。
	const float step = 1.f;
	const float next = std::clamp(sliderVal + dir * step, mn, mx);
	if (next == sliderVal) return true;
	sliderVal = next;
	const auto key = (curToolId == L"number" && numberStyle == NumberEmoji)
		? L"numberEmoji" : curToolId;
	rememberSlider(key, sliderVal);
	updateSliderValueLabel();
	if (slider) {
		suppressSliderStyleNotify = true;
		slider->setValue(sliderVal);
		suppressSliderStyleNotify = false;
	}
	win->onToolStyleChanged();
	win->pulseSizePreview();
	return true;
}

void ToolSub::updateSliderValueLabel()
{
	if (!sliderValue) return;
	sliderValue->setText(wfmt(L"%d", static_cast<int>(std::round(sliderVal))));
}

std::wstring ToolSub::getSliderTipKey() const
{
	if (curToolId == L"arrow") return L"tool.arrowWidth";
	if (curToolId == L"pen") {
		// 渐隐画笔就是画笔：粗细提示沿用「画笔粗细」，不再另起一个键
		if (isPenFade) return L"tool.penWidth";
		if (isPenSoft) return L"tool.softPenWidth";
		return L"tool.penWidth";
	}
	if (curToolId == L"text") return L"tool.fontSizeTip";
	if (curToolId == L"number") {
		return numberStyle == NumberEmoji ? L"tool.emojiSize" : L"tool.numberSize";
	}
	if (curToolId == L"mosaic") return isMosaicBlur ? L"tool.blurSize" : L"tool.mosaicSize";
	if (curToolId == L"patina") return L"tool.patinaSize";
	if (curToolId == L"watermark") return L"tool.wmSize";
	if (curToolId == L"highlight") return L"tool.strokeWidth";
	if (curToolId == L"opacity") return L"pin.opacityTool";
	return L"tool.strokeWidth";
}

float ToolSub::toPx(float logical) const
{
	return std::floor(logical * dpi);
}

float ToolSub::getDesiredHeight()
{
	float base = flatPopup_
		? toPx(btnSize) + toPx(ToolbarTheme::shadowPad) * 2.f
		: toPx(btnSize) + toPx(marginTop) + toPx(ToolbarTheme::shadowPad);
	// 快照属性栏下面还有一块缩略图网格
	if (sizeExtraH > 0.f) base += toPx(sizeExtraH);
	return base;
}

void ToolSub::setFlatPopup(bool on)
{
	if (flatPopup_ == on) return;
	flatPopup_ = on;
	if (contentNode) {
		const float pad = ToolbarTheme::shadowPad * dpi;
		contentNode->setPosition(Ling::Edge::Top, pad);
		contentNode->setPosition(Ling::Edge::Bottom, pad);
	}
	if (hasTools) refreshSize();
	refresh();
}

void ToolSub::setBubbleBorderless(bool on)
{
	bubbleBorderless_ = on;
	// 三级弹层（颜色面板 / 嵌套属性气泡）同属图片编辑器的弹出层，也要去掉描边
	if (colorPanel) colorPanel->setBorderless(on);
	if (nestedPanel) nestedPanel->setBorderless(on);
}

void ToolSub::initSize(int btnCount, bool withColors, bool centerOnBtn, float extraLogicW)
{
	hasTools = true;
	this->centerOnBtn = centerOnBtn;
	sizeBtnCount = btnCount;
	sizeWithColors = withColors;
	sizeExtraW = extraLogicW;
	const int sizeMode = Setting::get() ? Setting::get()->getToolbarSize() : 1;
	btnSize = (sizeMode == 0) ? 48.f : (sizeMode == 2 ? 38.f : 42.f);
	iconInner = btnSize - 8.f;
	ToolbarTheme::propBtnSize = btnSize;
	ToolbarTheme::propIconInner = iconInner;
	ToolbarTheme::iconSize = btnSize * 0.5f;
	ToolbarTheme::propPad = (sizeMode == 0) ? 12.f : (sizeMode == 2 ? 9.f : 10.f);
	ToolbarTheme::propGap = (sizeMode == 0) ? 18.f : (sizeMode == 2 ? 14.f : 16.f);
	const int nIcons = btnCount + (withColors ? 1 : 0);
	const float iconSlot = ToolbarTheme::iconSize + ToolbarTheme::propGap;
	auto pxW = toPx(ToolbarTheme::propPad) * 2.f
		+ toPx(iconSlot) * nIcons
		+ toPx(sizeExtraW)
		+ toPx(PropSlider::rowLogicW() * ((hasSidesSliderBar || hasMarkerOpacityBar) ? 2.f : 1.f))
		+ toPx(ToolbarTheme::shadowPad) * 2.f;
	setSize(pxW / dpi, getDesiredHeight() / dpi);
}

void ToolSub::refreshSize()
{
	if (!hasTools) return;
	// 快照属性栏的宽高按缩略图数量算，不走通用公式；
	// 通用公式总会预留滑条宽度，套上去就把宽度锁死在固定值。
	if (demoSnapToolsBuilt()) { refreshDemoSnapshot(); return; }
	initSize(sizeBtnCount, sizeWithColors, centerOnBtn, sizeExtraW);
}

void ToolSub::applyToolbarSize()
{
	const int mode = Setting::get() ? Setting::get()->getToolbarSize() : 1;
	btnSize = (mode == 0) ? 48.f : (mode == 2 ? 38.f : 42.f);
	iconInner = btnSize - 8.f;
	ToolbarTheme::propBtnSize = btnSize;
	ToolbarTheme::propIconInner = iconInner;
	ToolbarTheme::iconSize = btnSize * 0.5f;
	ToolbarTheme::propPad = (mode == 0) ? 12.f : (mode == 2 ? 9.f : 10.f);
	ToolbarTheme::propGap = (mode == 0) ? 18.f : (mode == 2 ? 14.f : 16.f);
	if (contentNode) {
		contentNode->setPaddingLeft(ToolbarTheme::propPad);
		contentNode->setPaddingRight(ToolbarTheme::propPad);
	}
	if (hasTools) refreshSize();
	layout();
	refresh();
}

D2D1_COLOR_F ToolSub::getSelectedColor() const
{
	return Ling::Color(colors[selectColorIndex]).getD2DColor();
}

UINT32 ToolSub::getSelectedColorValue() const
{
	return colors[selectColorIndex];
}

D2D1_COLOR_F ToolSub::getTextStrokeColor() const
{
	return Ling::Color(colors[strokeColorIndex]).getD2DColor();
}

UINT32 ToolSub::getTextStrokeColorValue() const
{
	return colors[strokeColorIndex];
}

float ToolSub::getTextStrokeWidthPx() const
{
	return textStrokeWidth * dpi;
}

void ToolSub::setTextStrokeWidthPx(float px)
{
	textStrokeWidth = std::clamp(px / dpi, 1.f, 12.f);
}

float ToolSub::getSliderVal() const
{
	return sliderVal * dpi;
}

bool ToolSub::hasContent()
{
	return hasTools;
}

void ToolSub::hideTools()
{
	flushRememberedSize();   // 收栏也把当前工具的粗细/字号落盘
	// 收属性栏：先把"展示选中标注属性"期间的工具状态还原
	endShapeStylePreview();
	hasTools = false;
	numberStyleBtns.clear();
	arrowHeadBtns.clear();
	arrowHeadStyles.clear();
	lineKindBtns.clear();
	bubbleKindBtn = nullptr;
	angleKindBtn = nullptr;
	waveKindBtn = nullptr;
	dimKindBtn = nullptr;
	fillBtn = nullptr;
	dashBtn = nullptr;
	softBtn = nullptr;
	boldBtn = nullptr;
	italicBtn = nullptr;
	hiEllipseBtn = nullptr;
	hiRectBtn = nullptr;
	hiBorderBtn = nullptr;
	arrowDashBtn = nullptr;
	arrowRoundBtn = nullptr;
	lineBtn = nullptr;
	markerBtn = nullptr;
	roundBtn = nullptr;
	if (sliderHover) {
		sliderHover = false;
		win->setSizePreviewHold(false);
	}
	closeColorPanel();
	closeNestedPanel();
	colorTrigger = nullptr;
	colorTriggerRing = nullptr;
	colorTriggerSwatch = nullptr;
	strokeBtn = nullptr;
	wmTextBox = nullptr;
	numberInput = nullptr;
	noTailBtn = nullptr;
	numberShowsSelected_ = false;
	selectedNumberLabel_.clear();
	angleBtn = nullptr;
	wmOpacityBtn = nullptr;
	patinaWmBtn = nullptr;
	emojiTrigger = nullptr;
	overlayBtn = nullptr;
	overlayBaseLabel = nullptr;
	overlayTopLabel = nullptr;
	overlayFlag = nullptr;
	styleToggles.clear();
	boardCustomCanvas = nullptr;
	boardOpacityBtn = nullptr;
	recPlayBtn = nullptr;
	recAudioBtn = nullptr;
	recMicBtn = nullptr;
	recGifBtn = nullptr;
	recSaveBtn = nullptr;
	recCancelBtn = nullptr;
	recDoneBtn = nullptr;
	recTimerLabel = nullptr;
	if (snapGhost) snapGhost->hide();
	tip->hide();
	if (!isVisible) return;
	hide();
	isVisible = false;
}

void ToolSub::suspendChrome()
{
	hideHoverTip();
	if (colorPanel && colorPanel->isOpen()) colorPanel->hide();
	if (nestedPanel && nestedPanel->isOpen()) nestedPanel->hide();
	if (!isVisible) return;
	hide();
	isVisible = false;
}

void ToolSub::resumeChrome(const RECT& workArea)
{
	if (!hasTools) return;
	// layoutTools 可能已摆过主属性栏；此处补 show，并兜底尚未显示的情况
	if (!isVisible) updatePosition(workArea);
	if (colorPanel && colorPanel->isOpen()) colorPanel->show();
	if (nestedPanel && nestedPanel->isOpen()) nestedPanel->show();
}

void ToolSub::bindOwner(HWND ownerHwnd)
{
	if (!hwnd || !ownerHwnd) return;
	SetWindowLongPtr(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(ownerHwnd));
}

void ToolSub::showNoActivate()
{
	if (!hwnd) return;
	// 每次显示都重新套用当前工具栏尺寸，避免隐藏期间改尺寸后仍用旧布局。
	applyToolbarSize();
	// 确保 NOACTIVATE 始终在（防被外部改掉），并用不激活的显示命令：
	// 否则 SW_SHOW 可能把激活抢到气泡上，宿主窗口标题栏随即变灰、画布失焦。
	LONG_PTR ex = GetWindowLongPtr(hwnd, GWL_EXSTYLE);
	if ((ex & WS_EX_NOACTIVATE) == 0)
		SetWindowLongPtr(hwnd, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE);
	ShowWindow(hwnd, SW_SHOWNOACTIVATE);
}

void ToolSub::setTopmost(bool on)
{
	if (!hwnd) return;
	LONG_PTR ex = GetWindowLongPtr(hwnd, GWL_EXSTYLE);
	if (on) ex |= WS_EX_TOPMOST;
	else ex &= ~WS_EX_TOPMOST;
	SetWindowLongPtr(hwnd, GWL_EXSTYLE, ex);
	SetWindowPos(hwnd, on ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

WinCap* ToolSub::maskHost() const
{
	// 属性栏的宿主可能是 WinCap（截图/长图）或 WinPin（钉图）
	return castAs<WinCap>(win);
}

void ToolSub::hideExtraHoverTips()
{
	if (colorPanel) colorPanel->hideHoverTip();
	if (nestedPanel) nestedPanel->hideHoverTip();
}

void ToolSub::onDpiAdopted()
{
	refreshSize();
}

void ToolSub::updatePosition(const RECT& workArea)
{
	if (!hasTools) return;
	// 属性栏同样按自己所在显示器的缩放重排：跟着主栏跨屏时，宿主的 dpi 可能来自另一块屏，
	// 不换缩放就会"栏比主栏大一圈、尖角也对不准"。
	adoptMonitorDpi();
	AnnotHost::MainBarAnchor bar{};
	if (!win->queryMainBarAnchor(bar)) return;
	// 工作区按「主工具栏所在显示器」取：多屏时调用方传进来的往往是截图窗口 /
	// 贴图窗口的矩形，主栏被拖到副屏后就属于另一块屏，照那个工作区夹紧 x
	// 会把属性栏甩到主屏上（用户看到的就是"属性栏跑到另一个屏幕"）。
	RECT barRect{ static_cast<LONG>(bar.x), static_cast<LONG>(bar.y),
		static_cast<LONG>(bar.x + bar.w), static_cast<LONG>(bar.y + bar.h) };
	const RECT wa = (bar.w > 0.f && bar.h > 0.f)
		? ToolbarChrome::workAreaNear(barRect) : workArea;

	if (flatPopup_) {
		// 固定弹窗：水平居中于底部工具栏、紧贴其上方（不跟随当前按钮、无尖角）
		float px = bar.x + (bar.w - w) * 0.5f;
		if (px < (float)wa.left) px = (float)wa.left;
		if (px + w > (float)wa.right) px = (float)wa.right - w;
		float py = bar.y - ToolbarTheme::propBubbleGap * bar.dpi - h;
		if (py < (float)wa.top) py = (float)wa.top;
		applyTipDirection(true);
		arrowX = bar.x + bar.w * 0.5f;
		const int nx = (int)std::lround(px);
		const int ny = (int)std::lround(py);
		if (nx != x || ny != y) setPosition(nx, ny);
		if (!isVisible) {
			showNoActivate();
			isVisible = true;
		}
		else {
			refresh();
		}
		if (colorPanel && colorPanel->isOpen()) colorPanel->updatePosition(wa);
		if (nestedPanel && nestedPanel->isOpen()) nestedPanel->updatePosition(wa);
		return;
	}

	auto btnCenterX = bar.btnCenterX;
	auto mainX = bar.x;
	const float mainW = bar.w;
	float px;
	if (w < mainW) {
		// 短于主栏：尽量以选中工具居中，但不允许左右超出主栏
		px = mainX + btnCenterX - w / 2.f;
		if (px < mainX) px = mainX;
		if (px + w > mainX + mainW) px = mainX + mainW - w;
	}
	else {
		px = mainX;
	}
	const float mainPad = ToolbarTheme::shadowPad * bar.dpi;
	const float refTop = bar.y + mainPad;
	const float refBottom = bar.y + bar.h - mainPad;
	const float arrowAnchor = mainX + btnCenterX;
	auto place = ToolbarChrome::placeBubble(
		wa, refTop, refBottom, w, h, ToolbarTheme::propBubbleGap,
		// 属性栏优先在主栏下方；图片编辑器里强制优先上方（下方是桌面）
		px, arrowAnchor, !bubbleAbove_, tipDown_, arrowX, x, y);

	// 属性栏不能压在框选上：主栏在选区上方时，属性栏默认落在主栏下方正好会盖住选区。
	// 这里再算一次"翻到主栏上方"的落点，两个落点里挑与选区重叠面积更小的那个。
	RECT avoid{};
	bool hasAvoid = false;
	if (auto* cap = castAs<WinCap>(win)) {
		if (cap->hwnd && cap->cutMask && cap->cutMask->hasRect()) {
			POINT tl{ (LONG)cap->cutMask->maskRect.left, (LONG)cap->cutMask->maskRect.top };
			POINT br{ (LONG)cap->cutMask->maskRect.right, (LONG)cap->cutMask->maskRect.bottom };
			ClientToScreen(cap->hwnd, &tl);
			ClientToScreen(cap->hwnd, &br);
			avoid = RECT{ (LONG)std::min(tl.x, br.x), (LONG)std::min(tl.y, br.y),
				(LONG)std::max(tl.x, br.x), (LONG)std::max(tl.y, br.y) };
			hasAvoid = avoid.right > avoid.left && avoid.bottom > avoid.top;
		}
	}
	if (hasAvoid) {
		auto overlapArea = [&](const ToolbarChrome::BubblePlacement& p) -> LONGLONG {
			const LONG l = (std::max)((LONG)p.x, avoid.left);
			const LONG t = (std::max)((LONG)p.y, avoid.top);
			const LONG r = (std::min)((LONG)p.x + (LONG)w, avoid.right);
			const LONG b = (std::min)((LONG)p.y + (LONG)h, avoid.bottom);
			return (r > l && b > t) ? (LONGLONG)(r - l) * (LONGLONG)(b - t) : 0;
		};
		if (overlapArea(place) > 0) {
			const auto flipped = ToolbarChrome::placeBubble(
				wa, refTop, refBottom, w, h, ToolbarTheme::propBubbleGap, px, arrowAnchor,
				false, tipDown_, arrowX, x, y);
			if (overlapArea(flipped) < overlapArea(place)) place = flipped;
		}
	}
	// 换向后无条件同步箭头方向，避免方向状态残留导致间距按旧方向计算
	applyTipDirection(place.tipDown);
	arrowX = place.arrowX;
	if (place.moved) setPosition(place.x, place.y);
	if (!isVisible) {
		showNoActivate();
		isVisible = true;
	}
	else if (place.needPaint) {
		refresh();
	}
	if (colorPanel && colorPanel->isOpen()) {
		colorPanel->updatePosition(wa);
	}
	if (nestedPanel && nestedPanel->isOpen()) {
		nestedPanel->updatePosition(wa);
	}
}
