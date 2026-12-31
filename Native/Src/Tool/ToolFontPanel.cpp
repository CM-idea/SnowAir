#include "pch.h"
#include <algorithm>
#include <cmath>
#include <cwctype>
#include "../Lang.h"
#include "../TextInitials.h"
#include "ToolFontPanel.h"
#include "ToolSub.h"
#include "SystemFonts.h"
#include "IconCodes.h"
#include "ToolbarChrome.h"
#include "ToolbarTheme.h"
#include "DpiUtil.h"

using namespace Microsoft::WRL;

namespace
{
	constexpr UINT kBlurCheckTimerId{ 0x7AF1 };

	std::wstring lowerCopy(const std::wstring& s)
	{
		std::wstring out{ s };
		for (auto& c : out) c = static_cast<wchar_t>(std::towlower(c));
		return out;
	}

	std::wstring trimSpaces(const std::wstring& s)
	{
		size_t b{ 0 }, e{ s.size() };
		while (b < e && (s[b] == L' ' || s[b] == L'\t')) b++;
		while (e > b && (s[e - 1] == L' ' || s[e - 1] == L'\t')) e--;
		return s.substr(b, e - b);
	}
}

ToolFontPanel::ToolFontPanel(ToolSub* owner) : Ling::WinBase(), owner(owner)
{
	dpi = owner->dpi;
	createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP);
}

ToolFontPanel::~ToolFontPanel()
{
	noteSearchFocus(false);
	// WinBase 析构不销毁 HWND：不 close 会留下"幽灵窗"，DPICHANGED 时重入已释放对象
	if (hwnd) { close(); hwnd = nullptr; }
}

