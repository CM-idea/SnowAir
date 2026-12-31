#include "pch.h"
#include "DesignKeys.h"
#include <commdlg.h>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include "../App.h"
#include "../Win/AnnotHost.h"
#include "../Win/SettingWidgets.h"
#include "../Win/WinCap.h"
#include "../Win/CutMask.h"
#include "../Lang.h"
#include "../Setting.h"
#include "../Tip.h"
#include "ToolSub.h"
#include "ToolCap.h"
#include "ToolInitialDefs.h"
#include "ToolColorPanel.h"
#include "ColorSwatch.h"
#include "ToolFontPanel.h"
#include "ToolNestedPanel.h"
#include "IconCodes.h"
#include "ToolbarChrome.h"
#include "ToolbarTheme.h"
#include "DpiUtil.h"
#include "PropSlider.h"
#include "SerialEmoji.h"
#include "SystemFonts.h"
#include "../Shape/ShapeBase.h"
#include "../Shape/ShapeLine.h"
#include "../Shape/ShapeNumber.h"
#include "../Shape/ShapeRect.h"
#include "../Translate/TranslateTypes.h"
#include "../Translate/TranslateModelManager.h"
#include <atomic>
#include "../History.h"

using namespace Microsoft::WRL;

namespace {
	// 正在编辑属性栏输入框的属性栏数量；>0 时窗口内 / 会话临时系统按键都要让给输入法。
	std::atomic<int> g_textInputFocusCount{ 0 };
	std::atomic<int> g_auxTextInputFocusCount{ 0 };
}

namespace {
	std::wstring translateLangLabel(const std::wstring& code)
	{
		if (_wcsicmp(code.c_str(), L"auto") == 0) return Lang::get(L"setting.fnLangAuto");
		for (int i = 0; i < kPopularLangCount; ++i)
			if (code == kPopularLangs[i].code) return Lang::get(kPopularLangs[i].labelKey);
		return code;
	}

	// 与快捷翻译的目标语言下拉同一份清单：离线服务只列已装语言包。
	std::vector<ToolFontPanel::LanguageOption> translateTargetOptions()
	{
		std::vector<std::wstring> codes;
		codes.reserve(kPopularLangCount);
		for (int i = 0; i < kPopularLangCount; ++i) codes.push_back(kPopularLangs[i].code);
		auto* s = Setting::get();
		if (s && _wcsicmp(s->getTranslateProvider().c_str(), TranslateProvider::Offline) == 0) {
			auto& mgr = TranslateModelManager::instance();
			std::vector<std::wstring> serve;
			if (mgr.isDllInstalled()) {
				serve.push_back(L"en");
				for (const auto& id : mgr.installedPacks()) {
					if (id == L"zh-en") serve.push_back(L"zh-CN");
					else if (id == L"zh-Hant") serve.push_back(L"zh-TW");
					else serve.push_back(id);
				}
			}
			std::vector<std::wstring> keep;
			for (const auto& code : codes) {
				for (const auto& ok : serve) {
					if (_wcsicmp(code.c_str(), ok.c_str()) == 0) { keep.push_back(code); break; }
				}
			}
			if (keep.size() >= 2) codes.swap(keep);
		}
		std::vector<ToolFontPanel::LanguageOption> out;
		for (const auto& code : codes)
			out.push_back({ code, translateLangLabel(code) });
		return out;
	}
}

namespace {
	std::vector<ToolSub*> g_toolSubs;

	// "#RRGGBB" / "RRGGBB"：凑满 6 位十六进制才算有效（与取色窗同一口径）
	bool parseHex6Color(const std::wstring& text, uint32_t& outRgb)
	{
		wchar_t digits[7]{};
		int n = 0;
		for (wchar_t c : text) {
			if (c == L'#' || c == L' ' || c == L'\t') continue;
			const bool hex = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
			if (!hex || n >= 6) return false;
			digits[n++] = c;
		}
		if (n != 6) return false;
		unsigned v = 0;
		if (swscanf_s(digits, L"%6X", &v) != 1) return false;
		outRgb = v & 0xFFFFFFu;
		return true;
	}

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
	// 文字工具的字体框：宽 132（够放 "Microsoft YaHei UI"），高 24（与输入框一致）；
	// marginH 按图标槽规则算，保证它和左右图标之间的间距仍是 propGap。
	constexpr float kFontFieldW{ 132.f };
	constexpr float kFontFieldH{ 24.f };
	constexpr float kFontFieldMarginH{ 1.5f };
	constexpr float kFontFieldSlotW{ kFontFieldW + kFontFieldMarginH * 2.f };
	// 字体行与「展开后变成搜索框」的那一行共用同一套几何：
	// 文字左边距 / 箭头盒宽度 / 箭头距右缘。两行用同一条规则排版，
	// 展开收起时文字与箭头的位置才不会跳（不靠遮片、不靠硬编码坐标）。
	constexpr float kFontTextLeft{ 6.f };
	constexpr float kFontArrowW{ 20.f };
	constexpr float kFontArrowRight{ 8.f };
	// 右栏字体下拉列表：行高 / 行间距 / 可见行数；内容高（含行间距）
	constexpr float kFontRowH{ 24.f };
	constexpr float kFontRowGap{ 4.f };
	constexpr int kFontRows{ 6 };
	inline float fontListHeight(int rows)
	{
		if (rows <= 0) return kFontRowH;
		return (float)rows * kFontRowH + (float)(rows - 1) * kFontRowGap;
	}

	// 图标可旋转的标签：字库没有左右箭头，序号「上一个 / 下一个」用下拉箭头（\ue64a）
	// 旋转 ±90° 得到。只转图标本身 —— 按钮本体是 42×28 的圆角底，
	// 连它一起转会跟着变成一条竖着的底（之前就是这么错的）。
	struct RotateIconLabel : Ling::Label
	{
		explicit RotateIconLabel(Ling::WinBase* win) : Ling::Label(win) {}
		float angle{ 0.f };
	protected:
		void layout() override
		{
			Ling::Label::layout();
			// Composition 的 CenterPoint 是视觉局部坐标，必须等 layout 拿到真实宽高
			visual.CenterPoint({ w * 0.5f, h * 0.5f, 0.f });
			visual.RotationAngleInDegrees(angle);
		}
	};

	// 命中测试用：point 是否落在某个 Slider 上（递归子树）
	bool hitSliderNode(Ling::Node* node, POINT pt)
	{
		if (!node || !node->visual.IsVisible()) return false;
		if (castAs<Ling::Slider>(node) && node->isPosIn(pt)) return true;
		for (auto& child : node->children)
			if (hitSliderNode(child.get(), pt)) return true;
		return false;
	}

	struct SliderCfg {
		const wchar_t* key;
		float min, max, def;
	};
	const std::pair<const wchar_t*, SliderCfg> sliderCfgs[]{
		{ L"rect",      { L"width",     1.f, 64.f,  4.f } },
		{ L"arrow",     { L"width",     1.f, 64.f,  4.f } },
		{ L"line",      { L"width",     1.f, 64.f,  4.f } },
		{ L"pen",       { L"width",     1.f, 64.f,  4.f } },
		{ L"number",    { L"radius",    6.f, 200.f, 24.f } },
		{ L"text",      { L"fontSize", 8.f, 333.f, 24.f } },
		{ L"mosaic",    { L"width",     0.f, 100.f, 30.f } },
		{ L"patina",    { L"width",     0.f, 100.f, 15.f } },
		{ L"watermark", { L"fontSize", 12.f, 200.f, 25.f } },
		{ L"highlight", { L"width",     1.f, 64.f,  4.f } },
		{ L"opacity",   { L"percent",   5.f, 100.f, 100.f } },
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
		if (tool != L"rect" && tool != L"arrow" && tool != L"line" && tool != L"pen" && tool != L"highlight")
			return fallback;
		auto* s = Setting::get();
		return s ? (float)s->getToolDefaultWidth() : fallback;
	}
}

ToolSub::ToolSub(AnnotHost* win, bool headless) : ToolbarWindow(), win(win), headless_(headless)
{
	dpi = win->dpi;
	if (headless) return;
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
		// Esc / 回车都先只结束本次编辑，不能顺手把截图会话也结束掉。
		const bool wmEditing = wmTextBox && wmTextBox->isFocused();
		const bool numberEditing = numberInput && numberInput->isFocused();
		if (wmEditing || numberEditing) {
			if (key == VK_ESCAPE) {
				if (wmTextBox && wmTextBox->isFocused()) wmTextBox->blur();
				if (numberInput && numberInput->isFocused()) numberInput->blur();
				endTextInputMode();
			}
			else if (key == VK_RETURN) {
				// 单行输入框：回车只确认（结束编辑），不插入换行，也不转发成截图完成。
				if (wmTextBox && wmTextBox->isFocused()) wmTextBox->blur();
				if (numberInput && numberInput->isFocused()) numberInput->blur();
				endTextInputMode();
			}
			return;
		}
		this->win->forwardKey(key);
	});
	// 点进输入框前先把属性栏真正激活并拿到焦点（NOACTIVATE 浮层的首次点击
	// 会被系统把焦点还给前台窗口，表现为要点两下才能编辑）。点在非输入区时退出。
	onMouseDown.add([this](POINT pos, bool isRight) {
		if (isRight || embedded() || !hwnd) return;
		if (hitTextInput(pos)) beginTextInputMode();
		else if (textInputMode_) endTextInputMode();
	});
	onBlur.add([this]() { endTextInputMode(); });
	createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP);
	colorPanel = std::make_unique<ToolColorPanel>(this);
	fontPanel = std::make_unique<ToolFontPanel>(this);
	nestedPanel = std::make_unique<ToolNestedPanel>(this);
}

// 双缓冲提交：删掉宿主里除新层以外的旧内容，再把新层显示出来。
// 重建期间旧面板一直在显示，所以合成器不会抓到空面板。
void ToolSub::commitEmbedContent()
{
	if (!embedStage_ || !embedHost_) return;
	std::vector<Ling::Node*> old;
	old.reserve(embedHost_->children.size());
	for (auto& ch : embedHost_->children) {
		if (ch.get() != embedStage_) old.push_back(ch.get());
	}
	for (auto* n : old) embedHost_->removeChild(n);
	embedStage_->show();
	embedHost_->markLayoutDirty();
	embedStage_ = nullptr;   // 已提交：contentNode 继续指向这一层
}

