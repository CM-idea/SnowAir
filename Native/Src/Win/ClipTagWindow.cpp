#include "pch.h"
#include "ClipTagWindow.h"
#include "../Lang.h"
#include "SettingTheme.h"

#include <algorithm>
#include <cmath>
#include <imm.h>

namespace
{
	// 逻辑像素几何（绘制时统一 × dpi）
	constexpr float kCardW{ 340.f };
	constexpr float kPadX{ 18.f };
	constexpr float kPadY{ 16.f };
	constexpr float kTitleH{ 20.f };
	constexpr float kTitleGap{ 10.f };
	constexpr float kLabelH{ 15.f };
	constexpr float kLabelGap{ 4.f };
	constexpr float kChipH{ 20.f };
	constexpr float kChipGap{ 4.f };
	constexpr float kSectionGap{ 10.f };
	constexpr float kFieldPadX{ 6.f };
	constexpr float kFieldPadY{ 5.f };
	constexpr float kEditW{ 96.f };
	constexpr float kGapFieldButton{ 10.f };
	constexpr float kGapBodyField{ 10.f };   // 标签区（胶囊）与输入框之间留出的空隙
	constexpr float kButtonH{ 30.f };
	constexpr float kButtonW{ 72.f };
	constexpr float kButtonGap{ 8.f };
	constexpr float kMinBodyH{ 60.f };
	constexpr float kMargin{ 8.f };
	// 已选标签最多画这么多枚（再多就只保留输入框和前面这些）：
	// 标签数正常不会到这个量级，这里只防「某个条目被打了 30 个标签」把窗口撑爆。
	constexpr size_t kMaxFieldChips{ 12 };

	uint32_t CardBgColor()
	{
		return SettingTheme::card;                 // neutral：浅 #FFFFFF / 深 #171717
	}

	uint32_t BorderColor()
	{
		return SettingTheme::sidebarBorder;        // 浅 #E5E5E5 / 深 rgba(255,255,255,.10)
	}

	uint32_t FieldBgColor()
	{
		return SettingTheme::secondary;            // 浅 #F5F5F5 / 深 #262626
	}

	uint32_t TagBgColor()
	{
		return SettingTheme::border;               // 浅 #E5E5E5 / 深 #2E2E2E（10% 白合成）
	}

	uint32_t ChipHoverColor()
	{
		return SettingTheme::contentBorderHover;   // 浅 #D4D4D4 / 深 #404040
	}

	bool PtInRectF(const D2D1_RECT_F& r, POINT p)
	{
		return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom;
	}

	std::wstring TrimSpace(std::wstring text)
	{
		size_t begin = 0;
		size_t end = text.size();
		while (begin < end && (text[begin] == L' ' || text[begin] == L'\t')) ++begin;
		while (end > begin && (text[end - 1] == L' ' || text[end - 1] == L'\t')) --end;
		return text.substr(begin, end - begin);
	}
}

ClipTagWindow::ClipTagWindow(HWND owner, float ownerDpi)
{
	dpi = ownerDpi > 0.f ? ownerDpi : 1.f;
	createNativeWindow(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, WS_POPUP);
	disableWinAnimation();
	disableBorderRadius();
	// owned 窗口：始终压在面板之上；面板收起时一起收（见 WinClipboard::CloseTagEditor）
	if (hwnd && owner) SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(owner));
}

ClipTagWindow::~ClipTagWindow()
{
	if (hwnd) { close(); hwnd = nullptr; }
}

