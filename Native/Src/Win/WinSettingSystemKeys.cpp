#include "pch.h"
#include "../Lang.h"
#include "../Setting.h"
#include "../CommandKeys.h"
#include "../Tool/IconCodes.h"
#include "WinSetting.h"
#include "WinSettingSystemKeys.h"
#include "SettingTheme.h"
#include "SettingWidgets.h"

namespace {
	// 键位框的显示文案：表内存的是稳定标识（MouseRight 等），仅在此处转换为界面语言。
	// 键盘键不做加工 —— 默认值与录制结果同为词首大写（Esc / Enter / Ctrl+C…），存什么显示什么。
	std::wstring chordDisplay(const std::wstring& chord)
	{
		if (chord.empty()) return Lang::get(L"shortcut.setToBind");
		// 鼠标键与键盘键共用同一 chord 命名空间：存 MouseRight 这类标识，显示时翻成界面语言
		if (_wcsicmp(chord.c_str(), L"MouseRight") == 0) return Lang::get(L"cmdkey.mouseRight");
		return chord;
	}

	// 录到的这组键能否作为「系统按键」：允许不带修饰键的单键（默认值里就有 1..0 / - / W / Q / F /
	// ` / Space / Esc / Enter / Tab / Backspace）—— 这些命令只在会话窗口有焦点时派发，
	// 不占用其他程序的按键。要求恰好一个主键，且主键能被 strToKey 识别（否则落盘后无法命中）。
	// 例外：命令显式允许时也接受"只有修饰键"（Alt / Ctrl / Shift）—— 目前只有「切换色值」，
	// 它只在框选时生效，框选一结束就失效，不会长期占住修饰键。
	bool isValidKeys(const std::vector<std::wstring>& keys, const std::wstring& id)
	{
		if (keys.empty()) return false;
		unsigned mains = 0;
		for (const auto& k : keys) if (!KeyCapture::isModifierKey(k)) mains++;
		const std::wstring chord = KeyCapture::joinKeys(keys);
		if (mains == 0) return CommandKeys::allowModifierOnly(id) && CommandKeys::validChord(chord, true);
		if (mains != 1) return false;
		return CommandKeys::validChord(chord);
	}

	// 配色与「全局热键」页同款：
	//   常态 = 白底 + 1px 描边 + 深字（悬停变 accent）
	//   录制中 = 官方绿底 + 白字/白转圈，去掉描边，悬停也取同值
	// 只读 / 未实装行不走这里 —— 它们的键位框不是按钮（见 readOnlyKeyBox）
	constexpr uint32_t kCaptureBg{ SettingTheme::brandGreen };
	constexpr uint32_t kCaptureFg{ 0xFFFFFFFF };
	void styleKeyBtn(Ling::Button* btn, bool capturing)
	{
		if (capturing) {
			btn->setBg(kCaptureBg);
			btn->setHoverBg(kCaptureBg);
			btn->setBorder(0.f, 0);
			btn->setColor(kCaptureFg);
			btn->setHoverColor(kCaptureFg);
		} else {
			btn->setBg(SettingTheme::inputBg);
			btn->setHoverBg(SettingTheme::accent);
			btn->setBorder(1.f, SettingTheme::input);
			btn->setColor(SettingTheme::textPrimary);
			btn->setHoverColor(SettingTheme::textPrimary);
		}
	}

	// 键位框宽度：双栏下窄一点，不然"开启/关闭系统音量"这类长标签会被挤成两行。
	// 只读框与可编辑框必须等宽，否则同一栏里两行对不齐
	constexpr float kKeyBoxW{ 116.f };
}

