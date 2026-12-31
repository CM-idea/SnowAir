#include "pch.h"
#include "../Win/WinCap.h"
#include "../Win/WinPin.h"
#include "../History.h"
#include "../Lang.h"
#include "../Setting.h"
#include "../Tip.h"
#include "ToolPicker.h"
#include "ToolSub.h"
#include "ToolCap.h"
#include "ToolbarChrome.h"
#include "ToolbarTheme.h"
#include "ToolbarStore.h"
#include "ToolInitialDefs.h"   // 初始属性的默认形态 → 工具栏图标（文案不变）
#include "ToolIconCompose.h"   // 复合图标（马赛克切模糊时叠两层）
#include "../Win/AnnotHost.h"
#include "../Win/PinMenu.h"
#include "../Win/SettingWidgets.h"
#include "../CommandKeys.h"

ToolCap::ToolCap(WinCap* capWin) : ToolbarWindow(), winCap(capWin)
{
	dpi = capWin->dpi;
	applyStoredLayout(0);   // 套用「截图工具栏外观」里保存的槽位顺序（没存过则为内置默认）
	refreshSize();
	onKeyDown.add([this](UINT key) {
		if (winPin) winPin->forwardKey(key);
		else if (winCap) winCap->forwardKey(key);
	});
	// 点工具栏（换工具/撤销/完成等）也结束序号 / 水印输入框的常态编辑
	onMouseDown.add([this](POINT, bool) {
		if (auto* host = annotHost(); host && host->toolSub) {
			host->toolSub->endNumberEdit();
			host->toolSub->endWatermarkEdit();
		}
	});
	onDpiChanged.add([this]() { dpiChanged = true; });
	onSizeChanged.add([this]() {
		if (!dpiChanged) return;
		dpiChanged = false;
		refreshSize();
		if (winPin) winPin->layoutTools();
		else if (winCap) winCap->layoutTool(this);
	});
}

ToolCap::ToolCap(WinPin* pin) : ToolbarWindow(), winPin(pin)
{
	dpi = pin->dpi;
	applyStoredLayout(3);   // 套用「贴图工具栏外观」里保存的槽位顺序（没存过则为内置默认）
	refreshSize();
	onKeyDown.add([this](UINT key) { this->winPin->forwardKey(key); });
	// 点工具栏（换工具/撤销/完成等）也结束序号 / 水印输入框的常态编辑
	onMouseDown.add([this](POINT, bool) {
		if (auto* host = annotHost(); host && host->toolSub) {
			host->toolSub->endNumberEdit();
			host->toolSub->endWatermarkEdit();
		}
	});
	onDpiChanged.add([this]() { dpiChanged = true; });
	onSizeChanged.add([this]() {
		if (!dpiChanged) return;
		dpiChanged = false;
		refreshSize();
		this->winPin->layoutTools();
	});
	// 钉图：窗在 setEditing(true) 里才建；此处不 createNativeWindow，避免未定位就出现在 (0,0)
}

float ToolCap::splitterSlotW() const
{
	return ToolbarTheme::splitterWidth + (ToolbarTheme::splitterGap - hoverInset) * 2.f;
}

void ToolCap::refreshSize()
{
	// 0 小 / 1 中 / 2 大：主工具栏高度 38 / 42 / 48。
	const int sizeMode = Setting::get() ? Setting::get()->getToolbarSize() : 1;
	btnSize = (sizeMode == 0) ? 48.f : (sizeMode == 2 ? 38.f : 42.f);
	// 图标始终占按钮的一半：24/21/19。之前小号用 21（占 39 的 54%），
	// 图标相对更大、边缘留白更少，看起来"小号字距更挤"；现在三档的
	// 图标/间距/内边距都按同一比例缩。
	ToolbarTheme::iconSize = btnSize * 0.5f;
	ToolbarTheme::propPad = (sizeMode == 0) ? 12.f : (sizeMode == 2 ? 9.f : 10.f);
	ToolbarTheme::propGap = (sizeMode == 0) ? 18.f : (sizeMode == 2 ? 14.f : 16.f);
	ToolbarTheme::paddingRight = (sizeMode == 0) ? 24.f : (sizeMode == 2 ? 20.f : 22.f);
	// 内容宽：左 pad + 拖拽 + 拖拽右距 + 工具格 + 右 pad（右距已扣掉末按钮 margin/字形边）
	float logicW{ ToolbarTheme::paddingLeft + ToolbarTheme::dragIconSize + dragMarginRight() };
	const auto vis = visibleSlots();
	for (size_t i = 0; i < btnIds.size(); i++) {
		if (!vis[i]) continue;
		logicW += (btnIds[i] == L"|") ? splitterSlotW() : btnSize;
	}
	logicW += contentPadRight();
	setSize(logicW + ToolbarTheme::shadowPad * 2.f, btnSize + ToolbarTheme::shadowPad * 2.f);
}

float ToolCap::iconSideInset() const
{
	return (btnSize - hoverInset * 2.f - ToolbarTheme::iconSize) * 0.5f;
}

float ToolCap::dragMarginRight() const
{
	// 拖拽本体 → 首个工具本体 = dragGap；扣掉首按钮左 margin 与字形侧边
	return ToolbarTheme::dragGap - hoverInset - iconSideInset();
}

float ToolCap::contentPadRight() const
{
	// 完成本体 → 栏右缘 = paddingRight
	return ToolbarTheme::paddingRight - hoverInset - iconSideInset();
}

float ToolCap::contentLeadWidth() const
{
	return ToolbarTheme::paddingLeft + ToolbarTheme::dragIconSize + dragMarginRight();
}

ToolCap::~ToolCap()
{
	// WinBase 析构不销毁 HWND：不 close 就析构（例如直接重新 make_unique 覆盖）会留下"幽灵窗"
	if (hwnd) { close(); hwnd = nullptr; }
}

bool ToolCap::isAnnotationTool(const std::wstring& id)
{
	return id == L"rect" || id == L"arrow" || id == L"line" || id == L"pen" || id == L"number"
		|| id == L"text" || id == L"mosaic" || id == L"patina"
		|| id == L"watermark" || id == L"invert" || id == L"highlight" || id == L"eraser";
}

bool ToolCap::isCapFeature(const std::wstring& id)
{
	return id == L"long" || id == L"extra" || id == L"ocr" || id == L"translate";
}

bool ToolCap::isPinHidden(const std::wstring& id)
{
	return isCapFeature(id) || id == L"pin" || id == L"show-cursor";
}

bool ToolCap::isPinOnly(const std::wstring& id)
{
	return id == L"border" || id == L"opacity";
}

std::vector<bool> ToolCap::visibleSlots() const
{
	std::vector<bool> keep(btnIds.size(), true);
	for (size_t i = 0; i < btnIds.size(); i++) {
		if (btnIds[i] == L"|") continue;
		if (winPin) {
			if (isPinHidden(btnIds[i])) keep[i] = false;
		}
		else if (isPinOnly(btnIds[i])) {
			keep[i] = false;
		}
	}
	// 折叠相邻 |，去掉首尾多余分隔
	std::vector<bool> out = keep;
	for (size_t i = 0; i < btnIds.size(); i++) {
		if (btnIds[i] == L"|") out[i] = false;
	}
	int prev = -1;
	for (size_t i = 0; i < btnIds.size(); i++) {
		if (btnIds[i] == L"|" || !keep[i]) continue;
		if (prev >= 0) {
			for (int j = (int)i - 1; j > prev; --j) {
				if (btnIds[j] == L"|") { out[j] = true; break; }
			}
		}
		prev = (int)i;
	}
	return out;
}

void ToolCap::applySlotVisibility()
{
	const auto vis = visibleSlots();
	size_t bi = 0, si = 0;
	for (size_t i = 0; i < btnIds.size(); i++) {
		if (btnIds[i] == L"|") {
			if (si < splitterNodes.size()) {
				if (vis[i]) splitterNodes[si]->show();
				else splitterNodes[si]->hide();
			}
			++si;
		}
		else {
			if (bi < btns.size()) {
				if (vis[i]) btns[bi]->show();
				else btns[bi]->hide();
			}
			++bi;
		}
	}
}