void ClipTagWindow::onCreated()
{
	body->setBg(0);

	canvas_ = body->makeChild<Ling::Canvas>();
	canvas_->setPositionType(Ling::Position::Absolute);
	canvas_->setSizePercent(100.f, 100.f);

	onMouseDown.add([this](POINT pos, bool right)
	{
		if (!open_ || right) return;
		const int button = ButtonAt(pos);
		if (button == 1) { closeEditor(false); return; }
		if (button == 2) { CommitDraft(); closeEditor(true); return; }

		const int field = ChipAt(pos, true);
		if (field >= 0)
		{
			const std::wstring name = fieldChips_[static_cast<size_t>(field)].name;
			auto found = std::find(selected_.begin(), selected_.end(), name);
			if (found != selected_.end()) selected_.erase(found);
			LayoutEditor();
			// 点胶囊不算「点输入框外面」：保持输入焦点，接着还能打字
			if (edit_) { edit_->holdFocusForHostPress(); edit_->focus(); }
			refresh();
			return;
		}
		if (PtInRectF(editRect_, pos)) { if (edit_) edit_->focus(); return; }
		if (PtInRectF(fieldRect_, pos)) { if (edit_) edit_->focus(); return; }

		const int cat = BodyChipAt(pos, true);
		if (cat >= 0) { ToggleTag(catChips_[static_cast<size_t>(cat)].name); return; }
		const int pool = BodyChipAt(pos, false);
		if (pool >= 0) { ToggleTag(poolChips_[static_cast<size_t>(pool)].name); return; }
	});

	onMouseMove.add([this](POINT pos)
	{
		if (!open_) return;
		if (pos.x == INT_MAX && pos.y == INT_MAX)
		{
			if (hoverCat_ >= 0 || hoverPool_ >= 0 || hoverField_ >= 0 || hoverButton_ != 0)
			{
				hoverCat_ = hoverPool_ = hoverField_ = -1;
				hoverButton_ = 0;
				refresh();
			}
			return;
		}
		const int cat = BodyChipAt(pos, true);
		const int pool = BodyChipAt(pos, false);
		const int field = ChipAt(pos, true);
		const int button = ButtonAt(pos);
		if (cat != hoverCat_ || pool != hoverPool_ || field != hoverField_
			|| button != hoverButton_)
		{
			hoverCat_ = cat;
			hoverPool_ = pool;
			hoverField_ = field;
			hoverButton_ = button;
			refresh();
		}
	});

	onMouseWheel.add([this](POINT, float space)
	{
		if (!open_) return;
		const float viewH = bodyViewport_.bottom - bodyViewport_.top;
		const float maxScroll = (std::max)(0.f, bodyContentH_ - viewH);
		if (maxScroll <= 0.f) return;
		const float next = std::clamp(bodyScroll_ - space, 0.f, maxScroll);
		if (next == bodyScroll_) return;
		bodyScroll_ = next;
		refresh();
	});

	onKeyDown.add([this](UINT vk)
	{
		if (!open_) return;
		if (vk == VK_ESCAPE)
		{
			if (!ImeComposing()) closeEditor(false);
			return;
		}
		if (vk == VK_RETURN)
		{
			if (ImeComposing()) return;   // 输入法组字时回车先上屏
			CommitDraft();
			closeEditor(true);
		}
	});

	onCursor.add([this](bool* handled)
	{
		if (!open_) return;
		if (hoverCat_ >= 0 || hoverPool_ >= 0 || hoverField_ >= 0 || hoverButton_ != 0)
		{
			SetCursor(LoadCursorW(nullptr, IDC_HAND));
			*handled = true;
		}
	});

	// 点到别的程序窗口 / 任务栏 = 关掉弹窗（不保存）。
	// 点面板时面板自己会收（见 WinClipboard::onMouseDown），两条路都走这里，closing_ 防重入。
	onBlur.add([this]()
	{
		if (open_ && !closing_) closeEditor(false);
	});

	// 标签输入框：和面板里的搜索框同一套样式；只有 20px 高，上下内边距必须为 0
	edit_ = body->makeChild<Ling::TextBox>();
	edit_->setPositionType(Ling::Position::Absolute);
	edit_->setBg(FieldBgColor());
	edit_->setBorderRadius(8.f);
	edit_->setFontSize(13.f);
	edit_->setColor(SettingTheme::foreground);
	edit_->setCaretColor(SettingTheme::foreground);
	edit_->setPlaceholderColor(SettingTheme::mutedForeground);
	edit_->setPlaceholder(Lang::get(L"clip.tagPlaceholder"));
	edit_->setSingleLine(true);
	edit_->setVerticalCenter(true);
	edit_->setPadding(4.f, 0.f, 6.f, 0.f);
	edit_->hide();
}

