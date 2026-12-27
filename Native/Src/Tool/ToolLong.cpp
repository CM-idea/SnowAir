#include "pch.h"
#include "../Win/WinCap.h"
#include "../Lang.h"
#include "../Tip.h"
#include "../History.h"
#include "ToolLong.h"
#include "DpiUtil.h"
#include "ToolbarChrome.h"
#include "ToolbarTheme.h"

ToolLong::ToolLong(WinCap* win) : ToolbarWindow(), win(win)
{
	dpi = win->dpi;
	refreshSize();
	onKeyDown.add([this](UINT key) { this->win->onKeyDown(key); });
	onDpiChanged.add([this]() { dpiChanged = true; });
	onSizeChanged.add([this]() {
		if (!dpiChanged) return;
		dpiChanged = false;
		refreshSize();
		this->win->layoutLongTool();
	});
}

float ToolLong::iconSideInset() const
{
	return (btnSize - ToolbarTheme::dragIconSize) * 0.5f;
}

float ToolLong::dragMarginRight() const
{
	return ToolbarTheme::dragGap - hoverInset - iconSideInset();
}

float ToolLong::contentPadRight() const
{
	return ToolbarTheme::paddingRight - hoverInset - iconSideInset();
}

float ToolLong::contentWidth() const
{
	const float drag = ToolbarTheme::paddingLeft + ToolbarTheme::dragIconSize + dragMarginRight();
	const float sep = ToolbarTheme::splitterWidth + (ToolbarTheme::splitterGap - hoverInset) * 2.f;
	if (!editMode_) {
		// drag + long + offset + | + edit + pin + save + close + clipboard
		return drag + btnSize * 7.f + sep + contentPadRight();
	}
	// drag + 7 annot + | + undo + | + save close clipboard
	return drag + btnSize * 11.f + sep * 2.f + contentPadRight();
}

void ToolLong::refreshSize()
{
	setSize(contentWidth() + ToolbarTheme::shadowPad * 2.f,
		btnSize + ToolbarTheme::shadowPad * 2.f);
}

ToolLong::~ToolLong()
{
	// WinBase 析构不销毁 HWND：正常路径由 CapLong::dispose() 先 close，
	// 这里是兜底 —— 漏了会留下残留窗口，系统发 WM_DPICHANGED 时重入已释放对象
	if (hwnd) { close(); hwnd = nullptr; }
}

void ToolLong::syncCaptureState(bool capturing, bool paused, bool finished, bool autoActive)
{
	this->capturing = capturing;
	this->paused = paused;
	this->finished = finished;
	this->autoActive = autoActive;
	applyLongBtnStyle();
	bindLongTip();
	if (hwnd) layout();
}

void ToolLong::setOffsetMode(bool on)
{
	offsetMode_ = on;
	if (!btnOffset) return;
	applyToggleStyle(btnOffset, offsetMode_);
}

void ToolLong::setEditMode(bool on)
{
	if (editMode_ == on) return;
	editMode_ = on;
	curAnnotId_.clear();
	buildBar();
	if (hwnd) {
		layout();
		win->layoutLongTool();
		win->layoutTools();
	}
}

void ToolLong::cancelAnnotSelect()
{
	curAnnotId_.clear();
	for (auto* b : annotBtns) applyToggleStyle(b, false);
	win->clearLongAnnotTool();
}

void ToolLong::updateUndoEnabled()
{
	if (!btnUndo) return;
	const bool ok = win->history && win->history->canUndo();
	if (ok) {
		btnUndo->setColor(Icon::ColorNormal);
		btnUndo->setHoverColor(Icon::ColorNormal);
		btnUndo->setHoverBg(ToolbarTheme::hoverBg);
	}
	else {
		btnUndo->setColor(Icon::ColorDisabled);
		btnUndo->setHoverColor(Icon::ColorDisabled);
		btnUndo->setHoverBg(0);
	}
}

float ToolLong::getBtnCenterX() const
{
	const float pad = ToolbarTheme::shadowPad * dpi;
	float x = pad + ToolbarTheme::paddingLeft * dpi
		+ ToolbarTheme::dragIconSize * dpi + dragMarginRight() * dpi;
	if (!editMode_) {
		// 非编辑栏：对准「编辑」钮（开始滚动、偏移 → 分隔线 → 编辑）
		const float sep = ToolbarTheme::splitterWidth + (ToolbarTheme::splitterGap - hoverInset) * 2.f;
		return x + (btnSize * 2.5f + sep) * dpi;
	}
	if (curAnnotId_.empty()) {
		// 编辑栏但还没选工具：对准第一个标注钮（矩形）
		return x + btnSize * dpi * 0.5f;
	}
	static const wchar_t* kAnnot[] = {
		L"rect", L"arrow", L"pen", L"text", L"number", L"mosaic", L"eraser"
	};
	for (const auto* id : kAnnot) {
		if (curAnnotId_ == id) {
			x += btnSize * dpi * 0.5f;
			return x;
		}
		x += btnSize * dpi;
	}
	return x + btnSize * dpi * 0.5f;
}