namespace {
	// 运行时槽位 id ↔ 设置页（ToolbarStore）槽位 id 的互转。两边历史上命名不统一
	// （number/serial-number、pin/fixed、long/scroll-screenshot、close/cancel、
	// clipboard/confirm、laser/laser-pointer、border/show-border），集中映射；
	// 分隔符 | 在设置页里叫 split-*。
	std::wstring storeIdOfRuntime(const std::wstring& rid)
	{
		if (rid == L"number") return L"serial-number";
		if (rid == L"pin") return L"fixed";
		if (rid == L"long") return L"scroll-screenshot";
		if (rid == L"close") return L"cancel";
		if (rid == L"clipboard") return L"confirm";
		if (rid == L"laser") return L"laser-pointer";
		if (rid == L"border") return L"show-border";
		return rid;
	}
	std::wstring runtimeIdOfStore(const std::wstring& sid)
	{
		if (sid.rfind(L"split", 0) == 0) return L"|";
		if (sid == L"serial-number") return L"number";
		if (sid == L"fixed") return L"pin";
		if (sid == L"scroll-screenshot") return L"long";
		if (sid == L"cancel") return L"close";
		if (sid == L"confirm") return L"clipboard";
		if (sid == L"laser-pointer") return L"laser";
		if (sid == L"show-border") return L"border";
		return sid;
	}
}

// 按设置页保存的布局重排运行时槽位表。没存过就保持内置默认（ToolbarStore 的默认
// 与运行时默认未必逐字相同，未自定义的用户不该被动改变）。
void ToolCap::applyStoredLayout(int kind)
{
	if (!ToolbarStore::hasSavedLayout(kind)) return;
	auto st = ToolbarStore::loadLayout(kind);

	struct Slot { std::wstring id, code, tip; };
	std::vector<Slot> pool;   // 设置页里存在的槽位：按设置页顺序重排
	std::vector<Slot> kept;   // 设置页里没有的槽位（如截图栏里贴图专属的 border/opacity）：保持原位、放最前
	for (size_t i = 0; i < btnIds.size(); i++) {
		if (btnIds[i] == L"|") continue;   // 分隔符位置改由设置页的 split-* 决定
		Slot s{ btnIds[i], i < btnCodes.size() ? btnCodes[i] : L"", i < btnTips.size() ? btnTips[i] : L"" };
		const auto sid = storeIdOfRuntime(s.id);
		bool known = false;
		for (const auto& a : st.active) if (a == sid) { known = true; break; }
		if (!known) for (const auto& h : st.inactive) if (h == sid) { known = true; break; }
		(known ? pool : kept).push_back(std::move(s));
	}

	std::vector<Slot> ordered;
	for (const auto& sid : st.active) {
		if (sid.rfind(L"split", 0) == 0) {
			ordered.push_back({ L"|", L"", L"" });
			continue;
		}
		const auto rid = runtimeIdOfStore(sid);
		for (auto& s : pool) {
			if (s.id == rid) { ordered.push_back(s); break; }
		}
	}
	// 清理一次多余分隔符（visibleSlots 运行时会再次折行）；空布局原样保留，避免工具栏为空
	std::vector<Slot> merged;
	for (auto& s : ordered) {
		if (s.id == L"|" && (merged.empty() || merged.back().id == L"|")) continue;
		merged.push_back(std::move(s));
	}
	while (!merged.empty() && merged.back().id == L"|") merged.pop_back();
	if (merged.empty()) return;

	btnIds.clear(); btnCodes.clear(); btnTips.clear();
	for (auto& s : kept) { btnIds.push_back(s.id); btnCodes.push_back(s.code); btnTips.push_back(s.tip); }
	for (auto& s : merged) { btnIds.push_back(s.id); btnCodes.push_back(s.code); btnTips.push_back(s.tip); }
}

// 演示模式（全屏画布）工具条：槽位与图标严格照默认全屏布局
// （ToolbarLayoutStore kind=2 默认布局）：
//   穿透 白板 ┊ 矩形 / 箭头 / 画笔 / 文字 / 序号 / 马赛克 / 橡皮擦 / 渐隐画笔 ┊ 撤销 ┊ 重置画布 / 关闭
// 与普通截图栏的差别：没有椭圆、没有贴图/OCR/翻译/长截图/保存/完成，多了渐隐画笔、重置画布、穿透、白板。
// 注意：要在 createNativeWindow（onCreated 建按钮）之前调用。
void ToolCap::applyDemoLayout()
{
	demoLayout = true;
	// 演示栏里 laser 与 pen 是同一层级的两个槽位（pickedSub 映射见 onCreated）
	btnIds = {
		L"mouse-through", L"whiteboard", L"|",
		L"rect", L"arrow", L"pen", L"text", L"number", L"mosaic", L"eraser", L"laser", L"|",
		L"undo", L"|",
		L"snapshot", L"extra", L"reset-canvas", L"close"
	};
	btnCodes = {
		Icon::Cursor, Icon::Board, L"",
		Icon::Rect, Icon::Arrow, Icon::Pen, Icon::Text, Icon::Number, Icon::Mosaic, Icon::Eraser, Icon::FadePen, L"|",
		Icon::Undo, L"|",
		Icon::Snapshot, Icon::Video, Icon::Redo, Icon::Cancel
	};
	btnTips = {
		L"tool.mouseThrough", L"tool.whiteboard", L"",
		L"tool.rect", L"tool.arrow", L"tool.pen", L"tool.text", L"tool.number", L"tool.mosaic", L"tool.eraser", L"tool.fadePen", L"",
		L"tool.undo", L"",
		L"tool.snapshot", L"cap.video", L"tool.resetCanvas", L"tool.close"
	};
	// 槽位换了必须重算窗口宽度：构造函数里那次 refreshSize 用的是默认（截图栏）槽位表，
	// 不重算的话演示栏会带着截图栏的宽度留一大截空白（"工具栏宽度没自适应"）。
	applyStoredLayout(2);   // 设置页若自定义过「全屏画布」布局，覆盖上面的内置默认
	// 老的自定义布局里没有白板槽位：补在穿透右边，保证升级后也能看到入口
	{
		bool hasBoard = false;
		for (const auto& id : btnIds) if (id == L"whiteboard") { hasBoard = true; break; }
		if (!hasBoard) {
			auto it = std::find(btnIds.begin(), btnIds.end(), L"mouse-through");
			const size_t pos = (it == btnIds.end()) ? 0 : (size_t)(it - btnIds.begin()) + 1;
			btnIds.insert(btnIds.begin() + pos, L"whiteboard");
			btnCodes.insert(btnCodes.begin() + pos, Icon::Board);
			btnTips.insert(btnTips.begin() + pos, L"tool.whiteboard");
		}
	}
	// 同样兼容旧布局：没有屏幕录制槽位就补在「重置画布」前面
	{
		bool hasRec = false;
		for (const auto& id : btnIds) if (id == L"extra") { hasRec = true; break; }
		if (!hasRec) {
			auto it = std::find(btnIds.begin(), btnIds.end(), L"reset-canvas");
			const size_t pos = (it == btnIds.end()) ? btnIds.size() : (size_t)(it - btnIds.begin());
			btnIds.insert(btnIds.begin() + pos, L"extra");
			btnCodes.insert(btnCodes.begin() + pos, Icon::Video);
			btnTips.insert(btnTips.begin() + pos, L"cap.video");
		}
	}
	// 快照槽位也是后加的：补在「屏幕录制」左边（没有录屏就补在「重置画布」前）
	{
		bool hasSnap = false;
		for (const auto& id : btnIds) if (id == L"snapshot") { hasSnap = true; break; }
		if (!hasSnap) {
			auto it = std::find(btnIds.begin(), btnIds.end(), L"extra");
			if (it == btnIds.end()) it = std::find(btnIds.begin(), btnIds.end(), L"reset-canvas");
			const size_t pos = (it == btnIds.end()) ? btnIds.size() : (size_t)(it - btnIds.begin());
			btnIds.insert(btnIds.begin() + pos, L"snapshot");
			btnCodes.insert(btnCodes.begin() + pos, Icon::Snapshot);
			btnTips.insert(btnTips.begin() + pos, L"tool.snapshot");
		}
	}
	refreshSize();
}

void ToolCap::setDemoBoardState(bool on)
{
	for (auto* b : btns) {
		if (!b || b->id != L"whiteboard") continue;
		if (on) applySelectedStyle(b);
		else applyNormalStyle(b);
		break;
	}
}

void ToolCap::setDemoRecordState(bool on)
{
	for (auto* b : btns) {
		if (!b || b->id != L"extra") continue;
		if (on) applySelectedStyle(b);
		else applyNormalStyle(b);
		break;
	}
}

void ToolCap::setDemoSnapshotState(bool on)
{
	for (auto* b : btns) {
		if (!b || b->id != L"snapshot") continue;
		if (on) applySelectedStyle(b);
		else applyNormalStyle(b);
		break;
	}
}