void ClipTagWindow::refreshTheme()
{
	if (edit_) {
		edit_->setBg(FieldBgColor());
		edit_->setColor(SettingTheme::foreground);
		edit_->setCaretColor(SettingTheme::foreground);
		edit_->setPlaceholderColor(SettingTheme::mutedForeground);
	}
	refresh();
}

void ClipTagWindow::layout()
{
	Ling::WinBase::layout();
	if (!canvas_ || !open_) return;
	PaintEditor();
}

void ClipTagWindow::openEditor(const std::vector<std::wstring>& selected,
	const std::vector<std::wstring>& categories,
	const std::vector<std::wstring>& pool,
	const std::vector<int>& counts,
	const RECT& panelRect,
	std::function<void(const std::vector<std::wstring>&)> onSave,
	std::function<void()> onClosed)
{
	if (!hwnd) return;
	selected_ = selected;
	categories_ = categories;
	pool_ = pool;
	poolCounts_ = counts;
	onSave_ = std::move(onSave);
	onClosed_ = std::move(onClosed);
	panelRect_ = panelRect;

	open_ = true;
	closing_ = false;
	bodyScroll_ = 0.f;
	hoverCat_ = hoverPool_ = hoverField_ = -1;
	hoverButton_ = 0;
	if (edit_)
	{
		edit_->setText(L"");
		edit_->show();
	}

	LayoutEditor();
	if (!hwnd) return;

	prevForeground_ = GetForegroundWindow();
	if (prevForeground_ == hwnd || prevForeground_ == nullptr) prevForeground_ = nullptr;

	ShowWindow(hwnd, SW_SHOWNOACTIVATE);
	SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
	// 输入法（中文组字）需要真实焦点：整个弹窗激活，焦点放进输入框。
	// 关闭时把焦点还给打开前的窗口（面板的键盘钩子随后照常接管打字）。
	activated_ = true;
	SetForegroundWindow(hwnd);
	SetFocus(hwnd);
	if (edit_) edit_->focus();
	refresh();
}

void ClipTagWindow::closeEditor(bool save, bool restoreFocus)
{
	if (!open_ || closing_) return;
	closing_ = true;
	// 先让宿主挂上 onBlur 豁免，再切焦点/隐藏窗口；否则面板可能在 SetForegroundWindow
	// 的同一拍里先收到失焦，把面板也收掉。
	if (onBeforeClose_) onBeforeClose_();
	if (save) CommitDraft();
	const std::vector<std::wstring> result = selected_;
	const bool hadFocus = hwnd && GetForegroundWindow() == hwnd;

	open_ = false;
	if (edit_) edit_->blur();
	if (hwnd) ShowWindow(hwnd, SW_HIDE);
	if (restoreFocus && activated_ && hadFocus && prevForeground_
		&& prevForeground_ != hwnd && IsWindow(prevForeground_))
	{
		SetForegroundWindow(prevForeground_);
	}
	activated_ = false;
	prevForeground_ = nullptr;
	closing_ = false;

	auto onSave = std::move(onSave_);
	auto onClosed = std::move(onClosed_);
	onSave_ = nullptr;
	onClosed_ = nullptr;
	if (save && onSave) onSave(result);
	if (onClosed) onClosed();
}

void ClipTagWindow::ToggleTag(const std::wstring& name)
{
	if (name.empty()) return;
	auto found = std::find(selected_.begin(), selected_.end(), name);
	if (found == selected_.end()) selected_.push_back(name);
	else selected_.erase(found);
	LayoutEditor();
	// 点胶囊不结束输入：焦点留在输入框里，方便接着打下一个标签
	if (edit_) { edit_->holdFocusForHostPress(); edit_->focus(); }
	refresh();
}

bool ClipTagWindow::IsCategoryTag(const std::wstring& name) const
{
	return std::find(categories_.begin(), categories_.end(), name) != categories_.end();
}