void ToolLong::applyLongBtnStyle()
{
	if (!btnLong) return;
	// 只有“自动滚动正在跑”才点亮；手动滚动时按钮保持“开始滚动”的样子，
	// 这时点它就是把滚动交给自动（无缝接上）。
	const bool on = autoActive && capturing && !paused && !finished;
	const uint32_t c = on ? Icon::ColorActive : Icon::ColorNormal;
	btnLong->setColor(c);
	btnLong->setHoverColor(c);
	// 结束（到底 / 太长）后图标仍按"开始/暂停"显示：这颗按钮的语义始终是"开始/暂停滚动"，
	// 换成工具图标会让人以为它变成了另一个工具。
	btnLong->setText(on ? Icon::ScrollPause : Icon::ScrollStart);
}

void ToolLong::bindLongTip()
{
	if (!tip || !btnLong) return;
	std::wstring key = L"long.start";
	if (autoActive && capturing && !paused) key = L"long.pause";
	tip->bind(btnLong, Lang::get(key));
}

void ToolLong::applyToggleStyle(Ling::Button* btn, bool selected)
{
	if (!btn) return;
	const uint32_t c = selected ? Icon::ColorActive : Icon::ColorNormal;
	btn->setColor(c);
	btn->setHoverColor(c);
	btn->setHoverBg(ToolbarTheme::hoverBg);
}

void ToolLong::applyAnnotSelect(const std::wstring& id)
{
	curAnnotId_ = id;
	for (auto* b : annotBtns) {
		if (!b) continue;
		applyToggleStyle(b, b->id == id);
	}
}

void ToolLong::onAnnotClick(const std::wstring& id)
{
	if (!curAnnotId_.empty() && curAnnotId_ == id) {
		// 已选中标注时再点同工具：保留选中，刷新属性栏
		if (win->hasSelectedAnnot()) {
			if (!win->startLongAnnotate(id)) return;
			win->presentSelectedAnnotStyle();
			return;
		}
		cancelAnnotSelect();
		return;
	}
	// 先让宿主真的切过去，成功了再点亮按钮（理由同 ToolVideo::onAnnotClick）
	if (!win->startLongAnnotate(id)) return;
	applyAnnotSelect(id);
	win->presentSelectedAnnotStyle();
}

// 「系统按键」用：绘图工具命令键 —— 与点这颗按钮**同一实现**（含"再按一次取消"的切换）。
// 同 ToolVideo：按钮不在本栏上，按键就不生效（长图栏同样没有标注按钮）
void ToolLong::cmdAnnotTool(const std::wstring& id)
{
	if (id.empty()) return;
	for (auto* b : annotBtns) {
		if (b && b->id == id) { onAnnotClick(id); return; }
	}
}

// 「系统按键」用：工具循环（Tab）—— 在可见的绘图工具按钮之间循环切换一个
void ToolLong::cycleAnnotTool()
{
	if (annotBtns.empty()) return;
	size_t next = 0;
	for (size_t i = 0; i < annotBtns.size(); i++) {
		if (annotBtns[i] && annotBtns[i]->id == curAnnotId_) { next = (i + 1) % annotBtns.size(); break; }
	}
	if (annotBtns[next]) cmdAnnotTool(annotBtns[next]->id);
}

Ling::Button* ToolLong::makeIconBtn(const std::wstring& code, const std::wstring& id)
{
	auto btn = contentNode->makeChild<Ling::Button>();
	btn->setId(id);
	btn->setText(code);
	const float inner{ btnSize - hoverInset * 2.f };
	btn->setSize(inner, inner);
	btn->setMargin(hoverInset);
	btn->setFlexGrow(0.f);
	btn->setFlexShrink(0.f);
	btn->setBorderRadius(hoverRadius);
	btn->setHoverBg(ToolbarTheme::hoverBg);
	btn->setAlignItems(Ling::Align::Center);
	btn->setJustifyContent(Ling::Justify::Center);
	btn->setFontFamily(Icon::Family);
	btn->setFontSize(Icon::Size);
	btn->setColor(Icon::ColorNormal);
	btn->setHoverColor(Icon::ColorNormal);
	return btn;
}