void ToolCap::setDemoThroughState(bool on)
{
	for (auto* b : btns) {
		if (!b || b->id != L"mouse-through") continue;
		if (on) applySelectedStyle(b);
		else applyNormalStyle(b);
		break;
	}
}

void ToolCap::setDemoThroughDisabled(bool on)
{
	for (auto* b : btns) {
		if (!b || b->id != L"mouse-through") continue;
		if (on) {
			// 置灰：与删除/保存按钮的不可用态同一套色（灰色图标、无选中底）
			b->setBg(0);
			b->setHoverBg(0);
			b->setColor(Icon::ColorDisabled);
			b->setHoverColor(Icon::ColorDisabled);
		}
		else {
			applyNormalStyle(b);
		}
		break;
	}
}

void ToolCap::applyPinLayout()
{
	if (!winPin) return;
	applySlotVisibility();
	for (auto* b : btns) {
		if (!b || b->id != L"border") continue;
		if (winPin->isBorderVisible()) applySelectedStyle(b);
		else applyNormalStyle(b);
		break;
	}
	refreshSize();
	layout();
	updateUndoEnabled();
}

void ToolCap::updateUndoEnabled()
{
	Ling::Button* undoBtn = nullptr;
	for (auto* b : btns) {
		if (b && b->id == L"undo") { undoBtn = b; break; }
	}
	if (!undoBtn) return;
	const bool ok = annotHost() && annotHost()->history && annotHost()->history->canUndo();
	// 仅弱化图标；不改光标（保持普通箭头），点击在 onClick 里拦截
	if (ok) {
		undoBtn->setColor(Icon::ColorNormal);
		undoBtn->setHoverColor(Icon::ColorNormal);
		undoBtn->setHoverBg(ToolbarTheme::hoverBg);
	}
	else {
		undoBtn->setColor(Icon::ColorDisabled);
		undoBtn->setHoverColor(Icon::ColorDisabled);
		undoBtn->setHoverBg(0);
	}
}

bool ToolCap::hasSubTools(const std::wstring& slotId)
{
	// extra（屏幕录制）不再有子工具气泡 —— 直接是普通按钮（只剩自己一项的气泡没有意义）
	return slotId == L"mosaic" || slotId == L"ocr" || slotId == L"arrow";
}

namespace {
	// 停悬气泡的内置候选（顺序即默认展示顺序）
	const std::vector<ToolPickItem>& builtinSubs(const std::wstring& slotId)
	{
		static const std::vector<ToolPickItem> empty;
		// 箭头槽位：箭头 / 标注（原来的「线段」，从箭头属性栏里独立出来）
		static const std::vector<ToolPickItem> arrowSubs = {
			{ L"arrow", Icon::Arrow, L"tool.arrow" },
			{ L"line", Icon::Dimension01, L"tool.line" },
		};
		static const std::vector<ToolPickItem> mosaicSubs = {
			{ L"mosaic", Icon::Mosaic, L"tool.mosaic" },
			{ L"invert", Icon::Invert, L"tool.invert" },
			{ L"patina", Icon::Patina, L"tool.patina" },
			{ L"watermark", Icon::Watermark, L"tool.watermark" },
			{ L"highlight", Icon::Highlight, L"tool.highlight" },
		};
		// 文字识别气泡：只剩「文字识别」一项。
		// 「识别二维码」不再占位 —— 框选完自动扫，命中就直接在码上浮按钮（见 WinCap::scheduleCodeScan）。
		static const std::vector<ToolPickItem> ocrSubs = {
			{ L"ocr", Icon::Ocr, L"cap.ocr" },
		};
		if (slotId == L"arrow") return arrowSubs;
		if (slotId == L"mosaic") return mosaicSubs;
		if (slotId == L"ocr") return ocrSubs;
		return empty;
	}
	bool csvHas(const std::wstring& csv, const std::wstring& id)
	{
		const std::wstring all = L"," + csv + L",";
		return all.find(L"," + id + L",") != std::wstring::npos;
	}
}

const std::vector<ToolPickItem>* ToolCap::getSubTools(const std::wstring& slotId)
{
	static std::vector<ToolPickItem> filtered;
	static std::wstring filteredSlot;
	// 初始属性里可以裁剪每个槽位的气泡内容（toolDesign/{slot}/bubble，逗号分隔的 id）
	// 没配过 = 内置全量；至少保留一项，避免出现空气泡
	auto* s = Setting::get();
	const std::wstring csv = s ? s->getToolDesignStr(slotId, L"bubble", L"") : std::wstring{};
	static std::wstring lastCsv;
	const auto& all = builtinSubs(slotId);
	if (all.empty()) return nullptr;
	if (filteredSlot != slotId || lastCsv != csv) {
		filtered.clear();
		for (const auto& item : all) {
			if (csv.empty() || csvHas(csv, item.id)) filtered.push_back(item);
		}
		if (filtered.empty()) filtered = all;
		filteredSlot = slotId;
		lastCsv = csv;
	}
	return &filtered;
}

std::wstring ToolCap::resolveToolId(const std::wstring& slotId) const
{
	auto it = pickedSub.find(slotId);
	if (it != pickedSub.end()) return it->second;
	return slotId;
}

void ToolCap::showComingSoon()
{
	MessageBoxW(hwnd, Lang::get(L"cap.comingSoon").c_str(), Lang::get(L"about.sysTip").c_str(),
		MB_OK | MB_ICONINFORMATION);
}

const std::vector<ToolPickItem>* ToolCap::getBuiltinSubTools(const std::wstring& slotId)
{
	const auto& all = builtinSubs(slotId);
	return all.empty() ? nullptr : &all;
}

void ToolCap::updateSlotButton(const std::wstring& slot)
{
	const auto eff = resolveToolId(slot);
	for (auto* b : btns) {
		if (b->id != slot) continue;
		const auto* subs = getSubTools(slot);
		if (!subs) break;
		for (const auto& item : *subs) {
			if (item.id != eff) continue;
			// 图标跟着「初始属性」的默认形态走；复合图标由 setSlotIcon 统一铺（会先清掉旧叠层）
			std::wstring icon = item.icon ? item.icon : L"";
			const auto* def = ToolInitial::find(ToolInitial::defIdOfSlot(item.id));
			if (def) {
				const std::wstring formIcon = ToolInitial::iconForSlot(item.id);
				if (!formIcon.empty()) icon = formIcon;
			}
			setSlotIcon(b, item.id, icon,
				curId == slot ? ToolbarTheme::iconActive : ToolbarTheme::iconNormal);
			if (item.tipKey) bindTip(b, Lang::get(item.tipKey), item.id);
			break;
		}
		break;
	}
}

void ToolCap::pickSub(const std::wstring& slot, const std::wstring& subId)
{
	pickedSub[slot] = subId;
	updateSlotButton(slot);
	if (winPin && curId == slot) {
		const auto eff = resolveToolId(slot);
		if (!isAnnotationTool(eff)) {
			cancelSelect();
			showComingSoon();
			return;
		}
		showToolSubForEffective(eff);
		if (auto* host = annotHost()) {
			host->syncViewportFilters();
			host->layoutTools();
		}
	}
}

void ToolCap::showToolSubForEffective(const std::wstring& eff)
{
	auto* host = annotHost();
	if (!host || !host->toolSub) return;
	// 属性栏内容只由宿主那一份映射决定（含收掉正在编辑的文字）
	host->showToolPanel(eff);
}

AnnotHost* ToolCap::annotHost() const
{
	if (winPin) return winPin;
	if (winCap) return winCap;
	return nullptr;
}

void ToolCap::syncOcrTranslateButtons()
{
	// 只有截图栏的「识别 / 翻译」是浮层开关，贴图栏走各自逻辑
	if (!winCap) return;
	const bool hasPanel = winCap->hasOcrPanel();
	const bool isTranslate = winCap->isTranslatePanel();
	for (auto* b : btns) {
		if (b->id == L"ocr") {
			if (hasPanel && !isTranslate) applySelectedStyle(b); else applyNormalStyle(b);
		}
		else if (b->id == L"translate") {
			if (hasPanel && isTranslate) applySelectedStyle(b); else applyNormalStyle(b);
		}
	}
}