void ClipTagWindow::CommitDraft()
{
	if (!edit_) return;
	std::wstring word = TrimSpace(edit_->getText());
	edit_->setText(L"");
	if (word.empty()) return;
	if (std::find(selected_.begin(), selected_.end(), word) == selected_.end())
		selected_.push_back(word);
}

bool ClipTagWindow::ImeComposing() const
{
	if (!hwnd) return false;
	HIMC himc = ImmGetContext(hwnd);
	if (!himc) return false;
	const LONG length = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
	ImmReleaseContext(hwnd, himc);
	return length > 0;
}

int ClipTagWindow::ChipAt(POINT pos, bool fieldChips) const
{
	if (!fieldChips) return -1;
	for (size_t i = 0; i < fieldChips_.size(); ++i)
		if (PtInRectF(fieldChips_[i].rect, pos)) return static_cast<int>(i);
	return -1;
}

int ClipTagWindow::BodyChipAt(POINT pos, bool categories) const
{
	if (!PtInRectF(bodyViewport_, pos)) return -1;
	const auto& chips = categories ? catChips_ : poolChips_;
	for (size_t i = 0; i < chips.size(); ++i)
		if (PtInRectF(BodyRect(chips[i].rect), pos)) return static_cast<int>(i);
	return -1;
}

int ClipTagWindow::ButtonAt(POINT pos) const
{
	if (PtInRectF(cancelRect_, pos)) return 1;
	if (PtInRectF(saveRect_, pos)) return 2;
	return 0;
}

D2D1_RECT_F ClipTagWindow::BodyRect(const D2D1_RECT_F& contentRect) const
{
	const float dy = bodyViewport_.top - bodyScroll_;
	return D2D1::RectF(contentRect.left, contentRect.top + dy,
		contentRect.right, contentRect.bottom + dy);
}