Ling::Node* ToolLong::makeSpliter()
{
	auto wrap = contentNode->makeChild<Ling::Node>();
	wrap->setWidth(ToolbarTheme::splitterWidth + (ToolbarTheme::splitterGap - hoverInset) * 2.f);
	wrap->setHeightPercent(100.f);
	wrap->setAlignItems(Ling::Align::Center);
	wrap->setJustifyContent(Ling::Justify::Center);
	wrap->setFlexGrow(0.f);
	wrap->setFlexShrink(0.f);
	auto line = wrap->makeChild<Ling::Node>();
	line->setWidth(ToolbarTheme::splitterWidth);
	line->setHeight(ToolbarTheme::splitterHeight);
	line->setBg(ToolbarTheme::splitter);
	return wrap;
}

void ToolLong::buildBar()
{
	annotBtns.clear();
	btnLong = btnOffset = btnUndo = dragHandle = nullptr;
	tip->hide();
	contentNode->removeAllChildren();
	refreshSize();

	const float marginV = (btnSize - ToolbarTheme::dragIconSize) * 0.5f;
	dragHandle = contentNode->makeChild<Ling::Button>();
	dragHandle->setId(L"drag");
	dragHandle->setText(Icon::DragHandle);
	dragHandle->setFontFamily(Icon::Family);
	dragHandle->setFontSize(Icon::Size);
	dragHandle->setColor(ToolbarTheme::dragHandleColor);
	dragHandle->setHoverColor(ToolbarTheme::dragHandleColor);
	dragHandle->setHoverBg(0);
	dragHandle->setSize(ToolbarTheme::dragIconSize, ToolbarTheme::dragIconSize);
	dragHandle->setMargin(0.f, marginV, dragMarginRight(), marginV);
	dragHandle->setFlexGrow(0.f);
	dragHandle->setFlexShrink(0.f);
	dragHandle->setAlignItems(Ling::Align::Center);
	dragHandle->setJustifyContent(Ling::Justify::Center);
	// 拖拽手柄不给悬停提示：它只是移动工具条

	if (!editMode_) {
		btnLong = makeIconBtn(Icon::ScrollStart, L"long");
		btnLong->onClick.add([this](Ling::Button* b) { onClick(b); });
		applyLongBtnStyle();
		bindLongTip();

		btnOffset = makeIconBtn(Icon::Offset, L"offset");
		tip->bind(btnOffset, Lang::get(L"long.offset"));
		btnOffset->onClick.add([this](Ling::Button* b) { onClick(b); });
		applyToggleStyle(btnOffset, offsetMode_);

		makeSpliter();

		auto btnEdit = makeIconBtn(Icon::Pen, L"edit");
		tip->bind(btnEdit, Lang::get(L"long.edit"));
		btnEdit->onClick.add([this](Ling::Button* b) { onClick(b); });

		auto btnPin = makeIconBtn(Icon::Pin, L"pin");
		tip->bind(btnPin, Lang::get(L"tool.pin"));
		btnPin->onClick.add([this](Ling::Button* b) { onClick(b); });

		auto btnSave = makeIconBtn(Icon::Save, L"save");
		tip->bind(btnSave, Lang::get(L"tool.save"));
		btnSave->onClick.add([this](Ling::Button* b) { onClick(b); });

		auto btnClose = makeIconBtn(Icon::Cancel, L"close");
		btnClose->setColor(Icon::ColorCancel);
		btnClose->setHoverColor(Icon::ColorCancel);
		tip->bind(btnClose, Lang::get(L"tool.close"));
		btnClose->onClick.add([this](Ling::Button* b) { onClick(b); });

		auto btnDone = makeIconBtn(Icon::Done, L"clipboard");
		btnDone->setColor(Icon::ColorDone);
		btnDone->setHoverColor(Icon::ColorDone);
		tip->bind(btnDone, Lang::get(L"tool.clipboard"));
		btnDone->onClick.add([this](Ling::Button* b) { onClick(b); });
		return;
	}

	struct AnnotItem { const wchar_t* id; const wchar_t* icon; const wchar_t* tip; };
	const AnnotItem annots[] = {
		{ L"rect", Icon::Rect, L"tool.rect" },
		{ L"arrow", Icon::Arrow, L"tool.arrow" },
		{ L"pen", Icon::Pen, L"tool.pen" },
		{ L"text", Icon::Text, L"tool.text" },
		{ L"number", Icon::Number, L"tool.number" },
		{ L"mosaic", Icon::Mosaic, L"tool.mosaic" },
		{ L"eraser", Icon::Eraser, L"tool.eraser" },
	};
	for (const auto& a : annots) {
		auto* btn = makeIconBtn(a.icon, a.id);
		tip->bind(btn, Lang::get(a.tip));
		btn->onClick.add([this, id = std::wstring(a.id)](Ling::Button*) { onAnnotClick(id); });
		annotBtns.push_back(btn);
	}

	makeSpliter();

	btnUndo = makeIconBtn(Icon::Undo, L"undo");
	btnUndo->onClick.add([this](Ling::Button*) {
		if (win->history && win->history->canUndo())
			win->history->undo();
		updateUndoEnabled();
	});
	tip->bind(btnUndo, Lang::get(L"tool.undo"));
	updateUndoEnabled();

	makeSpliter();

	auto btnSave = makeIconBtn(Icon::Save, L"save");
	tip->bind(btnSave, Lang::get(L"tool.save"));
	btnSave->onClick.add([this](Ling::Button* b) { onClick(b); });

	auto btnClose = makeIconBtn(Icon::Cancel, L"close");
	btnClose->setColor(Icon::ColorCancel);
	btnClose->setHoverColor(Icon::ColorCancel);
	// 编辑态这颗红叉是「取消编辑」：只退回长截图工具栏，不关闭整个长截图
	tip->bind(btnClose, Lang::get(L"tool.cancel"));
	btnClose->onClick.add([this](Ling::Button* b) { onClick(b); });

	auto btnDone = makeIconBtn(Icon::Done, L"clipboard");
	btnDone->setColor(Icon::ColorDone);
	btnDone->setHoverColor(Icon::ColorDone);
	tip->bind(btnDone, Lang::get(L"tool.clipboard"));
	btnDone->onClick.add([this](Ling::Button* b) { onClick(b); });
}