// 动作型按钮的选中态：只看宿主状态，不看是谁触发进来的。
// 这样点按钮 / 按快捷键 / 面板被自动收起，三种路径的结果必然一致。
void ToolCap::syncActionStates()
{
	syncOcrTranslateButtons();
	syncWatermarkState();
	if (!winCap) return;
	const bool pierce = winCap->mouseTransparent();
	const bool cursorOn = winCap->showCursorEnabled();
	for (auto* b : btns) {
		if (!b) continue;
		if (b->id == L"show-cursor") {
			if (cursorOn) applySelectedStyle(b); else applyNormalStyle(b);
			// 提示文字同样是"状态"的一部分：开着时写"隐藏光标"，否则写"显示光标"
			bindTip(b, Lang::get(cursorOn ? L"tool.hideCursor" : L"tool.showCursor"), b->id);
		}
		else if (b->id == L"mouse-through") { if (pierce) applySelectedStyle(b); else applyNormalStyle(b); }
	}
}

// 水印槽位的亮灭 = 「这个功能是不是开着」：
//   · 点水印 = 打开属性栏 = 正在使用 → 亮；
//   · 再点一次 = 收起属性栏：没输入过自定义文字 → 功能关闭 → 灭；
//   · 输入过自定义文字 → 再点只收栏，图标保持亮（看的是"有没有自定义文字"，
//     不看画面上还有没有水印层 —— 撤销掉水印层也不会把图标弄灭）。
void ToolCap::syncWatermarkState()
{
	auto* host = annotHost();
	if (!host) return;
	for (auto* b : btns) {
		if (!b || b->id != L"mosaic") continue;
		// 槽位当前显示的不是水印（马赛克 / 包浆）就没有水印图标可点
		if (resolveToolId(b->id) != L"watermark") return;
		if (host->watermarkActive()) applySelectedStyle(b);
		else applyNormalStyle(b);
		return;
	}
}

void ToolCap::selectAnnotTool(const std::wstring& id)
{
	// 标注与「识别 / 翻译」浮层可以并存：切标注工具时**不**收掉识别面板，
	// 用户不必先取消识别再标注（浮层里只有文字区域接收鼠标事件，其余区域穿透，仍可正常画）。
	// 切换工具前先结束“展示选中标注属性”模式：快照按上一个工具记录，不能套用到新工具。
	if (auto* host = annotHost(); host && host->toolSub) host->toolSub->endShapeStylePreview();
	// 打开工具时属性栏恢复初始属性（关闭后重新打开不沿用上次的选择）。
	if (auto* host = annotHost(); host && host->toolSub) host->toolSub->resetStyleToDefaults();
	// 渐隐画笔 / 画笔 是同级一级槽位，底层都是 pen：先定好 isPenFade 再建属性栏
	if (auto* host = annotHost(); host && host->toolSub) host->toolSub->setPenSlotMode(id);
	// 包浆/水印/反色/高亮是 mosaic 槽的子工具，工具栏按钮 id 仍是 mosaic
	std::wstring slot = id;
	if (id == L"patina" || id == L"watermark" || id == L"invert" || id == L"highlight") {
		slot = L"mosaic";
		pickedSub[L"mosaic"] = id;
		updateSlotButton(slot);
	}
	else if (id == L"line") {
		// 标注 = 箭头槽位里的线段子工具
		slot = L"arrow";
		pickedSub[L"arrow"] = id;
		updateSlotButton(slot);
	}
	else if (id == L"arrow") {
		pickedSub[L"arrow"] = id;
		updateSlotButton(slot);
	}
	Ling::Button* target = nullptr;
	for (auto b : btns) {
		if (b->id == slot) { target = b; break; }
	}
	if (!target) return;
	for (auto b : btns) {
		if (b->id == curId) applyNormalStyle(b);
		if (b->id == slot) applySelectedStyle(b);
	}
	curId = slot;
	showToolSubForEffective(resolveToolId(slot));
	if (auto* host = annotHost()) {
		host->presentSelectedAnnotStyle();
		host->syncViewportFilters();
		host->layoutTools();
	}
}

void ToolCap::onHoverMove(POINT pos)
{
	onHoverMoveInner(pos);
	raiseOpenPropPopups();
}

void ToolCap::raiseOpenPropPopups()
{
	if (winCap && winCap->toolSub) winCap->toolSub->bringOpenPopupsTop();
	else if (winPin && winPin->toolSub) winPin->toolSub->bringOpenPopupsTop();
}

void ToolCap::onHoverMoveInner(POINT pos)
{
	if (!picker) return;
	if (draggingBar) {
		cancelHidePicker();
		picker->hidePicker();
		hoverBtn = nullptr;
		return;
	}

	auto openFor = [this](Ling::Button* btn) {
		// 演示模式没有二级子工具（把马赛克/水印拆成独立槽，不弹气泡）
		if (demoLayout) return;
		const auto* subs = getSubTools(btn->id);
		// 初始属性把气泡裁到只剩一项时不再弹（单项气泡没有意义）
		if (!subs || subs->size() < 2) return;
		cancelHidePicker();
		hoverBtn = btn;
		picker->showFor(this, btn, *subs, resolveToolId(btn->id),
			[this, slot = btn->id](const std::wstring& subId) {
				pickSub(slot, subId);
				if (winPin) {
					for (auto* b : btns) {
						if (b->id == slot) { onClickPin(b); break; }
					}
				}
				else if (winCap && slot == L"mosaic" && isAnnotationTool(subId)) {
					winCap->startAnnotate(subId);
				}
				else if (winCap && slot == L"arrow" && isAnnotationTool(subId)) {
					winCap->startAnnotate(subId);
				}
				else if (winCap && slot == L"ocr") {
					if (subId == L"qrcode") winCap->startQrcode();
					else winCap->startOcr();
				}
			});
	};

	// 离开主栏 HWND：光标在气泡上（或主栏↔气泡通道里）就保持，否则延迟收。
	if (pos.x == INT_MAX) {
		POINT screen{};
		GetCursorPos(&screen);
		if (picker->isOpen() && picker->hitKeepOpen(screen)) {
			cancelHidePicker();
			return;
		}
		if (picker->isOpen()) scheduleHidePicker();
		return;
	}

	Ling::Button* found = nullptr;
	for (auto* b : btns) {
		if (b->isPosIn(pos)) { found = b; break; }
	}

	// 统一触发：只看当前指针下的按钮有没有子工具，与「是否已选中」完全无关。
	if (found) {
		const auto* subs = getSubTools(found->id);
		if (subs && subs->size() >= 2) {
			// 同一个按钮的气泡已经开着：只保持，不重建
			if (found == hoverBtn && picker->isOpen()) {
				cancelHidePicker();
				return;
			}
			openFor(found);
			return;
		}
		// 移到没有子工具的按钮上：立刻收气泡
		cancelHidePicker();
		if (picker->isOpen()) picker->hidePicker();
		hoverBtn = found;
		return;
	}

	// 主栏内但不在图标上（顶边/缝隙）：保持打开，才能移进气泡
	if (picker->isOpen()) cancelHidePicker();
}

void ToolCap::scheduleHidePicker()
{
	setTimer(120, pickerHideTimerId);
}

void ToolCap::cancelHidePicker()
{
	killTimer(pickerHideTimerId);
}

void ToolCap::onPickerHideTimer()
{
	killTimer(pickerHideTimerId);
	if (!picker || !picker->isOpen()) return;
	POINT pt{};
	GetCursorPos(&pt);
	if (picker->hitKeepOpen(pt)) return;
	picker->hidePicker();
	hoverBtn = nullptr;
}

void ToolCap::attachToPin(WinPin* pin, const std::wstring& initialTool)
{
	winPin = pin;
	winCap = nullptr;
	dpi = pin->dpi;
	applyPinLayout();
	// 预选工具由 WinPin 在进入编辑态时再 select（贴图默认藏栏）
	(void)initialTool;
	pin->layoutTools();
}

float ToolCap::getBtnCenterX() const
{
	// 按槽位宽度算中心；btn->w 不含 margin，不能靠累加按钮宽度。
	float result{ (ToolbarTheme::shadowPad + contentLeadWidth()) * dpi };
	const std::wstring& anchor = anchorId.empty() ? curId : anchorId;
	const auto vis = visibleSlots();
	for (size_t i = 0; i < btnIds.size(); i++)
	{
		if (!vis[i]) continue;
		if (btnIds[i] == L"|") {
			result += splitterSlotW() * dpi;
			continue;
		}
		if (anchor == btnIds[i]) {
			result += btnSize * dpi * 0.5f;
			return result;
		}
		result += btnSize * dpi;
	}
	return result;
}