WinSettingSystemKeys::WinSettingSystemKeys(Ling::WinBase* parent) : Ling::Node(parent)
{
	Ling::Node* titleRow = nullptr;
	SettingUi::sectionHeader(this, Lang::get(L"setting.systemKeys"),
		Lang::get(L"setting.systemKeysDesc"),
		Lang::get(L"setting.systemKeysTip"), &titleRow);
	// 标题行右端：恢复默认（重置图标按钮；删掉全部改绑 → 逐条回落命令表的默认键位）
	if (titleRow) {
		auto* spacer = titleRow->makeChild<Ling::Node>();
		spacer->setFlexGrow(1.f);
		spacer->setFlexShrink(1.f);
		restoreBtn = SettingUi::btnIconOutline(titleRow, Icon::Reset, [this]() {
			if (!CommandKeys::anyCustomBinding()) return;   // 本来就是默认键位
			this->capture_.end();          // 正在录制键位时先收尾（清掉转圈、恢复热键）
			CommandKeys::resetBindings();
			for (auto& row : this->rows) this->refreshRow(row.id);
			for (auto& row : this->staticRows) this->refreshRow(row.id);
			this->syncRestoreState();
		}, Lang::get(L"setting.restoreDefault"));
		restoreBtn->setMarginLeft(SettingTheme::sp3);
	}

	// 分组与组内顺序完全由命令表决定（不做第二份清单）
	for (const auto& gkey : CommandKeys::groupOrder()) {
		SettingUi::groupLabel(this, Lang::get(gkey));
		// 本页一律双栏：两两一行，每格 = 与「全局热键」页同款的行（标签 + 键位框）
		auto* grid = SettingUi::grid2(this);
		std::vector<Ling::Node*> keyRows;
		for (const auto& id : CommandKeys::idsInGroup(gkey)) {
			const std::wstring chord = CommandKeys::binding(id);
			const bool ro = CommandKeys::readOnly(id);
			const bool impl = CommandKeys::implemented(id);
			// 只读提示行 / 未实装行：键位按钮不可点、不可录
			const bool editable = impl && !ro;

			auto r = SettingUi::optionRow(grid, Lang::get(CommandKeys::labelKey(id)), L"", true);
			keyRows.push_back(r.row);
			r.row->setHeight(SettingTheme::hotkeyRowH);
			// 与热键页同一套行内边距：按右侧控件高度取上下留白
			r.row->setPadding(SettingTheme::sp4, 0,
				(SettingTheme::hotkeyRowH - SettingTheme::ctrlH) * 0.5f, 0);

			// 「切换色值」与「工具循环」默认同为 Tab（分属不同阶段）：标题旁给个「?」，
			// 免得两行都写着 Tab，被当成重复配置或以为工具循环坏了
			if (id == L"cmd_toggle_pix_color")
				SettingUi::helpTipButton(r.labRow, Lang::get(L"setting.toggleColorValueTip"));
			// 局部放大：说明连按两次修饰键 / 修饰键+滚轮调倍率
			if (id == L"cmd_toggle_magnifier")
				SettingUi::helpTipButton(r.labRow, Lang::get(L"cmdkey.localMagnifierKeyTip"));
			// 只读 / 未实装行：键位框换成只读展示框（不给手型、不可点），行名称保持正常色
			if (!editable) {
				const std::wstring shown = ro && chord.empty()
					? Lang::get(L"shortcut.overridden") : chordDisplay(chord);
				auto* box = SettingUi::staticBox(r.ctrlBox, shown, kKeyBoxW);
				Ling::Label* label = nullptr;
				if (box && !box->children.empty())
					label = static_cast<Ling::Label*>(box->children.front().get());   // staticBox 内固定只建一个 Label
				staticRows.push_back({ id, label });
				continue;
			}

			// 键位框：与「全局热键」页的快捷键按钮同款（白底 + 描边 + 圆角 + 定宽定高）
			auto* key = r.ctrlBox->makeChild<Ling::Button>();
			key->setId(id);
			key->setHeight(SettingTheme::ctrlH);
			key->setWidth(kKeyBoxW);
			key->setBorderRadius(SettingTheme::radiusCtl);
			styleKeyBtn(key, false);
			std::wstring shown = chordDisplay(chord);
			if (id == L"cmd_toggle_magnifier" && !chord.empty()) shown += L" ×2";
			key->setText(shown);
			// 未绑定的行：占位文案走 muted（与「点击设置」同色）
			if (chord.empty()) key->setColor(SettingTheme::textMuted);
			key->onClick.add([this](Ling::Button* b) { this->onBtnClick(b); });
			rows.push_back({ id, key });
		}
		// grid2Cells 会把落单的最后一格拉满整行；条目为奇数时先把它摘出来，
		// 用与「识别模型 → 自动复制结果」相同的 halfRow + halfCol 半栏写法单独放一行。
		std::unique_ptr<Ling::Node> loneRow;
		if (keyRows.size() % 2 != 0) loneRow = grid->detachChild(keyRows.back());
		SettingUi::grid2Cells(grid);
		if (loneRow) {
			auto* half = SettingUi::halfRow(this);
			// 半栏行接在网格后面；网格最后一行没有下边距，这里补上同样的行间距
			half->setMarginTop(SettingTheme::optionGap);
			auto* col = SettingUi::halfCol(half, false);
			SettingUi::adoptChild(col, loneRow.release());
		}
		// grid2Cells 会把每格高度统一成 gridItemH(44)：键位框 32 → 上下留白 6，
		// 右侧也取 6（不再沿用 50 行高的 9），三边一致；行高保持双栏原本的 44。
		const float rowPad = (SettingTheme::gridItemH - SettingTheme::ctrlH) * 0.5f;
		for (auto* row : keyRows) {
			row->setPadding(SettingTheme::sp4, 0, rowPad, 0);
		}
	}
	SettingUi::trimTrailingGap(this);

	// —— 录制交互：与「全局热键」页同款（点框录制 / 点别处或失焦取消）——
	// 录制过程统一交由 KeyCapture；本页只负责判定录制结果与写入配置。
	capture_.init(win, kSpinnerTimerId,
		[this](const std::wstring& id) { refreshRow(id); },       // 收尾后把框恢复成已落盘的值
		[this](const std::wstring& id, const std::vector<std::wstring>& keys) { applyChord(id, keys); },
		[this](const std::wstring& id) { CommandKeys::setBinding(id, L""); },
		[this](const std::vector<std::wstring>& keys) { return isValidKeys(keys, captureId_); });

	auto weakThis = getWeakThis();
	onKeyDownToken = win->onKeyDown.add([this, weakThis](UINT key) {
		if (!weakThis.lock()) return;
		capture_.handleKey(key);
		});
	// 松开修饰键：录制还没结束，把按钮里的预览退回（或退到剩余仍按住的修饰键）
	onKeyUpToken = win->onKeyUp.add([this, weakThis](UINT) {
		if (!weakThis.lock()) return;
		capture_.handleKeyUp();
		});
	onMouseDownToken = win->onMouseDown.add([this, weakThis](POINT pos, bool) {
		if (!weakThis.lock()) return;
		capture_.handleMouseDown(pos);
		});
	onTimerToken = win->onTimer.add([this, weakThis](UINT id) {
		if (!weakThis.lock()) return;
		capture_.handleTimer(id);
		});
	onBlurToken = win->onBlur.add([this, weakThis]() {
		if (!weakThis.lock()) return;
		capture_.handleBlur();
		});
	// 改绑发生在键位框自己的录制流程里，不在本函数建的那些行上触发重建：
	// 「恢复默认」的置灰借鼠标移动这个现成的高频回调同步（值没变时 setColor 不产生重绘）
	onMouseMoveToken = win->onMouseMove.add([this, weakThis](POINT) {
		if (!weakThis.lock()) return;
		this->syncRestoreState();
		});
	syncRestoreState();
}