void ToolFontPanel::onCreated()
{
	body->setBg(0);
	auto d2d = Ling::D2D::get();
	d2d->deviceContext->CreateSolidColorBrush(
		Ling::Color(ToolbarTheme::background).getD2DColor(), brushBg.GetAddressOf());

	chromeCanvas = body->makeChild<Ling::Canvas>();
	chromeCanvas->setPositionType(Ling::Position::Absolute);
	chromeCanvas->setSizePercent(100.f, 100.f);

	contentNode = body->makeChild<Ling::Node>();
	contentNode->setPositionType(Ling::Position::Absolute);
	const auto pad = ToolbarChrome::propBubbleContentPad(false);
	contentNode->setPosition(Ling::Edge::Left, ToolbarTheme::shadowPad);
	contentNode->setPosition(Ling::Edge::Right, ToolbarTheme::shadowPad);
	contentNode->setPosition(Ling::Edge::Top, pad.top);
	contentNode->setPosition(Ling::Edge::Bottom, pad.bottom);
	contentNode->setFlexDirection(Ling::FlexDirection::Column);
	contentNode->setAlignItems(Ling::Align::Stretch);
	contentNode->setPaddingLeft(kPad);
	contentNode->setPaddingRight(kPad);
	contentNode->setPaddingTop(kPad);
	contentNode->setPaddingBottom(kPad);

	searchBox = contentNode->makeChild<Ling::TextBox>();
	searchBox->setWidthPercent(100.f);
	searchBox->setHeight(kSearchH);
	searchBox->setFlexGrow(0.f);
	searchBox->setFlexShrink(0.f);
	searchBox->setMargin(0.f, 0.f, 0.f, kGap);
	searchBox->setBg(Ling::Color(ToolbarTheme::hoverBg));
	searchBox->setBorder(0.f, 0);
	searchBox->setBorderRadius(6.f);
	searchBox->setPadding(8.f, 2.f, 28.f, 2.f);   // 右侧给「×」留位
	searchBox->setFontSize(12.5f);
	searchBox->setColor(Ling::Color(ToolbarTheme::iconNormal));
	searchBox->setCaretColor(Ling::Color(ToolbarTheme::iconNormal));
	searchBox->setSelectionBgColor(Ling::Color(0x34C75966u));
	searchBox->setPlaceholder(Lang::get(L"tool.fontSearch"));
	searchBox->setPlaceholderColor(Ling::Color(0x999999FFu));
	searchBox->setSingleLine(true);
	searchBox->setVerticalCenter(true);
	searchBox->onTextChanged.add([this](Ling::TextBox*, const std::wstring& val) {
		if (syncingSearch) return;
		query = val;
		updateSearchHint();
		if (searchClear) searchClear->setVisible(!query.empty());
		rebuildMatches();
		current = 0;
		hover = -1;
		scrollY = 0.f;
		paintList();
	});
	searchBox->onFocusChanged.add([this](Ling::TextBox*, bool focused) {
		noteSearchFocus(focused);
		updateSearchHint();
	});

	searchHint = contentNode->makeChild<Ling::Label>();
	searchHint->setText(Lang::get(L"tool.fontSearch"));
	searchHint->setFontSize(12.5f);
	searchHint->setColor(Ling::Color(0x999999FFu));
	searchHint->setPositionType(Ling::Position::Absolute);
	searchHint->setPosition(Ling::Edge::Left, kPad + 8.f);
	searchHint->setPosition(Ling::Edge::Top, kPad + (kSearchH - 16.f) * 0.5f);

	listCanvas = contentNode->makeChild<Ling::Canvas>();
	listCanvas->setWidthPercent(100.f);
	listCanvas->setHeight(kListH);
	listCanvas->setFlexGrow(0.f);
	listCanvas->setFlexShrink(0.f);

	// 搜索框右侧的「×」：只输入内容时出现，单击清空并保持焦点
	searchClear = contentNode->makeChild<Ling::Button>();
	searchClear->setText(Icon::Cancel);
	searchClear->setFontFamily(Icon::Family);
	searchClear->setFontSize(10.f);
	searchClear->setSize(18.f, 18.f);
	searchClear->setBg(0);
	searchClear->setHoverBg(Ling::Color(ToolbarTheme::border));
	searchClear->setBorderRadius(9.f);
	searchClear->setJustifyContent(Ling::Justify::Center);
	searchClear->setAlignItems(Ling::Align::Center);
	searchClear->setColor(Ling::Color(Icon::ColorDisabled));
	searchClear->setHoverColor(Ling::Color(Icon::ColorNormal));
	searchClear->setPositionType(Ling::Position::Absolute);
	searchClear->setPosition(Ling::Edge::Right, kPad + 5.f);
	searchClear->setPosition(Ling::Edge::Top, kPad + (kSearchH - 18.f) * 0.5f);
	searchClear->setVisible(false);
	searchClear->onClick.add([this](Ling::Button*) {
		if (!searchBox) return;
		searchBox->setText(L"");
		searchBox->focus();
	});

	// 键盘：搜索框自己会吃掉字符输入；这里只处理上下移动与回车确认。
	// TextBox 也会收到同一批键（它先订阅）：方向键顺手挪一下插入符无妨，
	// Enter 会把搜索框 blur 掉，但本窗随后照常选中当前项并收起。
	onKeyDown.add([this](UINT key) {
		if (!open_) return;
		if (key == VK_ESCAPE) { closePanel(); return; }
		if (key == VK_RETURN) { pickCurrent(); return; }
		if (key == VK_UP) moveCurrent(-1);
		else if (key == VK_DOWN) moveCurrent(1);
		else if (key == VK_PRIOR) moveCurrent(-8);
		else if (key == VK_NEXT) moveCurrent(8);
		else if (key == VK_HOME) { current = 0; scrollToCurrent(); paintList(); }
		else if (key == VK_END) {
			current = static_cast<int>(matches.size()) - 1;
			scrollToCurrent();
			paintList();
		}
	});

	onMouseDown.add([this](POINT pos, bool isRight) {
		if (!open_ || isRight) return;
		if (searchBox && searchBox->isPosIn(pos)) return;
		if (!inList(pos)) return;
		if (inScrollBar(pos)) {
			const float ly = static_cast<float>(pos.y) - listCanvas->y;
			const float ty = thumbY();
			const float th = thumbH();
			if (ly >= ty && ly <= ty + th) {
				dragging = true;
				dragStartY = static_cast<float>(pos.y);
				dragStartScroll = scrollY;
				SetCapture(hwnd);
			}
			else {
				setScroll(scrollY + (ly < ty ? -viewH() : viewH()));
			}
			return;
		}
		const int idx = rowAt(pos);
		if (idx >= 0) {
			current = idx;
			pickCurrent();
		}
	});

	onMouseMove.add([this](POINT pos) {
		if (!open_) return;
		if (dragging) {
			const float maxS = maxScroll();
			if (maxS > 0.f) {
				const float range = (std::max)(1.f, viewH() - thumbH());
				setScroll(dragStartScroll + (static_cast<float>(pos.y) - dragStartY) * (maxS / range));
			}
			return;
		}
		updateHover(pos);
	});

	onMouseUp.add([this](POINT, bool) {
		if (dragging) {
			dragging = false;
			ReleaseCapture();
		}
	});

	onCaptureLost.add([this] {
		dragging = false;
	});

	onMouseWheel.add([this](POINT pos, float space) {
		if (!open_ || space == 0.f) return;
		if (!inList(pos) && !(searchBox && searchBox->isPosIn(pos))) return;
		setScroll(scrollY - space * 1.5f);
	});

	// 点画布 / 别的窗口 → 本窗失去键盘焦点。焦点在本进程内部短暂易手（宿主激活、
	// 属性栏按钮）是正常现象，延迟一拍再判断：焦点真落到宿主/画布才收起。
	onBlur.add([this] {
		if (!open_) return;
		if (GetTickCount64() - openedAt_ < 200) return;
		setTimer(120, kBlurCheckTimerId);
	});
	onTimer.add([this](UINT id) {
		if (id != kBlurCheckTimerId) return;
		killTimer(id);
		if (!open_) return;
		HWND fg = GetForegroundWindow();
		DWORD pid{ 0 };
		if (fg) GetWindowThreadProcessId(fg, &pid);
		if (pid != 0 && pid != GetCurrentProcessId()) {
			closePanel();
			return;
		}
		// 前台还在本进程，但焦点已经不在本弹层：点是画布/别的控件，收起。
		if (GetFocus() != hwnd) closePanel();
	});
}