void ToolCap::onCreated()
{
	// 首次建窗时把当前主题色板刷进 ToolbarTheme（含 Icon::ColorNormal/Disabled），
	// 之后所有 ToolbarTheme::background / hoverBg / 图标色调用点即拿到用户所选主题。
	ToolbarTheme::refresh();
	// 槽位默认子工具：初始属性里选过就用它（toolDesign/{slot}/pick），没选过用内置默认
	auto subPick = [](const wchar_t* slot, const wchar_t* def) -> std::wstring {
		auto* s = Setting::get();
		const std::wstring pick = s ? s->getToolDesignStr(slot, L"pick", def) : std::wstring{ def };
		const auto* subs = ToolCap::getSubTools(slot);
		if (subs) {
			for (const auto& item : *subs) {
				if (item.id == pick) return pick;
			}
			return subs->front().id;   // 记录的那项已被裁出气泡 → 回落到气泡第一项
		}
		return pick;
	};
	pickedSub[L"mosaic"] = subPick(L"mosaic", L"mosaic");
	pickedSub[L"extra"] = L"video";
	pickedSub[L"ocr"] = subPick(L"ocr", L"ocr");
	pickedSub[L"arrow"] = subPick(L"arrow", L"arrow");
	// 「渐隐画笔」是独立一级槽位，但底层工具仍是画笔（laser = pen + isPenFade）：
	// 槽位 id → 工具 id 显式映射，curId 可以是 laser（排他选中 / 取消选中 / 属性栏锚点按它算），
	// 而标注引擎通过 getCurToolId() 仍然拿到 pen。
	pickedSub[L"laser"] = L"pen";
	picker = std::make_unique<ToolPicker>();
	picker->onHoverChange = [this](bool inside) {
		if (inside) cancelHidePicker();
		else scheduleHidePicker();
	};
	onTimer.add([this](UINT id) {
		if (id == pickerHideTimerId) onPickerHideTimer();
		else if (id == demoEdgeTimerId) onDemoEdgeTimer();
	});
	body->setBg(0);
	initChrome(ToolbarTheme::paddingLeft, contentPadRight(),
		ToolbarTheme::shadowPad, ToolbarTheme::shadowPad, Ling::FlexDirection::Row);
	initDragHandle();
	const float sepMarginV = (btnSize - ToolbarTheme::splitterHeight) * 0.5f;
	const float sepMarginH = ToolbarTheme::splitterGap - hoverInset;
	for (size_t i = 0; i < btnIds.size(); i++)
	{
		auto& id = btnIds[i];
		if (id == L"|") {
			auto spliter = contentNode->makeChild<Ling::Node>();
			spliter->setSize(ToolbarTheme::splitterWidth, ToolbarTheme::splitterHeight);
			spliter->setMargin(sepMarginH, sepMarginV, sepMarginH, sepMarginV);
			spliter->setBg(ToolbarTheme::splitter);
			spliter->setFlexGrow(0.f);
			spliter->setFlexShrink(0.f);
			splitterNodes.push_back(spliter);
		}
		else {
			auto btn = contentNode->makeChild<Ling::Button>();
			btn->setId(id);
			// 只同步图标（默认形态被替换后，按钮显示新形态的图标；停悬文案仍是工具名，
			// 唯一例外：马赛克切到「模糊」时图标与文案一起变成模糊）
			const std::wstring storeId = storeIdOfRuntime(id);
			const std::wstring formIcon = ToolInitial::iconForSlot(storeId);
			setSlotIcon(btn, storeId, formIcon.empty() ? std::wstring(btnCodes[i]) : formIcon,
				ToolbarTheme::iconNormal);
			styleToolbarBtn(btn);
			btn->setFontFamily(Icon::Family);
			btn->setFontSize(ToolbarTheme::iconSize);
			applyActionColors(btn);
			btn->onClick.add([this](Ling::Button* btn) { onClick(btn); });
			if (winPin && id == L"close") {
				tip->bind(btn, Lang::get(L"pin.cancelEdit"));
			}
			else if (winPin && id == L"clipboard") {
				tip->bind(btn, Lang::get(L"pin.confirmEdit"));
			}
			else {
				const wchar_t* nameKey = ToolInitial::nameKeyForSlot(storeId);
				const std::wstring tipKey = nameKey ? std::wstring(nameKey) : btnTips[i];
				if (!tipKey.empty()) bindTip(btn, Lang::get(tipKey));
			}
			btns.push_back(btn);
		}
	}
	if (winPin) applyPinLayout();
	else applySlotVisibility();
	onMouseDown.add([this](POINT pos, bool isRight) { onDragDown(pos, isRight); });
	onMouseMove.add([this](POINT pos) {
		onDragMove(pos);
		onHoverMove(pos);
	});
	onMouseUp.add([this](POINT pos, bool isRight) { onDragUp(pos, isRight); });
	// 截图栏立即显示；钉图栏要等 WinPin 先 layoutTools 再 show
	if (!winPin) show();
	updateUndoEnabled();
}

void ToolCap::initDragHandle()
{
	dragHandle = contentNode->makeChild<Ling::Button>();
	dragHandle->setId(L"drag");
	dragHandle->setText(Icon::DragHandle);
	dragHandle->setFontFamily(Icon::Family);
	dragHandle->setFontSize(ToolbarTheme::iconSize);
	// 半透明手柄、无悬停灰底
	dragHandle->setColor(ToolbarTheme::dragHandleColor);
	dragHandle->setHoverColor(ToolbarTheme::dragHandleColor);
	dragHandle->setHoverBg(0);
	const float marginV = (btnSize - ToolbarTheme::dragIconSize) * 0.5f;
	dragHandle->setSize(ToolbarTheme::dragIconSize, ToolbarTheme::dragIconSize);
	dragHandle->setMargin(0.f, marginV, dragMarginRight(), marginV);
	dragHandle->setFlexGrow(0.f);
	dragHandle->setFlexShrink(0.f);
	dragHandle->setAlignItems(Ling::Align::Center);
	dragHandle->setJustifyContent(Ling::Justify::Center);
	// 拖拽手柄不给悬停提示：它只是移动工具条
}

void ToolCap::onDragDown(POINT pos, bool isRight)
{
	if (isRight) {
		// 工具栏右键：分层取消，但不重框选/退出
		if (winCap) winCap->handleLayerCancel(true);
		return;
	}
	if (!dragHandle || !dragHandle->isPosIn(pos)) return;
	// 开始拖动前清除自动隐藏态，避免拖拽过程中被探测定时器收回
	demoAutoHide = false;
	demoCollapsed = false;
	killTimer(demoEdgeTimerId);
	draggingBar = true;
	dragGrabOffset = pos;
	if (hwnd) SetCapture(hwnd);
	tip->hide();
	if (picker) {
		cancelHidePicker();
		picker->hidePicker();
	}
	hoverBtn = nullptr;
}

void ToolCap::onDragMove(POINT pos)
{
	if (winCap && winCap->isSimulatedSession() && demoCollapsed) demoExpandFromEdge();
	// 贴边自动隐藏：复用录屏工具栏那套 —— 缩进后只露一条边，鼠标移上去就滑出，
	// 离开工具栏（及属性栏）150ms 后再缩回。
	if (demoAutoHide && !draggingBar) {
		if (pos.x == INT_MAX && pos.y == INT_MAX) {
			if (!demoCollapsed) scheduleDemoCollapse();
		}
		else {
			killTimer(demoEdgeTimerId);
			if (demoCollapsed) demoExpandFromEdge();
		}
	}
	if (!draggingBar) return;
	POINT pt{};
	GetCursorPos(&pt);
	setPosition(pt.x - dragGrabOffset.x, pt.y - dragGrabOffset.y);
	if (picker && picker->isOpen()) picker->reposition();
	if (auto* host = annotHost(); host && host->toolSub && host->toolSub->hasContent()) {
		RECT winRect{ x, y, x + static_cast<int>(w), y + static_cast<int>(h) };
		host->toolSub->updatePosition(ToolbarChrome::workAreaNear(winRect));
	}
}

void ToolCap::onDpiAdopted()
{
	refreshSize();
}

void ToolCap::onDragUp(POINT, bool)
{
	if (!draggingBar) return;
	draggingBar = false;
	if (GetCapture() == hwnd) ReleaseCapture();
	if (auto* host = annotHost()) host->markMainToolUserPlaced();
	// 跨屏松手：先按落点那块屏的缩放重排尺寸，后面的贴边/夹取才用的是新尺寸
	adoptMonitorDpi();
	applyDemoEdgeBehavior();
}