void WinSettingSystemKeys::syncRestoreState()
{
	if (!restoreBtn) return;
	const bool grey = !CommandKeys::anyCustomBinding();
	restoreBtn->setColor(grey ? SettingTheme::textMuted : SettingTheme::textPrimary);
	restoreBtn->setHoverColor(grey ? SettingTheme::textMuted : SettingTheme::textPrimary);
}

WinSettingSystemKeys::~WinSettingSystemKeys()
{
	// 页面在录制中途被销毁（切走/关窗）时，热键仍是挂起状态，这里兜底恢复
	capture_.shutdown();
	win->onMouseMove.remove(onMouseMoveToken);
	win->onMouseDown.remove(onMouseDownToken);
	win->onKeyDown.remove(onKeyDownToken);
	win->onKeyUp.remove(onKeyUpToken);
	win->onTimer.remove(onTimerToken);
	win->onBlur.remove(onBlurToken);
}

void WinSettingSystemKeys::refreshRow(const std::wstring& id)
{
	const std::wstring chord = CommandKeys::binding(id);
	std::wstring text = chordDisplay(chord);
	if (id == L"cmd_toggle_magnifier" && !chord.empty()) text += L" ×2";
	for (auto& row : rows) {
		if (row.id != id) continue;
		row.btn->setText(text);
		const uint32_t color = chord.empty() ? SettingTheme::textMuted : SettingTheme::textPrimary;
		row.btn->setColor(color);
		row.btn->setHoverColor(color);
		return;
	}
	// 固定只读键被常用系统快捷键流程覆盖后，它的展示框也要更新；
	// 否则页面上还会显示 Ctrl+C，看起来像旧绑定仍然有效。
	for (auto& row : staticRows) {
		if (row.id != id || !row.label) continue;
		row.label->setText(chord.empty() ? Lang::get(L"shortcut.overridden") : text);
		return;
	}
}