void ClipTagWindow::LayoutEditor()
{
	if (!open_ || !edit_) return;
	if (!EnsureFormats()) return;
	const float s = dpi > 0.f ? dpi : 1.f;
	const float right = (kCardW - kPadX) * s;
	const float left = kPadX * s;
	const float chipH = kChipH * s;
	const float chipGap = kChipGap * s;
	const float labelH = kLabelH * s;
	// 标签区占满卡片内宽（不加滚动条：滚动只靠滚轮）
	const float chipsRight = right;

	// —— 1) 分类 / 标签：在「内容坐标系」里排版（y 从 0 起，滚动只影响绘制偏移）——
	catChips_.clear();
	poolChips_.clear();
	catLabelRect_ = D2D1_RECT_F{};
	tagLabelRect_ = D2D1_RECT_F{};
	float y = 0.f;
	if (!categories_.empty())
	{
		catLabelRect_ = D2D1::RectF(left, y, right, y + labelH);
		y += labelH + kLabelGap * s;
		float x = left;
		float rowTop = y;
		for (const auto& name : categories_)
		{
			const float chipW = TextWidth(name, chipFormat_.Get()) + 12.f * s;
			if (x + chipW > chipsRight && x > left)
			{
				x = left;
				rowTop += chipH + chipGap;
			}
			catChips_.push_back({ name, D2D1::RectF(x, rowTop, x + chipW, rowTop + chipH) });
			x += chipW + chipGap;
		}
		y = rowTop + chipH + kSectionGap * s;
	}
	tagLabelRect_ = D2D1::RectF(left, y, right, y + labelH);
	y += labelH + kLabelGap * s;
	{
		float x = left;
		float rowTop = y;
		for (size_t i = 0; i < pool_.size(); ++i)
		{
			const int count = i < poolCounts_.size() ? poolCounts_[i] : 0;
			const std::wstring label = pool_[i] + L" " + std::to_wstring(count);
			const float chipW = TextWidth(label, chipFormat_.Get()) + 12.f * s;
			if (x + chipW > chipsRight && x > left)
			{
				x = left;
				rowTop += chipH + chipGap;
			}
			poolChips_.push_back({ pool_[i], D2D1::RectF(x, rowTop, x + chipW, rowTop + chipH) });
			x += chipW + chipGap;
		}
		if (!pool_.empty()) y = rowTop + chipH;
	}
	bodyContentH_ = y;

	// —— 2) 已选标签 + 输入框：单独一块，永远在标签区下面，不参与滚动 ——
	fieldChips_.clear();
	const float fieldLeft = left + kFieldPadX * s;
	const float fieldRight = right - kFieldPadX * s;
	float fieldX = fieldLeft;
	float fieldY = kFieldPadY * s;
	size_t drawn = 0;
	for (const auto& tag : selected_)
	{
		// 分类名只在上面的分类区显示
		if (tag.empty() || IsCategoryTag(tag)) continue;
		if (drawn >= kMaxFieldChips) break;
		const float chipW = TextWidth(tag, chipFormat_.Get()) + 12.f * s;
		if (fieldX + chipW > fieldRight && fieldX > fieldLeft)
		{
			fieldX = fieldLeft;
			fieldY += chipH + chipGap;
		}
		fieldChips_.push_back({ tag, D2D1::RectF(fieldX, fieldY, fieldX + chipW, fieldY + chipH) });
		fieldX += chipW + chipGap;
		++drawn;
	}
	if (fieldX + kEditW * s > fieldRight && fieldX > fieldLeft)
	{
		fieldX = fieldLeft;
		fieldY += chipH + chipGap;
	}
	const D2D1_RECT_F editLocal = D2D1::RectF(fieldX, fieldY,
		fieldX + kEditW * s, fieldY + chipH);
	const float fieldH = fieldY + chipH + kFieldPadY * s;

	// —— 3) 定高：自然高 vs 面板所在显示器的工作区，标签多时中间滚动 ——
	const float headerH = (kPadY + kTitleH + kTitleGap) * s;
	// 标签区 → 输入框要留一段空隙（原来贴着看起来像 0 间距）；
	// 这段空隙是固定的，不参与标签区的滚动。
	const float footerH = (kGapBodyField + kGapFieldButton + kButtonH + kPadY) * s;
	MONITORINFO mi{ sizeof(MONITORINFO) };
	int workH = 0;
	HMONITOR mon = MonitorFromRect(&panelRect_, MONITOR_DEFAULTTONEAREST);
	if (mon && GetMonitorInfoW(mon, &mi)) workH = mi.rcWork.bottom - mi.rcWork.top;
	if (workH <= 0) workH = GetSystemMetrics(SM_CYSCREEN);
	const float workCapH = static_cast<float>(workH) - 2.f * kMargin * s;
	// 弹窗就放在面板里面：高度上限 = 面板高 − 上下各留 8px（不再伸出面板）。
	// 标签多了超过这个高度，中间的标签区滚动，底部输入框 / 取消 / 确定固定。
	const float panelCapH = static_cast<float>(panelRect_.bottom - panelRect_.top)
		- 2.f * kMargin * s;
	const float maxCardH = (std::max)(kMinBodyH * s + headerH + fieldH + footerH,
		(std::min)(workCapH, panelCapH));
	const float naturalH = headerH + bodyContentH_ + fieldH + footerH;
	float viewportH = bodyContentH_;
	if (naturalH > maxCardH)
		viewportH = (std::max)(0.f, maxCardH - (headerH + fieldH + footerH));
	const float cardH = headerH + viewportH + fieldH + footerH;
	const float fieldTop = headerH + viewportH + kGapBodyField * s;

	bodyViewport_ = D2D1::RectF(left, headerH, right, headerH + viewportH);
	const float bodyViewH = bodyViewport_.bottom - bodyViewport_.top;
	const float maxScroll = (std::max)(0.f, bodyContentH_ - bodyViewH);
	bodyScroll_ = std::clamp(bodyScroll_, 0.f, maxScroll);

	fieldRect_ = D2D1::RectF(left, fieldTop, right, fieldTop + fieldH);
	editRect_ = D2D1::RectF(editLocal.left, editLocal.top + fieldTop,
		editLocal.right, editLocal.bottom + fieldTop);
	for (auto& chip : fieldChips_)
		chip.rect = D2D1::RectF(chip.rect.left, chip.rect.top + fieldTop,
			chip.rect.right, chip.rect.bottom + fieldTop);

	const float buttonTop = fieldRect_.bottom + kGapFieldButton * s;
	saveRect_ = D2D1::RectF(right - kButtonW * s, buttonTop, right, buttonTop + kButtonH * s);
	cancelRect_ = D2D1::RectF(saveRect_.left - kButtonGap * s - kButtonW * s, buttonTop,
		saveRect_.left - kButtonGap * s, buttonTop + kButtonH * s);

	// TextBox 先摆好再改窗口尺寸：WM_SIZE 里的重绘就能拿到正确几何
	edit_->setPosition(Ling::Edge::Left, editRect_.left / s);
	edit_->setPosition(Ling::Edge::Top, editRect_.top / s);
	edit_->setSize((editRect_.right - editRect_.left) / s,
		(editRect_.bottom - editRect_.top) / s);

	setSize(kCardW, cardH / s);
	PlaceOverPanel();
}