// 演示模式：拖动结束后按「工具栏贴边」设置处理：
//   0 吸附边缘 —— 停手即贴到最近的上/下屏幕边（工作区，不压任务栏）；
//   1 自动隐藏 —— 复用录屏工具栏的「贴边隐藏」：贴到屏幕上下沿后缩进，只露 4px 条，
//                  鼠标移上去滑出、离开 150ms 再缩回；
//   2 无 —— 不吸附、不自动隐藏，停在拖放位置。
// 非演示模式（截图 / 贴图工具条）不走这套，保持落哪算哪。
void ToolCap::applyDemoEdgeBehavior()
{
	if (!demoLayout || !winCap) return;
	// 模拟会话进行中：工具栏保持展开，不吸附、不自动缩回。
	const int behavior = (winCap && winCap->isSimulatedSession())
		? 2 : Setting::get()->getDemoEdgeBehavior();
	if (behavior == 2) {
		// 无：位置保持拖放结果，仅让属性栏按当前落点重排（箭头方向跟着变）
		demoAutoHide = false;
		demoCollapsed = false;
		killTimer(demoEdgeTimerId);
		if (auto* host = annotHost()) host->layoutTools();
		return;
	}

	if (behavior != 1) {
		// 吸附边缘（工作区，避免压住任务栏）。
		// 贴边时上下都留出与「默认工具栏距顶部」相同的间距：贴到 y=0 后按钮停悬气泡会被屏幕
		// 上沿裁掉一截，留 12 逻辑像素后气泡正好回到默认位置的可见范围。
		const RECT wa = ToolbarChrome::workAreaNear(RECT{ x, y, x + (int)w, y + (int)h });
		const int barW = (int)w, barH = (int)h;
		const int edgeGap = (int)(12.f * dpi + 0.5f);
		const int distTop = y - wa.top;
		const int distBottom = wa.bottom - (y + barH);
		demoEdge = (distTop <= distBottom) ? 0 : 1;
		const int maxX = (std::max)((int)wa.left, (int)wa.right - barW);   // 栏比屏还宽时别算负值
		demoExpandX = (std::min)((std::max)(x, (int)wa.left), maxX);
		demoExpandY = (demoEdge == 0) ? wa.top + edgeGap : wa.bottom - barH - edgeGap;
		demoAutoHide = false;
		demoCollapsed = false;
		killTimer(demoEdgeTimerId);
		setPosition(demoExpandX, demoExpandY);
		// 吸附后必须立刻重排属性栏：否则它还停在上一次的位置，
		// 贴到底部时箭头也不会翻到上方。
		if (auto* host = annotHost()) host->layoutTools();
		return;
	}

	// 自动隐藏：与录屏工具栏一致，贴边判定和缩进都用整块屏幕 rcMonitor
	MONITORINFO mi{ sizeof(MONITORINFO) };
	if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return;
	const RECT area = mi.rcMonitor;
	const int barW = (int)w, barH = (int)h;
	const int distTop = y - area.top;
	const int distBottom = area.bottom - (y + barH);
	demoEdge = (distTop <= distBottom) ? 0 : 1;
	const int maxX = (std::max)((int)area.left, (int)area.right - barW);
	demoExpandX = (std::min)((std::max)(x, (int)area.left), maxX);
	demoExpandY = (demoEdge == 0) ? area.top : area.bottom - barH;
	demoAutoHide = true;
	demoCollapsed = false;
	demoCollapseToEdge();
}

// 缩进边缘：藏到屏幕之外，只露出 demoPeekStripPx 高的一条（与录屏工具栏一致）
void ToolCap::demoCollapseToEdge()
{
	if (!hwnd || !demoAutoHide) return;
	killTimer(demoEdgeTimerId);
	demoCollapsed = true;
	MONITORINFO mi{ sizeof(MONITORINFO) };
	RECT rc{ demoExpandX, demoExpandY, demoExpandX + (int)w, demoExpandY + (int)h };
	RECT area = rc;
	if (GetMonitorInfoW(MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST), &mi)) area = mi.rcMonitor;
	const int strip = (int)(demoPeekStripPx * dpi + 0.5f);
	const int nx = std::clamp(demoExpandX, (int)area.left, (int)area.right - (int)w);
	const int ny = (demoEdge == 0) ? area.top - ((int)h - strip) : area.bottom - strip;
	if (x != nx || y != ny) setPosition(nx, ny);
	if (auto* host = annotHost(); host && host->toolSub) host->toolSub->hideTools();
}

void ToolCap::demoExpandFromEdge()
{
	if (!demoAutoHide) return;
	killTimer(demoEdgeTimerId);
	demoCollapsed = false;
	setPosition(demoExpandX, demoExpandY);
	// 收起时一并藏了属性栏，弹回来时按当前工具恢复
	if (auto* host = annotHost()) host->layoutTools();
}

void ToolCap::scheduleDemoCollapse()
{
	if (winCap && winCap->isSimulatedSession()) {
		if (demoCollapsed) demoExpandFromEdge();
		return;
	}
	if (!demoAutoHide || demoCollapsed || draggingBar) return;
	setTimer(demoPeekHideDelayMs, demoEdgeTimerId);
}

// 延时到点：鼠标仍不在工具栏/属性栏上才缩回（避免从工具栏移到属性栏时被收起）
void ToolCap::onDemoEdgeTimer()
{
	killTimer(demoEdgeTimerId);
	if (winCap && winCap->isSimulatedSession()) {
		if (demoCollapsed) demoExpandFromEdge();
		return;
	}
	if (!demoAutoHide || demoCollapsed || draggingBar) return;
	POINT pt{};
	if (!GetCursorPos(&pt)) return;
	RECT bar{ x, y, x + (int)w, y + (int)h };
	if (PtInRect(&bar, pt)) return;
	if (auto* host = annotHost(); host && host->toolSub && host->toolSub->hwnd) {
		RECT sub{};
		if (GetWindowRect(host->toolSub->hwnd, &sub) && PtInRect(&sub, pt)) {
			// 人还在属性栏上：延后再看一次（属性栏离开主工具栏后不会再有鼠标移出事件）
			setTimer(demoPeekHideDelayMs, demoEdgeTimerId);
			return;
		}
	}
	demoCollapseToEdge();
}

void ToolCap::drawChrome(ID2D1DeviceContext* ctx)
{
	if (!brushBg) return;
	const float pad = ToolbarTheme::shadowPad * dpi;
	const float radius = toolbarRadius * dpi;
	const float borderW = ToolbarTheme::borderWidth * dpi;
	const D2D1_RECT_F bar{ pad, pad, w - pad, h - pad };
	ToolbarChrome::paintRoundBar(ctx, bar, radius, brushBg.Get(), borderW);
}

void ToolCap::hideExtraHoverTips()
{
	if (picker && picker->isOpen()) picker->hidePicker();
}

WinCap* ToolCap::maskHost() const
{
	return winCap;
}

// 停悬气泡：按「快捷键提示」(功能设置 > 其他功能) 决定是否把该按钮当前的键位拼进文字，
// 如 "形状" → "形状（1）"。贴图布局不属于命令表（贴图/镜像组已取消），故不提示。
void ToolCap::bindTip(Ling::Button* btn, const std::wstring& text, const std::wstring& lookup)
{	if (!tip || !btn) return;
	std::wstring full = text;
	if (!winPin && Setting::get() && Setting::get()->getHotkeyTip()) {
		const unsigned surface = demoLayout ? CommandKeys::SurfaceFullscreen : CommandKeys::SurfaceCapture;
		const std::wstring eff = lookup.empty() ? resolveToolId(btn->id) : lookup;
		const std::wstring chord = CommandKeys::hintChord(btn->id, eff, surface);
		if (!chord.empty()) full += L"（" + chord + L"）";
	}
	tip->bind(btn, full);
}

// 换槽位图标：只摘掉我们自己加的复合图标叠层，Button 自带的文字子节点不能动
void ToolCap::setSlotIcon(Ling::Button* btn, const std::wstring& toolId,
	const std::wstring& fallback, uint32_t color)
{
	if (!btn) return;
	for (auto it = slotOverlays.begin(); it != slotOverlays.end(); ++it) {
		if (it->first != btn) continue;
		if (it->second) btn->removeChild(it->second);
		slotOverlays.erase(it);
		break;
	}
	const auto* def = ToolInitial::find(ToolInitial::defIdOfSlot(toolId));
	const auto* form = def ? ToolInitial::currentForm(*def) : nullptr;
	if (form && form->overlayGlyph) {
		btn->setText(L"");
		if (auto* stack = ToolIcon::overlayGlyph(btn, form->glyph, form->overlayGlyph, ToolbarTheme::iconSize,
			color, ToolIcon::withAlpha(color, 0x40u)))
			slotOverlays.push_back({ btn, stack });
	}
	else {
		btn->setText(fallback);
	}
}