void ToolLong::onCreated()
{
	// 构造时只能拿宿主的 dpi；建窗后立即按本窗所在显示器校正一次，
	// 否则直接建在 300% 副屏时窗口尺寸与内容都停在宿主缩放上。
	adoptMonitorDpi();
	body->setBg(0);
	initChrome(ToolbarTheme::paddingLeft, contentPadRight(),
		ToolbarTheme::shadowPad, ToolbarTheme::shadowPad, Ling::FlexDirection::Row);
	tip->excludeFromCapture();
	buildBar();
	onMouseDown.add([this](POINT pos, bool isRight) { onDragDown(pos, isRight); });
	onMouseMove.add([this](POINT pos) { onDragMove(pos); });
	onMouseUp.add([this](POINT pos, bool isRight) { onDragUp(pos, isRight); });
	show();
}

void ToolLong::onDpiAdopted()
{
	refreshSize();
}

void ToolLong::drawChrome(ID2D1DeviceContext* ctx)
{
	if (!brushBg) return;
	const float pad = ToolbarTheme::shadowPad * dpi;
	const float radius = toolbarRadius * dpi;
	const float borderW = ToolbarTheme::borderWidth * dpi;
	const D2D1_RECT_F bar{ pad, pad, w - pad, h - pad };
	ToolbarChrome::paintRoundBar(ctx, bar, radius, brushBg.Get(), borderW);
}

void ToolLong::onDragDown(POINT pos, bool isRight)
{
	if (isRight) return;
	if (!dragHandle || !dragHandle->isPosIn(pos)) return;
	draggingBar = true;
	POINT scr{};
	GetCursorPos(&scr);
	dragMouseScreen = scr;
	dragWinX = x;
	dragWinY = y;
	SetCapture(hwnd);
}

void ToolLong::onDragMove(POINT)
{
	if (!draggingBar) return;
	POINT scr{};
	GetCursorPos(&scr);
	setPosition(dragWinX + scr.x - dragMouseScreen.x, dragWinY + scr.y - dragMouseScreen.y);
}

void ToolLong::onDragUp(POINT, bool)
{
	if (!draggingBar) return;
	draggingBar = false;
	ReleaseCapture();
	win->markMainToolUserPlaced();
	// 跨屏松手：按落点那块屏的缩放重排尺寸。
	adoptMonitorDpi();
}

void ToolLong::onClick(Ling::Button* btn)
{
	if (btn->id == L"long") {
		win->longToggle();
		return;
	}
	if (btn->id == L"offset") {
		win->toggleLongOffset();
		return;
	}
	if (btn->id == L"edit") {
		win->toggleLongEdit();
		return;
	}
	if (btn->id == L"close") {
		if (editMode_) {
			// 编辑栏的取消：回退到非编辑的长截图工具栏（长截图的「关闭」仍走下面 win->close）
			win->toggleLongEdit();
			return;
		}
		win->close();
		return;
	}
	if (btn->id == L"pin") {
		// 导出当前长图（含标注和四项裁剪）→ 贴到选区所在屏；失败就留在当前界面可重试。
		if (!win->longPinToScreen()) return;
	}
	if (btn->id == L"clipboard") {
		// 导出失败（像素还没拼好/D2D 合成失败）就别关窗，让用户能重试
		if (!win->longCopyToClipboard()) return;
	}
	else if (btn->id == L"save") {
		if (!win->longSaveToFile()) return;
	}
	win->close();
}