void ToolFontPanel::onMinMaxInfo(MINMAXINFO* mmi)
{
	mmi->ptMinTrackSize.x = 1;
	mmi->ptMinTrackSize.y = 1;
}

void ToolFontPanel::applyTipDirection(bool tipDown)
{
	tipDown_ = tipDown;
	ToolbarChrome::applyPropBubbleContentPad(contentNode, tipDown_);
}

void ToolFontPanel::refreshSize()
{
	// 属性气泡：字体下拉内容 200 宽（与颜色选择器同宽），外加投影余量与尖角高度
	// 语言列表复用同一外壳，但和翻译属性栏同宽（语种名比字体名短，不需要 202 宽）。
	float contentW = kContentW;
	if (languageMode_ && owner && owner->dpi > 0.f && owner->w > 0.f)
		contentW = owner->w / owner->dpi;
	const float logicW = contentW + ToolbarTheme::shadowPad * 2.f;
	const float logicH = kPad * 2.f + kSearchH + kGap + kListH
		+ ToolbarTheme::caretSize + ToolbarTheme::shadowPad * 2.f;
	setSize(logicW, logicH);
}

void ToolFontPanel::applyOwnerDpi()
{
	float target = owner ? owner->dpi : dpi;
	if (hwnd) {
		if (HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST))
			target = DpiUtil::dpiForMonitor(mon);
	}
	if (std::fabs(target - dpi) < 0.01f) return;
	dpi = target;
	body->applyDpiChange();
	if (hwnd) {
		refreshSize();
		refresh();
	}
}

void ToolFontPanel::paintChrome(ID2D1DeviceContext* ctx)
{
	// 属性气泡外壳：圆角矩形 + 指向字体框的尖角（截图工具栏的字体下拉一直是这样）
	ToolbarChrome::paintPropBubble(ctx, w, h, dpi, brushBg.Get(), arrowX_, tipDown_,
		borderless_ ? 0.f : ToolbarTheme::borderWidth);
}

void ToolFontPanel::layout()
{
	Ling::WinBase::layout();
	if (chromeCanvas) {
		auto ctx = chromeCanvas->startPaint();
		if (ctx) {
			ctx->Clear(0);
			paintChrome(ctx);
			chromeCanvas->finishPaint();
		}
	}
	paintList();
}