// 复合图标跟着选中态换色；普通图标的颜色由按钮文字自己跟
void ToolCap::restyleSlotOverlay(Ling::Button* btn, const std::wstring& toolId, uint32_t color)
{
	if (!btn) return;
	const auto* def = ToolInitial::find(ToolInitial::defIdOfSlot(toolId));
	const auto* form = def ? ToolInitial::currentForm(*def) : nullptr;
	if (!form || !form->overlayGlyph) return;
	setSlotIcon(btn, toolId, L"", color);
}

void ToolCap::styleToolbarBtn(Ling::Button* btn)
{
	const float inner{ btnSize - hoverInset * 2.f };
	btn->setSize(inner, inner);
	btn->setMargin(hoverInset);
	btn->setFlexGrow(0.f);
	btn->setFlexShrink(0.f);
	btn->setBorderRadius(hoverRadius);
	btn->setHoverBg(ToolbarTheme::hoverBg);
	btn->setAlignItems(Ling::Align::Center);
	btn->setJustifyContent(Ling::Justify::Center);
}

void ToolCap::applyActionColors(Ling::Button* btn)
{
	if (btn->id == L"close") {
		btn->setColor(Icon::ColorCancel);
		btn->setHoverColor(Icon::ColorCancel);
	}
	else if (btn->id == L"clipboard") {
		btn->setColor(Icon::ColorDone);
		btn->setHoverColor(Icon::ColorDone);
	}
	else {
		btn->setColor(ToolbarTheme::iconNormal);
		btn->setHoverColor(ToolbarTheme::iconNormal);   // 图标色（停悬/常态同一色）
	}
}

void ToolCap::applyNormalStyle(Ling::Button* btn)
{
	btn->setBg(0);
	btn->setHoverBg(ToolbarTheme::hoverBg);
	applyActionColors(btn);
	restyleSlotOverlay(btn, resolveToolId(btn->id), ToolbarTheme::iconNormal);
}

void ToolCap::applySelectedStyle(Ling::Button* btn)
{
	btn->setBg(0);
	btn->setHoverBg(ToolbarTheme::hoverBg);
	btn->setColor(ToolbarTheme::iconActive);      // 选中（主题色槽 4：accent）
	btn->setHoverColor(ToolbarTheme::iconActive);
	restyleSlotOverlay(btn, resolveToolId(btn->id), ToolbarTheme::iconActive);
}

void ToolCap::cancelSelect(bool dropFilters)
{
	if (curId.empty()) return;
	// 关闭工具：还原“展示选中标注属性”期间修改过的工具状态。
	if (auto* host = annotHost(); host && host->toolSub) host->toolSub->endShapeStylePreview();
	for (auto b : btns)
	{
		if (b->id == curId) {
			applyNormalStyle(b);
		}
	}
	curId.clear();
	if (auto* host = annotHost()) {
		// 白板属性栏不跟着绘图工具一起收：右键层级是先取消工具，再取消编辑背景，
		// 最后才收属性栏（见 WinCap::handleLayerCancel）。
		if (host->toolSub && !host->toolSub->boardToolsBuilt()) host->toolSub->hideTools();
		// 再点水印/包浆取消选中时立刻撤掉视口滤镜（不要等到切到别的工具）；
		// 退出贴图编辑时传 false，滤镜留在画面上
		if (dropFilters) host->syncViewportFilters();
		host->layoutTools();
		// 白板属性栏只是被工具属性栏临时替换：取消工具后还回来
		if (auto* cap = castAs<WinCap>(host)) cap->restoreDemoBoardBar();
	}
}

void ToolCap::restoreToolSelection(const std::wstring& id)
{
	if (id.empty()) return;
	// 只改选中态与画笔模式，不打开属性栏（白板属性栏刚收起，不应该冒出别的东西）
	if (auto* host = annotHost(); host && host->toolSub) host->toolSub->setPenSlotMode(id);
	Ling::Button* target = nullptr;
	for (auto b : btns) {
		if (b->id == id) { target = b; break; }
	}
	if (!target) return;
	for (auto b : btns) {
		if (b->id == curId) applyNormalStyle(b);
		if (b->id == id) applySelectedStyle(b);
	}
	curId = id;
	if (auto* host = annotHost()) host->presentSelectedAnnotStyle();
}

void ToolCap::bindOwner(HWND ownerHwnd)
{
	if (!hwnd || !ownerHwnd) return;
	// WS_POPUP 的 GWLP_HWNDPARENT = owner；owned 窗口始终在 owner 之上
	SetWindowLongPtr(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(ownerHwnd));
}

void ToolCap::selectTool(const std::wstring& id)
{
	for (auto b : btns) {
		if (b->id == id) {
			onClickPin(b);
			return;
		}
	}
}

// 「工具循环」(系统按键 Tab)：在可见的绘图工具槽位之间循环切换一个。
// 顺序即工具栏从左到右（btnIds 顺序）；隐藏的槽位不参与。
// 包浆/水印/高亮属 mosaic 槽的子工具，不单独计数（判据 isAnnotationTool）。
void ToolCap::cycleTool()
{
	const auto vis = visibleSlots();
	std::vector<Ling::Button*> tools;
	size_t bi = 0;   // btns 与 btnIds 里**非分隔符**的项一一对应
	for (size_t i = 0; i < btnIds.size(); i++) {
		if (btnIds[i] == L"|") continue;
		Ling::Button* b = (bi < btns.size()) ? btns[bi] : nullptr;
		++bi;
		if (!b || !isAnnotationTool(btnIds[i])) continue;
		if (i < vis.size() && !vis[i]) continue;
		tools.push_back(b);
	}
	if (tools.empty()) return;
	// 当前选中的若不是绘图工具（还没选/停在撤销之类上）→ 从第一个开始
	size_t next = 0;
	for (size_t k = 0; k < tools.size(); k++) {
		if (tools[k]->id == curId) { next = (k + 1) % tools.size(); break; }
	}
	// 与"按这个工具的系统按键"完全同一条路（含收气泡、焦点回落）
	activateSlot(tools[next]->id);
}

// 鼠标点击与「系统按键」的公共前段：收掉悬停气泡、定好画笔槽位的模式。
void ToolCap::prepareClick(Ling::Button* btn)
{
	cancelHidePicker();
	if (picker) picker->hidePicker();
	hoverBtn = nullptr;
	// 渐隐画笔 / 画笔：一级槽位，底层同为 pen —— 钉图路径不经过 selectAnnotTool，这里统一先定模式
	if ((btn->id == L"laser" || btn->id == L"pen")) {
		if (auto* host = annotHost(); host && host->toolSub) host->toolSub->setPenSlotMode(btn->id);
	}
	// 栏是 WS_EX_NOACTIVATE 悬浮窗：点完它键盘焦点会留在栏上，窗口内按键要转发一圈才回来，
	// 字符键还会先被输入法吃掉一次。这里先把焦点要回会话窗，之后不管走哪条动作
	// （含"取消"弹确认框、会话关闭）都不会再多动它。
	if (winCap) winCap->refocusSessionWindow();
}

// 选中一个槽位（点击按钮 / 命令键 / 工具循环共用这一段）
void ToolCap::clickSlot(Ling::Button* btn)
{
	if (winPin) onClickPin(btn);
	else onClickCap(btn);
}

// 再次点击已选中的工具：属性栏收着时先把它打开，属性栏已打开才关闭该工具。
// 演示画布默认只选中渐隐画笔、不展开属性栏，所以第一下是"打开属性栏"，第二下才是关闭。
// 这是所有工具共用的规则，不在演示画布里单独写。
void ToolCap::onClickSelected(Ling::Button* btn)
{
	auto* host = annotHost();
	if (host && host->toolSub && !host->toolSub->chromeVisible()) {
		clickSlot(btn);
		return;
	}
	// 水印输入过自定义文字：它已经留在画面上继续生效，这一槽位就该保持选中（图标常亮）。
	// 这时再点同一按钮只收属性栏；要退出水印请选别的工具，或右键逐层退出。
	if (host && resolveToolId(btn->id) == L"watermark" && host->watermarkHasText()) {
		host->collapseWatermarkBar();
		return;
	}
	cancelSelect();
}

void ToolCap::onClick(Ling::Button* btn)
{
	prepareClick(btn);
	if (!curId.empty() && btn->id == curId) {
		onClickSelected(btn);
		return;
	}
	clickSlot(btn);
}