void ClipTagWindow::PlaceOverPanel()
{
	if (!hwnd) return;
	MONITORINFO mi{ sizeof(MONITORINFO) };
	HMONITOR mon = MonitorFromRect(&panelRect_, MONITOR_DEFAULTTONEAREST);
	if (!mon || !GetMonitorInfoW(mon, &mi)) return;

	const int W = static_cast<int>(std::lround(w));
	const int H = static_cast<int>(std::lround(h));
	const int margin = static_cast<int>(std::lround(kMargin * dpi));
	const int workL = mi.rcWork.left + margin;
	const int workT = mi.rcWork.top + margin;
	const int workR = mi.rcWork.right - margin;
	const int workB = mi.rcWork.bottom - margin;

	// 正对面板居中、压在面板之上：标签多了窗口比面板高，就自然地向上下伸出面板，
	// 但仍是独立窗口，不会被面板客户区裁掉；只在屏幕工作区边缘收回。
	int x = panelRect_.left + ((panelRect_.right - panelRect_.left) - W) / 2;
	int y = panelRect_.top + ((panelRect_.bottom - panelRect_.top) - H) / 2;
	if (workR - W >= workL) x = std::clamp(x, workL, workR - W);
	else x = workL;
	if (workB - H >= workT) y = std::clamp(y, workT, workB - H);
	else y = workT;
	setPosition(x, y);
}

bool ClipTagWindow::EnsureFormats()
{
	if (formatScale_ == dpi && titleFormat_ && chipFormat_ && metaFormat_)
		return true;
	formatScale_ = dpi;
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->dwriteFactory) return false;
	auto make = [&](float size, Microsoft::WRL::ComPtr<IDWriteTextFormat>& out)
	{
		out.Reset();
		if (FAILED(d2d->dwriteFactory->CreateTextFormat(L"Microsoft YaHei", nullptr,
			DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
			DWRITE_FONT_STRETCH_NORMAL, size * dpi, L"zh-CN", out.GetAddressOf())))
			return;
		out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
		out->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
		out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
	};
	make(13.f, titleFormat_);
	make(12.f, chipFormat_);
	make(11.f, metaFormat_);
	return chipFormat_ != nullptr;
}

float ClipTagWindow::TextWidth(const std::wstring& text, IDWriteTextFormat* format)
{
	if (!format || text.empty()) return 0.f;
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->dwriteFactory) return 0.f;
	Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
	if (FAILED(d2d->dwriteFactory->CreateTextLayout(text.c_str(),
		static_cast<UINT32>(text.size()), format, 4096.f, 128.f,
		layout.GetAddressOf())) || !layout)
		return 0.f;
	DWRITE_TEXT_METRICS metrics{};
	if (FAILED(layout->GetMetrics(&metrics))) return 0.f;
	return metrics.widthIncludingTrailingWhitespace;
}