void ToolFontPanel::paintList()
{
	if (!listCanvas || !open_) return;
	auto ctx = listCanvas->startPaint();
	if (!ctx) return;

	const float W = listCanvas->w;
	const float H = listCanvas->h;
	ctx->Clear(0);
	if (W <= 0.f || H <= 0.f) {
		listCanvas->finishPaint();
		return;
	}

	ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
	auto makeBrush = [&](uint32_t rgba) {
		ComPtr<ID2D1SolidColorBrush> brush;
		ctx->CreateSolidColorBrush(Ling::Color(rgba).getD2DColor(), brush.GetAddressOf());
		return brush;
	};
	auto brushHover = makeBrush(ToolbarTheme::hoverBg);
	// 当前使用的字体：与文件格式下拉的当前项同一个表达（强调色文字，不额外铺底）
	auto brushActive = makeBrush(ToolbarTheme::selection);
	auto brushText = makeBrush(ToolbarTheme::iconNormal);
	auto brushMuted = makeBrush(Icon::ColorDisabled);
	auto brushThumb = makeBrush(Icon::ColorDisabled);

	const float rh = rowH();
	const float step = rowStep();
	const float rowRightEdge = rowRight();
	const int n = static_cast<int>(matches.size());

	if (n == 0) {
		auto lay = Ling::D2D::makeTextLayout(
			Lang::get(languageMode_ ? L"setting.noMatch" : L"tool.fontEmpty"), 12.f * dpi);
		if (lay) {
			DWRITE_TEXT_METRICS tm{};
			lay->GetMetrics(&tm);
			ctx->DrawTextLayout(
				{ (W - tm.width) * 0.5f, (H - tm.height) * 0.5f },
				lay.Get(), brushMuted.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
		}
		listCanvas->finishPaint();
		return;
	}

	const bool langs = languageMode_;
	const auto& fonts = SystemFonts::list();
	// 「当前字体」的族名：空 = 用默认字体（微软雅黑），否则高亮/选中会落到第一项
	const std::wstring selectedFamily = (owner && !owner->textFontFamily.empty())
		? owner->textFontFamily : SystemFonts::defaultFamily();
	const int first = (std::max)(0, static_cast<int>(std::floor(scrollY / step)));
	const int last = (std::min)(n - 1, static_cast<int>(std::floor((scrollY + H) / step)));

	for (int i = first; i <= last; i++) {
		const int idx = matches[i];
		const bool valid = langs
			? (idx >= 0 && idx < static_cast<int>(languageOptions_.size()))
			: (idx >= 0 && idx < static_cast<int>(fonts.size()));
		if (!valid) continue;
		const bool isSelected = langs
			? _wcsicmp(languageOptions_[(size_t)idx].code.c_str(), currentLanguage_.c_str()) == 0
			: _wcsicmp(fonts[(size_t)idx].family.c_str(), selectedFamily.c_str()) == 0;
		const float y = static_cast<float>(i) * step - scrollY;
		const bool isCurrent = i == current;
		const bool isHover = i == hover;

		// 悬停 / 键盘选中 = 一条浅底圆角行（与文件格式下拉的 hover 完全一致）
		if (isCurrent || isHover) {
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(D2D1::RectF(0.f, y, rowRightEdge, y + rh), 6.f * dpi, 6.f * dpi),
				brushHover.Get());
		}

		auto lay = Ling::D2D::makeTextLayout(
			langs ? languageOptions_[(size_t)idx].label : fonts[(size_t)idx].display, 12.f * dpi);
		if (!lay) continue;
		lay->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
		DWRITE_TEXT_METRICS tm{};
		lay->GetMetrics(&tm);
		const float tx = 9.f * dpi;
		ctx->PushAxisAlignedClip(
			D2D1::RectF(0.f, y, rowRightEdge, y + rh), D2D1_ANTIALIAS_MODE_ALIASED);
		ctx->DrawTextLayout(
			{ tx, y + (rh - tm.height) * 0.5f },
			lay.Get(), (isSelected ? brushActive : brushText).Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
		ctx->PopAxisAlignedClip();
	}

	if (maxScroll() > 0.f) {
		const float th = thumbH();
		const float ty = thumbY();
		const float tx = W - kScrollW * dpi;
		ctx->FillRoundedRectangle(
			D2D1::RoundedRect(
				D2D1::RectF(tx, ty, tx + kScrollW * dpi, ty + th),
				kScrollW * dpi * 0.5f, kScrollW * dpi * 0.5f),
			brushThumb.Get());
	}
	listCanvas->finishPaint();
}

float ToolFontPanel::rowH() const
{
	return kRowH * dpi;
}

float ToolFontPanel::rowStep() const
{
	return (kRowH + kRowGap) * dpi;
}

float ToolFontPanel::rowRight() const
{
	if (!listCanvas) return 0.f;
	// 没有滚动条时，内容可以铺到列表右边（外层 kPad 已经留出统一留白）
	if (maxScroll() <= 0.f) return listCanvas->w;
	// 选项 → kRowRightGap → 滚动条 → kPad → 面板边
	return listCanvas->w - (kRowRightGap + kScrollW) * dpi;
}

float ToolFontPanel::viewH() const
{
	return kListH * dpi;
}

float ToolFontPanel::maxScroll() const
{
	const float contentH = matches.empty() ? 0.f
		: static_cast<float>(matches.size()) * rowStep() - kRowGap * dpi;
	return (std::max)(0.f, contentH - viewH());
}

float ToolFontPanel::thumbH() const
{
	const float contentH = matches.empty() ? 0.f
		: static_cast<float>(matches.size()) * rowStep() - kRowGap * dpi;
	if (contentH <= viewH() || contentH <= 0.f) return viewH();
	return (std::max)(22.f * dpi, viewH() * viewH() / contentH);
}

float ToolFontPanel::thumbY() const
{
	const float maxS = maxScroll();
	if (maxS <= 0.f) return 0.f;
	const float range = (std::max)(0.f, viewH() - thumbH());
	return range * (scrollY / maxS);
}

void ToolFontPanel::setScroll(float y)
{
	// 选项必须整行出现：滚动量吸附到行高整数倍，顶部/底部不会露出半行字。
	const float step = rowStep();
	const float snapped = std::round(y / step) * step;
	const float next = std::clamp(snapped, 0.f, maxScroll());
	if (std::fabs(next - scrollY) < 0.01f) return;
	scrollY = next;
	paintList();
}

int ToolFontPanel::rowAt(POINT pos) const
{
	if (!listCanvas) return -1;
	const float lx = static_cast<float>(pos.x) - listCanvas->x;
	const float ly = static_cast<float>(pos.y) - listCanvas->y;
	if (lx < 0.f || lx >= listCanvas->w || ly < 0.f || ly >= listCanvas->h) return -1;
	if (lx >= rowRight()) return -1;
	const float y = ly + scrollY;
	const int idx = static_cast<int>(std::floor(y / rowStep()));
	if (idx < 0 || idx >= static_cast<int>(matches.size())) return -1;
	if (y - static_cast<float>(idx) * rowStep() >= rowH()) return -1;   // 落在选项之间的空隙
	return idx;
}

bool ToolFontPanel::inList(POINT pos) const
{
	return listCanvas && listCanvas->isPosIn(pos);
}

bool ToolFontPanel::inScrollBar(POINT pos) const
{
	if (!inList(pos) || maxScroll() <= 0.f) return false;
	const float lx = static_cast<float>(pos.x) - listCanvas->x;
	return lx >= listCanvas->w - kScrollW * dpi;
}

void ToolFontPanel::updateHover(POINT pos)
{
	const int next = inScrollBar(pos) ? -1 : rowAt(pos);
	if (next == hover) return;
	hover = next;
	// 鼠标划过某行时同步键盘选中项：此时直接回车就应该落下眼睛看到的那一项
	if (hover >= 0) current = hover;
	paintList();
}

void ToolFontPanel::rebuildMatches()
{
	matches.clear();
	if (languageMode_) {
		if (searchKeys.size() != languageOptions_.size()) {
			searchKeys.clear();
			searchKeys.reserve(languageOptions_.size());
			for (const auto& opt : languageOptions_) {
				searchKeys.push_back(lowerCopy(
					opt.label + L"\n" + opt.code + L"\n" + TextInitials::abbreviation(opt.label)));
			}
		}
		const std::wstring q = lowerCopy(trimSpaces(query));
		for (size_t i = 0; i < languageOptions_.size(); ++i) {
			if (q.empty() || searchKeys[i].find(q) != std::wstring::npos)
				matches.push_back(static_cast<int>(i));
		}
		return;
	}
	const auto& fonts = SystemFonts::list();
	if (searchKeys.size() != fonts.size()) {
		searchKeys.clear();
		searchKeys.reserve(fonts.size());
		for (const auto& f : fonts) {
			// 显示名 + 族名 + 拼音首字母一起进搜索键：
			// 中文界面里输入英文族名，或者输入「wryh」这种首字母都能命中
			searchKeys.push_back(lowerCopy(f.display + L"\n" + f.family + L"\n" + f.initials));
		}
	}
	const std::wstring q = lowerCopy(trimSpaces(query));
	if (q.empty()) {
		matches.resize(fonts.size());
		for (size_t i = 0; i < fonts.size(); i++) matches[i] = static_cast<int>(i);
		return;
	}
	for (size_t i = 0; i < fonts.size(); i++) {
		if (searchKeys[i].find(q) != std::wstring::npos)
			matches.push_back(static_cast<int>(i));
	}
}

void ToolFontPanel::scrollToCurrent()
{
	if (matches.empty()) {
		scrollY = 0.f;
		return;
	}
	if (current < 0) {
		scrollY = 0.f;
		return;
	}
	current = std::clamp(current, 0, static_cast<int>(matches.size()) - 1);
	const float rh = rowH();
	const float top = static_cast<float>(current) * rowStep();
	const float bottom = top + rh;
	if (top < scrollY) scrollY = top;
	else if (bottom > scrollY + viewH()) scrollY = bottom - viewH();
	scrollY = std::round(std::clamp(scrollY, 0.f, maxScroll()));
}

void ToolFontPanel::moveCurrent(int delta)
{
	if (matches.empty()) return;
	const int next = std::clamp(current + delta, 0, static_cast<int>(matches.size()) - 1);
	if (next == current) return;
	current = next;
	hover = -1;
	scrollToCurrent();
	paintList();
}

void ToolFontPanel::pickCurrent()
{
	if (current < 0 || current >= static_cast<int>(matches.size())) return;
	if (languageMode_) {
		const int idx = matches[(size_t)current];
		if (idx < 0 || idx >= static_cast<int>(languageOptions_.size())) return;
		const std::wstring code = languageOptions_[(size_t)idx].code;
		if (languagePicked_) languagePicked_(code);
		closePanel();
		return;
	}
	const auto& fonts = SystemFonts::list();
	const int fontIndex = matches[current];
	if (fontIndex < 0 || fontIndex >= static_cast<int>(fonts.size())) return;
	const auto family = fonts[fontIndex].family;
	if (owner) owner->onFontPicked(family);
	closePanel();
}

void ToolFontPanel::updateSearchHint()
{
	if (!searchHint) return;
	// 有插入符时提示必须收掉：此时该看到的是空的可编辑框 + 光标
	const bool show = query.empty() && !(searchBox && searchBox->isFocused());
	if (show) searchHint->show();
	else searchHint->hide();
}

void ToolFontPanel::noteSearchFocus(bool focused)
{
	if (searchFocusHeld_ == focused) return;
	searchFocusHeld_ = focused;
	ToolSub::setAuxTextInputActive(focused);
}

void ToolFontPanel::applySearchText()
{
	const std::wstring tip = Lang::get(languageMode_ ? L"setting.langSearch" : L"tool.fontSearch");
	if (searchBox) searchBox->setPlaceholder(tip);
	if (searchHint) searchHint->setText(tip);
	updateSearchHint();
}

void ToolFontPanel::open(const RECT& workArea)
{
	languageMode_ = false;
	applySearchText();
	openInternal(workArea);
}

void ToolFontPanel::openLanguages(const RECT& workArea,
	const std::vector<LanguageOption>& options, const std::wstring& currentCode,
	std::function<void(const std::wstring&)> onPick)
{
	languageMode_ = true;
	languageOptions_ = options;
	currentLanguage_ = currentCode;
	languagePicked_ = std::move(onPick);
	searchKeys.clear();
	applySearchText();
	openInternal(workArea);
}

void ToolFontPanel::openInternal(const RECT& workArea)
{
	// 先把窗口搬到字体框所在屏让 DPI 落定，再按真实 dpi 算尺寸（同 ToolColorPanel）
	if (!open_ && hwnd && owner && owner->hwnd) {
		float left{ 0.f }, top{ 0.f }, tw{ 0.f }, th{ 0.f };
		if (languageMode_) owner->getTranslateLangTriggerRect(left, top, tw, th);
		else owner->getFontTriggerRect(left, top, tw, th);
		ToolbarChrome::settleDpiAt(this, static_cast<int>(left), static_cast<int>(top));
	}
	applyOwnerDpi();
	refreshSize();

	if (!languageMode_) {
		// 首次打开才真正枚举系统字体；同时把属性栏字体框的显示名换成当前界面语言
		SystemFonts::list();
		if (owner) owner->updateFontTrigger();
	}

	syncingSearch = true;
	if (searchBox) searchBox->setText(L"");
	syncingSearch = false;
	query.clear();
	updateSearchHint();
	if (searchClear) searchClear->setVisible(false);
	rebuildMatches();

	current = languageMode_ ? -1 : 0;
	if (owner && !languageMode_) {
		// 字体族名空 = 用默认字体（微软雅黑）：展开时也要选中并滚到它，而不是落到第一项
		const std::wstring curFamily = owner->textFontFamily.empty()
			? SystemFonts::defaultFamily() : owner->textFontFamily;
		const auto& fonts = SystemFonts::list();
		for (size_t i = 0; i < matches.size(); i++) {
			const int fi = matches[i];
			if (fi >= 0 && fi < static_cast<int>(fonts.size())
				&& _wcsicmp(fonts[fi].family.c_str(), curFamily.c_str()) == 0) {
				current = static_cast<int>(i);
				break;
			}
		}
	}
	else if (languageMode_) {
		if (!currentLanguage_.empty() && _wcsicmp(currentLanguage_.c_str(), L"auto") != 0) {
			for (size_t i = 0; i < matches.size(); i++) {
				const int idx = matches[i];
				if (idx >= 0 && idx < static_cast<int>(languageOptions_.size())
					&& _wcsicmp(languageOptions_[(size_t)idx].code.c_str(), currentLanguage_.c_str()) == 0) {
					current = static_cast<int>(i);
					break;
				}
			}
		}
	}
	hover = -1;
	scrollY = 0.f;
	scrollToCurrent();

	open_ = true;
	openedAt_ = GetTickCount64();
	updatePosition(workArea);
	show();
	refresh();
	raiseTopmost();
	// 本窗是 WS_EX_NOACTIVATE 的浮层：点击它不会把宿主带到前台。
	// 若宿主（图片编辑器 / 截图遮罩）本来就不在前台，搜索框拿不到键盘焦点，
	// 用户打字会落到别的窗口上。属性栏这次点击本身就是用户输入，这里可以把根宿主
	// 合法地拉到前台，再让 TextBox 取焦点。
	if (HWND root = GetAncestor(hwnd, GA_ROOTOWNER)) {
		SetForegroundWindow(root);
		SetActiveWindow(root);
	}
	if (searchBox) searchBox->focus();
	updateSearchHint();
	paintList();
}

void ToolFontPanel::raiseTopmost()
{
	if (!hwnd) return;
	SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void ToolFontPanel::closePanel()
{
	if (!open_) return;
	open_ = false;
	killTimer(kBlurCheckTimerId);
	dragging = false;
	hover = -1;
	if (GetCapture() == hwnd) ReleaseCapture();
	if (searchBox) searchBox->blur();
	noteSearchFocus(false);
	hide();
}

void ToolFontPanel::updatePosition(const RECT& workArea)
{
	if (!open_) return;
	applyOwnerDpi();
	// 与其它属性气泡同一套落点：贴属性栏外侧、间距 propBubbleGap，尖角指向字体框中心
	float left{ 0.f }, top{ 0.f }, tw{ 0.f }, th{ 0.f };
	if (owner) {
		if (languageMode_) owner->getTranslateLangTriggerRect(left, top, tw, th);
		else owner->getFontTriggerRect(left, top, tw, th);
	}
	const float triggerCX = left + tw * 0.5f;
	const float subPad = ToolbarTheme::shadowPad * dpi;
	const float gap = ToolbarTheme::propBubbleGap;
	const RECT parent = owner ? owner->popupParentBodyRect()
		: RECT{ x, y, x + static_cast<int>(w), y + static_cast<int>(h) };
	const float refTop = static_cast<float>(parent.top) + subPad;
	const float refBottom = static_cast<float>(parent.bottom) - subPad;
	const bool preferBelow = owner ? !owner->tipDown() : true;
	const auto place = ToolbarChrome::placeBubble(
		workArea, refTop, refBottom, w, h, gap,
		triggerCX - w * 0.5f, triggerCX, preferBelow, tipDown_, arrowX_, x, y);
	applyTipDirection(place.tipDown);
	arrowX_ = place.arrowX;
	if (place.moved) setPosition(place.x, place.y);
	if (hwnd && owner && owner->hwnd) {
		SetWindowLongPtr(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(owner->hwnd));
	}
	if (place.needPaint) refresh();
}