void WinSettingSystemKeys::onBtnClick(Ling::Button* btn)
{
	captureId_ = btn->id;   // 校验要按这一行的规则来（是否允许纯修饰键）
	capture_.begin(btn, btn->id, styleKeyBtn);
}

// 录制提交：只读行占用的固定键直接拒绝；与同一界面其他命令撞键则先问是否覆盖。
// 调用前 KeyCapture 已完成收尾（输入框恢复原值）；取消时不做任何修改。
void WinSettingSystemKeys::applyChord(const std::wstring& id, const std::vector<std::wstring>& keys)
{
	const std::wstring chord = KeyCapture::joinKeys(keys);
	// 录到的还是原键位：没变化，不必走冲突判定
	//（否则「切换色值」重录一次默认的 Tab 会弹一句"已被 工具循环 占用"，莫名其妙）
	// 比较按规范化后的形态：旧配置里同样的键可能写成别的修饰键顺序，
	// 只是书写顺序不同时仍应视为"没变化"。
	if (_wcsicmp(CommandKeys::canonicalChord(chord).c_str(),
		CommandKeys::canonicalChord(CommandKeys::binding(id)).c_str()) == 0) return;
	const auto notice = CommandKeys::shortcutNotice(chord);
	// 只读行占用的固定键不让其他命令改绑（也即不提供"覆盖"），直接拒绝并说明被哪条占用
	// 但常用系统快捷键（Ctrl+C / Ctrl+X 等）按用户要求可以继续，
	// 由下面的通用提示 + 同页覆盖确认走完整流程，确认后解绑旧的只读项。
	std::wstring ownerLabel;
	if (notice.kind == CommandKeys::ShortcutNoticeKind::None
		&& CommandKeys::reservedChord(chord, &ownerLabel, id)) {
		SettingUi::ConfirmDialog::ask(win,
			KeyCapture::fillMessage(L"cmdkey.reserved", chord, Lang::get(ownerLabel)),
			[](bool) {});
		return;
	}
	if (notice.kind != CommandKeys::ShortcutNoticeKind::None) {
		// 系统按键虽然是窗口内的映射，但绑成 Ctrl+C / Alt+F4 这类常用键后，
		// 会先于本软件自身操作或窗口的默认行为被处理。允许用户设置，但需先明确提示。
		auto weakThis = getWeakThis();
		SettingUi::ConfirmDialog::ask(win,
			KeyCapture::fillMessage(L"shortcut.systemKeyCommon", chord,
				Lang::get(notice.descriptionKey)),
			[this, weakThis, id, keys](bool yes) {
				if (!weakThis.lock() || !yes) return;
				this->commitSystemChord(id, keys);
			},
			Lang::get(L"setting.confirm"), Lang::get(L"setting.cancel"));
		return;
	}
	commitSystemChord(id, keys);
}

void WinSettingSystemKeys::commitSystemChord(
	const std::wstring& id, const std::vector<std::wstring>& keys)
{
	const std::wstring chord = KeyCapture::joinKeys(keys);
	std::wstring otherLabel, otherId;
	if (CommandKeys::boundToOther(chord, id, &otherLabel, &otherId)) {
		// 与同一界面上其他命令撞键：先问「是否覆盖」，确认才解绑旧主再落值
		auto weakThis = getWeakThis();
		SettingUi::ConfirmDialog::ask(win,
			KeyCapture::fillMessage(L"cmdkey.conflict", chord, Lang::get(otherLabel)),
			[this, weakThis, id, chord, otherId](bool yes) {
				if (!weakThis.lock() || !yes) return;
				CommandKeys::setBinding(otherId, L"");   // 先解绑旧主
				CommandKeys::setBinding(id, chord);
				refreshRow(otherId);
				refreshRow(id);
			},
			Lang::get(L"setting.confirm"), Lang::get(L"setting.cancel"));
		return;
	}
	CommandKeys::setBinding(id, chord);
	refreshRow(id);
}