// 「系统按键」→「点这颗按钮」。
// 语义必须与鼠标点击完全一致：第一次是选中（属性栏随之打开），同一个键再按一次就是关闭。
// 唯一的差别是命令可以点名子工具（包浆 / 水印 / 高亮 共用 mosaic 槽位）：
// 点名了**另一个**子工具时按"在气泡里换一项"处理（切换，不关闭）。
void ToolCap::activateSlot(const std::wstring& slotId, const std::wstring& subTool)
{
	if (slotId.empty()) return;
	Ling::Button* btn = nullptr;
	for (auto* b : btns) {
		if (b && b->id == slotId) { btn = b; break; }
	}
	if (!btn) return;   // 这个界面上没有该槽位（被隐藏 / 不是本栏的功能）
	// 被「工具栏外观」隐藏 = 按钮不在栏上 = 点不到，按键同样不生效
	if (!slotAvailable(slotId)) return;
	// 点名了**变体**子工具（标注 / 包浆 / 水印 / 高亮）：本栏得有气泡入口才点得出来。
	// 演示画布把子工具拆成了独立槽位、不弹气泡；录屏与长图栏也没有标注按钮 ——
	// 那里按键不生效，和"按钮不在栏上"是同一条规则（见固定键说明）。
	if (!subTool.empty() && subTool != slotId) {
		bool offered = false;
		if (!demoLayout) {
			if (const auto* subs = getSubTools(slotId)) {
				for (const auto& item : *subs) {
					if (item.id == subTool) { offered = true; break; }
				}
			}
		}
		if (!offered) return;   // 气泡里没有这一项 / 本栏不弹气泡 → 按键不生效
	}
	prepareClick(btn);
	const bool sameTool = !curId.empty() && curId == slotId
		&& (subTool.empty() || resolveToolId(slotId) == subTool);
	if (sameTool) {
		onClickSelected(btn);
		return;
	}
	if (!subTool.empty() && resolveToolId(slotId) != subTool) pickSub(slotId, subTool);
	clickSlot(btn);
}

void ToolCap::onClickCap(Ling::Button* btn)
{
	const auto eff = resolveToolId(btn->id);
	// 「渐隐画笔 / 画笔」是一级同级槽位：都走画笔工具，靠 isPenFade 区分（见 startPenSlot）
	if (winCap && (btn->id == L"laser" || btn->id == L"pen")) {
		winCap->startPenSlot(btn->id == L"laser");
		return;
	}
	// 演示模式：重置画布、穿透、白板、取消都走 WinCap 的演示动作
	if (demoLayout && winCap) {
		if (btn->id == L"reset-canvas") { winCap->resetDemoCanvas(); return; }
		if (btn->id == L"mouse-through") { winCap->toggleDemoThrough(); return; }
		if (btn->id == L"whiteboard") { winCap->toggleDemoBoard(); return; }
		if (btn->id == L"snapshot") { winCap->toggleDemoSnapshotBar(); return; }
		if (btn->id == L"extra") { winCap->toggleDemoRecorder(); return; }
		if (btn->id == L"close") { winCap->requestExitDemoCanvas(); return; }
	}
	// 「显示光标」：截图/导出时把会话开始那一刻的系统光标一起拍进去（开关类，不参与工具排他）
	if (btn->id == L"show-cursor") {
		// 只管翻状态：按钮亮灭与提示文字由 syncActionStates 从状态推出来，
		// 点按钮和按系统按键才不会各画一套（以前快捷键触发时图标不亮）。
		if (winCap) winCap->toggleShowCursor();
		return;
	}
	if (hasSubTools(btn->id)) {
		if (btn->id == L"mosaic" || btn->id == L"arrow") {
			// 箭头槽位的有效工具是「箭头 / 标注」，两者都是标准标注工具
			if (isAnnotationTool(eff)) winCap->startAnnotate(eff);
			else showComingSoon();
		}
		else if (btn->id == L"ocr") {
			if (eff == L"qrcode") {
				winCap->startQrcode();
			}
			else {
				winCap->startOcr();
				// 识别面板开着时按钮为选中态；再点一次收面板并恢复常态
				cancelSelect();
				syncOcrTranslateButtons();
			}
		}
	}
	// 屏幕录制：气泡已取消，直接是普通按钮
	else if (btn->id == L"extra") {
		winCap->startVideo();
	}
	else if (isAnnotationTool(btn->id)) {
		winCap->startAnnotate(btn->id);
	}
	else if (btn->id == L"pin") {
		winCap->startPin();
	}
	else if (btn->id == L"long") {
		winCap->startLong();
	}
	else if (btn->id == L"translate") {
		winCap->startTranslate();
		// 翻译面板开着时按钮为选中态；再点一次收面板并恢复常态
		cancelSelect();
		syncOcrTranslateButtons();
	}
	else if (btn->id == L"undo") {
		if (winCap->isAnnotating() && winCap->history && winCap->history->canUndo())
			winCap->history->undo();
	}
	else if (btn->id == L"save") {
		winCap->saveToFile();
	}
	else if (btn->id == L"clipboard") {
		winCap->copyToClipboard();
	}
	else if (btn->id == L"close") {
		requestCaptureClose();
	}
}

// 「取消」关掉截图窗口。已经画了标注时先确认（受「功能设置 > “取消”弹窗」开关控制），
// 避免误触直接丢失刚画的内容；没画标注就直接关，不打扰。
void ToolCap::requestCaptureClose()
{
	if (!winCap) return;
	const bool hasAnnot = winCap->history && !winCap->history->shapes.empty();
	auto* s = Setting::get();
	if (hasAnnot && (!s || s->getCancelConfirmDialog())) {
		// 确认框是异步的：回调时工具条可能已随窗口销毁，借 body 的存活哨兵判断
		auto weak = body ? body->getWeakThis() : std::weak_ptr<bool>{};
		SettingUi::ConfirmDialog::ask(winCap, Lang::get(L"setting.cancelCaptureConfirm"),
			[this, weak](bool ok) {
				if (!ok || !weak.lock()) return;
				if (winCap) winCap->closeByUser();
			});
		return;
	}
	winCap->closeByUser();
}

void ToolCap::onClickPin(Ling::Button* btn)
{
	if (isPinHidden(btn->id)) return;
	if (btn->id == L"close") {
		winPin->finishEditing(false);
		return;
	}
	else if (btn->id == L"undo") {
		if (winPin->history && winPin->history->canUndo())
			winPin->history->undo();
		return;
	}
	else if (btn->id == L"redo") {
		winPin->history->redo();
		return;
	}
	else if (btn->id == L"save") {
		winPin->saveToFile();
		return;
	}
	else if (btn->id == L"clipboard") {
		winPin->finishEditing(true);
		return;
	}
	else if (btn->id == L"border") {
		winPin->toggleBorderVisible();
		if (winPin->isBorderVisible()) applySelectedStyle(btn);
		else applyNormalStyle(btn);
		return;
	}
	else if (btn->id == L"opacity") {
		// 透明度：与其它工具一致，走标准属性栏（ToolSub + PropSlider），不再弹右键菜单那套自绘滑条
		for (auto b : btns) {
			if (b->id == curId) applyNormalStyle(b);
			if (b->id == btn->id) applySelectedStyle(b);
		}
		curId = btn->id;
		showToolSubForEffective(L"opacity");
		winPin->layoutTools();
		return;
	}
	const auto eff = resolveToolId(btn->id);
	if (hasSubTools(btn->id) && !isAnnotationTool(eff)) {
		showComingSoon();
		return;
	}
	for (auto b : btns)
	{
		if (b->id == curId)
		{
			applyNormalStyle(b);
		}
		if (b->id == btn->id)
		{
			applySelectedStyle(b);
		}
	}
	curId = btn->id;
	showToolSubForEffective(eff);
	winPin->presentSelectedAnnotStyle();
	winPin->syncViewportFilters();
	winPin->layoutTools();
}
// 「这颗按钮在不在栏上」：槽位存在、且当前布局没有把它隐藏。
// 命令键 = 点那颗按钮，所以只要点不到，按键就不该有反应（和"外观设置里隐藏了"是一回事）。
bool ToolCap::slotAvailable(const std::wstring& slotId) const
{
	if (slotId.empty()) return false;
	const auto vis = visibleSlots();
	for (size_t i = 0; i < btnIds.size(); ++i) {
		if (btnIds[i] != slotId) continue;
		return i < vis.size() && vis[i];
	}
	return false;
}