ToolSub::~ToolSub()
{
	if (headless_) return;
	endTextInputMode();
	flushRememberedSize();   // 会话直接结束时也把当前工具的粗细/字号落盘
	bindEmbedCursor(nullptr);   // 宿主窗口比属性栏活得久：析构前摘掉光标回调
	// 窗口内字体下拉挂在宿主窗口上：先收掉，别在内容树清空后还引用已删的锚点
	embedFontPopup_.reset();
	// 内嵌内容的节点挂在宿主窗口的树里，宿主还在时先清掉，别留下指向本对象的按钮回调
	if (embedHost_) embedHost_->removeAllChildren();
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
	// 字体下拉展开时，点属性栏上的其它按钮/滑条都应先收起它；
	// 点字体框本身不在这里收，交给它的 onClick 做"再点一次关闭"。
	onMouseDown.add([this](POINT pos, bool) {
		if (fontPanel && fontPanel->isOpen()) {
			Ling::Button* anchor = fontPanel->isLanguageMode() ? translateLangTrigger : fontTrigger;
			if (!anchor || !anchor->isPosIn(pos)) closeFontPanel();
		}
		if (colorPanel && colorPanel->isOpen()
			&& (!colorTrigger || !colorTrigger->isPosIn(pos)))
			closeColorPanel();
	});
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
	// 右栏嵌入：滑条上悬停给横向调整光标（与图片编辑器属性行的整行拖动视觉一致）
	onCursor.add([this](bool* handled) {
		if (!embedded() || !handled || *handled || !hwnd) return;
		POINT p{};
		GetCursorPos(&p);
		ScreenToClient(hwnd, &p);
		if (hitSliderNode(contentNode, p)) {
			SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
			*handled = true;
		}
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
			snapGhost->setPosition(Ling::Edge::Left, DpiUtil::fromPx((float)pos.x - toPx(kSnapCellW) * 0.5f, dpi));
			snapGhost->setPosition(Ling::Edge::Top, DpiUtil::fromPx((float)pos.y - toPx(kSnapCellH) * 0.5f, dpi));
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

void ToolSub::beginTool(const std::wstring& id, const wchar_t* titleKey)
{
	endTextInputMode();
	// 「颜色跟随」：换工具前把上一个工具实际在用的颜色写回初始颜色
	flushInitialColorLink();
	// 切工具要重建内容。先把属性栏藏起来，等 updatePosition 用新宽度/新锚点算好箭头再显示；
	// 否则窗口会先按旧 arrowX 和新尺寸画一帧 —— 箭头会短暂指着上一件工具，闪一下才归位。
	// isVisible 保持 true：宿主在 layoutTools 之前还会用 chromeVisible() 判断属性栏是否开着，
	// 这里不能让它误判成收起（否则选中标注的样式同步会被跳过）。
	if (isVisible) {
		hide();
		pendingShow_ = true;
	}
	flushRememberedSize();   // 换工具前把上一个工具的粗细/字号按「记忆工具样式」落盘
	endMultiStyle();
	closeFontPanel();
	closeColorPanel();
	closeNestedPanel();
	tip->hide();
	if (hoverTip_) hoverTip_->hideTip();
	win->setMainBarAnchorId(L"");   // 默认跟随当前工具（白板栏会再单独指定）
	if (embedded() && embedHost_) {
		// 双缓冲：新内容先建在一个隐藏层里，旧工具的面板继续显示；
		// 等这次重建全部完成（commitEmbedContent）再一次性换上，
		// 避免合成器抓到「旧控件已删、新控件还没排版」的空面板那一帧。
		auto* stage = embedHost_->makeChild<Ling::Node>();
		stage->setWidth(std::max(120.f, embedW_ - 4.f));
		stage->setFlexDirection(Ling::FlexDirection::Row);
		stage->setFlexWrap(Ling::Wrap::Wrap);
		stage->setAlignItems(Ling::Align::FlexStart);
		stage->setJustifyContent(Ling::Justify::SpaceBetween);
		stage->setPaddingLeft(0.f);
		stage->setPaddingRight(0.f);
		stage->hide();
		embedStage_ = stage;
		contentNode = stage;
	}
	else {
		contentNode->removeAllChildren();
	}
	// 右栏：属性栏最上方是当前工具的分组标题（形状 / 箭头 / 画笔 / 文字 …）
	if (embedded()) {
		const std::wstring title = titleKey ? std::wstring(titleKey) : (L"imageEdit.tool." + id);
		addEmbedSectionTitle(title.c_str());
	}
	colorTrigger = nullptr;
	colorTriggerRing = nullptr;
	colorTriggerSwatch = nullptr;
	fontTrigger = nullptr;
	fontFieldBox = nullptr;
	translateLangTrigger = nullptr;
	translateLangField = nullptr;
	fontSearchHint_ = nullptr;
	fontArrow_ = nullptr;
	fontArrowGuard_ = false;
	strokeBtn = nullptr;
	slider = nullptr;
	sliderValue = nullptr;
	sliderFill = nullptr;
	sidesFill = nullptr;
	markerOpacityFill = nullptr;
	cornerSlider = nullptr;
	sidesEmbedLabel = nullptr;
	customBtn = nullptr;
	diamondBtn = nullptr;
	dotEndBtn = nullptr;
	embedFrameText_ = nullptr;
	embedColorSwatch = nullptr;
	embedColorHex = nullptr;
	embedColorAlpha = nullptr;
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
	embedWmBox_ = nullptr;
	wmAngleSlider_ = nullptr;
	wmAngleValue_ = nullptr;
	wmAngleFill_ = nullptr;
	numberInput = nullptr;
	noTailBtn = nullptr;
	numberNoFillBtn_ = nullptr;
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
	patinaPlanBtns_.clear();
	patinaSizeSlider_ = nullptr;
	patinaSizeValue_ = nullptr;
	patinaSizeFill_ = nullptr;
	emojiTrigger = nullptr;
	embedEmojiBox_ = nullptr;
	embedEmojiScroll_ = nullptr;
	embedEmojiList_ = nullptr;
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
	penRoundBtn = nullptr;
	markerOpacityRow_ = nullptr;
	underBtn = nullptr;
	embedStrokeColorRow_ = nullptr;
	embedStrokeSwatch_ = nullptr;
	embedStrokeHex_ = nullptr;
	embedStrokeAlpha_ = nullptr;
	embedTextBox_ = nullptr;
	editingTextBound_ = false;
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
	// 「颜色跟随」开着时，各工具统一用「初始颜色」开局（不吃本会话按工具记的颜色）
	const bool colorLink = Setting::get() && Setting::get()->getToolColorLink();
	auto cit = colorLink ? colorIndexMem.end() : colorIndexMem.find(id);
	if (cit != colorIndexMem.end() && cit->second < colors.size()) {
		selectColorIndex = cit->second;
		colors[customColorIndex] = sessionCustomColor;
	}
	else {
		// 本次截图里还没用过这个工具 → 用「初始属性 > 初始颜色」
		applyInitialColor();
	}
}

// 「初始属性 > 初始颜色」：色板里有同色预设就选中它，否则写进自定义色位再选中。
// 这样属性栏色块显示的就是初始颜色本身，点开面板也能看到它被选中。
void ToolSub::applyInitialColor()
{
	auto* s = Setting::get();
	const UINT32 init = s ? s->getToolInitColor() : colors[customColorIndex];
	for (size_t i = 0; i < colors.size(); ++i) {
		if (i == (size_t)customColorIndex) continue;   // 自定义色位是"当前色"容器，不参与匹配
		if (colors[i] == init) { selectColorIndex = (UINT)i; return; }
	}
	sessionCustomColor = init;
	colors[customColorIndex] = init;
	selectColorIndex = (UINT)customColorIndex;
}

// 「颜色跟随」：截图中改过色后把色值写回初始颜色。
// 只跟色值不跟透明度（% 由初始颜色行的输入框单独设定），且值没变时不重复落盘。
void ToolSub::flushInitialColorLink()
{
	if (curToolId.empty() || !hasTools || selectColorIndex >= colors.size()) return;
	auto* s = Setting::get();
	if (!s || !s->getToolColorLink()) return;
	const UINT32 next = (colors[selectColorIndex] & 0xFFFFFF00u) | (s->getToolInitColor() & 0xFFu);
	if (next != s->getToolInitColor()) s->setToolInitColor(next);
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

void ToolSub::saveSessionToggles()
{
	if (!rememberToolStyle() || curToolId.empty()) return;
	SessionToggleState s;
	s.rectFill = isRectFill; s.rectDash = isRectDash;
	s.arrowDash = isArrowDash; s.arrowRound = isArrowRound; s.arrowEnd = arrowEnd;
	s.lineDash = isLineDash; s.lineRound = isLineRound;
	s.penDash = isPenDash; s.penRound = isPenRound;
	s.textBold = isTextBold; s.textItalic = isTextItalic;
	s.textUnderline = isTextUnderline; s.textStroke = isTextStroke;
	s.highlightBorder = isHighlightBorder; s.highlightEllipse = isHighlightEllipse;
	s.numberFill = isNumberFill; s.numberNoTail = isNumberNoTail;
	s.mosaicBlur = isMosaicBlur;
	s.cornerRadius = cornerRadius; s.lastCornerRadius = lastCornerRadius;
	toggleMem_[curToolId] = s;
}

void ToolSub::applySessionToggles(const std::wstring& toolId)
{
	if (!rememberToolStyle()) return;
	auto it = toggleMem_.find(toolId);
	if (it == toggleMem_.end()) return;
	const auto& s = it->second;
	if (toolId == ToolKey::Rect) {
		isRectFill = s.rectFill; isRectDash = s.rectDash;
		cornerRadius = std::clamp(s.cornerRadius, 0.f, 100.f);
		lastCornerRadius = std::clamp(s.lastCornerRadius, 0.f, 100.f);
	}
	else if (toolId == ToolKey::Arrow) {
		isArrowDash = s.arrowDash; isArrowRound = s.arrowRound; arrowEnd = s.arrowEnd;
	}
	else if (toolId == ToolKey::Line) {
		isLineDash = s.lineDash; isLineRound = s.lineRound;
	}
	else if (toolId == ToolKey::Pen) {
		isPenDash = s.penDash; isPenRound = s.penRound;
	}
	else if (toolId == ToolKey::Text) {
		isTextBold = s.textBold; isTextItalic = s.textItalic;
		isTextUnderline = s.textUnderline; isTextStroke = s.textStroke;
	}
	else if (toolId == ToolKey::Highlight) {
		isHighlightBorder = s.highlightBorder; isHighlightEllipse = s.highlightEllipse;
	}
	else if (toolId == ToolKey::Number) {
		isNumberFill = s.numberFill; isNumberNoTail = s.numberNoTail;
	}
	else if (toolId == ToolKey::Mosaic) {
		isMosaicBlur = s.mosaicBlur;
	}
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
		const int form = formRememberInt(ToolKey::Rect, DesignKey::Form, defaultForm);
		if (form >= 0 && form <= 3) {
			isEllipse = (form == 1);
			rectKind = (form == 2) ? PolygonShape : (form == 3) ? StarShape : RectShape;
		}
		const int sides = rememberInt(ToolKey::Rect, DesignKey::Sides, -1);
		if (sides >= 0) polygonSides = std::clamp(sides, 3, 20);
		const int pts = rememberInt(ToolKey::Rect, DesignKey::Points, -1);
		if (pts >= 0) starPoints = std::clamp(pts, 3, 20);
	}
	applySessionToggles(ToolKey::Rect);
	// 默认形态是多边形（2）/星形（3）时：它的按钮不会出现在属性栏里，
	// 主栏要额外放一条「边数/角数」滑条，否则没有入口调边数/角数。
	hasSidesSliderBar = (defaultForm == 2 || defaultForm == 3);
	if (isRectFill && isRectDash) isRectDash = false;
	if (embedded()) {
		// 右栏形状属性栏：8 张卡片（无颜色/透明度卡片）+ 线宽 + 边数·角数 + 圆角 + 颜色条
		initSize(8, false);
		buildEmbedRectCards();
		initSlider();
		initSidesSlider(rectKind == StarShape);
		initCornerSlider();
		initEmbedColorRow();
		updateEmbedFormRows();
		return;
	}
	initSize(6, true);   // 三个形态 | 填充 | 虚线 | 圆角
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
		bindTip(b, Lang::get(tipKey));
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
			// 右栏：边数/角数就是栏里的整行滑轨，不再弹二级气泡
			if (!embedded()) nestedPanel->openShapeSides(workAreaRect(), btn, star);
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
			bindTip(rectBtn, Lang::get(c.tipKey ? c.tipKey : L"tool.rectDefault"));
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
	makeRectStyleBtns();
	initColorTrigger();
	// 先挂「边数/角数」，再挂「粗细」：属性栏里从左到右是边数/角数 → 粗细
	if (embedded()) {
		// 右栏：边数/角数、圆角都是栏内整行滑轨（统一样式），按形态显隐
		initSidesSlider(rectKind == StarShape);
		initCornerSlider();
	}
	else if (hasSidesSliderBar) {
		initSidesSlider(defaultForm == 3);
	}
	initSlider();
	if (embedded()) updateEmbedFormRows();
}

// 右栏分组标题：与固定区的「尺寸 / 背景色」标题同一套字号与颜色。
// 间距写进标题块的高度里（上 14 + 文字 16 + 下 5），文字绝对定位：
// 不再依赖 flex margin 的叠加 —— 否则标题与下面第一项的间距会随兄弟项变化，
// 出现「一般工具 / 高亮 / 布局」三种不同的上间距。
void ToolSub::addEmbedSectionTitle(const wchar_t* textKey)
{
	// 标题块：14（上）+ 16（文字）+ 14（下），文字绝对定位；
	// 下面第一项不再带上 margin，所以「标题 → 内容」恒为 14
	const float rowW = std::max(120.f, embedW_ - 4.f);
	auto* block = contentNode->makeChild<Ling::Node>();
	block->setWidth(rowW);
	block->setHeight(44.f);
	auto* title = block->makeChild<Ling::Label>();
	title->setPositionType(Ling::Position::Absolute);
	title->setPosition(Ling::Edge::Left, 0.f);
	title->setPosition(Ling::Edge::Top, 14.f);
	title->setWidth(rowW);
	title->setHeight(16.f);
	title->setText(Lang::get(textKey));
	title->setFontSize(12.f);
	title->setColor(embedStyle_.sliderLabel);
}

// 右栏形状属性栏的 8 张卡片：5 个形态（矩形 = 都不选）+ 填充 / 虚线 / 圆角
void ToolSub::buildEmbedRectCards()
{
	auto mkForm = [this](const wchar_t* icon, const wchar_t* tipKey, bool ellipse, int kind) {
		auto* b = contentNode->makeChild<Ling::Button>();
		b->setText(icon);
		styleToolbarBtn(b);
		b->setFontFamily(Icon::Family);
		b->setFontSize(ToolbarTheme::iconSize);
		applyToggleStyle(b, ellipse ? isEllipse : (!isEllipse && rectKind == kind));
		bindTip(b, Lang::get(tipKey));
		b->onClick.add([this, ellipse, kind](Ling::Button*) {
			closeColorPanel();
			// 单击选中；再点同一个 = 取消，回到基础矩形
			const bool same = ellipse ? isEllipse : (!isEllipse && rectKind == kind);
			if (same) {
				isEllipse = false;
				rectKind = RectShape;
			}
			else {
				isEllipse = ellipse;
				rectKind = ellipse ? RectShape : kind;
			}
			refreshRectKindBtns();
			win->onToolStyleChanged();
			});
		return b;
	};
	ellipseBtn = mkForm(Icon::Ellipse, L"tool.ellipse", true, RectShape);
	polyBtn = mkForm(Icon::Polygon, L"tool.polygon", false, PolygonShape);
	starBtn = mkForm(Icon::Star, L"tool.star", false, StarShape);
	customBtn = mkForm(Icon::CustomShape, L"imageEdit.customShape", false, CustomShape);
	diamondBtn = mkForm(Icon::Diamond, L"imageEdit.diamond", false, DiamondShape);
	makeRectStyleBtns();   // 填充 / 虚线 / 圆角
}

// 右栏箭头属性栏的 8 张卡片：
// 线段 / 大箭头 / 趣味箭头 / 左右箭头 / 标记箭头 / 圆点箭头 / 虚线 / 圆头
void ToolSub::buildEmbedArrowCards()
{
	// 线段：临时开关（与箭头形态互斥，再点回到箭头）
	lineBtn = contentNode->makeChild<Ling::Button>();
	lineBtn->setText(Icon::Line);
	styleToolbarBtn(lineBtn);
	lineBtn->setFontFamily(Icon::Family);
	lineBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(lineBtn, isLine);
	bindTip(lineBtn, Lang::get(L"tool.lineDefault"));
	lineBtn->onClick.add([this](Ling::Button*) {
		isLine = !isLine;
		if (isLine) {
			lineKind = LineStraight;
			arrowEnd = 0;   // 线段与「圆点箭头」互斥
		}
		refreshArrowHeadBtns();
		win->onToolStyleChanged();
	});

	// 四种箭头形态：复用截图属性栏那套按钮（单击选中、再点回初始属性的默认款）
	makeArrowHeadBtn(Icon::ArrowBig, ArrowBig, L"tool.arrowBig");
	makeArrowHeadBtn(Icon::FunArrow, ArrowFun, L"tool.arrowFun");
	makeArrowHeadBtn(Icon::ArrowBoth, ArrowBoth, L"tool.arrowBoth");
	makeArrowHeadBtn(Icon::AnnotBoth, ArrowAnnot, L"tool.arrowAnnot");

	// 圆点箭头：与左右箭头同一条轴线，只是两端换成实心圆（不画箭头/端杆）
	dotEndBtn = contentNode->makeChild<Ling::Button>();
	dotEndBtn->setText(Icon::DotEnd);
	styleToolbarBtn(dotEndBtn);
	dotEndBtn->setFontFamily(Icon::Family);
	dotEndBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(dotEndBtn, !isLine && arrowEnd == 2);
	bindTip(dotEndBtn, Lang::get(L"imageEdit.dotArrow"));
	dotEndBtn->onClick.add([this](Ling::Button*) {
		const bool on = (arrowEnd != 2);
		arrowEnd = on ? 2 : 0;
		if (on) isLine = false;   // 圆点箭头是箭头形态，与线段互斥
		refreshArrowHeadBtns();
		win->onToolStyleChanged();
	});
	registerStyleToggle([this] { return arrowEnd == 2; }, [this] { arrowEnd = 0; });

	// 虚线 / 圆头
	arrowDashBtn = makeToggleBtn(Icon::Dash, &isArrowDash, L"tool.dash", L"dash");
	registerStyleToggle([this] { return isArrowDash; }, [this] { isArrowDash = false; });
	arrowRoundBtn = makeToggleBtn(Icon::RoundCap, &isArrowRound, L"tool.roundCap", L"round");
	registerStyleToggle([this] { return isArrowRound; }, [this] { isArrowRound = false; });

	refreshArrowHeadBtns();
}

// 右栏标注属性栏的 8 张卡片：
// 气泡 / 爆裂 / 角度 / 波浪线 / 错误 / 正确 / 虚线 / 圆头
void ToolSub::buildEmbedLineCards()
{
	// 默认形态是「尺寸」，它不在卡片里：再点已选中的卡片 = 回到尺寸
	constexpr int defaultLine = LineDimension;
	auto mkCard = [this](const wchar_t* icon, int kind, const wchar_t* tipKey) {
		auto* b = contentNode->makeChild<Ling::Button>();
		b->setText(icon);
		styleToolbarBtn(b);
		b->setFontFamily(Icon::Family);
		b->setFontSize(ToolbarTheme::iconSize);
		applyToggleStyle(b, lineKind == kind);
		bindTip(b, Lang::get(tipKey));
		b->onClick.add([this, kind](Ling::Button*) {
			lineKind = toggledForm(lineKind, kind, defaultLine);
			refreshLineKindBtns();
			updateEmbedFrameTextBox();
			win->onToolStyleChanged();
		});
		lineKindBtns.push_back({ b, kind });
		registerStyleToggle([this, kind] { return lineKind == kind; }, [this] {
			lineKind = defaultLine;
			updateEmbedFrameTextBox();
		});
		return b;
	};
	bubbleKindBtn = mkCard(Icon::Bubble, LineBubble, L"tool.bubble");
	mkCard(Icon::ExplosionCloud, LineBurst, L"tool.burst");
	angleKindBtn = mkCard(Icon::Angle, LineAngle, L"tool.angleAnnot");
	mkCard(Icon::Magnifier, LineMagnifier, L"tool.magnifier");
	waveKindBtn = mkCard(Icon::WaveLine, LineWave, L"tool.waveLine");
	mkCard(Icon::MarkCross, LineCross, L"imageEdit.markCross");
	mkCard(Icon::MarkCheck, LineCheck, L"imageEdit.markCheck");

	// 虚线 / 圆头
	arrowDashBtn = makeToggleBtn(Icon::Dash, &isLineDash, L"tool.dash", L"dash");
	registerStyleToggle([this] { return isLineDash; }, [this] { isLineDash = false; });
	arrowRoundBtn = makeToggleBtn(Icon::RoundCap, &isLineRound, L"tool.roundCap", L"round");
	registerStyleToggle([this] { return isLineRound; }, [this] { isLineRound = false; });

	refreshLineKindBtns();
}

// 右栏画笔属性栏的 4 张卡片：荧光笔 / 软笔 / 虚线 / 圆头
void ToolSub::buildEmbedPenCards()
{
	auto refresh = [this]() {
		if (markerBtn) applyToggleStyle(markerBtn, isPenMarker);
		if (softBtn) applyToggleStyle(softBtn, isPenSoft);
		if (dashBtn) applyToggleStyle(dashBtn, isPenDash);
		if (penRoundBtn) applyToggleStyle(penRoundBtn, isPenRound);
		updateDashAvailability();      // 荧光笔 / 软笔不支持虚线：虚线卡片置灰
		updateMarkerOpacityRow();      // 荧光笔开关联动「透明度」那一行
	};
	// 荧光笔 / 软笔：互斥形态；再点当前形态 = 回到常规画笔
	auto mkForm = [this, refresh](const wchar_t* icon, const wchar_t* tipKey, bool marker) {
		auto* b = contentNode->makeChild<Ling::Button>();
		b->setText(icon);
		styleToolbarBtn(b);
		b->setFontFamily(Icon::Family);
		b->setFontSize(ToolbarTheme::iconSize);
		applyToggleStyle(b, marker ? isPenMarker : isPenSoft);
		bindTip(b, Lang::get(tipKey));
		b->onClick.add([this, refresh, marker](Ling::Button*) {
			const bool same = marker ? isPenMarker : isPenSoft;
			if (same) {
				// 再点当前形态 = 回到常规画笔
				if (marker) applyPenMarkerState(false);
				else isPenSoft = false;
			}
			else if (marker) {
				// 荧光笔：互斥、按初始属性取默认不透明度（默认 30）—— 颜色条右边的 % 就是它
				applyPenMarkerState(true);
			}
			else {
				const bool wasMarker = isPenMarker;
				isPenFade = false;
				isPenSoft = true;
				isPenMarker = false;
				isPenDash = false;   // 软笔不支持虚线
				if (wasMarker) restorePenAlphaAfterMarker();   // 退出荧光笔：透明度复原
			}
			rememberOpacity(penMarkerOpacity);
			saveLastInt(ToolKey::Pen, DesignKey::Form, isPenMarker ? 3 : (isPenSoft ? 1 : 0));
			refresh();
			updateEmbedColorRow();
			win->onToolStyleChanged();
			});
		registerStyleToggle([this, marker] { return marker ? isPenMarker : isPenSoft; },
			[this] { isPenMarker = false; isPenSoft = false; });
		return b;
	};
	markerBtn = mkForm(Icon::Marker, L"tool.marker", true);
	softBtn = mkForm(Icon::SoftPen, L"tool.softPen", false);

	// 虚线：与荧光笔 / 软笔互斥（不支持时置灰，点了也不生效）
	dashBtn = contentNode->makeChild<Ling::Button>();
	dashBtn->setText(Icon::Dash);
	styleToolbarBtn(dashBtn);
	dashBtn->setFontFamily(Icon::Family);
	dashBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(dashBtn, isPenDash);
	bindTip(dashBtn, Lang::get(L"tool.dash"));
	dashBtn->onClick.add([this, refresh](Ling::Button*) {
		if (isPenMarker || isPenSoft) return;
		isPenDash = !isPenDash;
		if (isPenDash) isPenFade = false;
		refresh();
		win->onToolStyleChanged();
		});
	registerStyleToggle([this] { return isPenDash; }, [this] { isPenDash = false; });

	// 圆头：笔迹两端的收头形态（默认平头；荧光笔同样跟随这个开关）
	penRoundBtn = makeToggleBtn(Icon::RoundCap, &isPenRound, L"tool.roundCap", L"round");
	registerStyleToggle([this] { return isPenRound; }, [this] { isPenRound = false; });

	refresh();
}

// 右栏文字属性栏的 4 张卡片：加粗 / 倾斜 / 下划线 / 描边
void ToolSub::buildEmbedTextCards()
{
	boldBtn = makeToggleBtn(Icon::Bold, &isTextBold, L"tool.bold", L"bold");
	italicBtn = makeToggleBtn(Icon::Italic, &isTextItalic, L"tool.italic", L"italic");

	// 下划线：字库字形（U + 下划线），与加粗/倾斜同一套开关卡片
	underBtn = makeToggleBtn(Icon::Underline, &isTextUnderline, L"tool.underline", L"underline");
	registerStyleToggle([this] { return isTextUnderline; }, [this] { isTextUnderline = false; });

	// 描边：打开时颜色下面多出一行「描边颜色」
	strokeBtn = contentNode->makeChild<Ling::Button>();
	strokeBtn->setText(Icon::Stroke);
	styleToolbarBtn(strokeBtn);
	strokeBtn->setFontFamily(Icon::Family);
	strokeBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(strokeBtn, isTextStroke);
	bindTip(strokeBtn, Lang::get(L"tool.textStroke"));
	strokeBtn->onClick.add([this](Ling::Button*) {
		isTextStroke = !isTextStroke;
		updateTextStrokeControls();
		win->onToolStyleChanged();
		});
	registerStyleToggle([this] { return isTextStroke; }, [this] {
		isTextStroke = false;
		updateTextStrokeControls();
		});
}

// 右栏包浆属性栏的 4 张卡片：绿幕 + 三个水印位置（中下右 / 下右 / 右下）。
// 三个位置原来是二级面板里的一项，右栏直接铺成卡片，少一层点击。
void ToolSub::buildEmbedPatinaCards()
{
	makeToggleBtn(Icon::GreenScreen, &isPatinaGreen, L"tool.patinaGreen", L"green");
	struct Plan { int id; const wchar_t* icon; const wchar_t* tipKey; };
	const Plan plans[] = {
		{ 2, Icon::CornerMidBR, L"tool.patinaWmCB" },
		{ 1, Icon::CornerBR, L"tool.patinaWmBR" },
		{ 0, Icon::Right, L"tool.patinaWmRight" },
	};
	for (const auto& pl : plans) {
		auto* b = contentNode->makeChild<Ling::Button>();
		b->setText(pl.icon);
		styleToolbarBtn(b);
		b->setFontFamily(Icon::Family);
		b->setFontSize(ToolbarTheme::iconSize);
		applyToggleStyle(b, isPatinaWatermark && patinaPlan == pl.id);
		bindTip(b, Lang::get(pl.tipKey));
		const int plan = pl.id;
		b->onClick.add([this, plan](Ling::Button*) {
			// 再点当前位置 = 关掉包浆水印；点别的位置 = 打开并切过去
			if (isPatinaWatermark && patinaPlan == plan) isPatinaWatermark = false;
			else {
				isPatinaWatermark = true;
				patinaPlan = plan;
			}
			refreshPatinaBtns();
			win->onToolStyleChanged();
			});
		patinaPlanBtns_.push_back(b);
	}
}

// 包浆水印位置卡片（非内嵌时这一项是二级面板的触发卡，回落到那个按钮）
void ToolSub::refreshPatinaBtns()
{
	if (patinaPlanBtns_.empty()) {
		if (patinaWmBtn) applyToggleStyle(patinaWmBtn, isPatinaWatermark);
		return;
	}
	static constexpr int kPlans[3]{ 2, 1, 0 };   // 与 buildEmbedPatinaCards 的顺序一致
	for (size_t i = 0; i < patinaPlanBtns_.size() && i < 3; ++i)
		applyToggleStyle(patinaPlanBtns_[i], isPatinaWatermark && patinaPlan == kPlans[i]);
}

// 右栏包浆第二条滑条：水印大小（与二级栏同一量程 8–80）
void ToolSub::initEmbedPatinaSizeSlider()
{
	patinaWmSize = std::clamp(patinaWmSize, 8, 80);
	auto onChange = [this](float val) {
		if (syncingOpenControls_) return;
		patinaWmSize = std::clamp((int)std::lround(val), 8, 80);
		win->onToolStyleChanged();
		};
	Ling::Label* valueLabel{ nullptr };
	patinaSizeSlider_ = mountEmbedSlider(8.f, 80.f, (float)patinaWmSize, onChange,
		L"tool.patinaWmSize", sliderUnitText(), &valueLabel, &patinaSizeFill_);
	patinaSizeValue_ = valueLabel;
}

// 右栏水印第一条滑条：倾斜角度（0–360°，与二级栏同一量程）
void ToolSub::initEmbedWmAngleSlider()
{
	watermarkAngle = std::clamp(watermarkAngle, 0.f, 360.f);
	auto onChange = [this](float val) {
		if (syncingOpenControls_) return;
		watermarkAngle = std::clamp(val, 0.f, 360.f);
		win->onToolStyleChanged();
		};
	Ling::Label* valueLabel{ nullptr };
	wmAngleSlider_ = mountEmbedSlider(0.f, 360.f, watermarkAngle, onChange,
		L"imageEdit.angleLabel", L"\u00B0", &valueLabel, &wmAngleFill_);
	wmAngleValue_ = valueLabel;
}

// 右栏水印：202×90 输入框（内容就是平铺到画布上的水印文字）
void ToolSub::initEmbedWatermarkBox()
{
	const auto& st = embedStyle_;
	embedWmBox_ = contentNode->makeChild<Ling::TextBox>();
	embedWmBox_->setSize(std::max(120.f, embedW_ - 4.f), 90.f);
	embedWmBox_->setMargin(0.f, 0.f, 0.f, 10.f);
	embedWmBox_->setBg(Ling::Color(st.sliderTrack));
	embedWmBox_->setBorder(0.f, 0);
	embedWmBox_->setBorderRadius(8.f);
	embedWmBox_->setPadding(8.f, 8.f, 8.f, 8.f);
	embedWmBox_->setFontSize(12.f);
	embedWmBox_->setColor(Ling::Color(st.sliderText));
	embedWmBox_->setScrollBarVisible(false);
	embedWmBox_->setPlaceholder(Lang::get(L"imageEdit.textPlaceholder"));
	embedWmBox_->setPlaceholderColor(Ling::Color(st.sliderUnit));
	embedWmBox_->setText(watermarkText);
	embedWmBox_->onTextChanged.add([this](Ling::TextBox*, const std::wstring& val) {
		constexpr size_t kMaxChars{ 20 };   // 与截图属性栏一致
		const std::wstring t = val.size() > kMaxChars ? val.substr(0, kMaxChars) : val;
		if (t.size() != val.size() && embedWmBox_) {
			embedWmBox_->setText(t);
			return;
		}
		if (t == watermarkText) return;
		watermarkText = t;
		win->onToolStyleChanged();
		});
	// 点进输入框就确保输入法可用（与文字输入框同一套）
	embedWmBox_->onFocusChanged.add([this](Ling::TextBox*, bool focused) {
		if (focused && win) win->ensureTextInputIme();
		});
}

// 右栏文字：描边颜色 + 透明度（插在正常颜色下面，与颜色条同为 150 + 10 + 42）
void ToolSub::initEmbedStrokeColorRow()
{
	const auto& st = embedStyle_;
	const float rowW = std::max(120.f, embedW_ - 4.f);
	constexpr float rowH{ 28.f };
	constexpr float railW{ 150.f };
	constexpr float numGap{ 10.f };
	constexpr float numW{ 42.f };
	embedStrokeColorRow_ = contentNode->makeChild<Ling::Node>();
	embedStrokeColorRow_->setSize(rowW, rowH);
	embedStrokeColorRow_->setMargin(0.f, 0.f, 0.f, 10.f);

	auto* left = embedStrokeColorRow_->makeChild<Ling::Node>();
	left->setPositionType(Ling::Position::Absolute);
	left->setPosition(Ling::Edge::Left, 0.f);
	left->setPosition(Ling::Edge::Top, 0.f);
	left->setSize(railW, rowH);
	left->setBg(st.sliderTrack);
	left->setBorderRadius(6.f);

	// 只有色块可点：打开颜色面板；色号可直接编辑
	embedStrokeSwatch_ = left->makeChild<ColorSwatchCanvas>();
	embedStrokeSwatch_->setPositionType(Ling::Position::Absolute);
	embedStrokeSwatch_->setPosition(Ling::Edge::Left, 5.f);
	embedStrokeSwatch_->setPosition(Ling::Edge::Top, 5.f);
	embedStrokeSwatch_->setSize(18.f, 18.f);
	embedStrokeSwatch_->setBorderRadius(4.f);
	embedStrokeSwatch_->setBg(0xFFFFFFFF);

	auto* hit = left->makeChild<Ling::Button>();
	hit->setPositionType(Ling::Position::Absolute);
	hit->setPosition(Ling::Edge::Left, 5.f);
	hit->setPosition(Ling::Edge::Top, 5.f);
	hit->setSize(18.f, 18.f);
	hit->setBg(0);
	hit->setHoverBg(0);
	hit->setBorderRadius(4.f);
	hit->onClick.add([this, hit, railW](Ling::Button*) {
		// 图片编辑器：用宿主的自绘取色窗；截图属性栏仍锚到描边色块下方开旧面板
		if (embedColorPickerHandler) {
			embedColorPickerHandler(true, hit);
			return;
		}
		// 颜色面板挂在描边色块下方（与截图侧描边色块的交互一致）
		const POINT org = panelScreenOrigin();
		const float cx = (float)org.x + railW * 0.5f;
		const float bottom = (float)org.y + (embedStrokeColorRow_ ? embedStrokeColorRow_->y + embedStrokeColorRow_->h : 0.f);
		openStrokeColorPanel(cx, bottom, panelScreenRect());
		});

	// 描边色号：可直接编辑
	embedStrokeHex_ = left->makeChild<Ling::TextBox>();
	embedStrokeHex_->setPositionType(Ling::Position::Absolute);
	embedStrokeHex_->setPosition(Ling::Edge::Left, 29.f);
	embedStrokeHex_->setPosition(Ling::Edge::Top, 0.f);
	embedStrokeHex_->setSize(100.f, rowH);
	embedStrokeHex_->setBg(0);
	embedStrokeHex_->setPadding(0.f);
	embedStrokeHex_->setSingleLine(true);
	embedStrokeHex_->setVerticalCenter(true);
	embedStrokeHex_->setFontSize(12.f);
	embedStrokeHex_->setColor(st.sliderText);
	embedStrokeHex_->onTextChanged.add([this](Ling::TextBox*, const std::wstring& t) {
		if (updatingEmbedStroke_) return;
		uint32_t v = 0;
		if (!parseHex6Color(t, v)) return;
		const UINT32 rgba = (v << 8) | 0xFFu;
		const UINT32 cur = (strokeColorIndex < colors.size()) ? colors[strokeColorIndex] : 0xFFFFFFFFu;
		if (rgba == cur) return;
		selectStrokeColorByValue(rgba);
		updateEmbedStrokeColorRow();
		notifyStyleChanged();
		});
	embedStrokeHex_->onFocusChanged.add([this](Ling::TextBox*, bool focused) {
		if (!focused) updateEmbedStrokeColorRow();
		});

	// 描边自己的颜色透明度：只作用于描边色，与文字颜色的 % 相乘
	auto* numBox = embedStrokeColorRow_->makeChild<Ling::Node>();
	numBox->setPositionType(Ling::Position::Absolute);
	numBox->setPosition(Ling::Edge::Left, railW + numGap);
	numBox->setPosition(Ling::Edge::Top, 0.f);
	numBox->setSize(numW, rowH);
	numBox->setBg(st.sliderTrack);
	numBox->setBorderRadius(6.f);

	embedStrokeAlpha_ = numBox->makeChild<Ling::TextBox>();
	embedStrokeAlpha_->setPositionType(Ling::Position::Absolute);
	embedStrokeAlpha_->setPosition(Ling::Edge::Left, 5.f);
	embedStrokeAlpha_->setPosition(Ling::Edge::Top, 0.f);
	embedStrokeAlpha_->setSize(22.f, 28.f);
	embedStrokeAlpha_->setBg(0);
	embedStrokeAlpha_->setPadding(0.f);
	embedStrokeAlpha_->setSingleLine(true);
	embedStrokeAlpha_->setVerticalCenter(true);
	embedStrokeAlpha_->setColor(st.sliderText);
	embedStrokeAlpha_->setFontSize(12.f);
	embedStrokeAlpha_->onTextChanged.add([this](Ling::TextBox*, const std::wstring& t) {
		if (updatingEmbedStroke_) return;
		const int p = std::clamp(_wtoi(t.c_str()), 10, 100);
		if (p == textStrokeOpacity) return;
		textStrokeOpacity = p;
		updateEmbedStrokeColorRow();
		if (nestedPanel && nestedPanel->kind() == ToolNestedPanel::Kind::TextStroke)
			nestedPanel->refreshTextStrokeSwatch();
		notifyStyleChanged();
		});

	auto* unit = numBox->makeChild<Ling::Label>();
	unit->setPositionType(Ling::Position::Absolute);
	unit->setPosition(Ling::Edge::Right, 2.f);
	unit->setPosition(Ling::Edge::Top, 7.f);
	unit->setSize(12.f, 14.f);
	unit->setText(L"%");
	unit->setFontSize(10.f);
	unit->setJustifyContent(Ling::Justify::End);
	unit->setColor(st.sliderUnit);

	updateEmbedStrokeColorRow();
}

void ToolSub::updateEmbedStrokeColorRow()
{
	if (embedStrokeColorRow_) {
		if (isTextStroke) embedStrokeColorRow_->show();
		else embedStrokeColorRow_->hide();
	}
	if (embedStrokeAlpha_ && !embedStrokeAlpha_->isFocused()) {
		updatingEmbedStroke_ = true;
		embedStrokeAlpha_->setText(std::to_wstring(std::clamp(textStrokeOpacity, 10, 100)));
		updatingEmbedStroke_ = false;
	}
	if (!embedStrokeSwatch_ && !embedStrokeHex_) return;
	const UINT32 c = (strokeColorIndex < colors.size()) ? colors[strokeColorIndex] : 0xFFFFFFFFu;
	if (embedStrokeHex_ && !embedStrokeHex_->isFocused()) {
		wchar_t buf[16]{};
		swprintf_s(buf, L"#%06X", (unsigned)((c >> 8) & 0xFFFFFF));
		updatingEmbedStroke_ = true;
		embedStrokeHex_->setText(buf);
		updatingEmbedStroke_ = false;
	}
	if (embedStrokeSwatch_) {
		embedStrokeSwatch_->setBg(getTextStrokeColorDisplayValue());
		embedStrokeSwatch_->setBorder(0.f, 0);
	}
}

// 右栏文字：220×100 输入框（框内文字 = 下一次落笔的文字）
void ToolSub::initEmbedTextBox()
{
	const auto& st = embedStyle_;
	embedTextBox_ = contentNode->makeChild<Ling::TextBox>();
	embedTextBox_->setSize(std::max(120.f, embedW_ - 4.f), 100.f);
	embedTextBox_->setMargin(0.f, 0.f, 0.f, 10.f);
	embedTextBox_->setBg(Ling::Color(st.sliderTrack));
	embedTextBox_->setBorder(0.f, 0);
	embedTextBox_->setBorderRadius(8.f);
	embedTextBox_->setPadding(8.f, 8.f, 8.f, 8.f);
	embedTextBox_->setFontSize(12.f);
	embedTextBox_->setColor(Ling::Color(st.sliderText));
	embedTextBox_->setScrollBarVisible(false);
	embedTextBox_->setPlaceholder(Lang::get(L"imageEdit.textPlaceholder"));
	embedTextBox_->setPlaceholderColor(Ling::Color(st.sliderUnit));
	// 没有正在编辑的文字时不出现：只有画布上单击落下了插入符，它才作为那条文字的
	// 输入框出现（见 bindEditingText）；它不是"下一次落笔的默认文字"
	embedTextBox_->setReadOnly(true);
	embedTextBox_->hide();
	embedTextBox_->onTextChanged.add([this](Ling::TextBox*, const std::wstring& val) {
		if (updatingEmbedText_) return;
		// 输入框就是正在编辑的那条文字：直接在画布上的文字里改
		if (editingTextBound_ && win) win->applyEditingTextFromPanel(val);
	});
	// 点进输入框就确保输入法可用（图片编辑器窗口常驻输入法，否则只能打英文）
	embedTextBox_->onFocusChanged.add([this](Ling::TextBox*, bool focused) {
		if (focused && win) win->ensureTextInputIme();
	});
}

// 画布上的文字编辑会话 → 右栏输入框：内容和可编辑状态跟着走（结束时恢复只读）
void ToolSub::bindEditingText(bool editing, const std::wstring& text)
{
	// 文字工具：输入框只在画布上落下插入符之后才出现（不是"下一次落笔的默认文字"）
	if (embedTextBox_) {
		editingTextBound_ = editing;
		if (embedTextBox_->isReadOnly() != !editing) embedTextBox_->setReadOnly(!editing);
		if (editing) {
			embedTextBox_->show();
		}
		else {
			if (embedTextBox_->isFocused()) embedTextBox_->blur();
			embedTextBox_->hide();
		}
		if (embedTextBox_->getText() == text) return;
		// 框里的文字与画布一致时不再回写：否则每次按键都会把插入符重置到末尾
		updatingEmbedText_ = true;
		embedTextBox_->setText(text);
		updatingEmbedText_ = false;
		return;
	}
	// 气泡 / 爆裂：输入框一直在（也能先填下一次的文字），编辑中改的就是画布上那条
	if (embedFrameText_) {
		editingTextBound_ = editing;
		if (!editing || !embedFrameText_) return;
		lineFrameText = text;
		if (embedFrameText_->getText() == text) return;
		updatingEmbedText_ = true;
		embedFrameText_->setText(text);
		updatingEmbedText_ = false;
	}
}
void ToolSub::initEmbedFrameTextBox()
{
	const auto& st = embedStyle_;
	embedFrameText_ = contentNode->makeChild<Ling::TextBox>();
	embedFrameText_->setSize(std::max(120.f, embedW_ - 4.f), 90.f);
	embedFrameText_->setMargin(0.f, 0.f, 0.f, 10.f);
	embedFrameText_->setBg(Ling::Color(st.sliderTrack));
	embedFrameText_->setBorder(0.f, 0);
	embedFrameText_->setBorderRadius(8.f);
	embedFrameText_->setPadding(8.f, 8.f, 8.f, 8.f);
	embedFrameText_->setFontSize(12.f);
	embedFrameText_->setColor(Ling::Color(st.sliderText));
	embedFrameText_->setScrollBarVisible(false);
	embedFrameText_->setPlaceholder(Lang::get(L"imageEdit.textPlaceholder"));
	embedFrameText_->setPlaceholderColor(Ling::Color(st.sliderUnit));
	embedFrameText_->setText(lineFrameText);
	embedFrameText_->onTextChanged.add([this](Ling::TextBox*, const std::wstring& val) {
		if (updatingFrameText_ || updatingEmbedText_) return;
		lineFrameText = val;
		// 编辑中：这个框就是画布上那条气泡/爆裂文字的输入框（统一逻辑，与文字工具一致）
		if (editingTextBound_ && win) {
			win->applyEditingTextFromPanel(val);
			return;
		}
		win->onToolStyleChanged();
	});
	// 点进输入框就确保输入法可用（图片编辑器窗口常驻输入法，否则只能打英文）
	embedFrameText_->onFocusChanged.add([this](Ling::TextBox*, bool focused) {
		if (focused && win) win->ensureTextInputIme();
	});
}

void ToolSub::updateEmbedFrameTextBox()
{
	if (!embedFrameText_) return;
	const bool on = (lineKind == LineBubble || lineKind == LineBurst);
	if (on) embedFrameText_->show();
	else embedFrameText_->hide();
	if (on && embedFrameText_->getText() != lineFrameText) {
		updatingFrameText_ = true;
		embedFrameText_->setText(lineFrameText);
		updatingFrameText_ = false;
	}
}

void ToolSub::refreshRectKindBtns()
{
	if (ellipseBtn) applyToggleStyle(ellipseBtn, isEllipse);
	if (rectBtn) applyToggleStyle(rectBtn, !isEllipse && rectKind == RectShape);
	if (polyBtn) applyToggleStyle(polyBtn, rectKind == PolygonShape && !isEllipse);
	if (starBtn) applyToggleStyle(starBtn, rectKind == StarShape && !isEllipse);
	if (customBtn) applyToggleStyle(customBtn, rectKind == CustomShape && !isEllipse);
	if (diamondBtn) applyToggleStyle(diamondBtn, rectKind == DiamondShape && !isEllipse);
	refreshRoundBtnStyle();
	refreshSidesSliderStyle();   // 切到不支持边数/角数的形态时，主栏滑条置灰
	updateEmbedFormRows();       // 右栏：边数/角数、圆角两条滑轨跟着形态显隐
}

// 圆角按钮：椭圆/自定义形状没有圆角 → 置灰（点了也不响应）；矩形/多边形/星形按是否开着圆角高亮
void ToolSub::refreshRoundBtnStyle()
{
	if (!roundBtn) return;
	if (isEllipse || rectKind == CustomShape) {
		grayBtn(roundBtn);
		if (embedded()) updateEmbedFormRows();
		return;
	}
	applyToggleStyle(roundBtn, cornerRadius > 0.f);
	// 右栏：圆角滑条跟着「圆角」卡片的开/关显隐
	if (embedded()) updateEmbedFormRows();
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
	const bool fresh = (curToolId != L"arrow" || !hasTools);
	beginTool(L"arrow");
	if (rememberToolStyle()) {
		if (auto it = opacityMem_.find(curToolId); it != opacityMem_.end())
			rectOpacity = std::clamp(it->second, 10, 100);
	}
	isArrowFill = true;
	isLine = false;   // 默认画箭头；需要线段时点属性栏的「线段」临时开关
	if (arrowHead < ArrowDefault || arrowHead > ArrowFun) arrowHead = ArrowDefault;
	// 初始属性（外观 > 工具栏外观）：存过默认形态就优先用它；
	// 开启「记忆工具样式」时，上次实际用过的箭头形态优先
	arrowHead = std::clamp(formRememberInt(ToolKey::Arrow, DesignKey::Head, arrowHead),
		(int)ArrowDefault, (int)ArrowFun);
	if (fresh) applySessionToggles(ToolKey::Arrow);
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
	if (embedded()) {
		// 右栏箭头属性栏：8 张卡片（线段/大箭头/趣味箭头/左右箭头/标记箭头/圆点箭头/虚线/圆头）
		initSize(8, false);
		buildEmbedArrowCards();
		initSlider();
		initEmbedColorRow();
		return;
	}
	initSize(7, true); // 4 个箭头样式 + 线段 + 虚线 + 圆头，再加色块与滑条
	// 线段：临时开关（与箭头样式互斥；切走工具后回到箭头）
	lineBtn = contentNode->makeChild<Ling::Button>();
	lineBtn->setText(Icon::Line);
	styleToolbarBtn(lineBtn);
	lineBtn->setFontFamily(Icon::Family);
	lineBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(lineBtn, isLine);
	bindTip(lineBtn, Lang::get(L"tool.lineDefault"));
	lineBtn->onClick.add([this](Ling::Button*) {
		isLine = !isLine;
		if (isLine) {
			lineKind = LineStraight;
			arrowEnd = 0;   // 线段与「圆点箭头」互斥
		}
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
		grayBtn(dashBtn);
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
		// 颜色透明度是临时值：先记住打开前的，退出荧光笔时还原
		penAlphaBeforeMarker = penMarkerOpacity;
		penMarkerOpacity = 30;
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
		// 退出荧光笔：颜色透明度复原成打开荧光笔之前的值
		restorePenAlphaAfterMarker();
	}
	updateDashAvailability();
}

// 退出荧光笔：把「颜色透明度」还原成打开荧光笔之前的值
void ToolSub::restorePenAlphaAfterMarker()
{
	penMarkerOpacity = (penAlphaBeforeMarker >= 10 && penAlphaBeforeMarker <= 100)
		? penAlphaBeforeMarker : 100;
	penAlphaBeforeMarker = 100;
	rememberOpacity(penMarkerOpacity);
}

void ToolSub::showLineTools(int forceKind)
{
	const bool fresh = (curToolId != L"line" || !hasTools);
	// 标注 = 只有轴线：形态（尺寸 / 气泡 / 爆裂 / 角度 / 波浪线 / 叉 / 勾）+ 虚线 / 圆头 / 颜色 / 粗细。
	// 它是独立工具组（id = line）：线型、线宽、颜色记忆与「箭头」互不影响。
	beginTool(L"line", L"imageEdit.panelAnnot");
	if (rememberToolStyle()) {
		if (auto it = opacityMem_.find(curToolId); it != opacityMem_.end())
			rectOpacity = std::clamp(it->second, 10, 100);
	}
	isArrowFill = true;
	loadStrokeSlider(L"line");
	// 初始属性：标注默认形态是「尺寸」；旧配置里的 0（直线）按尺寸处理。
	// defaultLine 只认初始属性（决定工具栏图标、属性栏顺序、属性栏里不重复的那款）；
	// 记忆只决定打开工具时默认选中哪一个形态。
	int defaultLine = LineDimension;
	{
		const int d = designInt(ToolKey::Line, DesignKey::Form, LineDimension);
		if (d == LineBubble || d == LineBurst || d == LineAngle || d == LineWave || d == LineDimension
			|| d == LineMagnifier)
			defaultLine = d;
	}
	lineKind = defaultLine;
	if (forceKind >= 0) {
		// 独立「尺寸」主按钮：形态固定为尺寸，不受上次记忆影响
		lineKind = forceKind;
		defaultLine = forceKind;
	}
	else {
		const int form = formRememberInt(ToolKey::Line, DesignKey::Form, defaultLine);
		if (form == LineBubble || form == LineBurst || form == LineAngle
			|| form == LineWave || form == LineDimension || form == LineMagnifier) {
			lineKind = form;
		}
		const int lw = designInt(ToolKey::Line, DesignKey::Width, -1);
		if (lw >= 0 && !rememberToolStyle()) sliderVal = std::clamp((float)lw, sliderMin, sliderMax);
	}
	if (fresh) applySessionToggles(ToolKey::Line);
	if (embedded()) {
		// 右栏标注属性栏：9 张卡片（气泡/爆裂/放大镜/角度/波浪线/错误/正确/虚线/圆头）
		initSize(9, false);
		buildEmbedLineCards();
		initSlider();
		initEmbedColorRow();
		initEmbedFrameTextBox();
		updateEmbedFrameTextBox();
		return;
	}
	initSize(7, true);   // 5 个非默认形态 + 虚线 + 圆头，再加色块与滑条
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
		bindTip(b, Lang::get(tipKey));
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
	arrowDashBtn = makeToggleBtn(Icon::Dash, &isLineDash, L"tool.dash", L"dash");
	registerStyleToggle([this] { return isLineDash; }, [this] { isLineDash = false; });
	arrowRoundBtn = makeToggleBtn(Icon::RoundCap, &isLineRound, L"tool.roundCap", L"round");
	registerStyleToggle([this] { return isLineRound; }, [this] { isLineRound = false; });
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
	// 右栏：输入框只在气泡 / 爆裂时出现，并回填该类标注自己的文字
	if (embedded()) updateEmbedFrameTextBox();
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
			const int form = formRememberInt(ToolKey::Pen, DesignKey::Form, designForm);
			const int f = (form >= 0 && form <= 3) ? form : 0;
			isPenMarker = (f == 3);
			isPenSoft = (f == 1);
			isPenDash = (f == 2);
		}
	}
	if (fresh) applySessionToggles(ToolKey::Pen);
	if (isPenSoft && isPenDash) isPenDash = false;
	if (isPenFade && (isPenSoft || isPenDash)) {
		isPenSoft = false;
		isPenDash = false;
	}
	if (embedded()) {
		// 右栏画笔属性栏：4 张卡片（荧光笔 / 软笔 / 虚线 / 圆头）+ 线宽 + 颜色。
		// 画笔的透明度不用单开一行：颜色条右边那个 % 就是「颜色透明度」，
		// 荧光笔打开时它自动落到 30（见 buildEmbedPenCards）
		initSize(isPenFade ? 0 : 4, false);
		buildEmbedPenCards();
		initSlider();               // 线宽
		initEmbedColorRow();        // 颜色（含颜色透明度 %）
		return;
	}
	// 渐隐画笔属性栏只有「颜色 + 粗细滑条 + 数值」；渐隐画笔是全屏画布的
	// 专属工具，截图/贴图工具栏不再提供入口，所以画笔属性栏也不放渐隐开关。
	// 荧光笔的透明度统一走颜色面板里的颜色透明度，不再单独放一条滑条。
	hasMarkerOpacityBar = false;
	// 图标槽：非默认形态（2 个）+ 虚线 + 圆头
	initSize(isPenFade ? 0 : 4, true);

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
		const bool wasMarker = isPenMarker;
		isPenMarker = false;
		isPenSoft = (defaultPen == 1);
		if (wasMarker) restorePenAlphaAfterMarker();   // 退出荧光笔：颜色透明度复原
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
			bindTip(markerBtn, Lang::get(c.tipKey ? c.tipKey : L"tool.marker"));
			markerBtn->onClick.add([this, refreshPenForms, savePenForm](Ling::Button*) {
				if (isPenMarker) applyPenMarkerState(false);
				else applyPenMarkerState(true);
				closeColorPopup();
				refreshPenForms();
				updateDashAvailability();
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
			bindTip(softBtn, Lang::get(c.tipKey ? c.tipKey : L"tool.softPen"));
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
			bindTip(penBaseBtn, Lang::get(c.tipKey ? c.tipKey : L"tool.penDefault"));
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
	bindTip(dashBtn, Lang::get(L"tool.dash"));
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
	// 圆头：笔迹两端的收头（默认平头；荧光笔 / 软笔同样跟随）
	penRoundBtn = makeToggleBtn(Icon::RoundCap, &isPenRound, L"tool.roundCap", L"round");
	registerStyleToggle([this] { return isPenRound; }, [this] { isPenRound = false; });
	updateDashAvailability();
	}   // !isPenFade

	initColorTrigger();
	initSlider();
}

void ToolSub::showNumberTools()
{
	// 同一栏因点击重建时不要再套用初始属性，否则刚选的样式会被默认形态顶回去
	const bool fresh = (curToolId != L"number" || !hasTools);
	beginTool(L"number");
	if (rememberToolStyle()) {
		if (auto it = opacityMem_.find(curToolId); it != opacityMem_.end())
			rectOpacity = std::clamp(it->second, 10, 100);
	}
	// 重新打开工具才回到"填充"；同一栏里切形态重建时保留用户刚选的「取消填充」状态
	if (fresh) isNumberFill = true;
	// 初始属性：默认序号类型（0 数字 / 1 字母 / 2 Emoji）。
	// defaultNum 只认初始属性（决定工具栏图标、属性栏顺序、属性栏里不重复的那款）；
	// 「记忆工具样式」只决定打开工具时默认选中哪一种。
	int defaultNum = NumberDigit;
	{
		const int form = designInt(ToolKey::Number, DesignKey::Form, NumberDigit);
		if (form >= NumberDigit && form <= NumberEmoji) defaultNum = form;
	}
	if (fresh) {
		const int last = formRememberInt(ToolKey::Number, DesignKey::Form, defaultNum);
		numberStyle = (last >= NumberDigit && last <= NumberEmoji) ? last : defaultNum;
	}
	if (numberStyle < NumberDigit || numberStyle > NumberEmoji) numberStyle = NumberDigit;
	if (serialEmoji.empty()) serialEmoji = SerialEmoji::Default;
	if (fresh) applySessionToggles(ToolKey::Number);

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
	}
	else {
		loadStrokeSlider(L"number");
	}
	if (embedded()) {
		// 右栏序号属性栏：4 张卡片（字母序号 / Emoji / 停用填充 / 关闭尾巴）+「序号大小」滑条；
		// Emoji 形态下面接 202×180 的内嵌表情选择框，其它形态是颜色条 +「当前序号」一行
		initSize(4, false);
		buildEmbedNumberCards();
		initSlider();          // 序号大小 / 表情大小
		if (emojiMode) {
			initEmbedEmojiGrid();
		}
		else {
			initEmbedColorRow();        // 颜色（含颜色透明度 %）
			initEmbedNumberValueRow();  // 最下面：上一个 / 当前序号 / 下一个
		}
		return;
	}
	if (emojiMode) {
		initSize(5, false); // 字母 / Emoji开关 / 当前表情 / 停用填充 / 停用尾巴
	}
	else {
		// 字母序号右边带「当前序号」输入框 + 「停用填充 / 停用尾巴」开关：都要算进属性栏宽度
		const float inputW = measureNumberInputW(numberInputDisplay());
		initSize(4, true, false, inputW + 8.f);
	}
	makeNumberStyleBtns();
	if (!emojiMode) initColorTrigger();
	initSlider();
}

void ToolSub::showTextTools()
{
	const bool newBar = (curToolId != L"text" || !hasTools);
	beginTool(L"text");
	if (rememberToolStyle()) {
		if (auto it = opacityMem_.find(curToolId); it != opacityMem_.end())
			rectOpacity = std::clamp(it->second, 10, 100);
	}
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
		textStrokeOpacity = 100;
		strokeColorIndex = 5;   // 默认白色
	}
	if (newBar) applySessionToggles(ToolKey::Text);
	// 字体保持「未指定」时沿用 D2D 默认字体（与改动前一致），字体框只是显示默认族名
	// 属性栏一出现就把字体清单枚举一次：否则字体框先显示英文族名，
	// 要等用户点开下拉后才变成「微软雅黑」。清单会缓存，后续零成本。
	SystemFonts::list();
	if (embedded()) {
		// 右栏文字属性栏：4 张卡片（加粗 / 倾斜 / 下划线 / 描边）+「字号」滑条
		// + 颜色 + 字体 + 文字输入框；打开描边时，颜色下面多出一行「描边颜色」
		initSize(4, false);
		buildEmbedTextCards();
		initSlider();               // 字号（beginTool 已按 text 的 fontSize 量程装好）
		initEmbedColorRow();        // 文字颜色（含颜色透明度 %）
		initEmbedStrokeColorRow();  // 描边颜色（随描边开关显隐）
		initFontTrigger();          // 字体下拉（整行）
		initEmbedTextBox();         // 220×100 输入框：下一次落笔的文字
		return;
	}
	// 字体框比图标宽：额外宽度在 initSize 里单独加（refreshSize 也走同一份 sizeExtraW）
	// 卡片：加粗 / 倾斜 / 下划线 / 描边
	initSize(4, true, false, kFontFieldSlotW);
	boldBtn = makeToggleBtn(Icon::Bold, &isTextBold, L"tool.bold", L"bold");
	italicBtn = makeToggleBtn(Icon::Italic, &isTextItalic, L"tool.italic", L"italic");
	// 下划线：与加粗/倾斜同一套开关卡片
	underBtn = makeToggleBtn(Icon::Underline, &isTextUnderline, L"tool.underline", L"underline");
	registerStyleToggle([this] { return isTextUnderline; }, [this] { isTextUnderline = false; });
	// 描边按钮自己处理切换：开启时弹出二级属性栏，关闭时收起来。
	// 不能拆成 makeToggleBtn + 第二个 onClick —— 事件触发顺序不保证，面板会时开时不开。
	strokeBtn = contentNode->makeChild<Ling::Button>();
	strokeBtn->setText(Icon::Stroke);
	styleToolbarBtn(strokeBtn);
	strokeBtn->setFontFamily(Icon::Family);
	strokeBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(strokeBtn, isTextStroke);
	bindTip(strokeBtn, Lang::get(L"tool.textStroke"));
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
	// 字体框放在色值左侧
	initFontTrigger();
	initColorTrigger();
	initSlider();
	updateTextStrokeControls();
}

void ToolSub::showMosaicTools()
{
	const bool fresh = (curToolId != L"mosaic" || !hasTools);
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
	if (fresh) applySessionToggles(ToolKey::Mosaic);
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
			bindTip(overlayBtn, Lang::get(c.tipKey ? c.tipKey : L"tool.mosaic"));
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

void ToolSub::showInvertTools()
{
	// 反色没有可调属性：只切换工具与图标，不弹属性栏；像马赛克一样拖选范围。
	hideTools();
	curToolId = L"invert";
	curSliderKey.clear();
}

void ToolSub::showTranslateTools()
{
	if (curToolId == L"translate" && hasTools) {
		refreshTranslateLangTrigger();
		return;
	}
	beginTool(L"translate");
	win->setMainBarAnchorId(L"translate");
	curSliderKey.clear();
	// 只有一颗目标语言下拉：与文字字体框同宽同高，宽度按同一套公式算出。
	initSize(0, false, true, kFontFieldSlotW - PropSlider::rowLogicW());
	initTranslateLangTrigger();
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
	if (embedded()) {
		// 右栏：绿幕 + 三个水印位置共 4 张卡片，下面「强度」「大小」两条滑条
		initSize(4, false, true);
		buildEmbedPatinaCards();
		initSlider();
		initEmbedPatinaSizeSlider();
		return;
	}
	initSize(2, false, true);
	makeToggleBtn(Icon::GreenScreen, &isPatinaGreen, L"tool.patinaGreen", L"green");
	patinaWmBtn = contentNode->makeChild<Ling::Button>();
	patinaWmBtn->setText(Icon::PatinaWatermark);
	styleToolbarBtn(patinaWmBtn);
	patinaWmBtn->setFontFamily(Icon::Family);
	patinaWmBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(patinaWmBtn, isPatinaWatermark);
	bindTip(patinaWmBtn, Lang::get(L"tool.patinaWm"));
	patinaWmBtn->onClick.add([this](Ling::Button*) {
		closeColorPanel();
		nestedPanel->openPatinaWm(workAreaRect(), patinaWmBtn);
	});
	initSlider();
}

void ToolSub::showWatermarkTools()
{
	beginTool(L"watermark");
	// 截图属性栏的水印输入是单行：历史配置里可能残留换行，读入时先压成一行。
	// 图片编辑器右栏是自适应换行的多行输入，保留用户输入的换行。
	if (!embedded()) {
		watermarkText.erase(std::remove_if(watermarkText.begin(), watermarkText.end(),
			[](wchar_t c) { return c == L'\r' || c == L'\n'; }), watermarkText.end());
	}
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
		auto layout = Ling::D2D::get()->makeTextLayout(sample, DpiUtil::px(12.f, dpi));
		float tw = 0.f;
		if (layout) {
			DWRITE_TEXT_METRICS m{};
			layout->GetMetrics(&m);
			tw = DpiUtil::fromPx(m.widthIncludingTrailingWhitespace, dpi);
		}
		// 右栏嵌入：输入框不能超出 202 宽的行
		const float cap = embedded() ? std::max(wmInputMinW, embedW_ - 4.f) : wmInputMaxW;
		return std::clamp(tw + 16.f, wmInputMinW, cap);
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
	if (embedded()) {
		// 右栏水印属性栏：没有卡片图标 —— 只有「角度」「大小」两条滑条 + 颜色 + 字体
		// + 202×90 水印输入框
		SystemFonts::list();
		initSize(0, false, true);
		initEmbedWmAngleSlider();
		initSlider();               // 大小（beginTool 已按 watermark 的 fontSize 量程装好）
		initEmbedColorRow();        // 颜色（右边 % 即水印不透明度）
		initFontTrigger();          // 字体下拉（整行）
		initEmbedWatermarkBox();    // 202×90 水印文字
		return;
	}
	initSize(1, true, true, wmInputW + marginH * 2.f);

	angleBtn = contentNode->makeChild<Ling::Button>();
	angleBtn->setText(Icon::Angle);
	styleToolbarBtn(angleBtn);
	angleBtn->setFontFamily(Icon::Family);
	angleBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(angleBtn, false);
	bindTip(angleBtn, Lang::get(L"tool.wmAngle"));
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
	bindTip(wmOpacityBtn, Lang::get(L"tool.opacity"));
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
	// 与序号输入框一致：点进输入框即持续编辑，鼠标移出属性栏不退出，
	// 由点画布 / 右键 / 点工具栏显式结束。
	wmTextBox->setKeepFocusOnWindowBlur(true);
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
	if (rememberToolStyle()) {
		if (auto it = opacityMem_.find(curToolId); it != opacityMem_.end())
			rectOpacity = std::clamp(it->second, 10, 100);
	}
	// 初始属性：0 矩形 / 1 椭圆；边框开关单独存
	int defaultHi = 0;
	{
		const int form = designInt(ToolKey::Highlight, DesignKey::Form, -1);
		if (form >= 0) defaultHi = (form == 1) ? 1 : 0;
		// 记忆工具样式：只在重新打开工具时恢复上次形态
		if (fresh) {
			const int last = formRememberInt(ToolKey::Highlight, DesignKey::Form, defaultHi);
			isHighlightEllipse = (last == 1);
		}
		const int border = designInt(ToolKey::Highlight, DesignKey::Border, -1);
		if (border >= 0) isHighlightBorder = (border == 1);
	}
	if (fresh) applySessionToggles(ToolKey::Highlight);
	if (embedded()) {
		// 右栏高亮属性栏：只有两张卡片（椭圆高亮 / 高亮描边）+「线宽」滑条 + 颜色。
		// 卡片直接放进和其它工具同一套 4 列卡片网格（不再套单独容器，避免容器对齐把卡片推偏）；
		// 后面补两个透明占位把这一行凑成 4 格，两张卡就按 11.33 的网格间距贴左排。
		initSize(2, false, true);
		hiEllipseBtn = makeToggleBtn(Icon::Ellipse, &isHighlightEllipse,
			L"tool.highlightEllipse", L"ellipse");
		hiEllipseBtn->onClick.add([this](Ling::Button*) {
			saveLastInt(ToolKey::Highlight, DesignKey::Form, isHighlightEllipse ? 1 : 0);
			});
		hiBorderBtn = makeToggleBtn(Icon::DashRect, &isHighlightBorder,
			L"tool.highlightBorder", L"border");
		for (int i = 0; i < 2; ++i) {
			auto* pad = contentNode->makeChild<Ling::Node>();
			pad->setSize(embedStyle_.card, embedStyle_.card);
			pad->setMargin(0.f, 0.f, 0.f, embedStyle_.gapY);
			pad->setFlexGrow(0.f);
			pad->setFlexShrink(0.f);
		}
		registerStyleToggle([this] { return isHighlightEllipse != (designInt(ToolKey::Highlight, DesignKey::Form, 0) == 1); },
			[this] { isHighlightEllipse = designInt(ToolKey::Highlight, DesignKey::Form, 0) == 1; });
		registerStyleToggle([this] { return isHighlightBorder; }, [this] { isHighlightBorder = false; });
		initSlider();         // 线宽
		initEmbedColorRow();  // 颜色
		return;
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
			bindTip(b, Lang::get(c.tipKey ? c.tipKey : L"tool.highlightRect"));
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
	// 量程先按「透明度」自己的配置摆好：不能沿用上一个工具留下的 sliderMin / sliderMax，
	// 否则下面 clamp 出来的初始值会被旧量程截断（显示成 0 / 25 / 50 之类），
	// 一动滑条还会把错值写进贴图。
	if (const auto* cfg = findSliderCfg(L"opacity")) {
		sliderMin = cfg->min;
		sliderMax = cfg->max;
	}
	// 初始值取当前贴图画面不透明度（而不是会话记忆值），保证与右键菜单一致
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
		bindTip(b, text);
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
		bindTip(b, tipText);
		b->onClick.add([this, cap, color, custom, b](Ling::Button*) {
			if (!cap) return;
			if (custom) cap->demoBoardPickColor(b);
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
		bindTip(b, text);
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
	recGifBtn = makeIcon(Icon::GifFormat(Setting::get()->getGifFormat()), Lang::get(L"video.outputGif"),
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
	const bool finishing = cap->demoRecFinishing();
	const bool paused = cap->demoRecPaused();
	const bool gif = cap->demoRecGifMode();

	auto setDisabled = [this](Ling::Button* b, bool disabled) {
		if (!b) return;
		if (disabled) grayBtn(b);
	};

	// 播放/暂停：录到一半显示暂停图标 + 选中态
	if (recPlayBtn) {
		recPlayBtn->setText((running && !paused) ? Icon::Pause : Icon::Play);
		applyToggleStyle(recPlayBtn, running && !paused);
		setDisabled(recPlayBtn, finishing);
	}
	if (recTimerLabel) {
		const int sec = running ? cap->demoRecElapsed() : 0;
		recTimerLabel->setText(wfmt(L"%02d:%02d", (int)(sec / 60), (int)(sec % 60)));
	}
	// 音频 / 麦克风：动图模式与录制中都不可改（GIF 无音轨）
	if (recAudioBtn) {
		applyToggleStyle(recAudioBtn, cap->demoRecAudioOn());
		setDisabled(recAudioBtn, running || finishing || gif);
	}
	if (recMicBtn) {
		applyToggleStyle(recMicBtn, cap->demoRecMicOn());
		setDisabled(recMicBtn, running || finishing || gif);
	}
	// 动图：开录后锁定
	if (recGifBtn) {
		recGifBtn->setText(Icon::GifFormat(Setting::get()->getGifFormat()));
		applyToggleStyle(recGifBtn, gif);
		setDisabled(recGifBtn, running || finishing);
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
		bindTip(b, Lang::get(tipKey));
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
	setSize(needW, DpiUtil::fromPx(getDesiredHeight(), dpi));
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
	const float d = DpiUtil::normalized(dpi);
	const float lx = DpiUtil::fromPx((float)pos.x - snapCanvas->x, d);
	const float ly = DpiUtil::fromPx((float)pos.y - snapCanvas->y + snapScroll->getScrollY(), d);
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
		auto logical = std::clamp(DpiUtil::fromPx(px, dpi), 20.f, 240.f);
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
		return DpiUtil::px(logical, dpi);
	}
	auto cfg = findSliderCfg(tool);
	if (!cfg) return px;
	auto logical = std::clamp(DpiUtil::fromPx(px, dpi), cfg->min, cfg->max);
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
	return DpiUtil::px(logical, dpi);
}

void ToolSub::drawChrome(ID2D1DeviceContext* ctx)
{
	if (flatPopup_) {
		// 平底板：只画圆角底，不带边框/尖角（图片编辑器右栏嵌入同此）
		ToolbarChrome::paintRoundBar(ctx,
			D2D1::RectF(0.f, 0.f, std::floor(w), std::floor(h)),
			DpiUtil::px(ToolbarTheme::borderRadius, dpi), brushBg.Get(), 0.f);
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
	// 右栏嵌入：内容折行后按实际占位回写窗口高度（窗口先把内容撑出来，再贴合内容）
	syncEmbedHeight();
}

void ToolSub::syncEmbedHeight()
{
	// 内嵌时内容高度由宿主容器的 Yoga 自动算出，不需要回写窗口尺寸；
	// 截图 / 钉图的属性气泡高度由 initSize 决定，这里只服务图片编辑器旧的浮窗气泡
	// （它的宽度由 setEmbedWidth 指定，内容折行后要按实际占位回写高度）。
	if (embedded() || embedW_ <= 0.f) return;
	if (!contentNode || embedResizing_) return;
	float bottom{ 0.f };
	for (auto& c : contentNode->children) {
		if (!c || !c->visual.IsVisible()) continue;
		// 子节点 y/h 是物理像素，且已含父容器的 padding / 自己的 margin
		bottom = std::max(bottom, c->y + c->h + DpiUtil::px(c->getMarginBottom(), dpi));
	}
	if (bottom <= 0.f) return;
	const float want = contentNode->y + bottom
		+ DpiUtil::px(contentNode->getPaddingBottom(), dpi)
		+ DpiUtil::px(ToolbarTheme::shadowPad, dpi);
	if (std::fabs(want - h) < 1.5f) return;
	embedResizing_ = true;
	setSize(embedW_, DpiUtil::fromPx(want, dpi));
	embedResizing_ = false;
}

void ToolSub::applyTipDirection(bool tipDown)
{
	if (flatPopup_) {
		// 固定平底板：没有尖角，上下内边距对称
		tipDown_ = true;
		if (contentNode) {
			const float pad = DpiUtil::px(ToolbarTheme::shadowPad, dpi);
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
	// 图片编辑器右栏：色块圆角比截图工具栏大一点（4），截图侧保持原来的 2
	const float sr = embedded() ? 4.f : swatchRadius;
	ui.ring = ui.btn->makeChild<Ling::Node>();
	ui.ring->setSize(swatchRing, swatchRing);
	ui.ring->setBorderRadius(sr + 1.f);
	ui.ring->setAlignItems(Ling::Align::Center);
	ui.ring->setJustifyContent(Ling::Justify::Center);
	ui.swatch = ui.ring->makeChild<ColorSwatchCanvas>();
	ui.swatch->setSize(swatchSize, swatchSize);
	ui.swatch->setBorderRadius(sr);
	return ui;
}

void ToolSub::initColorTrigger()
{
	auto ui = makeColorTrigger(contentNode);
	colorTrigger = ui.btn;
	colorTriggerRing = ui.ring;
	colorTriggerSwatch = ui.swatch;
	bindTip(colorTrigger, L"颜色");
	colorTrigger->onClick.add([this](Ling::Button*) {
		// 多选且颜色不一致：色块置灰，点开也没有"共同颜色"可改
		if (multiStyleActive_ && multiMixed_.color) return;
		toggleColorPanel(false);
	});
	updateColorTriggerSwatch();
}

void ToolSub::updateColorTriggerSwatch()
{
	// 右栏没有色块卡片，颜色由整行颜色条表达
	if (embedded()) updateEmbedColorRow();
	if (!colorTriggerSwatch) return;
	const auto c = getSelectedColorDisplayValue();
	colorTriggerSwatch->setBg(c);
	if (selectColorIndex == 5 || (c & 0xFFFFFF00u) == 0xFFFFFF00u) {
		colorTriggerSwatch->setBorder(1.f, 0xA8A8A8FF);
	}
	else {
		colorTriggerSwatch->setBorder(0.f, 0);
	}
	if (nestedPanel && nestedPanel->kind() == ToolNestedPanel::Kind::TextStroke)
		nestedPanel->refreshTextStrokeSwatch();
}

void ToolSub::initFontTrigger()
{
	fontTrigger = contentNode->makeChild<Ling::Button>();
	if (embedded()) {
		// 右栏：字体下拉是整行（和颜色行同宽同高）
		const float rowW = std::max(120.f, embedW_ - 4.f);
		fontTrigger->setSize(rowW, 28.f);
		fontTrigger->setMargin(0.f, 0.f, 0.f, 10.f);
	}
	else {
		const float marginV = (btnSize - kFontFieldH) * 0.5f;
		fontTrigger->setSize(kFontFieldW, kFontFieldH);
		fontTrigger->setMargin(kFontFieldMarginH, marginV, kFontFieldMarginH, marginV);
	}
	fontTrigger->setFlexGrow(0.f);
	fontTrigger->setFlexShrink(0.f);
	fontTrigger->setPadding(0.f);
	fontTrigger->setJustifyContent(Ling::Justify::Start);
	fontTrigger->setAlignItems(Ling::Align::Center);
	// 无描边、6 圆角、12 号字；默认不给底色，悬停才浮出背景，展开期间常亮
	setFontTriggerActive(false);
	fontTrigger->setBorder(0.f, 0);
	fontTrigger->setBorderRadius(6.f);
	// 悬停提示：图片编辑器右栏不要（整行控件，提示只是噪音）；截图工具栏保留
	if (!embedded()) bindTip(fontTrigger, Lang::get(L"tool.font"));
	fontTrigger->onClick.add([this](Ling::Button*) {
		// 多选且字体不一致：没有"共同字体"可改（与颜色置灰同一套规则）
		if (multiStyleActive_ && multiMixed_.font) return;
		if (embedded()) {
			// 右栏：窗口内下拉。展开/收起只有一个开关 —— 右侧箭头；文字区是搜索框。
			//  - 收起态点这一行（文字或箭头）→ 展开
			//  - 展开态点文字区 → 由输入框自己插光标（这里什么都不做）
			//  - 展开态点箭头 → 箭头自己的 onClick 收起（这里同样什么都不做）
			if (embedFontPopup_) return;
			openEmbedFontPopup();
			// 展开这一下如果落在箭头上，箭头自己的 onClick 会在同一轮派发里再跑一次，
			// 把它吃掉，否则"点箭头展开"会立刻又被收回去
			fontArrowGuard_ = true;
			if (auto* app = Ling::App::get()) {
				auto* self = this;
				app->dq.TryEnqueue([self]() { self->fontArrowGuard_ = false; });
			}
			return;
		}
		if (fontPanel && fontPanel->isOpen()) {
			closeFontPanel();
			return;
		}
		if (!fontPanel) return;
		closeColorPanel();
		closeNestedPanel();
		fontPanel->open(workAreaRect());
	});

	// 字体行 = 一个输入框（显示当前字体，只读、单行省略）+ 右侧箭头。
	// 展开后的搜索行用同一套几何（同一个输入框换成可编辑、同一个箭头盒），
	// 两行按同一条 flex 规则排版，所以展开/收起时文字与箭头的位置完全一致。
	fontTrigger->setFlexDirection(Ling::FlexDirection::Row);
	fontTrigger->setAlignItems(Ling::Align::Center);
	fontTrigger->setJustifyContent(Ling::Justify::Start);
	fontTrigger->setPadding(0.f);

	const float fieldH = embedded() ? 28.f : kFontFieldH;
	fontFieldBox = fontTrigger->makeChild<Ling::TextBox>();
	fontFieldBox->setHeight(fieldH);
	fontFieldBox->setFlexGrow(1.f);
	fontFieldBox->setFlexShrink(1.f);
	fontFieldBox->setBg(0);
	fontFieldBox->setBorder(0.f, 0);
	fontFieldBox->setBorderRadius(0.f);
	fontFieldBox->setPadding(0.f);
	fontFieldBox->setMarginLeft(kFontTextLeft);
	fontFieldBox->setFontSize(12.f);
	fontFieldBox->setColor(Ling::Color(embedded() ? embedStyle_.sliderText : ToolbarTheme::iconNormal));
	fontFieldBox->setSingleLine(true);
	fontFieldBox->setVerticalCenter(true);
	fontFieldBox->setTextEllipsis(true);   // 字体名太长就省略，不再靠"盖片"遮住尾巴
	fontFieldBox->setScrollBarVisible(false);
	fontFieldBox->setReadOnly(true);
	// 收起时这一行是下拉按钮（输入框不接管焦点/插入符）；展开后它会切换成搜索框，
	// 这时的输入用来过滤字体列表
	fontFieldBox->setMouseSelectionEnabled(false);
	fontFieldBox->setTextHoverCursor(false);
	fontFieldBox->onTextChanged.add([this](Ling::TextBox*, const std::wstring&) {
		updateFontSearchHint();
		if (updatingFontField_ || !embedFontPopup_) return;
		rebuildFontList();
	});
	// 点进搜索行（拿到插入符）就把「搜索字体」提示收掉；同时确保输入法可用
	// （图片编辑器窗口常驻输入法，否则这里只能打英文）
	fontFieldBox->onFocusChanged.add([this](Ling::TextBox*, bool focused) {
		updateFontSearchHint();
		if (focused && win) win->ensureTextInputIme();
	});

	// 「搜索字体」占位：TextBox 聚焦时不画自己的 placeholder（既定行为），
	// 而展开时这一行就是搜索框，所以用一条覆盖文字把提示补上。
	const float triggerW = embedded() ? std::max(120.f, embedW_ - 4.f) : kFontFieldW;
	fontSearchHint_ = fontTrigger->makeChild<Ling::Label>();
	fontSearchHint_->setPositionType(Ling::Position::Absolute);
	fontSearchHint_->setPosition(Ling::Edge::Left, kFontTextLeft);
	fontSearchHint_->setPosition(Ling::Edge::Top, 0.f);
	fontSearchHint_->setPosition(Ling::Edge::Bottom, 0.f);
	fontSearchHint_->setWidth((std::max)(20.f, triggerW - kFontTextLeft - kFontArrowW - kFontArrowRight));
	fontSearchHint_->setFlexDirection(Ling::FlexDirection::Row);
	fontSearchHint_->setJustifyContent(Ling::Justify::Start);
	fontSearchHint_->setAlignItems(Ling::Align::Center);
	fontSearchHint_->setFontSize(12.f);
	fontSearchHint_->setColor(Ling::Color(embedded() ? embedStyle_.sliderUnit : ToolbarTheme::iconDisabled));
	fontSearchHint_->setText(Lang::get(L"tool.fontSearch"));
	fontSearchHint_->hide();

	// 右侧箭头：自己也能点 —— 展开/收起的开关就是它（文字区留给搜索）。
	// 展开时字形垂直镜像（见 setFontArrowExpanded），所以同一个图标就能表示"收起"。
	fontArrow_ = fontTrigger->makeChild<Ling::Button>();
	auto* fontTriggerArrow = fontArrow_;
	const UINT32 arrowColor = embedded() ? embedStyle_.sliderText : ToolbarTheme::iconNormal;
	fontTriggerArrow->setText(Icon::Dropdown);
	fontTriggerArrow->setFontFamily(Icon::Family);
	fontTriggerArrow->setFontSize(embedded() ? 14.f : 12.f);
	fontTriggerArrow->setColor(Ling::Color(arrowColor));
	fontTriggerArrow->setHoverColor(Ling::Color(arrowColor));   // 悬停不变色（高亮交给整行）
	fontTriggerArrow->setBg(0);
	fontTriggerArrow->setHoverBg(0);
	fontTriggerArrow->setBorder(0.f, 0);
	fontTriggerArrow->setPadding(0.f);
	fontTriggerArrow->setSize(kFontArrowW, fieldH);
	fontTriggerArrow->setMarginRight(kFontArrowRight);
	fontTriggerArrow->setFlexShrink(0.f);
	fontTriggerArrow->onClick.add([this](Ling::Button*) {
		if (fontArrowGuard_) { fontArrowGuard_ = false; return; }   // 同一次按下里刚展开
		if (embedFontPopup_) closeEmbedFontPopup();
	});

	updateFontTrigger();
}

void ToolSub::setFontTriggerActive(bool on)
{
	if (!fontTrigger) return;
	// 悬停 / 展开常亮：与下拉选项的悬停同色。
	// 常态不给底色（0 = 完全透明），背景只在悬停或展开时才出现。
	const UINT32 fieldHover = embedded()
		? (embedStyle_.menuHover ? embedStyle_.menuHover : ToolbarTheme::hoverBg) : ToolbarTheme::hoverBg;
	fontTrigger->setBg(Ling::Color(on ? fieldHover : 0u));
	fontTrigger->setHoverBg(Ling::Color(fieldHover));
}

void ToolSub::updateFontTrigger()
{
	if (!fontTrigger) return;
	const bool mixed = multiStyleActive_ && multiMixed_.font;
	const bool isDefault = textFontFamily.empty();   // 未指定 = 默认字体（微软雅黑）
	const std::wstring family = isDefault ? SystemFonts::defaultFamily() : textFontFamily;
	if (fontFieldBox && !embedFontPopup_) {
		// 展开期间这一行是搜索框：不要用当前字体覆盖用户的输入
		fontFieldBox->setText(mixed ? L"\u2014" : SystemFonts::displayOf(family));
		// 默认字体沿用占位灰（与翻译目标语言「选择目标语言」预留文字同色），
		// 表示"未指定、用默认"；用户明确选过字体才用正常色。右栏嵌入态用自己那套弱色。
		const UINT32 weak = embedded() ? embedStyle_.sliderUnit : ToolbarTheme::iconDisabled;
		const UINT32 normal = embedded() ? embedStyle_.sliderText : ToolbarTheme::iconNormal;
		fontFieldBox->setColor(Ling::Color(mixed ? Icon::ColorDisabled
			: (isDefault ? weak : normal)));
	}
}

void ToolSub::initTranslateLangTrigger()
{
	translateLangTrigger = contentNode->makeChild<Ling::Button>();
	translateLangTrigger->setSize(kFontFieldW, kFontFieldH);
	translateLangTrigger->setMargin(kFontFieldMarginH, (btnSize - kFontFieldH) * 0.5f,
		kFontFieldMarginH, (btnSize - kFontFieldH) * 0.5f);
	translateLangTrigger->setFlexGrow(0.f);
	translateLangTrigger->setFlexShrink(0.f);
	translateLangTrigger->setPadding(0.f);
	translateLangTrigger->setBorder(0.f, 0);
	translateLangTrigger->setBorderRadius(6.f);
	// 与字体下拉一致：默认无底色，悬停才浮出背景
	translateLangTrigger->setBg(Ling::Color(0u));
	translateLangTrigger->setHoverBg(Ling::Color(ToolbarTheme::hoverBg));
	translateLangTrigger->setFlexDirection(Ling::FlexDirection::Row);
	translateLangTrigger->setAlignItems(Ling::Align::Center);
	translateLangTrigger->setJustifyContent(Ling::Justify::Start);
	bindTip(translateLangTrigger, Lang::get(L"tool.translateTarget"));
	translateLangTrigger->onClick.add([this](Ling::Button*) {
		if (fontPanel && fontPanel->isOpen() && fontPanel->isLanguageMode()) {
			closeFontPanel();
			return;
		}
		closeFontPanel();
		closeColorPanel();
		closeNestedPanel();
		if (!fontPanel) return;
		const auto options = translateTargetOptions();
		std::wstring cur = Setting::get() ? Setting::get()->getCapTranslateTargetLang() : L"auto";
		if (_wcsicmp(cur.c_str(), L"auto") == 0) cur.clear();
		refreshTranslateLangTrigger();
		fontPanel->openLanguages(workAreaRect(), options, cur,
			[this](const std::wstring& code) { onTranslateLangPicked(code); });
	});

	translateLangField = translateLangTrigger->makeChild<Ling::TextBox>();
	translateLangField->setHeight(kFontFieldH);
	translateLangField->setFlexGrow(1.f);
	translateLangField->setFlexShrink(1.f);
	translateLangField->setBg(0);
	translateLangField->setBorder(0.f, 0);
	translateLangField->setBorderRadius(0.f);
	translateLangField->setPadding(0.f);
	translateLangField->setMarginLeft(kFontTextLeft);
	translateLangField->setFontSize(12.f);
	translateLangField->setColor(Ling::Color(ToolbarTheme::iconNormal));
	translateLangField->setSingleLine(true);
	translateLangField->setVerticalCenter(true);
	translateLangField->setTextEllipsis(true);
	translateLangField->setScrollBarVisible(false);
	translateLangField->setReadOnly(true);
	translateLangField->setMouseSelectionEnabled(false);
	translateLangField->setTextHoverCursor(false);

	auto* arrow = translateLangTrigger->makeChild<Ling::Label>();
	arrow->setText(Icon::Dropdown);
	arrow->setFontFamily(Icon::Family);
	arrow->setFontSize(12.f);
	arrow->setColor(Ling::Color(ToolbarTheme::iconNormal));
	arrow->setSize(kFontArrowW, kFontFieldH);
	arrow->setMarginRight(kFontArrowRight);
	arrow->setFlexShrink(0.f);
	arrow->setAlignItems(Ling::Align::Center);
	arrow->setJustifyContent(Ling::Justify::Center);

	refreshTranslateLangTrigger();
}

void ToolSub::refreshTranslateLangTrigger()
{
	if (!translateLangField) return;
	auto* s = Setting::get();
	std::wstring code = s ? s->getCapTranslateTargetLang() : L"auto";
	if (code.empty()) code = L"auto";
	const bool automatic = _wcsicmp(code.c_str(), L"auto") == 0;
	translateLangField->setText(automatic ? Lang::get(L"tool.translateTargetPlaceholder")
		: translateLangLabel(code));
	translateLangField->setColor(Ling::Color(automatic ? ToolbarTheme::iconDisabled
		: ToolbarTheme::iconNormal));
}

void ToolSub::onTranslateLangPicked(const std::wstring& code)
{
	auto* s = Setting::get();
	if (!s) return;
	s->setCapTranslateTargetLang(code.empty() ? L"auto" : code);
	refreshTranslateLangTrigger();
	if (auto* cap = castAs<WinCap>(win); cap && cap->isTranslatePanel())
		cap->retranslateSelection();
}

void ToolSub::getTranslateLangTriggerRect(float& left, float& top, float& w, float& h) const
{
	if (translateLangTrigger) {
		const float bx = embedHostWin_ ? (float)embedHostWin_->x : (float)x;
		const float by = embedHostWin_ ? (float)embedHostWin_->y : (float)y;
		left = bx + translateLangTrigger->x;
		top = by + translateLangTrigger->y;
		w = translateLangTrigger->w;
		h = translateLangTrigger->h;
	}
	else {
		const RECT pr = panelScreenRect();
		left = (float)pr.left;
		top = (float)pr.top;
		w = (float)(pr.right - pr.left);
		h = (float)(pr.bottom - pr.top);
	}
}

void ToolSub::onFontPicked(const std::wstring& family)
{
	if (family.empty()) return;
	textFontFamily = family;
	// 用户在字体面板里选了字体 = 明确要统一这一项
	if (multiStyleActive_) multiMixed_.font = false;
	updateFontTrigger();
	notifyStyleChanged();
}

// 字体下拉的锚定矩形（屏幕物理坐标）：下拉面板与触发框左缘对齐、等宽
void ToolSub::getFontTriggerRect(float& left, float& top, float& w, float& h) const
{
	if (fontTrigger) {
		const float bx = embedHostWin_ ? (float)embedHostWin_->x : (float)x;
		const float by = embedHostWin_ ? (float)embedHostWin_->y : (float)y;
		left = bx + fontTrigger->x;
		top = by + fontTrigger->y;
		w = fontTrigger->w;
		h = fontTrigger->h;
	}
	else {
		const RECT pr = panelScreenRect();
		left = (float)pr.left;
		top = (float)pr.top;
		w = (float)(pr.right - pr.left);
		h = (float)(pr.bottom - pr.top);
	}
}

void ToolSub::closeFontPanel()
{
	if (fontPanel) fontPanel->closePanel();
	closeEmbedFontPopup();
}

// 图片编辑器右栏的字体下拉：外观照合并文档的【文件格式下拉】（202 宽、圆角 10、
// 选项 24 高 / 圆角 6、悬停浅底、当前项强调色），交互照快捷翻译语言栏 ——
// 展开时首行搜索框正好盖住字体行，也就是"下拉本体变成搜索框"。窗口内层，不抢焦点。
void ToolSub::openEmbedFontPopup()
{
	if (!fontTrigger || !embedHostWin_) return;
	if (embedFontPopup_) { closeEmbedFontPopup(); return; }   // 再点一次 = 收起
	const auto& fonts = SystemFonts::list();
	if (fonts.empty()) return;

	// 当前字体：族名为空 = 默认字体（微软雅黑），展开时要选中并滚到它
	const std::wstring curFamily = textFontFamily.empty() ? SystemFonts::defaultFamily() : textFontFamily;
	fontCurrentIndex_ = 0;
	for (size_t i = 0; i < fonts.size(); i++) {
		if (_wcsicmp(fonts[i].family.c_str(), curFamily.c_str()) == 0) {
			fontCurrentIndex_ = (int)i;
			break;
		}
	}

	const float boxW = std::max(120.f, embedW_ - 4.f);
	const float boxH = fontListHeight(kFontRows) + 8.f;   // 面板只装选项：上下各 4px

	auto pop = std::make_unique<SettingUi::InlinePopup>(embedHostWin_, fontTrigger, boxW, boxH);
	auto* raw = pop.get();
	embedFontPopup_ = std::move(pop);
	// 与字体行之间留 4px：独立浮层，不和字体行拼成一体
	raw->setAttachInset(0.f);
	raw->setGap(4.f);

	auto* box = raw->box();
	// 面板底比字体行亮一档（#2E2E2E）：和上方的字体行明显是两块
	const UINT32 menuBg = embedStyle_.menuBg ? embedStyle_.menuBg : embedStyle_.sliderTrack;
	box->setBg(Ling::Color(menuBg));
	box->setBorder(0.f, 0);
	box->setBorderRadius(10.f);
	box->setPadding(0.f);
	box->setFlexDirection(Ling::FlexDirection::Column);

	auto* gapTop = box->makeChild<Ling::Node>();
	gapTop->setHeight(4.f);
	gapTop->setFlexShrink(0.f);

	fontScroll_ = box->makeChild<Ling::ScrollerBox>();
	fontScroll_->setWidthPercent(100.f);
	fontScroll_->setHeight(fontListHeight(kFontRows));
	fontScroll_->setFlexShrink(0.f);
	fontScroll_->setScrollBarVisible(true);    // 字体多：右侧可见滚动条（与普通下拉一致）
	fontScroll_->setScrollBarWidth(4.f);       // 细一点（与截图工具栏字体面板一致）
	fontScroll_->setScrollStep(kFontRowH + kFontRowGap);   // 整行滚动，不裁剪选项
	fontListHost_ = fontScroll_->content;
	fontListHost_->setWidthPercent(100.f);
	fontListHost_->setFlexDirection(Ling::FlexDirection::Column);
	// 右内边距让出滚动条车道（4 宽 + 4 间距），选项不会被滚动条压住、也点得到
	fontListHost_->setPadding(4.f, 0.f, 10.f, 0.f);

	auto* gapBottom = box->makeChild<Ling::Node>();
	gapBottom->setHeight(4.f);
	gapBottom->setFlexShrink(0.f);

	// 字体行本身变成搜索框（面板里不再有搜索行），并保持常亮；箭头翻成"向上"
	setFontFieldSearch(true);
	setFontTriggerActive(true);
	setFontArrowExpanded(true);

	rebuildFontList();

	raw->onDismiss = [this]() { closeEmbedFontPopup(); };
	raw->onKeyDown = [this](UINT key) {
		if (key == VK_ESCAPE) { closeEmbedFontPopup(); return; }
		// 回车 = 落下列表里的第一项（当前字体 / 过滤后最匹配的那个）
		if (key == VK_RETURN && !fontMatches_.empty()) applyFontAt(fontMatches_.front());
	};

	// 延迟打开：本回调跑在按钮 onClick 的派发链里，不能改动宿主事件订阅。
	// 展开时不抢焦点：这一行先显示「搜索字体」，点它才插入光标开始筛选；
	// 再点（已聚焦）收回，点外面 / Esc / 选中一项也收起。
	// 行的"可点选"也要等这一下派发完再开：否则展开的那一次按下会被输入框
	// 自己的 onDown 接住，一展开就插进了光标。
	auto* rawOpen = raw;
	auto weakField = fontFieldBox ? fontFieldBox->getWeakThis() : std::weak_ptr<bool>{};
	auto field = fontFieldBox;
	auto openNow = [rawOpen, field, weakField]() {
		rawOpen->open();
		if (field && !weakField.expired()) {
			field->setMouseSelectionEnabled(true);
			field->setTextHoverCursor(true);
		}
	};
	if (auto* app = Ling::App::get()) app->dq.TryEnqueue(openNow);
	else openNow();
}

void ToolSub::closeEmbedFontPopup()
{
	if (!embedFontPopup_) return;
	embedFontPopup_->hide();
	// 字体行退出搜索态、恢复显示当前字体；底色也回到常态，箭头转回"向下"
	setFontFieldSearch(false);
	setFontTriggerActive(false);
	setFontArrowExpanded(false);
	fontScroll_ = nullptr;
	fontListHost_ = nullptr;
	fontMatches_.clear();
	// 在事件回调里关闭时推迟析构（析构会解绑宿主事件）
	if (auto* app = Ling::App::get()) {
		auto pending = std::make_shared<std::unique_ptr<SettingUi::InlinePopup>>(std::move(embedFontPopup_));
		app->dq.TryEnqueue([pending]() { pending->reset(); });
	}
	else {
		embedFontPopup_.reset();
	}
	// 弹层指针已释放，这里才能把字体行恢复成"显示当前字体"
	updateFontTrigger();
}

// 字体行在「显示当前字体」与「搜索框」之间切换：同一个控件、同一套几何，
// 只切换可编辑性/占位/省略 —— 展开就是这一行变成了搜索框，不另开一行。
void ToolSub::setFontFieldSearch(bool on)
{
	if (!fontFieldBox) return;
	if (on) {
		updatingFontField_ = true;
		fontFieldBox->setText(L"");
		updatingFontField_ = false;
		fontFieldBox->setReadOnly(false);
		fontFieldBox->setPlaceholder(L"");   // 提示由 fontSearchHint_ 画（聚焦后收掉）
		fontFieldBox->setCaretColor(Ling::Color(embedStyle_.sliderText));
		fontFieldBox->setSelectionBgColor(Ling::Color(0x34C75966u));
		fontFieldBox->setTextEllipsis(false);
		// 可点选（插入光标）由 openEmbedFontPopup 在这次按下派发完之后再打开：
		// 展开这一下不能被输入框自己的 onDown 接住
		fontFieldBox->setMouseSelectionEnabled(false);
		fontFieldBox->setTextHoverCursor(false);
		updateFontSearchHint();
	}
	else {
		if (fontFieldBox->isFocused()) fontFieldBox->blur();
		fontFieldBox->setReadOnly(true);
		fontFieldBox->setPlaceholder(L"");
		fontFieldBox->setTextEllipsis(true);
		fontFieldBox->setMouseSelectionEnabled(false);
		fontFieldBox->setTextHoverCursor(false);
		if (fontSearchHint_) fontSearchHint_->hide();
	}
}

// 展开时箭头字形垂直镜像（⌄ → ⌃，不换图标，避免字重/尺寸对不上）；
// Composition 的 CenterPoint 是视觉局部坐标，必须在有真实宽高之后设成半个宽高。
void ToolSub::setFontArrowExpanded(bool on)
{
	if (!fontArrow_) return;
	const float dpi = fontArrow_->win ? DpiUtil::normalized(fontArrow_->win->dpi) : 1.f;
	const float wPx = fontArrow_->w > 0.f ? fontArrow_->w : DpiUtil::px(kFontArrowW, dpi);
	const float hPx = fontArrow_->h > 0.f ? fontArrow_->h : DpiUtil::px(kFontFieldH, dpi);
	fontArrow_->visual.CenterPoint({ wPx * 0.5f, hPx * 0.5f, 0.f });
	fontArrow_->visual.Scale({ 1.f, on ? -1.f : 1.f, 1.f });
	fontArrow_->win->refresh();
}

// 「搜索字体」提示：展开且还没开始搜索时显示。一旦点进这一行（有插入符），
// 提示就收掉 —— 此时看到的应该是空的可编辑框 + 光标。
void ToolSub::updateFontSearchHint()
{
	if (!fontSearchHint_ || !fontFieldBox) return;
	const bool show = embedFontPopup_ && fontFieldBox->getText().empty()
		&& !fontFieldBox->isFocused();
	if (show) fontSearchHint_->show();
	else fontSearchHint_->hide();
}

// 右栏字体下拉的列表：按搜索词过滤后逐行重建（外观与【文件格式下拉】的选项一致）
void ToolSub::rebuildFontList()
{
	if (!fontListHost_) return;
	fontListHost_->removeAllChildren();
	const auto& fonts = SystemFonts::list();

	// 搜索词就在字体行里（展开时它是搜索框）
	std::wstring q = fontFieldBox ? fontFieldBox->getText() : std::wstring{};
	for (auto& c : q) c = static_cast<wchar_t>(std::towlower(c));
	const auto b = q.find_first_not_of(L" \t");
	const auto e = q.find_last_not_of(L" \t");
	q = (b == std::wstring::npos) ? std::wstring{} : q.substr(b, e - b + 1);

	// 过滤结果：搜索为空时把当前字体排第一（与【文件格式下拉】"当前项排第一"同一约定），
	// 这样展开就能直接看到选中项，不依赖滚动位置
	fontMatches_.clear();
	if (q.empty()) {
		if (fontCurrentIndex_ >= 0 && fontCurrentIndex_ < (int)fonts.size())
			fontMatches_.push_back(fontCurrentIndex_);
		for (int i = 0; i < (int)fonts.size(); i++) {
			if (i != fontCurrentIndex_) fontMatches_.push_back(i);
		}
	}
	else {
		for (int i = 0; i < (int)fonts.size(); i++) {
			std::wstring key = fonts[i].display + L"\n" + fonts[i].family + L"\n" + fonts[i].initials;
			for (auto& c : key) c = static_cast<wchar_t>(std::towlower(c));
			if (key.find(q) != std::wstring::npos) fontMatches_.push_back(i);
		}
	}

	bool firstRow = true;
	for (int i : fontMatches_) {
		auto* row = fontListHost_->makeChild<Ling::Button>();
		row->setWidthPercent(100.f);
		row->setHeight(kFontRowH);
		if (!firstRow) row->setMarginTop(kFontRowGap);   // 选项之间留 2px，不连成一片
		firstRow = false;
		row->setFlexShrink(0.f);
		row->setText(fonts[i].display);
		row->setFontSize(12.f);
		const bool active = (i == fontCurrentIndex_);
		// 悬停 / 默认选中的那一行：同一块浅底（与【文件格式下拉】的选项悬停一致）
		const UINT32 rowSel = embedStyle_.menuHover ? embedStyle_.menuHover : embedStyle_.cardBg;
		row->setColor(Ling::Color(active ? embedStyle_.active : embedStyle_.sliderText));
		row->setHoverColor(Ling::Color(active ? embedStyle_.active : embedStyle_.sliderText));
		// 当前字体（默认微软雅黑）常亮选中底 + 强调色文字
		row->setBg(active ? Ling::Color(rowSel) : 0);
		row->setHoverBg(Ling::Color(rowSel));
		row->setBorder(0.f, 0);
		row->setBorderRadius(6.f);
		// Button 默认是纵向居中排文本；改成横向 + 左对齐，文字才贴左边（与下拉项一致）
		row->setFlexDirection(Ling::FlexDirection::Row);
		row->setJustifyContent(Ling::Justify::Start);
		row->setAlignItems(Ling::Align::Center);
		row->setPadding(9.f, 0.f, 9.f, 0.f);
		row->onClick.add([this, i](Ling::Button*) { applyFontAt(i); });
	}

	const int shown = (int)fontMatches_.size();
	if (shown == 0) {
		auto* none = fontListHost_->makeChild<Ling::Label>();
		none->setHeight(kFontRowH);
		none->setWidthPercent(100.f);
		none->setText(Lang::get(L"tool.fontEmpty"));
		none->setFontSize(12.f);
		none->setColor(Ling::Color(embedStyle_.sliderUnit));
		none->setJustifyContent(Ling::Justify::Center);
		none->setAlignItems(Ling::Align::Center);
	}

	// 列表高度随结果收缩（最多 6 行）；面板只有"上边距 4 + 列表 + 下边距 4"
	const int rowsShown = std::max(1, std::min(shown > 0 ? shown : 1, kFontRows));
	const float listH = fontListHeight(rowsShown);
	if (fontScroll_) fontScroll_->setHeight(listH);
	if (embedFontPopup_) embedFontPopup_->resizeHeight(listH + 8.f);
	if (fontScroll_) fontScroll_->scrollTo(0.f);
	if (embedHostWin_) embedHostWin_->refresh();
}

void ToolSub::applyFontAt(int fontIndex)
{
	const auto& fonts = SystemFonts::list();
	if (fontIndex < 0 || fontIndex >= (int)fonts.size()) return;
	const std::wstring family = fonts[fontIndex].family;
	// 先收起（字体行恢复显示态），再落字体：字体行的提示文字由 close 里的更新负责
	closeEmbedFontPopup();
	onFontPicked(family);
}

void ToolSub::openStrokeColorPanel(float screenCenterX, float screenBottom, const RECT& parentRect)
{
	if (!colorPanel) return;
	closeFontPanel();
	// 同一个描边色块再次点击 = 收起颜色面板
	if (colorPanel->isOpen() && !colorPanel->isExternal() && colorPanelForStroke_) {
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
	const int caret = static_cast<int>(std::lround(DpiUtil::px(ToolbarTheme::caretSize, dpi)));
	if (parentAbove) r.bottom -= caret;
	else r.top += caret;
	return r;
}

RECT ToolSub::popupParentBodyRect() const
{
	return bodyRectForChildPopup(panelScreenRect(), tipDown());
}

RECT ToolSub::colorPanelParentBodyRect() const
{
	const RECT parent = colorParentOverride_ ? colorParentRect_ : panelScreenRect();
	const bool parentAbove = colorParentOverride_ && nestedPanel
		? nestedPanel->tipDown() : tipDown();
	return bodyRectForChildPopup(parent, parentAbove);
}

// 属性栏整块在屏幕上的矩形：内嵌时用宿主节点（宿主窗口坐标 + 节点坐标）
RECT ToolSub::panelScreenRect() const
{
	if (embedHost_ && embedHostWin_) {
		const float px = (float)embedHostWin_->x + embedHost_->x;
		const float py = (float)embedHostWin_->y + embedHost_->y;
		return RECT{ (LONG)std::lround(px), (LONG)std::lround(py),
			(LONG)std::lround(px + embedHost_->w), (LONG)std::lround(py + embedHost_->h) };
	}
	return RECT{ x, y, x + static_cast<int>(w), y + static_cast<int>(h) };
}

POINT ToolSub::panelScreenOrigin() const
{
	if (embedded() && embedHostWin_) {
		const RECT pr = panelScreenRect();
		return POINT{ pr.left, pr.top };
	}
	return POINT{ x, y };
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
	closeFontPanel();
	closeNestedPanel();
	if (colorPanel->isOpen() && !colorPanel->isExternal() && colorPanelForStroke_ == stroke) {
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

void ToolSub::dismissColorPanelFromPicker()
{
	closeColorPanel();
}

void ToolSub::setEyedropperActive(bool on)
{
	if (win) win->onEyedropperPicking(on);
}

bool ToolSub::copyFrozenSnapshot(POINT& origin, int& width, int& height,
	std::vector<BYTE>& bgra)
{
	return win && win->copyFrozenSnapshot(origin, width, height, bgra);
}

void ToolSub::closeColorPanelForDrawing()
{
	if (colorPanel && colorPanel->isOpen()) closeColorPanel();
}

bool ToolSub::colorPanelIsOpen() const
{
	return colorPanel && colorPanel->isOpen();
}

bool ToolSub::openExternalColorPanel(ToolColorPanel::ExternalRequest request, const RECT& workArea)
{
	return colorPanel && colorPanel->openExternal(std::move(request), workArea);
}

bool ToolSub::externalColorPanelOpen() const
{
	return colorPanel && colorPanel->isOpen() && colorPanel->isExternal();
}

void ToolSub::closeExternalColorPanel()
{
	if (externalColorPanelOpen()) colorPanel->closePanel();
}

bool ToolSub::colorPanelClickInsideBars(POINT screenPos) const
{
	RECT r{};
	if (hwnd && GetWindowRect(hwnd, &r) && PtInRect(&r, screenPos)) return true;
	if (nestedPanel && nestedPanel->hwnd && IsWindowVisible(nestedPanel->hwnd)
		&& GetWindowRect(nestedPanel->hwnd, &r) && PtInRect(&r, screenPos))
		return true;
	return false;
}

void ToolSub::closeColorPopup()
{
	closeFontPanel();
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
	// 右栏：描边颜色那一行跟着描边开关显隐
	if (embedded()) updateEmbedStrokeColorRow();
	if (nestedPanel && nestedPanel->kind() == ToolNestedPanel::Kind::TextStroke)
		nestedPanel->refreshTextStrokeSwatch();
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
	// 换工具前先记下当前工具的开关状态（仅开启「记忆工具样式」且只在本次截图会话内）
	saveSessionToggles();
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
	isLineDash = false;
	isLineRound = false;
	arrowEnd = 0;
	arrowHead = rememberInt(ToolKey::Arrow, DesignKey::Head, ArrowDefault);
	isLine = false;
	lineKind = rememberInt(ToolKey::Line, DesignKey::Form, LineDimension);
	// 画笔形态与形状/箭头同一套：记忆开启时取上次用过的形态，关闭时回初始属性
	const int pf = rememberInt(ToolKey::Pen, DesignKey::Form, 0);
	isPenMarker = (pf == 3);
	isPenSoft = (pf == 1);
	isPenDash = (pf == 2);
	isPenRound = false;   // 圆头默认关闭（平头）
	// 荧光笔透明度也要回到「初始属性」，否则关闭工具再打开会沿用上一次的临时值
	{
		const int markerOp = designInt(ToolKey::Marker, DesignKey::Opacity, -1);
		penMarkerOpacity = markerOp >= 0 ? std::clamp(markerOp, 10, 100) : 30;
		// 画笔的颜色透明度跟着形态走：荧光笔 = 30（或初始属性值），其它形态不透明
		if (!isPenMarker) penMarkerOpacity = 100;
		penAlphaBeforeMarker = 100;
	}
	const int tf = designInt(ToolKey::Text, DesignKey::Form, 0);
	isTextBold = (tf & 1) != 0;
	isTextItalic = (tf & 2) != 0;
	// 字体保持「未指定」：落笔沿用 D2D 默认字体，与改动前一致；
	// 只有在字体面板里明确选过才写族名。
	textFontFamily.clear();
	isTextStroke = false;
	isTextUnderline = false;
	textStrokeWidth = 2.f;
	textStrokeOpacity = 100;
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
		toggleMem_.clear();
	}
	updateDashAvailability();
}

void ToolSub::capturePreviewSnapshot(StylePreviewSnapshot& s) const
{
	s.isEllipse = isEllipse; s.isRectFill = isRectFill; s.isRectDash = isRectDash;
	s.isNumberNoTail = isNumberNoTail;
	s.isArrowDash = isArrowDash; s.isArrowRound = isArrowRound; s.isLine = isLine;
	s.isLineDash = isLineDash; s.isLineRound = isLineRound;
	s.isPenDash = isPenDash; s.isPenSoft = isPenSoft; s.isPenMarker = isPenMarker;
	s.isPenRound = isPenRound;
	s.isTextBold = isTextBold; s.isTextItalic = isTextItalic; s.isTextUnderline = isTextUnderline;
	s.isTextStroke = isTextStroke;
	s.textStrokeWidth = textStrokeWidth; s.strokeColorIndex = strokeColorIndex;
	s.textFontFamily = textFontFamily;
	s.isHighlightBorder = isHighlightBorder; s.isHighlightEllipse = isHighlightEllipse;
	s.isMosaicBlur = isMosaicBlur;
	s.rectKind = rectKind; s.polygonSides = polygonSides; s.starPoints = starPoints;
	s.arrowHead = arrowHead; s.lineKind = lineKind; s.numberStyle = numberStyle;
	s.arrowEnd = arrowEnd;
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
	isLineDash = s.isLineDash; isLineRound = s.isLineRound;
	isPenDash = s.isPenDash; isPenSoft = s.isPenSoft; isPenMarker = s.isPenMarker;
	isPenRound = s.isPenRound;
	isTextBold = s.isTextBold; isTextItalic = s.isTextItalic; isTextUnderline = s.isTextUnderline;
	isTextStroke = s.isTextStroke;
	textStrokeWidth = s.textStrokeWidth; strokeColorIndex = s.strokeColorIndex;
	textFontFamily = s.textFontFamily;
	isHighlightBorder = s.isHighlightBorder; isHighlightEllipse = s.isHighlightEllipse;
	isMosaicBlur = s.isMosaicBlur;
	rectKind = s.rectKind; polygonSides = s.polygonSides; starPoints = s.starPoints;
	arrowHead = s.arrowHead; lineKind = s.lineKind; numberStyle = s.numberStyle;
	arrowEnd = s.arrowEnd;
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
	isLineDash = pickB(isLineDash, s.isLineDash, b.isLineDash);
	isLineRound = pickB(isLineRound, s.isLineRound, b.isLineRound);
	isLine = pickB(isLine, s.isLine, b.isLine);
	isPenDash = pickB(isPenDash, s.isPenDash, b.isPenDash);
	isPenRound = pickB(isPenRound, s.isPenRound, b.isPenRound);
	isPenSoft = pickB(isPenSoft, s.isPenSoft, b.isPenSoft);
	isPenMarker = pickB(isPenMarker, s.isPenMarker, b.isPenMarker);
	isTextBold = pickB(isTextBold, s.isTextBold, b.isTextBold);
	isTextItalic = pickB(isTextItalic, s.isTextItalic, b.isTextItalic);
	isTextUnderline = pickB(isTextUnderline, s.isTextUnderline, b.isTextUnderline);
	isTextStroke = pickB(isTextStroke, s.isTextStroke, b.isTextStroke);
	// 字体是字符串：与 synced 不同就说明用户改过，保留当前值；否则回工具原默认
	textFontFamily = (_wcsicmp(textFontFamily.c_str(), s.textFontFamily.c_str()) != 0)
		? textFontFamily : b.textFontFamily;
	isHighlightBorder = pickB(isHighlightBorder, s.isHighlightBorder, b.isHighlightBorder);
	isHighlightEllipse = pickB(isHighlightEllipse, s.isHighlightEllipse, b.isHighlightEllipse);
	isMosaicBlur = pickB(isMosaicBlur, s.isMosaicBlur, b.isMosaicBlur);
	rectKind = pickI(rectKind, s.rectKind, b.rectKind);
	polygonSides = pickI(polygonSides, s.polygonSides, b.polygonSides);
	starPoints = pickI(starPoints, s.starPoints, b.starPoints);
	arrowHead = pickI(arrowHead, s.arrowHead, b.arrowHead);
	arrowEnd = pickI(arrowEnd, s.arrowEnd, b.arrowEnd);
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
	s.isLineDash = isLineDash;
	s.isLineRound = isLineRound;
	s.isLine = isLine;
	s.isPenDash = isPenDash;
	s.isPenSoft = isPenSoft;
	s.isPenMarker = isPenMarker;
	s.isPenRound = isPenRound;
	s.isPenFade = isPenFade;
	s.isTextBold = isTextBold;
	s.isTextItalic = isTextItalic;
	s.isTextUnderline = isTextUnderline;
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
	s.arrowEnd = arrowEnd;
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
	s.textFontFamily = textFontFamily;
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
	isLineDash = s.isLineDash;
	isLineRound = s.isLineRound;
	isLine = s.isLine;
	isPenDash = s.isPenDash;
	isPenSoft = s.isPenSoft;
	isPenMarker = s.isPenMarker;
	isPenRound = s.isPenRound;
	isPenFade = s.isPenFade;
	isTextBold = s.isTextBold;
	isTextItalic = s.isTextItalic;
	isTextUnderline = s.isTextUnderline;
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
	arrowEnd = s.arrowEnd;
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
	textFontFamily = s.textFontFamily;
	sliderMem = s.sliderMem;
	colorIndexMem = s.colorIndexMem;
}

int ToolSub::multiFormKey() const
{
	if (curToolId == L"line") return 1000 + lineKind;
	if (curToolId == L"arrow") {
		if (isLine) return 1500 + lineKind;   // 箭头栏的「线段」也是独立形态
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
	if (key == L"underline") return multiMixed_.underline;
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
		else if (curToolId == L"line") {
			// 标注组：虚线 / 圆头 / 形态都只属于自己这一组
			if (s.isLineDash != c.isLineDash) multiMixed_.dash = true;
			if (s.isLineRound != c.isLineRound) multiMixed_.round = true;
			if (s.lineKind != c.lineKind) multiMixed_.form = true;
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
			if (s.isTextUnderline != c.isTextUnderline) multiMixed_.underline = true;
			if (s.isTextStroke != c.isTextStroke || fdiff(s.textStrokeWidth, c.textStrokeWidth))
				multiMixed_.textStroke = true;
			if (_wcsicmp(s.textFontFamily.c_str(), c.textFontFamily.c_str()) != 0)
				multiMixed_.font = true;
		}
		else if (curToolId == L"pen") {
			if (s.isPenDash != c.isPenDash) multiMixed_.dash = true;
			if (s.isPenRound != c.isPenRound) multiMixed_.round = true;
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
		isLineDash = d.isLineDash;
		isRectDash = d.isRectDash;
		isPenDash = d.isPenDash;
	}
	if (!multiMixed_.round) {
		isArrowRound = d.isArrowRound;
		isLineRound = d.isLineRound;
		isPenRound = d.isPenRound;
	}
	if (!multiMixed_.fill) {
		isRectFill = d.isRectFill;
		isArrowFill = d.isArrowFill;
		isNumberFill = d.isNumberFill;
	}
	if (!multiMixed_.bold) isTextBold = d.isTextBold;
	if (!multiMixed_.italic) isTextItalic = d.isTextItalic;
	if (!multiMixed_.underline) isTextUnderline = d.isTextUnderline;
	if (!multiMixed_.textStroke) {
		isTextStroke = d.isTextStroke;
		textStrokeWidth = d.textStrokeWidth;
		strokeColorIndex = d.strokeColorIndex;
	}
	if (!multiMixed_.font) textFontFamily = d.textFontFamily;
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
	arrowEnd = d.arrowEnd;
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
	auto gray = [this](Ling::Button* b) { grayBtn(b); };
	const bool mixedSize = multiStyleActive_ && multiMixed_.size;
	if (slider) {
		if (embedded()) {
			// 右栏：只给自绘滑条本体换色（Slider 本身保持透明）
			if (sliderFill) sliderFill->setBg(mixedSize ? embedStyle_.sliderTrack : embedStyle_.sliderFill);
		}
		else {
			slider->setTrackColor(mixedSize ? 0xE5E5E5FFu : ToolbarTheme::sliderTrack);
			slider->setFillColor(mixedSize ? 0xE5E5E5FFu : ToolbarTheme::sliderFill);
			slider->setThumbColor(mixedSize ? 0xBDBDBDFFu : ToolbarTheme::sliderThumb);
			slider->setHoverThumbColor(mixedSize ? 0xBDBDBDFFu : ToolbarTheme::sliderThumb);
		}
	}
	if (sliderValue) {
		sliderValue->setColor(mixedSize ? Icon::ColorDisabled
			: (embedded() ? embedStyle_.sliderText : Icon::ColorNormal));
		if (mixedSize) sliderValue->setText(L"\u2014");
	}
	if (!multiStyleActive_) return;
	if (multiMixed_.dash) { gray(arrowDashBtn); gray(dashBtn); }
	if (multiMixed_.round) gray(arrowRoundBtn);
	if (multiMixed_.fill) gray(fillBtn);
	if (multiMixed_.bold) gray(boldBtn);
	if (multiMixed_.italic) gray(italicBtn);
	if (multiMixed_.underline) gray(underBtn);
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
	updateFontTrigger();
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
	// 右栏：颜色条（色号 + 透明度）跟着工具状态回填
	if (embedded()) {
		updateEmbedColorRow();
		updateEmbedStrokeColorRow();
	}
	if (fillBtn) applyToggleStyle(fillBtn, isRectFill);
	if (dashBtn) {
		bool on = isArrowDash;
		if (curToolId == L"rect") on = isRectDash;
		else if (curToolId == L"pen") on = isPenDash;
		applyToggleStyle(dashBtn, on);
	}
	if (roundBtn) refreshRoundBtnStyle();
	if (ellipseBtn) applyToggleStyle(ellipseBtn, isEllipse);
	if (rectBtn) applyToggleStyle(rectBtn, !isEllipse && rectKind == RectShape);
	if (polyBtn) applyToggleStyle(polyBtn, rectKind == PolygonShape && !isEllipse);
	if (starBtn) applyToggleStyle(starBtn, rectKind == StarShape && !isEllipse);
	if (customBtn) applyToggleStyle(customBtn, rectKind == CustomShape && !isEllipse);
	if (diamondBtn) applyToggleStyle(diamondBtn, rectKind == DiamondShape && !isEllipse);
	if (lineBtn) applyToggleStyle(lineBtn, isLine);
	if (softBtn) applyToggleStyle(softBtn, isPenSoft);
	if (markerBtn) applyToggleStyle(markerBtn, isPenMarker);
	if (penBaseBtn) applyToggleStyle(penBaseBtn, !isPenMarker && !isPenSoft);
	if (penRoundBtn) applyToggleStyle(penRoundBtn, isPenRound);
	if (boldBtn) applyToggleStyle(boldBtn, isTextBold);
	if (italicBtn) applyToggleStyle(italicBtn, isTextItalic);
	if (underBtn) applyToggleStyle(underBtn, isTextUnderline);
	if (strokeBtn) applyToggleStyle(strokeBtn, isTextStroke);
	if (hiEllipseBtn) applyToggleStyle(hiEllipseBtn, isHighlightEllipse);
	if (hiRectBtn) applyToggleStyle(hiRectBtn, !isHighlightEllipse);
	if (hiBorderBtn) applyToggleStyle(hiBorderBtn, isHighlightBorder);
	// 箭头组 / 标注组各有自己的虚线·圆头状态，按钮是同一对控件，按当前工具组取状态
	const bool lineGroup = (curToolId == L"line");
	if (arrowDashBtn) applyToggleStyle(arrowDashBtn, lineGroup ? isLineDash : isArrowDash);
	if (arrowRoundBtn) applyToggleStyle(arrowRoundBtn, lineGroup ? isLineRound : isArrowRound);
	refreshArrowHeadBtns();   // 线段 / 箭头形态 / 圆点端点
	if (overlayBtn) {
		if (overlayFlag) applyOverlayToggleStyle(*overlayFlag);
		else applyToggleStyle(overlayBtn, !isMosaicBlur);
	}
	refreshRectKindBtns();
	refreshLineKindBtns();
	refreshArrowHeadBtns();
	refreshNumberStyleBtns();
	refreshNestedTrigger();
	refreshMarkerOpacityStyle();
	updateFontTrigger();
	updateDashAvailability();
	// 全局同步：主滑条、二级气泡滑条（文字描边/圆角/透明度/边数/水印…）、右栏嵌入滑条
	syncOpenStyleControls();
}

void ToolSub::syncOpenStyleControls()
{
	if (syncingOpenControls_) return;
	syncingOpenControls_ = true;
	// 主滑条（含右栏整行滑轨的亮色本体）
	if (slider && curToolId != L"opacity") {
		slider->setValue(sliderVal);
		if (sliderFill) syncEmbedSliderFill(slider, sliderFill);
	}
	updateSliderValueLabel();
	syncSidesSlider();
	syncMarkerOpacitySlider();
	syncCornerSlider();
	// 右栏包浆 / 水印的独立滑轨
	if (patinaSizeSlider_) {
		patinaSizeSlider_->setValue((float)patinaWmSize);
		syncEmbedSliderFill(patinaSizeSlider_, patinaSizeFill_);
	}
	if (wmAngleSlider_) {
		wmAngleSlider_->setValue(watermarkAngle);
		syncEmbedSliderFill(wmAngleSlider_, wmAngleFill_);
	}
	// 二级属性气泡当前开着的滑条：值来源由气泡创建滑条时登记，统一回刷，
	// 不需要在这里按 Kind 列举控件（新增气泡无需再同步改这里）
	if (nestedPanel && nestedPanel->isOpen())
		nestedPanel->syncFromOwner();
	updateColorTriggerSwatch();
	updateTextStrokeControls();
	syncingOpenControls_ = false;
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
	if (patinaWmBtn || !patinaPlanBtns_.empty()) refreshPatinaBtns();
	if (markerBtn) applyToggleStyle(markerBtn, isPenMarker);
	refreshNumberStyleBtns();
}

RECT ToolSub::workAreaRect() const
{
	// 内嵌右栏：属性栏自己的窗口是隐藏的，取它所在显示器会跑偏；
	// 二级面板/颜色面板要按宿主窗口所在显示器的工作区夹紧。
	if (embedded() && embedHostWin_ && embedHostWin_->hwnd) {
		RECT wr{};
		GetWindowRect(embedHostWin_->hwnd, &wr);
		return ToolbarChrome::workAreaNear(wr);
	}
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

void ToolSub::getColorTriggerAnchor(float& screenCenterX, float& screenBottom) const
{
	if (colorPanelForStroke_ && colorAnchorCX_ >= 0.f) {
		screenCenterX = colorAnchorCX_;
		screenBottom = colorAnchorBottom_;
		return;
	}
	if (colorTrigger) {
		// 内嵌时节点在宿主窗口里，基准换成宿主窗口原点
		const float bx = embedHostWin_ ? (float)embedHostWin_->x : (float)x;
		const float by = embedHostWin_ ? (float)embedHostWin_->y : (float)y;
		screenCenterX = bx + colorTrigger->x + colorTrigger->w * 0.5f;
		screenBottom = by + colorTrigger->y + colorTrigger->h;
	}
	else {
		const RECT pr = panelScreenRect();
		screenCenterX = (pr.left + pr.right) * 0.5f;
		screenBottom = (float)pr.bottom;
	}
}

void ToolSub::styleToolbarBtn(Ling::Button* btn)
{
	if (embedded()) {
		// 右栏卡片网格：42×42 卡片，4 列整宽 202。
		// 水平间距交给容器的 space-between 精确均分（首卡贴左、末卡贴右），这里只管上下间距
		const auto& s = embedStyle_;
		btn->setSize(s.card, s.card);
		// 只带下间距：项与项之间恒为 gapY（上间距由前一项的下间距提供），
		// 首行前面是标题块，标题块自己已经带了下间距
		btn->setMargin(0.f, 0.f, 0.f, s.gapY);
		btn->setFlexGrow(0.f);
		btn->setFlexShrink(0.f);
		btn->setBorderRadius(s.radius);
		btn->setBg(s.cardBg);
		btn->setHoverBg(s.cardHover);
		btn->setAlignItems(Ling::Align::Center);
		btn->setJustifyContent(Ling::Justify::Center);
		return;
	}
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

// 悬停提示：右栏嵌入用图片编辑器那套自绘气泡（无系统 tooltip 的方角/延迟），
// 截图属性栏仍用原来的系统 tooltip
void ToolSub::bindTip(Ling::Button* b, const std::wstring& text)
{
	if (!b) return;
	if (embedded() && hoverTip_) {
		hoverTip_->bind(b, text);
		return;
	}
	tip->bind(b, text);
}

// 置灰：右栏卡片保留底色，只把图标本体变灰（截图栏仍是透明底）
void ToolSub::grayBtn(Ling::Button* b)
{
	if (!b) return;
	if (embedded()) {
		b->setBg(embedStyle_.cardBg);
		b->setHoverBg(embedStyle_.cardHover);
	}
	else {
		b->setBg(0);
		b->setHoverBg(0);
	}
	b->setColor(Icon::ColorDisabled);
	b->setHoverColor(Icon::ColorDisabled);
}

void ToolSub::applyToggleStyle(Ling::Button* btn, bool selected)
{
	if (embedded()) {
		const auto& s = embedStyle_;
		// 选中：底色持续保持亮一档 + 图标点亮；未选中：常态底色
		btn->setBg(selected ? s.cardHover : s.cardBg);
		btn->setHoverBg(s.cardHover);
		btn->setColor(selected ? s.active : s.icon);
		btn->setHoverColor(selected ? s.active : s.iconHover);
		return;
	}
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
	bindTip(btn, Lang::get(tipKey));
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
	bindTip(btn, Lang::get(tipKey));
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

// 右栏序号属性栏：4 张卡片 —— 字母序号 / Emoji / 取消填充 / 关闭尾巴。
// 数字序号是默认形态（工具栏按钮上已经有），这里不再重复；点当前形态 = 回到数字序号。
void ToolSub::buildEmbedNumberCards()
{
	numberStyleBtns.clear();
	numberStyleVals.clear();
	emojiTrigger = nullptr;
	// 右栏不放「当前序号」输入框：序号按画布上已有的序号自动递增
	numberInput = nullptr;

	auto addFormCard = [this](const wchar_t* icon, int style, const wchar_t* tipKey) {
		auto* btn = contentNode->makeChild<Ling::Button>();
		btn->setText(icon);
		styleToolbarBtn(btn);
		btn->setFontFamily(Icon::Family);
		btn->setFontSize(ToolbarTheme::iconSize);
		applyToggleStyle(btn, numberStyle == style);
		bindTip(btn, Lang::get(tipKey));
		btn->onClick.add([this, style](Ling::Button*) {
			const bool backToDigit = (numberStyle == style);
			numberStyle = backToDigit ? NumberDigit : style;
			saveLastInt(ToolKey::Number, DesignKey::Form, numberStyle);
			// 切形态即重建属性栏：Emoji 形态下面会出现内嵌表情选择框，
			// 其它形态则恢复颜色条 +「当前序号」行
			showNumberTools();
			win->onToolStyleChanged();
		});
		numberStyleBtns.push_back(btn);
		numberStyleVals.push_back(style);
		return btn;
	};
	addFormCard(Icon::NumberLetter, NumberLetter, L"tool.numberLetter");
	emojiTrigger = addFormCard(Icon::NumberEmoji, NumberEmoji, L"tool.numberEmoji");

	// 停用填充：高亮 = 只画描边、不填底色（圆形的禁止图标）
	makeNumberNoFillBtn();

	// 关闭尾巴（Emoji 序号没有尾巴，那种形态下由 refreshNumberStyleBtns 置灰）
	makeNumberNoTailBtn();
	refreshNumberStyleBtns();
}

// 右栏最下面一行「当前序号」：上一个 42×28 + 数字 98×28 + 下一个 42×28，
// 三者铺满 202 宽（42+98+42，余量 20 由 space-between 均分成 10 的两段间距）。
// 数字框可点进去直接改；两边按钮各 ∓1。
void ToolSub::initEmbedNumberValueRow()
{
	const auto& st = embedStyle_;
	const float rowW = std::max(120.f, embedW_ - 4.f);
	constexpr float rowH{ 28.f };
	constexpr float cell{ 42.f };
	constexpr float valueW{ 98.f };

	auto* row = contentNode->makeChild<Ling::Node>();
	row->setSize(rowW, rowH);
	row->setMargin(0.f, 0.f, 0.f, 10.f);
	row->setFlexDirection(Ling::FlexDirection::Row);
	row->setAlignItems(Ling::Align::Center);
	row->setJustifyContent(Ling::Justify::SpaceBetween);

	auto makeStepBtn = [this, row, cell, rowH, &st](bool prev) {
		auto* btn = row->makeChild<Ling::Button>();
		btn->setSize(cell, rowH);
		btn->setFlexGrow(0.f);
		btn->setFlexShrink(0.f);
		btn->setBg(st.sliderTrack);
		btn->setHoverBg(st.cardHover);
		btn->setBorderRadius(6.f);
		// 图标单独用一个可旋转的 Label：按钮底不跟着转（否则 42×28 会被转成竖条）
		auto* icon = btn->makeChild<RotateIconLabel>();
		icon->angle = prev ? 90.f : -90.f;   // 下拉箭头顺时针 90° 指左、逆时针 90° 指右
		icon->setText(Icon::Dropdown);
		icon->setFontFamily(Icon::Family);
		icon->setFontSize(14.f);
		icon->setColor(st.sliderUnit);
		// 图标不是按钮自己的文字，悬停变色要自己转发
		const UINT32 idleColor = st.sliderUnit, hotColor = st.sliderText;
		btn->onEnter.add([icon, hotColor](Ling::Button*) { icon->setColor(Ling::Color(hotColor)); });
		btn->onLeave.add([icon, idleColor](Ling::Button*) { icon->setColor(Ling::Color(idleColor)); });
		btn->onClick.add([this, prev](Ling::Button*) { stepNumber(prev ? -1 : 1); });
		return btn;
	};
	makeStepBtn(true);
	// 中间的数字框：保持 98 宽，不跟内容伸缩
	auto* box = row->makeChild<Ling::Node>();
	box->setSize(valueW, rowH);
	box->setFlexGrow(0.f);
	box->setFlexShrink(0.f);
	box->setBg(st.sliderTrack);
	box->setBorderRadius(6.f);

	numberInput = box->makeChild<Ling::TextBox>();
	numberInput->setPositionType(Ling::Position::Absolute);
	numberInput->setPosition(Ling::Edge::Left, 0.f);
	numberInput->setPosition(Ling::Edge::Top, 0.f);
	numberInput->setSize(valueW, rowH);
	numberInput->setBg(0);
	numberInput->setBorder(0.f, 0);
	numberInput->setPadding(0.f);
	numberInput->setSingleLine(true);
	numberInput->setVerticalCenter(true);
	numberInput->setTextAlignCenter(true);
	numberInput->setFontSize(12.f);
	numberInput->setColor(st.sliderText);
	// 图片编辑器是普通窗口，宿主失焦不该结束这里的编辑
	numberInput->setKeepFocusOnWindowBlur(true);
	numberInputSyncing = true;
	numberInput->setText(numberInputDisplay());
	numberInputSyncing = false;
	// 点进来全选：直接输入即可替换当前序号
	numberInput->onFocusChanged.add([this](Ling::TextBox*, bool focused) {
		if (!numberInput) return;
		if (focused) { numberInput->selectAll(); if (win) win->ensureTextInputIme(); }
		else syncNumberInput();   // 空文本 / 非规范输入 → 失焦时回写成当前序号
	});
	numberInput->onTextChanged.add([this](Ling::TextBox*, const std::wstring&) {
		applyNumberInputEdited();
	});

	makeStepBtn(false);
}

// 右栏 Emoji 序号：202×180 的内嵌表情选择框（外观与右栏文字输入框同一套），
// 只在 Emoji 形态出现 —— 它替代下面的颜色条与「当前序号」行。
// 一排 4 个；滚动条不画（要的是"能滚但看不到条"），滚轮照样能翻。
void ToolSub::initEmbedEmojiGrid()
{
	const auto& st = embedStyle_;
	const float rowW = std::max(120.f, embedW_ - 4.f);
	constexpr float boxH{ 180.f };
	constexpr float pad{ 8.f };
	constexpr int cols{ 4 };
	constexpr float gap{ 4.f };
	constexpr float cellH{ 40.f };
	// 4 列 + 3 个间距正好铺满内容宽，保证一排 4 个
	const float cellW = (rowW - pad * 2.f - gap * (cols - 1)) / (float)cols;

	embedEmojiBox_ = contentNode->makeChild<Ling::Node>();
	embedEmojiBox_->setSize(rowW, boxH);
	embedEmojiBox_->setMargin(0.f, 0.f, 0.f, 10.f);
	embedEmojiBox_->setBg(st.sliderTrack);
	embedEmojiBox_->setBorder(0.f, 0);
	embedEmojiBox_->setBorderRadius(8.f);
	embedEmojiBox_->setPadding(pad);
	embedEmojiBox_->setFlexDirection(Ling::FlexDirection::Column);
	// 滚动条只有视觉作用：关掉它，滚轮、代码滚动都照常
	// （悬停滑块的高亮也一并消失，右侧不再占一条车道）
	embedEmojiScroll_ = embedEmojiBox_->makeChild<Ling::ScrollerBox>();
	embedEmojiScroll_->setWidthPercent(100.f);
	embedEmojiScroll_->setHeight(boxH - pad * 2.f);
	embedEmojiScroll_->setScrollBarVisible(false);
	embedEmojiScroll_->setScrollStep(cellH + gap);   // 按行吸附（含行间距）

	auto* list = embedEmojiScroll_->content;
	embedEmojiList_ = list;
	list->setWidthPercent(100.f);
	list->setFlexDirection(Ling::FlexDirection::Row);
	list->setFlexWrap(Ling::Wrap::Wrap);
	list->setAlignItems(Ling::Align::FlexStart);
	list->setJustifyContent(Ling::Justify::Start);

	for (int i = 0; i < SerialEmoji::kCount; ++i) {
		const wchar_t* emoji = SerialEmoji::kList[i];
		auto* btn = list->makeChild<Ling::Button>();
		btn->setSize(cellW, cellH);
		btn->setFlexGrow(0.f);
		btn->setFlexShrink(0.f);
		// 图标之间留 4px：最后一列不加右边距，否则 4 个就排不下一行
		btn->setMargin(0.f, 0.f, (i % cols) + 1 < cols ? gap : 0.f, gap);
		btn->setText(emoji);
		btn->setFontFamily(L"Segoe UI Emoji");
		btn->setFontSize(26.f);
		// 彩色 emoji 用近黑作非彩色回退色即可，别用灰/绿 tint
		btn->setColor(0x000000FFu);
		btn->setHoverColor(0x000000FFu);
		btn->setBg(0);
		btn->setHoverBg(st.cardHover);
		btn->setBorderRadius(6.f);
		btn->onClick.add([this, emoji](Ling::Button*) {
			serialEmoji = emoji;
			refreshEmbedEmojiSelection();
			notifyStyleChanged();
		});
	}
	refreshEmbedEmojiSelection();
}

// 表情框里高亮当前选中的那个（只换底色，不重建节点）
void ToolSub::refreshEmbedEmojiSelection()
{
	if (!embedEmojiList_) return;
	const std::wstring cur = serialEmoji.empty() ? SerialEmoji::Default : serialEmoji;
	for (auto& child : embedEmojiList_->children) {
		auto* btn = castAs<Ling::Button>(child.get());
		if (!btn) continue;
		const bool on = (btn->getText() == cur);
		btn->setBg(on ? embedStyle_.cardHover : 0);
		btn->setHoverBg(embedStyle_.cardHover);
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
		bindTip(btn, Lang::get(tipKey));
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
		bindTip(emojiTrigger, tipText);
		emojiTrigger->onClick.add([this](Ling::Button*) {
			closeColorPanel();
			nestedPanel->openEmoji(workAreaRect(), emojiTrigger);
		});
		// 「停用填充 / 停用尾巴」放在选择表情右边；Emoji 形态下置灰不可用
		makeNumberNoFillBtn();
		makeNumberNoTailBtn();
	}
	else {
		buildNumberInput();
		// 属性栏提示文字是"停用xx"，两个开关排在序号输入框之后
		makeNumberNoFillBtn();
		makeNumberNoTailBtn();
	}
	refreshNumberStyleBtns();
}

void ToolSub::makeNumberNoFillBtn()
{
	// 停用填充：高亮 = 只画描边、不填底色（圆形的禁止图标）
	numberNoFillBtn_ = contentNode->makeChild<Ling::Button>();
	auto* noFill = numberNoFillBtn_;
	noFill->setText(Icon::Forbid);
	styleToolbarBtn(noFill);
	noFill->setFontFamily(Icon::Family);
	noFill->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(noFill, !isNumberFill);
	bindTip(noFill, Lang::get(L"tool.numberNoFill"));
	noFill->onClick.add([this, noFill](Ling::Button*) {
		// Emoji 序号没有圆身，填充/描边无从谈起
		if (numberStyle == NumberEmoji) return;
		isNumberFill = !isNumberFill;
		applyToggleStyle(noFill, !isNumberFill);
		win->onToolStyleChanged();
	});
	registerStyleToggle([this] { return !isNumberFill; }, [this] { isNumberFill = true; });
}

void ToolSub::makeNumberNoTailBtn()
{
	noTailBtn = contentNode->makeChild<Ling::Button>();
	noTailBtn->setText(Icon::NoTail);
	styleToolbarBtn(noTailBtn);
	noTailBtn->setFontFamily(Icon::Family);
	noTailBtn->setFontSize(ToolbarTheme::iconSize);
	applyToggleStyle(noTailBtn, isNumberNoTail);
	bindTip(noTailBtn, Lang::get(L"tool.numberNoTail"));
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
	if (!embedded()) {   // 右栏的数字框是固定 98 宽
		numberInput->setWidth(measureNumberInputW(text));
		sizeExtraW = measureNumberInputW(text) + 8.f;
		refreshSize();
	}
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
	// 序号 / 水印输入框编辑中：整段跳过 —— 既不结束编辑，也不抢它正在用的鼠标捕获
	// （拖选数字时鼠标划出属性栏，ReleaseCapture 会把选区打断）
	if (numberInput && numberInput->isFocused()) return;
	// 水印输入框与序号同一交互：鼠标移到画布只保持编辑，不因为移动就失焦。
	if (wmTextBox && wmTextBox->isFocused()) return;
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
	endTextInputMode();
}

bool ToolSub::watermarkEditActive() const
{
	return wmTextBox && wmTextBox->isFocused();
}

void ToolSub::endWatermarkEdit()
{
	if (wmTextBox && wmTextBox->isFocused()) wmTextBox->blur();
	endTextInputMode();
}

bool ToolSub::wheelNumberAt(int dir)
{
	if (!numberInput || dir == 0) return false;
	if (numberInput->isFocused()) return false;   // 编辑中不抢滚轮
	// 内嵌右栏：控件挂在宿主窗口里，命中测试必须换算到宿主客户区 ——
	// 自己的属性栏窗口是隐藏的，用它永远命不中（右栏「当前序号」滚轮失灵就是这个）
	Ling::WinBase* target = win;
	if (embedded()) {
		target = embedHostWin_;
		if (!target || !target->hwnd || !embedHost_ || !embedHost_->visual.IsVisible()) return false;
	}
	else if (!hwnd || !isVisible) {
		return false;
	}
	POINT p{};
	GetCursorPos(&p);
	ScreenToClient(target->hwnd, &p);
	if (!numberInput->isPosIn(p)) return false;
	stepNumber(dir);
	return true;
}

// 右栏颜色条右侧的百分比：悬停滚轮 ±1%，与图片编辑器固定属性行（背景色等）的颜色行
// 完全同一套交互。值的落点仍然走输入框的 onTextChanged（画笔 = 颜色透明度，其它 = 不透明度）
bool ToolSub::wheelEmbedColorAlpha(POINT pos, int dir)
{
	if (!embedded() || dir == 0) return false;
	// 文字描边那一行：滚轮同样改描边色的透明度
	if (embedStrokeAlpha_ && embedStrokeAlpha_->visual.IsVisible() && embedStrokeAlpha_->isPosIn(pos)) {
		const int next = std::clamp(textStrokeOpacity + dir, 10, 100);
		if (next != textStrokeOpacity) embedStrokeAlpha_->setText(std::to_wstring(next));
		return true;
	}
	if (!embedColorAlpha || !embedColorAlpha->visual.IsVisible()) return false;
	if (!embedColorAlpha->isPosIn(pos)) return false;
	const int cur = (curToolId == L"pen") ? penMarkerOpacity : rectOpacity;
	const int next = std::clamp(cur + dir, 0, 100);
	if (next == cur) return true;
	embedColorAlpha->setText(std::to_wstring(next));
	return true;
}

void ToolSub::stepNumber(int delta)
{
	if (!numberInput || delta == 0 || numberStyle == NumberEmoji) return;
	std::wstring text = numberInput->getText();
	if (text.empty()) text = numberInputDisplay();
	// 数字：直接 ∓1（左右按钮与悬停滚轮都走这里，规则只有一份）
	if (text.find_first_not_of(L"0123456789") == std::wstring::npos) {
		const int cur = _wtoi(text.c_str());
		const int next = std::clamp(cur + delta, 1, 9999);
		if (next == cur) return;
		numberInput->setText(std::to_wstring(next));
		return;
	}
	// 字母序号：A/B/…/Z/AA 解成序号再顺延
	if (numberStyle != NumberLetter) return;   // Emoji / 自定义文字不动
	int v = 0;
	for (wchar_t c : text) {
		c = (wchar_t)std::towupper(c);
		if (c < L'A' || c > L'Z') return;
		v = v * 26 + (c - L'A' + 1);
	}
	if (v <= 0) return;
	v = std::clamp(v + delta, 1, 9999);
	numberInput->setText(formatNumberLabel(NumberLetter, v));
}

float ToolSub::measureNumberInputW(const std::wstring& text) const
{
	const std::wstring sample = text.empty() ? L"1" : text;
		auto layout = Ling::D2D::get()->makeTextLayout(sample, DpiUtil::px(12.f, dpi));
	float tw = 0.f;
	if (layout) {
		DWRITE_TEXT_METRICS m{};
		layout->GetMetrics(&m);
		tw = DpiUtil::fromPx(m.widthIncludingTrailingWhitespace, dpi);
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
	// 属性栏输入框都是单行：回车确认（结束编辑），换行文本粘贴进来也压成一行。
	box->setSingleLine(true);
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
			// 右栏的数字框固定 98 宽，不跟着内容改宽
			if (!embedded()) {
				numberInput->setWidth(measureNumberInputW(selectedNumberLabel_));
				sizeExtraW = measureNumberInputW(selectedNumberLabel_) + 8.f;
			}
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
	// 右栏的数字框固定 98 宽，不需要按内容改宽/重排属性栏
	if (!embedded()) {
		numberInput->setWidth(measureNumberInputW(text));
		sizeExtraW = measureNumberInputW(text) + 8.f;
		refreshSize();
	}
	win->layoutTools();
}

void ToolSub::syncNumberInput()
{
	if (!numberInput) return;
	numberInputSyncing = true;
	numberInput->setText(numberInputDisplay());
	numberInputSyncing = false;
	if (!embedded()) numberInput->setWidth(measureNumberInputW(numberInputDisplay()));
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
	// 右栏那张卡片固定画「Emoji」这个字形（它是形态卡片，不是当前表情的预览）；
	// 选了哪个表情在表情面板里有选中态，不需要把卡片换成表情字符
	if (embedded()) return;
	emojiTrigger->setText(serialEmoji.empty() ? SerialEmoji::Default : serialEmoji);
}

void ToolSub::refreshNumberStyleBtns()
{
	for (size_t i = 0; i < numberStyleBtns.size() && i < numberStyleVals.size(); i++)
		applyToggleStyle(numberStyleBtns[i], numberStyle == numberStyleVals[i]);
	// 尾巴是属性、表情是工具：Emoji 形态下「停用尾巴」置灰不可用
	if (noTailBtn) {
		if (numberStyle == NumberEmoji) {
			grayBtn(noTailBtn);
		}
		else {
			applyToggleStyle(noTailBtn, isNumberNoTail);
		}
	}
	// 同理：Emoji 序号没有圆身，「停用填充」也无从生效
	if (numberNoFillBtn_) {
		if (numberStyle == NumberEmoji) {
			grayBtn(numberNoFillBtn_);
		}
		else {
			applyToggleStyle(numberNoFillBtn_, !isNumberFill);
		}
	}
	// 截图工具栏：Emoji 卡片只有"面板开着"时才亮一块底（普通卡片本来就没有常驻底色）；
	// 右栏卡片有常驻底色，亮灭由 applyToggleStyle 统一管，这里不能再去改底色，
	// 否则它一上来就被刷成透明、只有悬停才显出来。
	if (emojiTrigger && !embedded()) {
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
	bindTip(fillBtn, Lang::get(L"tool.rectFill"));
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
	bindTip(dashBtn, Lang::get(L"tool.dash"));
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
	bindTip(roundBtn, Lang::get(isEllipse ? L"tool.roundCornerEllipse" : L"tool.roundCorner"));
	roundBtn->onClick.add([this](Ling::Button*) {
		if (isEllipse || rectKind == CustomShape) return;
		closeColorPanel();
		if (embedded()) {
			// 右栏：圆角是栏里的整行滑轨，点卡片=开/关圆角，不弹二级气泡
			if (cornerRadius > 0.f) {
				lastCornerRadius = cornerRadius;
				cornerRadius = 0.f;
			}
			else {
				cornerRadius = lastCornerRadius > 0.f ? lastCornerRadius : 10.f;
			}
			refreshRoundBtnStyle();
			syncCornerSlider();
			win->onToolStyleChanged();
			return;
		}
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
	bindTip(btn, Lang::get(tipKey));
	btn->onClick.add([this, style](Ling::Button*) {
		// 再点同一个箭头 = 取消，回到初始属性里的默认箭头形态
		const int defaultHead = std::clamp(designInt(ToolKey::Arrow, DesignKey::Head, (int)ArrowDefault),
			(int)ArrowDefault, (int)ArrowFun);
		arrowHead = (arrowHead == style) ? defaultHead : style;
		isLine = false;   // 选任一箭头样式 = 退出「线段」模式
		arrowEnd = 0;     // 箭头形态与「圆点箭头」互斥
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
		applyToggleStyle(arrowHeadBtns[i], !isLine && arrowEnd != 2 && arrowHead == arrowHeadStyles[i]);
	if (lineBtn) applyToggleStyle(lineBtn, isLine);
	if (dotEndBtn) applyToggleStyle(dotEndBtn, !isLine && arrowEnd == 2);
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
	auto onChange = [this](float val) {
		if (syncingOpenControls_) return;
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
		};
	if (embedded()) {
		// 右栏：整行滑轨（深轨 + 亮色本体），左侧标签 + 右侧数值
		Ling::Label* valueLabel{ nullptr };
		const std::wstring tipKey = (curToolId == L"rect" || curToolId == L"arrow" || curToolId == L"line")
			? L"imageEdit.lineWidth" : getSliderTipKey();
		slider = mountEmbedSlider(sliderMin, sliderMax, sliderVal, onChange,
			tipKey.c_str(), sliderUnitText(), &valueLabel, &sliderFill);
		sliderValue = valueLabel;
		return;
	}
	// 与二级属性栏共用 PropSlider（尺寸 / 间距同一套）
	auto pair = PropSlider::mount(contentNode, sliderMin, sliderMax, sliderVal, onChange);
	slider = pair.slider;
	sliderValue = pair.value;
}

// 右栏嵌入：整行滑条 = 深色轨道 + 从左延伸的亮色本体（可拖）+ 左侧标签 + 右侧数值。
// 截图的 Slider 只负责拖动/滚轮/步进，视觉全部交给这行自绘，避免细轨与圆点跑出来。
Ling::Slider* ToolSub::mountEmbedSlider(float minV, float maxV, float val,
	std::function<void(float)> onChange, const wchar_t* labelKey, const wchar_t* unitText,
	Ling::Label** outValue, Ling::Node** outFill, Ling::Label** outLabel, Ling::Node** outRow)
{
	const auto& st = embedStyle_;
	const float rowW = std::max(120.f, embedW_ - 4.f);
	const float rowH = 28.f;
	constexpr float railW{ 150.f };
	constexpr float numGap{ 10.f };
	constexpr float numW{ 42.f };

	auto* row = contentNode->makeChild<Ling::Node>();
	row->setSize(rowW, rowH);
	row->setMargin(0.f, 0.f, 0.f, 10.f);   // 项与项之间 10（与卡片网格的 gapY 一致）
	row->setBg(0);

	// 滑轨：只有这一块是可滑行程
	auto* rail = row->makeChild<Ling::Node>();
	rail->setPositionType(Ling::Position::Absolute);
	rail->setPosition(Ling::Edge::Left, 0.f);
	rail->setPosition(Ling::Edge::Top, 0.f);
	rail->setSize(railW, rowH);
	rail->setBg(st.sliderTrack);
	rail->setBorderRadius(6.f);

	auto* fill = rail->makeChild<Ling::Node>();
	fill->setPositionType(Ling::Position::Absolute);
	fill->setPosition(Ling::Edge::Left, 0.f);
	fill->setPosition(Ling::Edge::Top, 0.f);
	fill->setSize(0.f, rowH);
	// 直角：两端由滑轨的圆角裁剪，视觉上是同一块底分成亮/暗两段
	fill->setBorderRadius(0.f);
	fill->setBg(st.sliderFill);

	auto* label = row->makeChild<Ling::Label>();
	label->setPositionType(Ling::Position::Absolute);
	label->setPosition(Ling::Edge::Left, 10.f);
	label->setPosition(Ling::Edge::Top, 6.f);
	label->setSize(railW - 16.f, 16.f);
	label->setText(labelKey ? Lang::get(labelKey) : L"");
	label->setFontSize(12.f);
	label->setColor(st.sliderLabel);

	// 数值栏：独立一块，样式与右栏固定属性行一致
	auto* numBox = row->makeChild<Ling::Node>();
	numBox->setPositionType(Ling::Position::Absolute);
	numBox->setPosition(Ling::Edge::Left, railW + numGap);
	numBox->setPosition(Ling::Edge::Top, 0.f);
	numBox->setSize(numW, rowH);
	numBox->setBg(st.sliderTrack);
	numBox->setBorderRadius(6.f);

	auto* valueLabel = numBox->makeChild<Ling::Label>();
	valueLabel->setPositionType(Ling::Position::Absolute);
	valueLabel->setPosition(Ling::Edge::Left, 5.f);
	valueLabel->setPosition(Ling::Edge::Top, 6.f);
	valueLabel->setSize(22.f, 16.f);
	valueLabel->setText(std::to_wstring((int)std::lround(val)));
	valueLabel->setFontSize(12.f);
	valueLabel->setColor(st.sliderText);

	// 单位：与固定属性行同一套（右侧、10 号灰、Top 7 高 14）
	if (unitText && unitText[0]) {
		auto* unit = numBox->makeChild<Ling::Label>();
		unit->setPositionType(Ling::Position::Absolute);
		unit->setPosition(Ling::Edge::Right, wcscmp(unitText, L"%") == 0 ? 2.f : 5.f);
		unit->setPosition(Ling::Edge::Top, 7.f);
		unit->setSize(12.f, 14.f);
		unit->setText(unitText);
		unit->setFontSize(10.f);
		unit->setJustifyContent(Ling::Justify::End);
		unit->setColor(st.sliderUnit);
	}

	// 覆盖整行的透明 Slider：只吃拖动/滚轮，不画细轨和圆点
	auto* sl = row->makeChild<Ling::Slider>();
	sl->setPositionType(Ling::Position::Absolute);
	sl->setPosition(Ling::Edge::Left, 0.f);
	sl->setPosition(Ling::Edge::Top, 0.f);
	sl->setSize(railW, rowH);
	sl->setRange(minV, maxV);
	sl->setValue(val);
	sl->setStep(1.f);
	sl->setTrackFullWidth(true);
	sl->setTrackColor(0);
	sl->setFillColor(0);
	sl->setThumbColor(0);
	sl->setHoverThumbColor(0);
	sl->onValueChanged.add([this, onChange, valueLabel, fill, sl](Ling::Slider*, float v) {
		syncEmbedSliderFill(sl, fill);
		if (valueLabel) valueLabel->setText(std::to_wstring((int)std::lround(v)));
		if (onChange) onChange(v);
		});
	syncEmbedSliderFill(sl, fill);
	if (outValue) *outValue = valueLabel;
	if (outFill) *outFill = fill;
	if (outLabel) *outLabel = label;
	if (outRow) *outRow = row;
	return sl;
}

void ToolSub::syncEmbedSliderFill(Ling::Slider* s, Ling::Node* fill)
{
	if (!s || !fill) return;
	const float span = std::max(0.01f, s->getMax() - s->getMin());
	const float t = std::clamp((s->getValue() - s->getMin()) / span, 0.f, 1.f);
	fill->setWidth(t * 150.f);
}

// 右栏颜色条：左块（色块 + #RRGGBB）+ 间距 10 + 右数值栏（透明度 + %），与背景色行同款
void ToolSub::initEmbedColorRow()
{
	const auto& st = embedStyle_;
	const float rowW = std::max(120.f, embedW_ - 4.f);
	const float rowH = 28.f;
	constexpr float railW{ 150.f };
	constexpr float numGap{ 10.f };
	constexpr float numW{ 42.f };

	auto* row = contentNode->makeChild<Ling::Node>();
	row->setSize(rowW, rowH);
	row->setMargin(0.f, 0.f, 0.f, 10.f);   // 项与项之间 10（与卡片网格的 gapY 一致）

	auto* left = row->makeChild<Ling::Node>();
	left->setPositionType(Ling::Position::Absolute);
	left->setPosition(Ling::Edge::Left, 0.f);
	left->setPosition(Ling::Edge::Top, 0.f);
	left->setSize(railW, rowH);
	left->setBg(st.sliderTrack);
	left->setBorderRadius(6.f);

	// 只有色块可点：打开颜色面板（色号改成可直接编辑，不再整行点开）
	embedColorSwatch = left->makeChild<ColorSwatchCanvas>();
	embedColorSwatch->setPositionType(Ling::Position::Absolute);
	embedColorSwatch->setPosition(Ling::Edge::Left, 5.f);
	embedColorSwatch->setPosition(Ling::Edge::Top, 5.f);
	embedColorSwatch->setSize(18.f, 18.f);
	embedColorSwatch->setBorderRadius(4.f);
	embedColorSwatch->setBg(0xFFFFFFFF);

	auto* hit = left->makeChild<Ling::Button>();
	hit->setPositionType(Ling::Position::Absolute);
	hit->setPosition(Ling::Edge::Left, 5.f);
	hit->setPosition(Ling::Edge::Top, 5.f);
	hit->setSize(18.f, 18.f);
	hit->setBg(0);
	hit->setHoverBg(0);
	hit->setBorderRadius(4.f);
	hit->onClick.add([this, hit](Ling::Button*) {
		// 图片编辑器：用宿主的自绘取色窗；截图属性栏由 ToolColorPanel 复用同一取色窗
		if (embedColorPickerHandler) {
			embedColorPickerHandler(false, hit);
			return;
		}
		toggleColorPanel(false);
		});

	// 色号：可直接编辑（回车/失焦生效，满 6 位十六进制才改色）
	embedColorHex = left->makeChild<Ling::TextBox>();
	embedColorHex->setPositionType(Ling::Position::Absolute);
	embedColorHex->setPosition(Ling::Edge::Left, 29.f);
	embedColorHex->setPosition(Ling::Edge::Top, 0.f);
	embedColorHex->setSize(100.f, rowH);
	embedColorHex->setBg(0);
	embedColorHex->setPadding(0.f);
	embedColorHex->setSingleLine(true);
	embedColorHex->setVerticalCenter(true);
	embedColorHex->setFontSize(12.f);
	embedColorHex->setColor(st.sliderText);
	embedColorHex->onTextChanged.add([this](Ling::TextBox*, const std::wstring& t) {
		if (updatingEmbedColor_) return;
		uint32_t v = 0;
		if (!parseHex6Color(t, v)) return;
		const UINT32 rgba = (v << 8) | 0xFFu;
		if (rgba == colors[selectColorIndex]) return;
		selectColorByValue(rgba);
		notifyStyleChanged();
		});
	embedColorHex->onFocusChanged.add([this](Ling::TextBox*, bool focused) {
		if (!focused) updateEmbedColorRow();   // 输入不完整：失焦收回当前色号
		});

	auto* numBox = row->makeChild<Ling::Node>();
	numBox->setPositionType(Ling::Position::Absolute);
	numBox->setPosition(Ling::Edge::Left, railW + numGap);
	numBox->setPosition(Ling::Edge::Top, 0.f);
	numBox->setSize(numW, rowH);
	numBox->setBg(st.sliderTrack);
	numBox->setBorderRadius(6.f);

	embedColorAlpha = numBox->makeChild<Ling::TextBox>();
	embedColorAlpha->setPositionType(Ling::Position::Absolute);
	embedColorAlpha->setPosition(Ling::Edge::Left, 5.f);
	embedColorAlpha->setPosition(Ling::Edge::Top, 0.f);
	embedColorAlpha->setSize(22.f, 28.f);
	embedColorAlpha->setBg(0);
	embedColorAlpha->setPadding(0.f);
	embedColorAlpha->setSingleLine(true);
	embedColorAlpha->setVerticalCenter(true);
	embedColorAlpha->setColor(st.sliderText);
	embedColorAlpha->setFontSize(12.f);
	embedColorAlpha->onTextChanged.add([this](Ling::TextBox*, const std::wstring& t) {
		if (updatingEmbedColor_) return;
		setEmbedColorOpacity(std::clamp(_wtoi(t.c_str()), 0, 100));
		});

	auto* unit = numBox->makeChild<Ling::Label>();
	unit->setPositionType(Ling::Position::Absolute);
	unit->setPosition(Ling::Edge::Right, 2.f);
	unit->setPosition(Ling::Edge::Top, 7.f);
	unit->setSize(12.f, 14.f);
	unit->setText(L"%");
	unit->setFontSize(10.f);
	unit->setJustifyContent(Ling::Justify::End);
	unit->setColor(st.sliderUnit);

	updateEmbedColorRow();
}

void ToolSub::updateEmbedColorRow()
{
	if (!embedColorHex && !embedColorSwatch && !embedColorAlpha) return;
	const UINT32 c = colors[selectColorIndex];
	wchar_t buf[16]{};
	swprintf_s(buf, L"#%06X", (unsigned)((c >> 8) & 0xFFFFFF));
	if (embedColorHex && !embedColorHex->isFocused()) {
		updatingEmbedColor_ = true;
		embedColorHex->setText(buf);
		updatingEmbedColor_ = false;
	}
	if (embedColorSwatch) {
		embedColorSwatch->setBg(getSelectedColorDisplayValue());
		embedColorSwatch->setBorder(0.f, 0);   // 无描边（圆角描边看起来像噪点）
	}
	if (embedColorAlpha && !embedColorAlpha->isFocused()) {
		// 画笔的 % 是颜色透明度（荧光笔 30 / 其它形态不透明），水印是水印不透明度，
		// 其它工具是形状不透明度
		const int pct = embedColorOpacity();
		updatingEmbedColor_ = true;
		embedColorAlpha->setText(std::to_wstring(pct));
		updatingEmbedColor_ = false;
	}
}

int ToolSub::embedColorOpacity() const
{
	if (curToolId == L"pen") return penMarkerOpacity;
	if (curToolId == L"watermark") return watermarkOpacity;
	return rectOpacity;
}

void ToolSub::embedColorOpacityRange(int& mn, int& mx) const
{
	mn = 10;
	mx = 100;
}

void ToolSub::setEmbedColorOpacity(int percent)
{
	percent = std::clamp(percent, 10, 100);
	// 画笔 / 水印 / 其它标注：% 统一表示颜色的透明度（10–100）。
	if (curToolId == L"pen") {
		const int v = percent;
		if (v != penMarkerOpacity) {
			penMarkerOpacity = v;
			rememberOpacity(v);
		}
	}
	else if (curToolId == L"watermark") {
		const int v = percent;
		if (v != watermarkOpacity) watermarkOpacity = v;
	}
	else {
		const int v = percent;
		if (v != rectOpacity) {
			rectOpacity = v;
			rememberOpacity(v);
		}
	}
	updateColorTriggerSwatch();
	if (embedded() && isTextStroke) updateEmbedStrokeColorRow();
	if (nestedPanel && nestedPanel->kind() == ToolNestedPanel::Kind::TextStroke)
		nestedPanel->refreshTextStrokeSwatch();
	notifyStyleChanged();
}

void ToolSub::applyEmbedColor(bool stroke, UINT32 rgba, int percent)
{
	// 颜色本身恒不透明：alpha 由百分比单独表达，色板按纯色匹配才不会把预设色变成自定义色
	const UINT32 rgb = rgba | 0xFFu;
	if (stroke) {
		selectStrokeColorByValue(rgb);
		textStrokeOpacity = std::clamp(percent, 10, 100);
		updateEmbedStrokeColorRow();
		if (nestedPanel && nestedPanel->kind() == ToolNestedPanel::Kind::TextStroke)
			nestedPanel->refreshTextStrokeSwatch();
		notifyStyleChanged();
		return;
	}
	selectColorByValue(rgb);
	setEmbedColorOpacity(percent);
}

// 默认形态是多边形/星形时，主栏里的第二条滑条：边数 / 角数。
// 默认形态的按钮不在属性栏里，没有它就没有入口改边数/角数。
void ToolSub::initSidesSlider(bool star)
{
	auto onChange = [this, star](float nv) {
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
		};
	if (embedded()) {
		// 右栏：边数/角数是栏内一条整行滑轨（与其它滑轨统一样式），随形态切换星形角数/多边形边数
		auto onEmbedChange = [this](float nv) {
			if (suppressSidesSlider) return;
			if (!sidesSliderActive()) { syncSidesSlider(); return; }
			const int v = std::clamp((int)std::lround(nv), 3, 20);
			const bool st = (rectKind == StarShape);
			if (st) starPoints = v;
			else polygonSides = v;
			rememberShapeSides(st, v);
			applyShapeSidesLive(st, v);
			notifyStyleChanged();
			pulseShapePreview();
			};
		Ling::Label* valueLabel{ nullptr };
		sidesSliderStar = (rectKind == StarShape);
		sidesSlider = mountEmbedSlider(3.f, 20.f,
			sidesSliderStar ? (float)starPoints : (float)polygonSides,
			onEmbedChange, sidesSliderStar ? L"imageEdit.pointsLabel" : L"imageEdit.sidesLabel", L"n",
			&valueLabel, &sidesFill, &sidesEmbedLabel);
		sidesValue = valueLabel;
		refreshSidesSliderStyle();
		return;
	}
	auto pair = PropSlider::mount(contentNode, 3.f, 20.f,
		star ? (float)starPoints : (float)polygonSides, onChange);
	sidesSlider = pair.slider;
	sidesValue = pair.value;
	sidesSliderStar = star;
	refreshSidesSliderStyle();
}

// 右栏：圆角也是一条整行滑轨（只有「圆角」卡片选中时出现）
void ToolSub::initCornerSlider()
{
	auto onChange = [this](float v) {
		if (suppressCorner) return;
		cornerRadius = std::clamp(v, 0.f, 100.f);
		if (cornerRadius > 0.f) lastCornerRadius = cornerRadius;
		rememberCornerRadius(cornerRadius);
		applyCornerRadiusLive();
		notifyStyleChanged();
		};
	Ling::Label* valueLabel{ nullptr };
	cornerSlider = mountEmbedSlider(0.f, 100.f, cornerRadius, onChange,
		L"tool.roundCorner", L"Px", &valueLabel, nullptr);
}

void ToolSub::syncCornerSlider()
{
	if (!cornerSlider) return;
	suppressCorner = true;
	cornerSlider->setValue(cornerRadius);
	suppressCorner = false;
}

// 右栏：形态变化后同步「边数/角数」「圆角」两条滑轨的语义与显隐
void ToolSub::updateEmbedFormRows()
{
	if (!embedded()) return;
	const bool starForm = !isEllipse && rectKind == StarShape;
	if (sidesSliderStar != starForm) {
		sidesSliderStar = starForm;
		if (sidesEmbedLabel)
			sidesEmbedLabel->setText(Lang::get(starForm ? L"imageEdit.pointsLabel" : L"imageEdit.sidesLabel"));
		syncSidesSlider();
	}
	auto setRow = [](Ling::Slider* s, bool on) {
		if (!s || !s->parent) return;
		if (on) s->parent->show();
		else s->parent->hide();
		};
	setRow(sidesSlider, !isEllipse && (rectKind == PolygonShape || rectKind == StarShape));
	// 圆角滑条只在「圆角」选中（cornerRadius > 0）时出现；椭圆与自定义形状没有圆角
	setRow(cornerSlider, !isEllipse && rectKind != CustomShape && cornerRadius > 0.f);
}

// 主滑条单位：线宽/圆角/字号/大小都是像素，透明度是百分比
const wchar_t* ToolSub::sliderUnitText() const
{
	if (curToolId == L"opacity") return L"%";
	return L"Px";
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
	if (embedded()) {
		// 右栏：滑条本体是自绘的亮色块，只调它的颜色（Slider 本身保持透明）
		if (sidesFill) sidesFill->setBg(on ? embedStyle_.sliderFill
			: (embedStyle_.sliderFill & 0xFFFFFF00u) | 0x33u);
		if (sidesValue) sidesValue->setColor(on ? embedStyle_.sliderText : disabled);
	}
	else {
		sidesSlider->setTrackColor(on ? ToolbarTheme::sliderTrack : disabledTrack);
		sidesSlider->setFillColor(on ? ToolbarTheme::sliderFill : disabledTrack);
		sidesSlider->setThumbColor(on ? ToolbarTheme::sliderThumb : disabled);
		sidesSlider->setHoverThumbColor(on ? ToolbarTheme::sliderThumb : disabled);
		if (sidesValue) sidesValue->setColor(on ? Icon::ColorNormal : disabled);
	}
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
	auto onChange = [this](float nv) {
		if (suppressMarkerOpacity) return;
		// 当前不是荧光笔：滑条已置灰，拖动不生效
		if (!markerOpacityActive()) { syncMarkerOpacitySlider(); return; }
		penMarkerOpacity = std::clamp((int)std::lround(nv), 10, 100);
		rememberOpacity(penMarkerOpacity);
		// 选中/刚画完的荧光笔本体立即跟着变；没有本体时画一条半透明笔迹预览
		applyLiveHighlighterStyle();
		notifyStyleChanged();
		setPenOpacityPreview(true);
		};
	if (embedded()) {
		Ling::Label* valueLabel{ nullptr };
		markerOpacitySlider = mountEmbedSlider(10.f, 100.f, (float)penMarkerOpacity, onChange,
			L"tool.markerOpacity", L"%", &valueLabel, &markerOpacityFill, nullptr, &markerOpacityRow_);
		markerOpacityValue = valueLabel;
		updateMarkerOpacityRow();
		return;
	}
	auto pair = PropSlider::mount(contentNode, 10.f, 100.f, (float)penMarkerOpacity, onChange);
	markerOpacitySlider = pair.slider;
	markerOpacityValue = pair.value;
	refreshMarkerOpacityStyle();
}

bool ToolSub::markerOpacityActive() const
{
	return markerOpacitySlider && isPenMarker && !isPenSoft;
}

// 右栏：荧光笔透明度那一行只在荧光笔开启时出现（其它形态整行收起、不占高度）
void ToolSub::updateMarkerOpacityRow()
{
	if (!markerOpacityRow_) return;
	if (isPenMarker && !isPenSoft) markerOpacityRow_->show();
	else markerOpacityRow_->hide();
	refreshMarkerOpacityStyle();
}

void ToolSub::refreshMarkerOpacityStyle()
{
	if (!markerOpacitySlider) return;
	const bool on = markerOpacityActive();
	const UINT32 disabled = Icon::ColorDisabled;
	const UINT32 disabledTrack = (disabled & 0xFFFFFF00u) | 0x33u;
	if (embedded()) {
		if (markerOpacityFill) markerOpacityFill->setBg(on ? embedStyle_.sliderFill
			: (embedStyle_.sliderFill & 0xFFFFFF00u) | 0x33u);
		if (markerOpacityValue) markerOpacityValue->setColor(on ? embedStyle_.sliderText : disabled);
	}
	else {
		markerOpacitySlider->setTrackColor(on ? ToolbarTheme::sliderTrack : disabledTrack);
		markerOpacitySlider->setFillColor(on ? ToolbarTheme::sliderFill : disabledTrack);
		markerOpacitySlider->setThumbColor(on ? ToolbarTheme::sliderThumb : disabled);
		markerOpacitySlider->setHoverThumbColor(on ? ToolbarTheme::sliderThumb : disabled);
		if (markerOpacityValue) markerOpacityValue->setColor(on ? Icon::ColorNormal : disabled);
	}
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
	// 画笔（常规 / 软笔 / 渐隐画笔）的滑条统一叫「线宽」
	if (curToolId == L"pen") return L"tool.strokeWidth";
	if (curToolId == L"text") return L"tool.fontSizeTip";   // 字号
	if (curToolId == L"number") {
		return numberStyle == NumberEmoji ? L"tool.emojiSize" : L"tool.numberSize";
	}
	// 马赛克（马赛克 / 模糊）与包浆的主滑条都叫「强度」
	if (curToolId == L"mosaic") return L"tool.intensity";
	if (curToolId == L"patina") return L"tool.intensity";
	if (curToolId == L"watermark") return L"imageEdit.sizeLabel";   // 大小
	if (curToolId == L"highlight") return L"tool.strokeWidth";
	if (curToolId == L"opacity") return L"pin.opacityTool";
	return L"tool.strokeWidth";
}

float ToolSub::toPx(float logical) const
{
	return std::floor(DpiUtil::px(logical, dpi));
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
		const float pad = DpiUtil::px(ToolbarTheme::shadowPad, dpi);
		contentNode->setPosition(Ling::Edge::Top, pad);
		contentNode->setPosition(Ling::Edge::Bottom, pad);
	}
	if (hasTools) refreshSize();
	refresh();
}

void ToolSub::bindEmbedCursor(Ling::WinBase* hostWin)
{
	if (embedCursorWin_) {
		embedCursorWin_->onCursor.remove(embedCursorTok_);
		embedCursorWin_ = nullptr;
	}
	if (!hostWin) return;
	embedCursorWin_ = hostWin;
	embedCursorTok_ = hostWin->onCursor.add([this](bool* handled) {
		if (!embedded() || !embedHost_ || !embedHost_->visual.IsVisible()) return;
		if (!handled || *handled) return;
		POINT p{};
		if (!GetCursorPos(&p)) return;
		ScreenToClient(embedHostWin_->hwnd, &p);
		if (!hitSliderNode(embedHost_, p)) return;
		SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
		*handled = true;
	});
}

void ToolSub::setEmbedHost(Ling::Node* host, Ling::WinBase* hostWin)
{
	if (embedHost_ == host) return;
	hideTools();
	embedHost_ = host;
	embedStage_ = nullptr;   // 旧宿主上的暂存层随 removeAllChildren 一起销毁
	if (host) {
		if (!ownContent_) ownContent_ = contentNode;
		embedHostWin_ = hostWin;
		// 接管宿主容器的排版：4 列卡片折行、贴满 202 宽（与属性行右边缘对齐）、首尾贴边
		host->removeAllChildren();
		host->setFlexDirection(Ling::FlexDirection::Row);
		host->setFlexWrap(Ling::Wrap::Wrap);
		host->setAlignItems(Ling::Align::FlexStart);
		host->setJustifyContent(Ling::Justify::SpaceBetween);
		host->setPaddingLeft(0.f);
		host->setPaddingRight(0.f);
		// 顶部 14 与底部 10 都写在标题块 / 末项 margin 里，宿主不再加 padding
		host->setPaddingTop(0.f);
		host->setPaddingBottom(0.f);
		contentNode = host;
		// 悬停气泡挂到宿主窗口上，坐标才和节点一致
		hoverTip_.reset();
		if (hostWin) {
			hoverTip_ = std::make_unique<SettingUi::HoverTip>(hostWin);
			// 卡片网格排得密，气泡会盖住旁边的卡片：锚点一失焦就收，
			// 否则旧提示粘住、旁边卡片也触发不了新提示
			hoverTip_->setDismissOnLeave(true);
		}
		bindEmbedCursor(hostWin);
	}
	else {
		bindEmbedCursor(nullptr);
		embedHostWin_ = nullptr;
		contentNode = ownContent_;
		hoverTip_.reset();
	}
}

// 内嵌时滚轮事件只到宿主窗口：序号「当前序号」数字框上的滚动 = 快速换值。
// 统一由图片编辑器的 onWheelAdjust → wheelNumberAt 转发，这里不再单独订阅，避免加减两次。

void ToolSub::setEmbedWidth(float logicW)
{
	embedW_ = std::max(0.f, logicW);
	if (embedded()) {
		// 内嵌：内容直接排在宿主容器里，属性栏自己的窗口不参与任何尺寸/位置
		if (tip) tip->setDelayMs(120);
		if (hasTools) refreshSize();
		return;
	}
	if (tip) tip->setDelayMs(1000);
	if (hasTools) refreshSize();
	layout();
	refresh();
}

void ToolSub::setEmbedStyle(const EmbedStyle& s)
{
	embedStyle_ = s;
	// 面板底色跟右栏一致（不再用截图工具栏的气泡色）
	if (brushBg && s.panelBg) brushBg->SetColor(Ling::Color(s.panelBg).getD2DColor());
	if (embedded()) return;   // 内嵌时排版由宿主容器决定
	if (contentNode) {
		contentNode->setPaddingLeft(2.f);
		contentNode->setPaddingRight(2.f);
	}
	if (hasTools) refreshSize();
	layout();
	refresh();
}

void ToolSub::setBubbleBorderless(bool on)
{
	bubbleBorderless_ = on;
	// 三级弹层（颜色面板 / 嵌套属性气泡）同属图片编辑器的弹出层，也要去掉描边
	if (colorPanel) colorPanel->setBorderless(on);
	if (fontPanel) fontPanel->setBorderless(on);
	if (nestedPanel) nestedPanel->setBorderless(on);
}

// 打开工具时的「形态」取值：图片编辑器（右栏嵌入）不预选任何形态卡片，
// 一律回到「初始属性」的配置款（配置款本来就不在属性栏里重复出现 → 没有一张卡是亮的）。
int ToolSub::formRememberInt(const wchar_t* tool, const wchar_t* key, int def)
{
	if (embedded()) return designInt(tool, key, def);
	return rememberInt(tool, key, def);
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
	if (embedded()) {
		// 内嵌：只定义卡片/图标的尺寸口径，窗口尺寸和内容高度都交给宿主布局
		ToolbarTheme::propPad = 2.f;
		ToolbarTheme::iconSize = embedStyle_.iconSize;
		return;
	}
	const float iconSlot = ToolbarTheme::iconSize + ToolbarTheme::propGap;
	auto pxW = toPx(ToolbarTheme::propPad) * 2.f
		+ toPx(iconSlot) * nIcons
		+ toPx(sizeExtraW)
		+ toPx(PropSlider::rowLogicW() * ((hasSidesSliderBar || hasMarkerOpacityBar) ? 2.f : 1.f))
		+ toPx(ToolbarTheme::shadowPad) * 2.f;
	setSize(DpiUtil::fromPx(pxW, dpi), DpiUtil::fromPx(getDesiredHeight(), dpi));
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
	// 内嵌右栏：卡片/图标尺寸由 EmbedStyle 固定，跟截图工具栏的尺寸设置无关，
	// 更不能去改宿主容器的内边距（那会把 202 宽的行挤出去）
	if (embedded()) return;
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
	if (fontTrigger) {
		const float marginV = (btnSize - kFontFieldH) * 0.5f;
		fontTrigger->setMargin(kFontFieldMarginH, marginV, kFontFieldMarginH, marginV);
	}
	if (translateLangTrigger) {
		const float marginV = (btnSize - kFontFieldH) * 0.5f;
		translateLangTrigger->setMargin(kFontFieldMarginH, marginV, kFontFieldMarginH, marginV);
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

UINT32 ToolSub::getSelectedColorDisplayValue() const
{
	const UINT32 c = colors[selectColorIndex];
	const int pct = std::clamp(embedColorOpacity(), 0, 100);
	// 色板颜色自身也带透明度（「初始属性 > 初始颜色」的 %），色块要按最终落笔的 alpha 显示
	const float a = (float)(c & 0xFFu) / 255.f * (float)pct / 100.f;
	return (c & 0xFFFFFF00u) | ((UINT32)std::lround(255.f * a) & 0xFFu);
}

D2D1_COLOR_F ToolSub::getTextStrokeColor() const
{
	return Ling::Color(colors[strokeColorIndex]).getD2DColor();
}

UINT32 ToolSub::getTextStrokeColorValue() const
{
	return colors[strokeColorIndex];
}

UINT32 ToolSub::getTextStrokeColorDisplayValue() const
{
	const UINT32 c = colors[strokeColorIndex];
	const float textAlpha = std::clamp(rectOpacity, 10, 100) / 100.f;
	const float strokeAlpha = std::clamp(textStrokeOpacity, 10, 100) / 100.f;
	const UINT32 a = (UINT32)std::lround(255.f * textAlpha * strokeAlpha);
	return (c & 0xFFFFFF00u) | (a & 0xFFu);
}

float ToolSub::getTextStrokeWidthPx() const
{
	return DpiUtil::px(textStrokeWidth, dpi);
}

void ToolSub::setTextStrokeWidthPx(float px)
{
	textStrokeWidth = std::clamp(DpiUtil::fromPx(px, dpi), 1.f, 33.f);
}

float ToolSub::getSliderVal() const
{
	return DpiUtil::px(sliderVal, dpi);
}

float ToolSub::getSliderLogicalVal() const
{
	return sliderVal;
}

bool ToolSub::hasContent()
{
	return hasTools;
}

void ToolSub::hideTools()
{
	endTextInputMode();
	pendingShow_ = false;
	flushRememberedSize();   // 收栏也把当前工具的粗细/字号落盘
	flushInitialColorLink(); // 「颜色跟随」：收栏前把这次用的颜色写回初始颜色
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
	closeFontPanel();
	// 选区投影色板的宿主是信息栏，不属于标注工具属性栏：
	// 鼠标抬起触发 toolbar 重排/隐藏工具时不能顺带把它关掉。普通工具色板仍照常收起；
	// 投影色板自己有点画布、点工具/空白处、切换色块和会话结束的收起路径。
	if (!colorPanel || !colorPanel->isExternal()) closeColorPanel();
	closeNestedPanel();
	sliderFill = nullptr;
	sidesFill = nullptr;
	markerOpacityFill = nullptr;
	cornerSlider = nullptr;
	sidesEmbedLabel = nullptr;
	customBtn = nullptr;
	diamondBtn = nullptr;
	dotEndBtn = nullptr;
	embedFrameText_ = nullptr;
	embedColorSwatch = nullptr;
	embedColorHex = nullptr;
	embedColorAlpha = nullptr;
	colorTrigger = nullptr;
	colorTriggerRing = nullptr;
	colorTriggerSwatch = nullptr;
	fontTrigger = nullptr;
	fontFieldBox = nullptr;
	translateLangTrigger = nullptr;
	translateLangField = nullptr;
	fontSearchHint_ = nullptr;
	fontArrow_ = nullptr;
	fontArrowGuard_ = false;
	strokeBtn = nullptr;
	wmTextBox = nullptr;
	embedWmBox_ = nullptr;
	wmAngleSlider_ = nullptr;
	wmAngleValue_ = nullptr;
	wmAngleFill_ = nullptr;
	numberInput = nullptr;
	noTailBtn = nullptr;
	numberNoFillBtn_ = nullptr;
	numberShowsSelected_ = false;
	selectedNumberLabel_.clear();
	angleBtn = nullptr;
	wmOpacityBtn = nullptr;
	patinaWmBtn = nullptr;
	patinaPlanBtns_.clear();
	patinaSizeSlider_ = nullptr;
	patinaSizeValue_ = nullptr;
	patinaSizeFill_ = nullptr;
	emojiTrigger = nullptr;
	embedEmojiBox_ = nullptr;
	embedEmojiScroll_ = nullptr;
	embedEmojiList_ = nullptr;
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
	if (embedded() && embedHost_) embedHost_->hide();
	else hide();
	isVisible = false;
}

bool ToolSub::hitTextInput(POINT pos) const
{
	if (!contentNode) return false;
	std::function<bool(Ling::Node*)> walk = [&](Ling::Node* node) -> bool {
		if (!node) return false;
		if (auto* box = castAs<Ling::TextBox>(node)) {
			if (box->isPosIn(pos)) return true;
		}
		for (auto& child : node->children) {
			if (walk(child.get())) return true;
		}
		return false;
	};
	return walk(contentNode);
}

void ToolSub::beginTextInputMode()
{
	if (embedded() || !hwnd || textInputMode_) return;
	textInputMode_ = true;
	g_textInputFocusCount.fetch_add(1, std::memory_order_relaxed);
	if (win) win->onTextInputEditingChanged(true);
	// 临时摘掉 WS_EX_NOACTIVATE：首次点击输入框就要成为前台/焦点窗口，
	// 否则系统会在同一拍把焦点还给宿主，表现为第一下点不进编辑态。
	LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	if (ex & WS_EX_NOACTIVATE) {
		SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex & ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE));
		SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE);
	}
	const HWND fg = GetForegroundWindow();
	if (fg != hwnd) {
		const DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
		const DWORD myTid = GetCurrentThreadId();
		const bool attached = fgTid && fgTid != myTid
			&& AttachThreadInput(fgTid, myTid, TRUE);
		SetForegroundWindow(hwnd);
		SetFocus(hwnd);
		if (attached) AttachThreadInput(fgTid, myTid, FALSE);
	}
	else {
		SetFocus(hwnd);
	}
}

void ToolSub::endTextInputMode()
{
	if (!textInputMode_) return;
	textInputMode_ = false;
	g_textInputFocusCount.fetch_sub(1, std::memory_order_relaxed);
	// 恢复 NOACTIVATE：点其它工具/画布不再把属性栏激活成前台窗口。
	if (hwnd) {
		LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
		if ((ex & WS_EX_NOACTIVATE) == 0) {
			SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex | static_cast<LONG_PTR>(WS_EX_NOACTIVATE));
			SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE);
		}
	}
	// 编辑结束把键盘还给会话宿主（截图窗口 / 贴图 / 演示画布）。
	if (win) {
		win->onTextInputEditingChanged(false);
		const HWND host = win->annotInputHwnd();
		if (host && hwnd) {
			if (GetForegroundWindow() == hwnd) SetForegroundWindow(host);
			if (GetFocus() == hwnd) SetFocus(host);
		}
	}
}

bool ToolSub::textInputActive()
{
	return g_textInputFocusCount.load(std::memory_order_relaxed) > 0
		|| g_auxTextInputFocusCount.load(std::memory_order_relaxed) > 0;
}

void ToolSub::setAuxTextInputActive(bool active)
{
	if (active) g_auxTextInputFocusCount.fetch_add(1, std::memory_order_relaxed);
	else {
		int old = g_auxTextInputFocusCount.load(std::memory_order_relaxed);
		while (old > 0 && !g_auxTextInputFocusCount.compare_exchange_weak(
			old, old - 1, std::memory_order_relaxed)) {}
	}
}

void ToolSub::suspendChrome()
{
	endTextInputMode();
	pendingShow_ = false;
	hideHoverTip();
	closeFontPanel();
	if (colorPanel && colorPanel->isOpen()) colorPanel->hide();
	if (nestedPanel && nestedPanel->isOpen()) nestedPanel->hide();
	if (!isVisible) return;
	if (embedded() && embedHost_) embedHost_->hide();
	else hide();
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
	pendingShow_ = false;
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
	// 属性栏自己被重新置顶后，已打开的浮层要压回它上面（新弹出来的永远盖前面）
	if (on) bringOpenPopupsTop();
}

void ToolSub::bringOpenPopupsTop()
{
	if (fontPanel && fontPanel->isOpen()) fontPanel->raiseTopmost();
	if (nestedPanel && nestedPanel->isOpen() && nestedPanel->hwnd) {
		SetWindowPos(nestedPanel->hwnd, HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
	// 颜色面板是三级浮层：主工具栏/属性栏悬停重新置顶后，必须再把它压回来。
	if (colorPanel && colorPanel->isOpen()) colorPanel->raiseTopmost();
}

WinCap* ToolSub::maskHost() const
{
	// 属性栏的宿主可能是 WinCap（截图/长图）或 WinPin（钉图）
	return castAs<WinCap>(win);
}

void ToolSub::hideExtraHoverTips()
{
	if (hoverTip_) hoverTip_->hideTip();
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
	if (embedded()) {
		// 内容已经在宿主窗口的节点树里：只负责显隐 + 让宿主重排，没有窗口摆位这回事
		if (embedHost_) {
			if (!isVisible || pendingShow_) {
				pendingShow_ = false;
				embedHost_->show();
				isVisible = true;
			}
			embedHost_->markLayoutDirty();
			if (embedHostWin_) embedHostWin_->refresh();
		}
		if (colorPanel && colorPanel->isOpen()) colorPanel->updatePosition(workArea);
		if (fontPanel && fontPanel->isOpen()) fontPanel->updatePosition(workArea);
		if (nestedPanel && nestedPanel->isOpen()) nestedPanel->updatePosition(workArea);
		return;
	}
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
		if (!isVisible || pendingShow_) {
			pendingShow_ = false;
			showNoActivate();
			isVisible = true;
		}
		else {
			refresh();
		}
		if (colorPanel && colorPanel->isOpen()) colorPanel->updatePosition(wa);
		if (fontPanel && fontPanel->isOpen()) fontPanel->updatePosition(wa);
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
	if (!isVisible || pendingShow_) {
		pendingShow_ = false;
		showNoActivate();
		isVisible = true;
	}
	else if (place.needPaint) {
		refresh();
	}
	if (colorPanel && colorPanel->isOpen()) {
		colorPanel->updatePosition(wa);
	}
	if (fontPanel && fontPanel->isOpen()) {
		fontPanel->updatePosition(wa);
	}
	if (nestedPanel && nestedPanel->isOpen()) {
		nestedPanel->updatePosition(wa);
	}
}