void ClipTagWindow::DrawTextInRect(ID2D1DeviceContext* ctx, const std::wstring& text,
	IDWriteTextFormat* format, const D2D1_RECT_F& rect, ID2D1Brush* brush,
	DWRITE_TEXT_ALIGNMENT align, DWRITE_PARAGRAPH_ALIGNMENT paraAlign)
{
	if (!ctx || !format || !brush || text.empty()) return;
	const float width = rect.right - rect.left;
	const float height = rect.bottom - rect.top;
	if (width <= 0.f || height <= 0.f) return;
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->dwriteFactory) return;
	Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
	if (FAILED(d2d->dwriteFactory->CreateTextLayout(text.c_str(),
		static_cast<UINT32>(text.size()), format, width, height,
		layout.GetAddressOf())) || !layout)
		return;
	layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
	layout->SetTextAlignment(align);
	layout->SetParagraphAlignment(paraAlign);
	Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
	if (SUCCEEDED(d2d->dwriteFactory->CreateEllipsisTrimmingSign(format,
		ellipsis.GetAddressOf())) && ellipsis)
	{
		DWRITE_TRIMMING trimming{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
		layout->SetTrimming(&trimming, ellipsis.Get());
	}
	ctx->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), layout.Get(), brush,
		D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
}

void ClipTagWindow::PaintEditor()
{
	if (!canvas_ || !hwnd || !open_) return;
	if (!EnsureFormats()) return;
	ID2D1DeviceContext* ctx = canvas_->startPaint();
	if (!ctx) return;
	ctx->Clear(0);

	const float s = dpi > 0.f ? dpi : 1.f;
	const float W = w;
	const float H = h;
	const float right = (kCardW - kPadX) * s;
	const float left = kPadX * s;

	auto makeBrush = [&](uint32_t color)
	{
		Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
		ctx->CreateSolidColorBrush(Ling::Color(color).getD2DColor(), brush.GetAddressOf());
		return brush;
	};
	auto cardBrush = makeBrush(CardBgColor());
	auto borderBrush = makeBrush(BorderColor());
	auto fieldBrush = makeBrush(FieldBgColor());
	auto tagBrush = makeBrush(TagBgColor());
	auto chipHoverBrush = makeBrush(ChipHoverColor());
	auto fgBrush = makeBrush(SettingTheme::foreground);
	auto mutedBrush = makeBrush(SettingTheme::mutedForeground);
	auto successBrush = makeBrush(SettingTheme::accentGreen);
	auto whiteBrush = makeBrush(0xFFFFFFFFu);

	// —— 卡片底 + 描边 ——
	if (cardBrush)
		ctx->FillRoundedRectangle(
			D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, W - 0.5f, H - 0.5f), 10.f * s, 10.f * s),
			cardBrush.Get());
	if (borderBrush)
		ctx->DrawRoundedRectangle(
			D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, W - 0.5f, H - 0.5f), 10.f * s, 10.f * s),
			borderBrush.Get(), 1.f);

	DrawTextInRect(ctx, Lang::get(L"clip.tagEditorTitle"), titleFormat_.Get(),
		D2D1::RectF(left, kPadY * s, right, (kPadY + kTitleH) * s), fgBrush.Get(),
		DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

	auto drawChip = [&](const D2D1_RECT_F& chip, const std::wstring& label,
		bool selected, bool hovered)
	{
		const D2D1_ROUNDED_RECT rounded = D2D1::RoundedRect(chip, 4.f * s, 4.f * s);
		if (selected && successBrush)
			ctx->FillRoundedRectangle(rounded, successBrush.Get());
		else if (hovered && chipHoverBrush)
			ctx->FillRoundedRectangle(rounded, chipHoverBrush.Get());
		else if (tagBrush)
			ctx->FillRoundedRectangle(rounded, tagBrush.Get());
		DrawTextInRect(ctx, label, chipFormat_.Get(), chip,
			selected && whiteBrush ? whiteBrush.Get() : mutedBrush.Get(),
			DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	};

	// —— 分类 / 标签区：滚动只在绘制时偏移，命中测试用同一套偏移 ——
	ctx->PushAxisAlignedClip(bodyViewport_, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
	if (catLabelRect_.bottom > catLabelRect_.top)
	{
		const D2D1_RECT_F labelRect = BodyRect(catLabelRect_);
		DrawTextInRect(ctx, Lang::get(L"clip.categoryLabel"), metaFormat_.Get(), labelRect,
			mutedBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
	}
	for (size_t i = 0; i < catChips_.size(); ++i)
	{
		const auto& chip = catChips_[i];
		const bool selected = std::find(selected_.begin(), selected_.end(), chip.name)
			!= selected_.end();
		drawChip(BodyRect(chip.rect), chip.name, selected, hoverCat_ == static_cast<int>(i));
	}
	if (tagLabelRect_.bottom > tagLabelRect_.top)
	{
		const D2D1_RECT_F labelRect = BodyRect(tagLabelRect_);
		DrawTextInRect(ctx, Lang::get(L"clip.tagTitle"), metaFormat_.Get(), labelRect,
			mutedBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
	}
	for (size_t i = 0; i < poolChips_.size(); ++i)
	{
		const auto& chip = poolChips_[i];
		const bool selected = std::find(selected_.begin(), selected_.end(), chip.name)
			!= selected_.end();
		const int count = (i < poolCounts_.size()) ? poolCounts_[i] : 0;
		const std::wstring label = chip.name + L" " + std::to_wstring(count);
		drawChip(BodyRect(chip.rect), label, selected, hoverPool_ == static_cast<int>(i));
	}
	ctx->PopAxisAlignedClip();

	// —— 已选标签 + 输入框 ——
	if (fieldBrush)
		ctx->FillRoundedRectangle(
			D2D1::RoundedRect(fieldRect_, 8.f * s, 8.f * s), fieldBrush.Get());
	for (size_t i = 0; i < fieldChips_.size(); ++i)
	{
		const auto& chip = fieldChips_[i];
		const D2D1_ROUNDED_RECT rounded = D2D1::RoundedRect(chip.rect, 4.f * s, 4.f * s);
		if (hoverField_ == static_cast<int>(i) && chipHoverBrush)
			ctx->FillRoundedRectangle(rounded, chipHoverBrush.Get());
		else if (tagBrush)
			ctx->FillRoundedRectangle(rounded, tagBrush.Get());
		DrawTextInRect(ctx, chip.name, chipFormat_.Get(), chip.rect, mutedBrush.Get(),
			DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	}

	// —— 取消 / 保存：和晾衣架弹窗同一套按钮 ——
	// 取消 = 卡片底色（悬停 tagHover），保存 = 主题主色（悬停提亮 9%），6px 圆角。
	auto cancelBgBrush = makeBrush(SettingTheme::card);
	auto cancelHoverBrush = makeBrush(SettingTheme::dialogCancelHoverColor());
	auto primaryBrush = makeBrush(SettingTheme::primary);
	auto primaryHoverBrush = makeBrush(SettingTheme::lightenColor(SettingTheme::primary, 0.09f));
	auto primaryFgBrush = makeBrush(SettingTheme::primaryForeground);
	if (cancelBgBrush)
	{
		ctx->FillRoundedRectangle(
			D2D1::RoundedRect(cancelRect_, 6.f * s, 6.f * s),
			hoverButton_ == 1 && cancelHoverBrush ? cancelHoverBrush.Get() : cancelBgBrush.Get());
		DrawTextInRect(ctx, Lang::get(L"clip.cancel"), chipFormat_.Get(), cancelRect_,
			fgBrush.Get(), DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	}
	if (primaryBrush)
	{
		ctx->FillRoundedRectangle(
			D2D1::RoundedRect(saveRect_, 6.f * s, 6.f * s),
			hoverButton_ == 2 && primaryHoverBrush ? primaryHoverBrush.Get() : primaryBrush.Get());
		DrawTextInRect(ctx, Lang::get(L"clip.save"), chipFormat_.Get(), saveRect_,
			primaryFgBrush ? primaryFgBrush.Get() : fgBrush.Get(),
			DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	}

	canvas_->finishPaint();
}
