#include "pch.h"
#include "WinSettingFeatures.h"
#include "SettingWidgets.h"
#include "SettingTheme.h"
#include "../Setting.h"
#include "../ClipboardPaging.h"
#include "../Lang.h"
#include "../Util.h"
#include "../App.h"
#include "../Tool/IconCodes.h"
#include "../Ocr/OcrModelManager.h"
#include "../Ocr/OcrRuntimeManager.h"
#include "../Ocr/OcrPackVariant.h"
#include "../Ocr/LwPpOcrEngine.h"
#include "../Translate/TranslateTypes.h"
#include "../Plugin/PluginHost.h"
#include "WinCap.h"
#include "WinSetting.h"
#include "CapVideo.h"
#include "CursorImage.h"
#include "MagLens.h"
#include "ClipboardPlacement.h"
#include "McpServer.h"
#include <shobjidl.h>
#include <commdlg.h>
#include <cmath>

using SettingUi::halfCol;
using SettingUi::halfRow;

namespace {

	// 数字输入弹窗（截图回溯 / 保留天数共用）：外观、确认/取消、Enter 行为完全一致。
	// 回调拿到的是去掉首尾空白后的原始文本；0 / 非法字符的语义由调用方解释。
	void showNumberInputDialog(Ling::WinBase* win, const std::wstring& title,
		const std::wstring& placeholder,
		std::function<void(const std::wstring&)> onConfirm,
		std::function<void()> onCancel)
	{
		auto boxPtr = std::make_shared<Ling::TextBox*>(nullptr);
		SettingUi::ModalOptions opt;
		opt.scope = SettingUi::ModalScope::Content;
		opt.title = title;
		opt.paddingX = 18.f;
		opt.paddingY = 16.f;
		opt.buttonWidth = 72.f;
		opt.buttonsTop = 10.f;
		opt.confirmText = Lang::get(L"setting.confirm");
		opt.cancelText = Lang::get(L"setting.cancel");
		opt.confirmOnEnter = true;
		opt.build = [boxPtr, placeholder](Ling::Node* card) {
			auto* box = card->makeChild<Ling::TextBox>();
			box->setWidthPercent(100.f);
			box->setHeight(34.f);
			box->setBorder(1.f, SettingTheme::input);
			box->setBorderRadius(SettingTheme::radiusSm);
			box->setBg(SettingTheme::inputBg);
			box->setColor(SettingTheme::textPrimary);
			box->setPadding(8.f, 0.f, 8.f, 0.f);
			box->setFontSize(SettingTheme::fontBase);
			box->setVerticalCenter(true);
			box->setSingleLine(true);
			box->setText(L"");
			box->setPlaceholder(placeholder);
			box->setPlaceholderColor(SettingTheme::placeholder);
			box->setMarginBottom(0.f);
			*boxPtr = box;
		};
		// 不自动聚焦：保持 placeholder 可见；TextBox 点击即聚焦。
		opt.onResult = [boxPtr, onConfirm, onCancel](bool ok) {
			if (!ok) { if (onCancel) onCancel(); return; }
			std::wstring text = (boxPtr && *boxPtr) ? (*boxPtr)->getText() : L"";
			while (!text.empty() && iswspace(text.front())) text.erase(text.begin());
			while (!text.empty() && iswspace(text.back())) text.pop_back();
			if (onConfirm) onConfirm(text);
		};
		SettingUi::Modal::open(win, std::move(opt));
	}

	// 解析「保留天数」输入：空 / 非数字 / 0 = 与点击「取消」相同（不改设置，只恢复显示）；
	// 1-3333 = 天数；超过最大值 = 永久保留（存 -1）。
	int parseRetentionDays(const std::wstring& text, bool* ok)
	{
		if (ok) *ok = false;
		if (text.empty()) return -1;
		for (wchar_t ch : text) {
			if (ch < L'0' || ch > L'9') return -1;
		}
		unsigned long long value = 0;
		for (wchar_t ch : text) {
			value = value * 10ull + static_cast<unsigned long long>(ch - L'0');
			if (value > 3333ull) break;
		}
		if (value == 0ull) return -1;   // 0 = 取消（ok 保持 false）
		if (ok) *ok = true;
		if (value > 3333ull) return -1; // 超过最大值 = 永久保留
		return static_cast<int>(value);
	}

	// 下拉里显示非预设天数（如 15 天 / 15 days）。
	std::wstring formatRetentionDays(int days)
	{
		std::wstring s = Lang::get(L"setting.retentionDaysFmt");
		const std::wstring token = L"%1";
		const size_t pos = s.find(token);
		if (pos != std::wstring::npos) s.replace(pos, token.size(), std::to_wstring(days));
		return s;
	}

	constexpr int kPageSizeCustom{ -2 };

	std::wstring formatClipboardPageCount(int count)
	{
		std::wstring s = Lang::get(L"setting.clipboardPageSizeCount");
		const std::wstring token = L"%1";
		const size_t pos = s.find(token);
		if (pos != std::wstring::npos) s.replace(pos, token.size(), std::to_wstring(count));
		return s;
	}

	// 当前每页条数 → 下拉显示状态：命中预设选中对应项；自定义值显示实际条数。
	std::pair<int, std::wstring> clipboardPageDdlState(int pageSize,
		const std::vector<int>& values, const std::vector<std::wstring>& labels)
	{
		for (size_t i = 0; i < values.size(); ++i) {
			if (values[i] == kPageSizeCustom) continue;
			if (values[i] == pageSize) return { static_cast<int>(i), labels[i] };
		}
		if (pageSize >= ClipboardPaging::kMinPageSize && pageSize <= ClipboardPaging::kMaxPageSize)
			return { -1, formatClipboardPageCount(pageSize) };
		return { 3, labels[3] };   // 不限制
	}

	constexpr int kEncoderThreadsCustom{ -2 };

	std::wstring formatEncoderThreadCount(int count)
	{
		std::wstring s = Lang::get(L"setting.fnRecEncoderThreadsCount");
		const std::wstring token = L"%1";
		const size_t pos = s.find(token);
		if (pos != std::wstring::npos) s.replace(pos, token.size(), std::to_wstring(count));
		return s;
	}

	std::pair<int, std::wstring> encoderThreadsDdlState(int threads,
		const std::vector<int>& values, const std::vector<std::wstring>& labels)
	{
		for (size_t i = 0; i < values.size(); ++i) {
			if (values[i] == kEncoderThreadsCustom) continue;
			if (values[i] == threads) return { static_cast<int>(i), labels[i] };
		}
		if (threads >= 1 && threads <= Setting::kMaxSoftwareEncoderThreads)
			return { -1, formatEncoderThreadCount(threads) };
		return { 0, labels[0] };
	}

	bool parseEncoderThreadCount(const std::wstring& text, int& out)
	{
		if (text.empty()) return false;
		int n = 0;
		for (wchar_t ch : text) {
			if (ch < L'0' || ch > L'9') return false;
			if (n <= Setting::kMaxSoftwareEncoderThreads)
				n = n * 10 + (ch - L'0');
		}
		if (n < 1) return false;   // 0 仍视为取消
		// 超过 64 视为不限制（与把超大值写进配置时的归一化结果一致）。
		out = n > Setting::kMaxSoftwareEncoderThreads ? 0 : n;
		return true;
	}

	// 当前保留天数 → 下拉应该显示的 (选中下标, 显示文字)。
	// 命中预设档位就选中该档；1-3333 的非预设值显示成「N 天」（下标 -1）；
	// 0 / 超过 3333 / 其它负数都按永久保留。
	std::pair<int, std::wstring> retentionDdlState(int days,
		const std::vector<int>& values,
		const std::vector<std::wstring>& labels,
		int permanentIndex)
	{
		for (size_t i = 0; i < values.size(); ++i) {
			if (values[i] == -2) continue;   // -2 是「自定义」哨兵，不是真实天数
			if (values[i] == days) return { static_cast<int>(i), labels[i] };
		}
		if (days > 0 && days <= 3333) return { -1, formatRetentionDays(days) };
		return { permanentIndex, labels[permanentIndex] };
	}

	// 截图回溯当前值 → 下拉 (选中下标, 显示文字)；与保留天数同一套「取消后恢复原显示」逻辑。
	std::pair<int, std::wstring> trailDdlState(int depth,
		const std::vector<int>& values,
		const std::vector<std::wstring>& labels)
	{
		if (depth > 3333) depth = -1;   // 超过最大值 = 不限制
		for (size_t i = 0; i < values.size(); ++i) {
			if (values[i] == -2) continue;   // -2 是「自定义」哨兵
			if (values[i] == depth) return { static_cast<int>(i), labels[i] };
		}
		if (depth > 0) return { -1, std::to_wstring(depth) + L" 张" };
		return { 0, labels[0] };
	}
	// 某个子 Tab 是否仍是出厂值：0 基本功能 / 1 视频录制 / 2 快捷浮窗 / 3 识别模型 / 4 文件输出 / 5 其他功能
	//（与 build() 里给 segmentedPills 的标签顺序一致，也与 restoreBtn 的动作分派一致）
	bool functionAtDefaults(int tab)
	{
		auto* s = Setting::get();
		switch (tab) {
		case 1:  return s->functionRecordAtDefaults();
		case 2:  return s->functionQuickFloatAtDefaults();
		case 3:  return s->functionOcrAtDefaults() && s->functionTranslateAtDefaults();
		case 4:  return s->functionOutputAtDefaults();
		case 5:  return s->functionOtherAtDefaults();
		default: return s->functionScreenshotAtDefaults();
		}
	}

	// 文件夹选择
	std::wstring pickFolder(HWND owner, const std::wstring& start)
	{
		std::wstring out;
		IFileOpenDialog* dlg = nullptr;
		if (FAILED(CoCreateInstance(__uuidof(FileOpenDialog), nullptr, CLSCTX_INPROC_SERVER,
			__uuidof(IFileOpenDialog), (void**)&dlg)) || !dlg)
			return out;
		DWORD opts = 0;
		if (SUCCEEDED(dlg->GetOptions(&opts)))
			dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
		if (!start.empty()) {
			IShellItem* dir = nullptr;
			if (SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(&dir)))) {
				dlg->SetFolder(dir);
				dir->Release();
			}
		}
		if (SUCCEEDED(dlg->Show(owner))) {
			IShellItem* item = nullptr;
			if (SUCCEEDED(dlg->GetResult(&item))) {
				PWSTR p = nullptr;
				if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
					out = p;
					CoTaskMemFree(p);
				}
				item->Release();
			}
		}
		dlg->Release();
		return out;
	}

	// 文件输出页标签列固定宽，使各输入框左缘整齐
	// 「文件输出」标题列宽：按当前语言实际文字宽度算（见 buildOutput），中文比英文短，
	// 输入框能多占一点；所有行仍按同一宽度左缘对齐。
	float gOutputLabelW{ 150.f };

	bool isTrashGlyph(const wchar_t* glyph) { return glyph && _wcsicmp(glyph, Icon::Remove) == 0; }

	// 「鼠标轨迹效果」下拉的显示顺序：高亮 / 线条 / 局部放大 / 无。
	int trailEffectFromIndex(int i)
	{
		static const int kOrder[]{ Setting::kMouseTrailHighlight, Setting::kMouseTrailLine,
			Setting::kMouseTrailMagnifier, Setting::kMouseTrailNone };
		return kOrder[std::clamp(i, 0, 3)];
	}
	int trailIndexFromEffect(int effect)
	{
		static const int kOrder[]{ Setting::kMouseTrailHighlight, Setting::kMouseTrailLine,
			Setting::kMouseTrailMagnifier, Setting::kMouseTrailNone };
		for (int i = 0; i < 4; ++i)
			if (kOrder[i] == effect) return i;
		return 3;
	}

	// 「鼠标单击效果」下拉的显示顺序：波纹 / 放大 / 组合 / 无。
	// 存储值保持 0/1/2（无）/3（组合），不能直接拿下标当配置值（旧配置 2 = 无）。
	int clickEffectFromIndex(int i)
	{
		static const int kOrder[]{ Setting::kMouseClickRipple, Setting::kMouseClickZoom,
			Setting::kMouseClickCombo, Setting::kMouseClickNone };
		return kOrder[std::clamp(i, 0, 3)];
	}
	int clickIndexFromEffect(int effect)
	{
		static const int kOrder[]{ Setting::kMouseClickRipple, Setting::kMouseClickZoom,
			Setting::kMouseClickCombo, Setting::kMouseClickNone };
		for (int i = 0; i < 4; ++i)
			if (kOrder[i] == effect) return i;
		return 3;
	}

	// 取色色块：浅色（含白色）在深色卡片上补一圈描边，其余颜色不描边（避免圆角灰锯齿）
	void styleColorSwatch(Ling::Button* b, UINT32 v)
	{
		if (!b) return;
		const float lum = (0.299f * ((v >> 24) & 0xFF) + 0.587f * ((v >> 16) & 0xFF)
			+ 0.114f * ((v >> 8) & 0xFF)) / 255.f;
		if (lum > 0.82f) b->setBorder(1.f, SettingTheme::input);
		else b->setBorder(0.f, 0);
		b->setBg(v);
		b->setHoverBg(v);   // 悬停不改底色（否则会盖掉颜色本身）
	}

	// 「文件输出」行右侧辅助按钮（方形图标按钮，与输入框同高）
	// 样式对齐「插件集成 → 下载按钮」：平铺 neutral secondary、无描边、无停悬变化；
	// 垃圾桶图标（重置）用 destructive 图标。
	Ling::Button* outIconBtn(Ling::Node* row, const wchar_t* glyph)
	{
		const bool danger = isTrashGlyph(glyph);
		const uint32_t dangerBg = (SettingTheme::destructive & 0xFFFFFF00u) | 0x33u;
		const uint32_t ink = danger ? SettingTheme::destructive : SettingTheme::foreground;
		auto* b = row->makeChild<Ling::Button>();
		b->setText(glyph);
		b->setFontFamily(Icon::Family);
		b->setFontSize(Icon::SizeSm);
		b->setColor(ink);
		b->setHoverColor(ink);
		b->setWidth(SettingTheme::ctrlH);
		b->setHeight(SettingTheme::ctrlH);
		b->setFlexShrink(0.f);
		b->setBorderRadius(SettingTheme::radiusCtl);
		b->setBorder(0.f, 0);
		b->setBg(danger ? dangerBg : SettingTheme::secondary);
		b->setHoverBg(danger ? dangerBg : SettingTheme::secondary);
		b->setMarginLeft(SettingTheme::sp2);
		b->hide();   // 默认不显示：点进输入框（或已有自定义值）才浮出
		return b;
	}

	enum class OutputRowKind { Format, Dir };

	// 「文件输出」行：软灰底 + 1px 描边 + 圆角 8；左标签定宽，右输入框吃满剩余宽度。
	// 交互：
	//   · 空 / 恰等于默认值 = 没改过 → 只显示**灰色占位符**（默认模板 / 默认目录）；
	//   · 点进输入框（此时自动填入默认值方便编辑，只显示不落盘）→ 右侧浮出辅助按钮：
	//       Format = 「重置」；Dir = 「选择文件夹」+「重置」；
	//   · 失焦：自动填入的默认值原样收回成灰占位符（不写设置），手打的值才提交。
	Ling::TextBox* outputRow(Ling::Node* p, const std::wstring& label,
		const std::wstring& storedValue, const std::wstring& defaultValue, OutputRowKind kind,
		std::function<void(const std::wstring&)> onCommit,
		const wchar_t* tipKey = L"setting.outputDirTip",
		const wchar_t* helpKey = nullptr)
	{
		auto* row = p->makeChild<Ling::Node>();
		row->setFlexDirection(Ling::FlexDirection::Row);
		row->setWidthPercent(100.f);
		row->setAlignItems(Ling::Align::Center);
		row->setBg(SettingTheme::card);   // 白底，与其它卡片保持一致（只靠 1px 描边分界）
		row->setBorder(1.f, SettingTheme::border);
		// 行外框 = 控件圆角(8) + 行内边距(sp2)，与输入框同心
		row->setBorderRadius(SettingTheme::radiusCtl + SettingTheme::sp2);
		// 右内边距取与控件上下留白相同的 sp2：输入框上/下/右三侧留白一致
		row->setPadding(SettingTheme::sp3, SettingTheme::sp2, SettingTheme::sp2, SettingTheme::sp2);
		row->setMarginBottom(SettingTheme::optionGap);
		YGNodeStyleSetMinWidth(row->node, 0.f);
		YGNodeStyleSetMinHeight(row->node, 0.f);

		// 标题 + 可选「?」：固定宽度保证各行输入框左缘对齐，问号紧跟标题文字
		auto* titleRow = row->makeChild<Ling::Node>();
		titleRow->setWidth(gOutputLabelW);
		titleRow->setFlexShrink(0.f);
		titleRow->setFlexDirection(Ling::FlexDirection::Row);
		titleRow->setAlignItems(Ling::Align::Center);

		auto* lab = titleRow->makeChild<Ling::Label>();
		lab->setText(label);
		lab->setFontSize(SettingTheme::fontBase);
		lab->setColor(SettingTheme::textPrimary);
		lab->setFlexShrink(0.f);
		if (helpKey) SettingUi::helpTipButton(titleRow, Lang::get(helpKey));

		// 空 / 恰等于默认值 = 没改过 → 显示成灰占位符
		const bool isDefault = storedValue.empty() ||
			_wcsicmp(storedValue.c_str(), defaultValue.c_str()) == 0;

		auto* box = row->makeChild<Ling::TextBox>();
		box->setHeight(SettingTheme::ctrlH);
		box->setWidthPercent(0.f);
		box->setFlexGrow(1.f);
		box->setFlexShrink(1.f);
		YGNodeStyleSetMinWidth(box->node, 0.f);
		box->setBorderRadius(SettingTheme::radiusCtl);   // 与外层容器同心（比外框小一档）
		box->setBorder(1.f, SettingTheme::input);
		box->setBg(SettingTheme::card);
		box->setColor(SettingTheme::textPrimary);
		box->setPadding(SettingTheme::sp2, 0, SettingTheme::sp2, 0);
		box->setFontSize(SettingTheme::fontBase);
		box->setVerticalCenter(true);
		box->setMarginLeft(SettingTheme::sp3);
		box->setPlaceholder(defaultValue);
		box->setPlaceholderColor(SettingTheme::placeholder);
		box->setText(isDefault ? L"" : storedValue);
		box->setScrollBarVisible(false);   // 高度不够时靠加高，不出现滚动条

		// 顺序：选择文件夹在前、重置在后（浏览 → 垃圾桶）
		auto* browseBtn = (kind == OutputRowKind::Dir)               // 选择文件夹
			? outIconBtn(row, Icon::Folder) : nullptr;
		auto* resetBtn = outIconBtn(row, Icon::Remove);              // 重置（恢复默认）

		auto autoFilled = std::make_shared<bool>(false);
		auto syncButtons = [box, resetBtn, browseBtn]() {
			const bool on = box->isFocused() || !box->getText().empty();
			if (on) {
				resetBtn->show();
				if (browseBtn) browseBtn->show();
			}
			else {
				resetBtn->hide();
				if (browseBtn) browseBtn->hide();
			}
		};

		box->onFocusChanged.add([box, defaultValue, autoFilled, syncButtons, onCommit](
			Ling::TextBox*, bool focused) {
			if (focused) {
				if (box->getText().empty()) {
					// 先 setText（会触发 onTextChanged 清掉标记），再把标记置真
					box->setText(defaultValue);
					*autoFilled = true;
				}
				else {
					*autoFilled = false;
				}
				syncButtons();
				box->fitHeightToText(SettingTheme::ctrlH * 3.5f, SettingTheme::ctrlH);   // 长路径折行显示，不加滚动条
				return;
			}
			// 失焦：自动填入的默认值原样收回（不落盘）→ 回到灰占位符。
			// 注意：点行尾「选择文件夹 / 重置」按钮时，mousedown 会先让输入框失焦，
			// 若同拍就隐藏按钮并把输入框收回单行高度，按钮会在随后的 onDown 判定前
			// 消失/移位，点击被吞掉（表现为点文件夹等同于取消）。把失焦处理延后一拍，
			// 让本次点击先落到按钮上，再由 TextBox 自身状态决定按钮显隐。
			auto weak = box->getWeakThis();
			auto applyBlur = [weak, box, defaultValue, autoFilled, syncButtons, onCommit]() {
				if (!weak.lock()) return;
				// 延后执行期间可能已经重新聚焦（例如选完文件夹回填后 focus()），
				// 这种就不该再按失焦收回高度。
				if (box->isFocused()) return;
				bool doCommit = true;
				if (*autoFilled) {
					*autoFilled = false;
					box->setText(L"");
					doCommit = false;
				}
				else if (_wcsicmp(box->getText().c_str(), defaultValue.c_str()) == 0) {
					// 手打了一遍默认值 = 没改过
					box->setText(L"");
					doCommit = false;
				}
				syncButtons();
				box->setHeightAndReflow(SettingTheme::ctrlH);   // 失焦收回单行高度
				if (doCommit && onCommit) onCommit(box->getText());
			};
			if (auto* app = Ling::App::get(); app && app->dq.TryEnqueue(applyBlur)) return;
			applyBlur();
		});
		box->onTextChanged.add([box, autoFilled, syncButtons](Ling::TextBox*, const std::wstring&) {
			*autoFilled = false;   // 内容被改过 → 不再是"自动填入的默认值"
			syncButtons();
			if (box->isFocused()) box->fitHeightToText(SettingTheme::ctrlH * 3.5f, SettingTheme::ctrlH);
		});

		resetBtn->onClick.add([box, autoFilled, syncButtons, onCommit](Ling::Button*) {
			*autoFilled = false;
			box->setText(L"");
			box->blur();                 // 清空后退出编辑态 → 回到灰占位符
			if (onCommit) onCommit(L"");
			syncButtons();
		});
		if (browseBtn) {
			browseBtn->onClick.add([box, defaultValue, autoFilled, syncButtons, onCommit](Ling::Button*) {
				std::wstring start = box->getText();
				if (start.empty()) start = defaultValue;
				const std::wstring picked = pickFolder(box->win ? box->win->hwnd : nullptr, start);
				if (picked.empty()) return;          // 取消选择 → 保持原样
				*autoFilled = false;
				box->setText(picked);
				box->focus();                        // 保持编辑态，两个按钮继续可见
				if (onCommit) onCommit(picked);
				syncButtons();
			});
		}

		// 悬停提示：
		//   · 格式行 → 把当前模板展开成示例文件名预览（编辑态不预览）；
		//   · 目录行 → 目录说明。
		// 离开即收（带 owner，避免误关别人的提示）。
		if (auto* tip = SettingUi::helpTip()) {
			if (kind == OutputRowKind::Format) {
				box->onEnter.add([box, tip, defaultValue](Ling::TextBox*) {
					if (box->isFocused()) return;
					const std::wstring fmt = box->getText().empty() ? defaultValue : box->getText();
					const std::wstring name = Util::previewFileName(fmt, defaultValue, L"");
					if (name.empty()) return;
					tip->showFor(box, Lang::get(L"setting.previewPrefix") + name, true);
				});
			}
			else if (tipKey && *tipKey) {
				box->onEnter.add([box, tip, tipKey](Ling::TextBox*) {
					tip->showFor(box, Lang::get(tipKey));
				});
			}
			box->onLeave.add([box, tip](Ling::TextBox*) { tip->hideFor(box); });
		}
		return box;
	}

}

WinSettingFeatures::WinSettingFeatures(Ling::WinBase* parent) : Ling::Node(parent)
{
	setFlexDirection(Ling::FlexDirection::Column);
	build();
	initPreviewOverlay();
	// 预览只在窗口级鼠标事件里更新（页面重建不影响订阅）
	mouseMoveTok = win->onMouseMove.add([this](POINT pos) {
		updatePreviewOnMouseMove(pos);
		// 各行的改动不触发本页重建，「恢复默认」的置灰借这个高频回调同步：
		// 值没变时 setColor 会被 Text 内部的相等判断吃掉，不产生多余重绘
		syncRestoreState();
	});
	mouseDownTok_ = win->onMouseDown.add([this](POINT pos, bool isRight) {
		if (!isRight) updatePreviewOnMouseDown(pos);
	});
	timerTok_ = win->onTimer.add([this](UINT id) {
		if (id == kPreviewTimerId) updatePreviewFrame();
		else if (id == kMcpCopyTimerId) {
			win->killTimer(kMcpCopyTimerId);
			if (mcpCopyBtn_) {
				mcpCopyBtn_->setText(Lang::get(L"setting.mcpCopyConfig"));
				mcpCopyBtn_->setColor(SettingTheme::mutedForeground);
				mcpCopyBtn_->setHoverColor(SettingTheme::foreground);
			}
		}
	});
}

WinSettingFeatures::~WinSettingFeatures()
{
	SettingUi::closePopup(win);
	SettingUi::closeColorPicker(win);
	if (!FeatureDemo::isShowing()) MagLens::get().hide();
	restorePreviewCursor();
	if (!win) return;
	win->onMouseMove.remove(mouseMoveTok);
	win->onMouseDown.remove(mouseDownTok_);
	win->onTimer.remove(timerTok_);
	win->killTimer(kPreviewTimerId);
	win->killTimer(kMcpCopyTimerId);
	if (previewCanvas_) {
		if (win->body) win->body->removeChild(previewCanvas_);
		previewCanvas_ = nullptr;
	}
	// 高亮圆挂在 previewCanvas_ 的视觉树上，随页面子树一起销毁，
	// 这里只需要松掉引用（跨树 Remove 在窗口正在销毁时可能抛异常，直接把进程带走）。
}

// 预览层：盖在设置页最上面的透明 Canvas。几何与 WinCap 里的录制绘制保持一致，
// 所以停悬/单击看到的就是录进视频里的样子。
void WinSettingFeatures::initPreviewOverlay()
{
	if (!win || !win->body || previewCanvas_) return;
	previewCanvas_ = win->body->makeChild<Ling::Canvas>();
	// 这块 canvas 每帧都在重画（线条跟随 / 波纹动画），必须双缓冲原子换出：
	// 单缓冲会被合成器采到「擦干净→重画」的中间态，整块预览区闪一下。
	previewCanvas_->enableSwapChain();
	previewCanvas_->setPositionType(Ling::Position::Absolute);
	previewCanvas_->setPosition(Ling::Edge::Left, 0.f);
	previewCanvas_->setPosition(Ling::Edge::Top, 0.f);
	previewCanvas_->setPosition(Ling::Edge::Right, 0.f);
	previewCanvas_->setPosition(Ling::Edge::Bottom, 0.f);

	// 高亮圆：直接用 Composition 的椭圆形状画。
	// 它不进 Yoga 树（不会因为重排被冲回原点）、没有绘制表面（不需要重绘、也不可能被采到中间态），
	// 跟着光标走的时候只改一个 Offset。
	previewDotVisual_ = win->compositor.CreateShapeVisual();
	previewDotGeo_ = win->compositor.CreateEllipseGeometry();
	previewDotShape_ = win->compositor.CreateSpriteShape(previewDotGeo_);
	previewDotBrush_ = win->compositor.CreateColorBrush(Ling::Color(0).getUIColor());
	previewDotShape_.FillBrush(previewDotBrush_);
	previewDotVisual_.Shapes().Append(previewDotShape_);
	previewDotVisual_.IsVisible(false);
	// 挂在本页**自己的** Canvas 视觉树上，而不是窗口 body：
	// 页面销毁时 Ling 会把整棵子树一起收掉，不需要在析构里跨树 Remove
	// （以前挂 body，析构时 Remove 有概率抛 hresult_error → 未捕获 → 进程退出）。
	if (previewCanvas_ && previewCanvas_->visual)
		previewCanvas_->visual.Children().InsertAtTop(previewDotVisual_);
	else
		win->body->visual.Children().InsertAtTop(previewDotVisual_);
}

// 高亮圆的位置/显隐：纯视觉属性，不触发排版、不重绘任何 surface
void WinSettingFeatures::updatePreviewDot(const POINT& pos, bool on)
{
	if (!previewDotVisual_) return;
	auto* s = Setting::get();
	if (!on || !s) { previewDotVisual_.IsVisible(false); return; }
	const UINT32 rgba = s->getMouseHighlightColor();
	const BYTE a = (BYTE)(MouseFx::highlightAlpha * 255.f + 0.5f);
	if (rgba != previewDotColor_) {
		previewDotBrush_.Color(Ling::Color((rgba & 0xFFFFFF00u) | a).getUIColor());
		previewDotColor_ = rgba;
	}
	const float d = (win && win->dpi > 0.f) ? win->dpi : 1.f;
	float ox = 0.f, oy = 0.f;
	Util::cursorBodyOffset(ox, oy);
	const float r = MouseFx::highlightRadius * d;
	previewDotVisual_.Size({ r * 2.f, r * 2.f });
	previewDotGeo_.Center({ r, r });
	previewDotGeo_.Radius({ r, r });
	previewDotVisual_.Offset({ (float)pos.x + ox - r, (float)pos.y + oy - r, 0.f });
	previewDotVisual_.IsVisible(true);
}

// 悬停轨迹行：
//   高亮提醒 → 圆跟着光标走（同色同径，与录制时一致）
//   线条跟随 → 记录最近一段光标位置，画一条会变短、渐隐的笔迹
void WinSettingFeatures::updatePreviewOnMouseMove(const POINT& pos)
{
	// 功能演示的鼠标效果宿主是唯一的全屏效果绘制者：设置页的悬停预览不能再
	// 抢占 MagLens / 系统光标的显示与置顶权，否则镜头会在「预览显示 → 演示宿主
	// 收回 → 预览再显示」之间来回闪，且鼠标一到卡片上就会被预览逻辑藏掉。
	if (FeatureDemo::isShowing()) {
		restorePreviewCursor();
		const bool wasActive = previewHoverOn_ || !previewTrail_.points.empty()
			|| !previewClicks_.empty();
		previewHoverOn_ = false;
		previewTrail_ = {};
		previewClicks_.clear();
		updatePreviewDot(pos, false);
		if (wasActive) paintPreview();
		stopPreviewTimerIfIdle();
		return;
	}
	// 鼠标离开窗口：如果正在「光标放大」预览，立刻把系统光标放回来，
	// 否则用户移出窗口后会有最多 320ms 看不到光标。
	if (pos.x == INT_MAX || pos.y == INT_MAX) {
		restorePreviewCursor();
		// 放大镜是置顶窗，鼠标进入它时卡片可能收到 WM_MOUSELEAVE；
		// 此时真实光标还在卡片上，不能 hide，否则会 hide→show→leave 疯狂闪烁。
		bool cursorInCard = false;
		POINT cur{};
		if (GetCursorPos(&cur)) {
			if (win && win->hwnd) ScreenToClient(win->hwnd, &cur);
			cursorInCard = trailPreviewArea_ && trailPreviewArea_->isPosIn(cur);
		}
		if (!cursorInCard) MagLens::get().hide();
		updatePreviewDot(pos, false);
		previewHoverOn_ = false;
		previewTrail_ = {};
		previewClicks_.clear();
		paintPreview();
		return;
	}

	auto* s = Setting::get();
	if (!s || tabIndex != 1) {
		const bool wasActive = previewHoverOn_ || !previewTrail_.points.empty()
			|| !previewClicks_.empty();
		updatePreviewDot(pos, false);
		previewHoverOn_ = false;
		previewTrail_ = {};
		MagLens::get().hide();
		if (wasActive) paintPreview();
		return;
	}

	const bool wasActive = previewHoverOn_ || !previewTrail_.points.empty()
		|| !previewClicks_.empty();
	const bool inArea = trailPreviewArea_ && trailPreviewArea_->isPosIn(pos);
	const int trailMode = s->getMouseTrailEffect();

	// 局部放大用独立的圆形放大镜窗口预览（实时放大卡片本身），不在 Canvas 上画
	if (inArea && trailMode == Setting::kMouseTrailMagnifier) {
		POINT p = pos;
		if (win && win->hwnd) ClientToScreen(win->hwnd, &p);
		// 与录制一致：镜头圆心取光标本体中心，不是热点尖角
		float ox = 0.f, oy = 0.f;
		Util::cursorBodyOffset(ox, oy);
		p.x += (LONG)ox;
		p.y += (LONG)oy;
		// 设置页预览：镜头盖在下拉菜单/悬停气泡上面
		MagLens::get().raiseTop();
		MagLens::get().showAt(p, win ? win->dpi : 1.f);
		updatePreviewDot(pos, false);
		previewHoverOn_ = false;
		previewTrail_ = {};
		paintPreview();
		return;
	}
	MagLens::get().hide();

	// 高亮提醒：只挪那个圆角色块（纯视觉属性，不重排、不重绘）
	updatePreviewDot(pos, inArea && trailMode == Setting::kMouseTrailHighlight);

	if (inArea && trailMode == Setting::kMouseTrailLine) {
		previewHoverOn_ = true;
		previewHoverPt_ = pos;
		{
			// 与录制时同一套渐隐画笔：点带时间戳，笔宽随点龄收细；
			// 寿命取一半，预览里看到的长度也和录制一致。
			previewTrail_.width = 5.f * (win && win->dpi > 0.f ? win->dpi : 1.f);
			previewTrail_.lifeMs = 240;   // 与录制一致
			LaserStroke::addPoint(previewTrail_, (float)pos.x, (float)pos.y,
				(int64_t)GetTickCount64());
			startPreviewTimer();
		}
	}
	else {
		previewHoverOn_ = false;
	}
	// 切回高亮/无时把上一次的线条清掉
	if (trailMode != Setting::kMouseTrailLine) previewTrail_ = {};

	const bool isActive = previewHoverOn_ || !previewTrail_.points.empty()
		|| !previewClicks_.empty();
	if (isActive || wasActive) paintPreview();
}

// 单击「鼠标单击效果」行左侧（标题/空白处）直接预览该效果；点右侧下拉只是选值。
void WinSettingFeatures::updatePreviewOnMouseDown(const POINT& pos)
{
	// 功能演示期间单击效果由演示宿主统一处理，设置页不重复绘制/重复隐藏光标。
	if (FeatureDemo::isShowing()) return;
	auto* s = Setting::get();
	if (!s || tabIndex != 1) return;
	if (!clickPreviewArea_ || !clickPreviewArea_->isPosIn(pos)) return;
	const int mode = s->getMouseClickEffect();
	if (mode == Setting::kMouseClickNone) return;
	if (mode == Setting::kMouseClickZoom || mode == Setting::kMouseClickCombo) {
		// 每次单击都重新抓一次"当前"系统光标，不能一直用第一次缓存下来的样子：
		// 箭头 / 手型 / 工字 / 自定义光标会随控件变化，预览必须跟当前样式一致。
		if (previewCursorHidden_) restorePreviewCursor();   // 隐藏状态下 GetCursorInfo 抓不到光标
		previewCursorBmp_.Reset();
		previewCursorTried_ = false;
		// 先抓光标再藏，否则抓到的是"正在被我们藏掉"的空光标；
		// 抓不到就干脆不藏，免得光标消失却没有放大的光标顶上。
		if (!ensurePreviewCursorBitmap()) return;
		if (!previewCursorHidden_) {
			ShowCursor(FALSE);
			previewCursorHidden_ = true;
		}
	}
	previewClicks_.push_back({ pos, GetTickCount64() });
	if (previewClicks_.size() > 6) previewClicks_.erase(previewClicks_.begin());
	startPreviewTimer();
	paintPreview();
}

void WinSettingFeatures::pickMouseFxColor(Ling::Button* anchor)
{
	auto* s = Setting::get();
	if (!s || !anchor) return;
	const UINT32 cur = s->getMouseHighlightColor();
	const int pct = std::clamp((int)std::lround(((cur & 0xFFu) * 100.0) / 255.0), 10, 100);
	// 自绘取色板：轨迹高亮 / 线条跟随 / 单击波纹共用同一个色号，改一处两处色块同步
	SettingUi::openColorPicker(win, anchor, cur, pct, 10, 100,
		[this](uint32_t rgba, int) {
			auto* st = Setting::get();
			if (!st) return;
			// 录制端按固定透明度绘制（色号只存 RGB）；这里统一存不透明值，避免无效的 alpha 残留
			const uint32_t v = (rgba & 0xFFFFFF00u) | 0xFFu;
			if (v == st->getMouseHighlightColor()) return;
			st->setMouseHighlightColor(v);
			syncColorSwatches();
			paintPreview();   // 颜色变了立刻重画预览（笔刷按新色号重建）
		});
}

void WinSettingFeatures::syncColorSwatches()
{
	auto* s = Setting::get();
	if (!s) return;
	const UINT32 v = s->getMouseHighlightColor();
	styleColorSwatch(trailSwatch_, v);
	styleColorSwatch(clickSwatch_, v);
}

// 色块只在对应效果真的用色时出现：
//   轨迹：高亮提醒 / 线条跟随；单击：仅单色波纹（光标放大没有颜色可调）
void WinSettingFeatures::updateSwatchVisibility()
{
	auto* s = Setting::get();
	if (!s) return;
	const int trail = s->getMouseTrailEffect();
	const bool useTrailColor = trail == Setting::kMouseTrailHighlight
		|| trail == Setting::kMouseTrailLine;
	if (trailSwatch_) {
		if (useTrailColor) trailSwatch_->show();
		else trailSwatch_->hide();
	}
	const int clickMode = s->getMouseClickEffect();
	const bool useClickColor = clickMode == Setting::kMouseClickRipple
		|| clickMode == Setting::kMouseClickCombo;
	if (clickSwatch_) {
		if (useClickColor) clickSwatch_->show();
		else clickSwatch_->hide();
	}
}

void WinSettingFeatures::restorePreviewCursor()
{
	if (!previewCursorHidden_) return;
	// ShowCursor 是计数式的：隐藏一次就恢复一次
	ShowCursor(TRUE);
	previewCursorHidden_ = false;
}

void WinSettingFeatures::startPreviewTimer()
{
	if (!win || previewTimerOn_) return;
	win->setTimer(kPreviewTickMs, kPreviewTimerId);
	previewTimerOn_ = true;
}

void WinSettingFeatures::stopPreviewTimerIfIdle()
{
	if (!win || !previewTimerOn_ || !previewTrail_.points.empty()
		|| !previewClicks_.empty()) return;
	win->killTimer(kPreviewTimerId);
	previewTimerOn_ = false;
}

void WinSettingFeatures::updatePreviewFrame()
{
	if (FeatureDemo::isShowing()) {
		restorePreviewCursor();
		if (previewDotVisual_) previewDotVisual_.IsVisible(false);
		previewHoverOn_ = false;
		previewTrail_ = {};
		previewClicks_.clear();
		paintPreview();
		stopPreviewTimerIfIdle();
		return;
	}
	const ULONGLONG now = GetTickCount64();
	const int64_t nowMs = (int64_t)now;
	// 只在整条轨迹过期时清空：刚采到 1 个点时 visible 仍是 false，
	// 若按 visible 清掉就永远攒不到第 2 个点。
	const int64_t life = std::max<int64_t>(1, previewTrail_.lifeMs);
	if (!previewTrail_.points.empty() && nowMs - previewTrail_.points.back().t >= life)
		previewTrail_ = {};
	while (!previewClicks_.empty() && now - previewClicks_.front().t > 520)
		previewClicks_.erase(previewClicks_.begin());
	// 放大动画（320ms）结束就恢复系统光标；不能等 click 记录 520ms 清掉
	bool zoomActive = false;
	const int clickMode = Setting::get() ? Setting::get()->getMouseClickEffect()
		: Setting::kMouseClickNone;
	if (clickMode == Setting::kMouseClickZoom || clickMode == Setting::kMouseClickCombo) {
		for (const auto& fx : previewClicks_)
			if (now - fx.t < 320) { zoomActive = true; break; }
	}
	if (!zoomActive) restorePreviewCursor();
	paintPreview();
	stopPreviewTimerIfIdle();
}

ID2D1SolidColorBrush* WinSettingFeatures::ensurePreviewBrush()
{
	auto* s = Setting::get();
	if (!s) return nullptr;
	const UINT32 rgba = s->getMouseHighlightColor();
	if (!previewBrush_ || previewBrushColor_ != rgba) {
		previewBrush_.Reset();
		auto* d2d = Ling::D2D::get();
		if (!d2d || !d2d->deviceContext) return nullptr;
		d2d->deviceContext->CreateSolidColorBrush(
			D2D1::ColorF(((rgba >> 24) & 0xFFu) / 255.f, ((rgba >> 16) & 0xFFu) / 255.f,
				((rgba >> 8) & 0xFFu) / 255.f, 1.f),
			previewBrush_.GetAddressOf());
		previewBrushColor_ = rgba;
	}
	return previewBrush_.Get();
}

// 抓一次当前系统光标，供「光标放大」预览使用。抓不到（远程桌面/隐藏光标）就只显示波纹兜底。
bool WinSettingFeatures::ensurePreviewCursorBitmap()
{
	if (previewCursorBmp_) return true;
	if (previewCursorTried_) return false;
	previewCursorTried_ = true;
	// 失败时允许下一次单击再试（远程桌面/光标暂时隐藏都可能第一次抓不到）
	auto fail = [this]() { previewCursorTried_ = false; return false; };

	CURSORINFO ci{ sizeof(CURSORINFO) };
	if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return fail();
	ICONINFO ii{};
	if (!GetIconInfo(ci.hCursor, &ii)) return fail();
	int width = 0, height = 0;
	auto cleanup = [&] {
		if (ii.hbmColor) DeleteObject(ii.hbmColor);
		if (ii.hbmMask) DeleteObject(ii.hbmMask);
		ii.hbmColor = ii.hbmMask = nullptr;
	};
	if (!CursorImage::ChooseSize(ii, &width, &height)) {
		cleanup();
		previewCursorTried_ = false;
		return false;
	}
	previewCursorHotspot_ = POINT{ (LONG)ii.xHotspot, (LONG)ii.yHotspot };

	HDC screenDc = GetDC(nullptr);
	HDC memDc = screenDc ? CreateCompatibleDC(screenDc) : nullptr;
	std::vector<BYTE> px, xorMask;
	const bool got = memDc && CursorImage::Extract(memDc, ii, width, height, px, &xorMask)
		&& px.size() == (size_t)width * height * 4;
	if (memDc) DeleteDC(memDc);
	if (screenDc) ReleaseDC(nullptr, screenDc);
	cleanup();
	if (!got) {
		previewCursorTried_ = false;
		return false;
	}
	// 单色光标的"反色"像素按白色给出，预览卡片是浅色底也能看见
	std::vector<BYTE> pm(px.size());
	for (size_t i = 0; i + 3 < pm.size(); i += 4) {
		const BYTE a = px[i + 3];
		pm[i] = (BYTE)(px[i] * a / 255);
		pm[i + 1] = (BYTE)(px[i + 1] * a / 255);
		pm[i + 2] = (BYTE)(px[i + 2] * a / 255);
		pm[i + 3] = a;
	}
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->deviceContext) return false;
	D2D1_BITMAP_PROPERTIES1 prop{
		.pixelFormat{ DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED },
		.dpiX{ 96.0f }, .dpiY{ 96.0f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_NONE }
	};
	if (FAILED(d2d->deviceContext->CreateBitmap(
		D2D1::SizeU((UINT32)width, (UINT32)height), pm.data(),
		(UINT32)width * 4, &prop, previewCursorBmp_.GetAddressOf()))) {
		previewCursorTried_ = false;
		return false;
	}
	previewCursorW_ = width;
	previewCursorH_ = height;
	return true;
}

void WinSettingFeatures::paintPreview()
{
	if (!previewCanvas_ || !win) return;
	if (previewCanvas_->w <= 0.f || previewCanvas_->h <= 0.f) return;
	auto* s = Setting::get();
	if (!s) return;
	ID2D1DeviceContext* ctx = previewCanvas_->startPaint();
	if (!ctx) return;
	ctx->Clear(0);

	const float d = win->dpi > 0.f ? win->dpi : 1.f;
	auto* brush = ensurePreviewBrush();
	if (!brush) {
		previewCanvas_->finishPaint();
		return;
	}

	// 悬停预览：高亮圆 / 跟随线条
	// 高亮圆由 previewDot_ 这个视觉节点画（移动不重绘），这里只处理需要逐帧重画的轨迹/波纹
	const int trailMode = s->getMouseTrailEffect();
	if (trailMode == Setting::kMouseTrailLine) {
		const int64_t nowMs = (int64_t)GetTickCount64();
		if (LaserStroke::visible(previewTrail_, nowMs)) {
			brush->SetOpacity(0.5f);   // 与录制时一致：半透明
			LaserStroke::paint(ctx, brush, previewTrail_, nowMs);
		}
	}

	// 单击预览：单色波纹 / 光标放大
	const int clickMode = s->getMouseClickEffect();
	if (clickMode == Setting::kMouseClickRipple || clickMode == Setting::kMouseClickCombo) {
		const ULONGLONG now = GetTickCount64();
		for (const auto& fx : previewClicks_) {
			const ULONGLONG age = now - fx.t;
			if (age >= MouseFx::rippleLifeMs) continue;
			const float k = (float)age / (float)MouseFx::rippleLifeMs;
			const float r = MouseFx::rippleRadius(k) * d;
			brush->SetOpacity(MouseFx::rippleAlpha(k));
			ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F((float)fx.pt.x, (float)fx.pt.y), r, r),
				brush, MouseFx::rippleWidth(k) * d);
		}
	}
	if ((clickMode == Setting::kMouseClickZoom || clickMode == Setting::kMouseClickCombo)
		&& previewCursorBmp_ && win && win->hwnd) {
		const ULONGLONG now = GetTickCount64();
		const PreviewClickFx* latest = nullptr;
		for (const auto& fx : previewClicks_)
			if (now - fx.t < 320) latest = &fx;
		if (latest) {
			// 跟着鼠标实时位置画，不把光标钉在点击点：动效期间鼠标仍可自由移动。
			POINT p{};
			if (GetCursorPos(&p)) {
				ScreenToClient(win->hwnd, &p);
				RECT rc{};
				GetClientRect(win->hwnd, &rc);
				if (p.x >= 0 && p.y >= 0 && p.x < rc.right && p.y < rc.bottom) {
					const float k = (float)(now - latest->t) / 320.f;
					const float grow = std::sin(k * 3.14159265f);
					const float scale = 1.f + 0.8f * grow;   // 与 WinCap::clickZoomScale 一致
					// 系统光标在这段时间被藏起来了，所以这里画实心光标，不能再用半透明叠层
					const float l = (float)p.x - previewCursorHotspot_.x * scale;
					const float t = (float)p.y - previewCursorHotspot_.y * scale;
					ctx->DrawBitmap(previewCursorBmp_.Get(),
						D2D1::RectF(l, t, l + previewCursorW_ * scale, t + previewCursorH_ * scale),
						1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
				}
			}
		}
	}

	brush->SetOpacity(1.f);
	previewCanvas_->finishPaint();
}

void WinSettingFeatures::showTab(int index)
{
	if (index < 0 || index >= (int)tabs.size()) return;
	// 切页时收起上一个 Tab 的预览（尤其线条/波纹还没走完的动画）
	if (!FeatureDemo::isShowing()) MagLens::get().hide();
	restorePreviewCursor();
	if (previewDotVisual_) previewDotVisual_.IsVisible(false);
	previewHoverOn_ = false;
	previewHoverPt_ = POINT{ -1, -1 };
	previewTrail_ = {};
	previewClicks_.clear();
	stopPreviewTimerIfIdle();
	paintPreview();
	tabIndex = index;
	// 同步胶囊选中态（不触发 onChange，避免点击后递归）
	segPills.select(index);
	for (int i = 0; i < (int)tabs.size(); i++) {
		if (tabs[i]) {
			if (i == index) tabs[i]->show();
			else tabs[i]->hide();
		}
	}
	syncRestoreState();
}

// 「恢复默认」的置灰：当前子页各项都还是出厂值 → 灰色图标（点击也不做事，见按钮回调）。
// 与「外观设置 > 工具栏外观」的 tbRefreshRestore 同款口径。
void WinSettingFeatures::syncRestoreState()
{
	if (!restoreBtn) return;
	const bool grey = functionAtDefaults(tabIndex);
	restoreBtn->setColor(grey ? SettingTheme::textMuted : SettingTheme::textPrimary);
	restoreBtn->setHoverColor(grey ? SettingTheme::textMuted : SettingTheme::textPrimary);
}

void WinSettingFeatures::rebuildTab(int index)
{
	if (index < 0 || index >= (int)tabs.size() || !tabs[index]) return;
	// 重建会销毁行节点：预览触发区/动画先全部收掉，避免旧指针和新状态残留
	if (!FeatureDemo::isShowing()) MagLens::get().hide();
	restorePreviewCursor();
	previewHoverOn_ = false;
	previewHoverPt_ = POINT{ -1, -1 };
	previewTrail_ = {};
	previewClicks_.clear();
	trailPreviewArea_ = nullptr;
	clickPreviewArea_ = nullptr;
	trailSwatch_ = clickSwatch_ = nullptr;
	stopPreviewTimerIfIdle();
	paintPreview();
	tabs[index]->removeAllChildren();
	if (index == 0) buildBasic(tabs[index]);
	else if (index == 1) buildRecord(tabs[index]);
	else if (index == 2) buildQuickFloat(tabs[index]);
	else if (index == 3) buildRecognize(tabs[index]);
	else if (index == 4) buildOutput(tabs[index]);
	else buildOther(tabs[index]);
	// 内容区只有外层 content 提供底部留白：清掉该 tab 末尾元素的 marginBottom。
	SettingUi::trimTrailingGap(tabs[index]);
}

void WinSettingFeatures::deferRebuildTab(int index)
{
	auto weak = getWeakThis();
	auto task = [this, weak, index]() { if (weak.lock()) rebuildTab(index); };
	if (auto* app = Ling::App::get()) app->dq.TryEnqueue(task);
	else task();
}

void WinSettingFeatures::build()
{
	const std::vector<std::wstring> labels = {
		Lang::get(L"setting.fnTabBasic"), Lang::get(L"setting.fnTabVideo"),
		Lang::get(L"setting.fnTabQuickFloat"), Lang::get(L"setting.fnTabRecognize"),
		Lang::get(L"setting.fnTabOutput"),
		Lang::get(L"setting.fnTabOther")
	};
	// 分段胶囊 Tab（点击滑块滑动）＋ 右侧「恢复默认」
	auto tabRow = makeChild<Ling::Node>();
	tabRow->setFlexDirection(Ling::FlexDirection::Row);
	tabRow->setWidthPercent(100.f);
	tabRow->setAlignItems(Ling::Align::Center);
	tabRow->setMarginBottom(SettingTheme::sp3);
	segPills = SettingUi::segmentedPills(tabRow, labels, 0,
		[this](int i) { showTab(i); });
	// 胶囊自适应宽度 + 中间弹性空白，把右侧「恢复默认」推到最右
	auto* spacer = tabRow->makeChild<Ling::Node>();
	spacer->setFlexGrow(1.f);
	spacer->setFlexShrink(1.f);
	// 「恢复默认」与外观页保持一致：方形图标按钮（Outline 变体：白底 + 边框 + 重置图标），非 Ghost。
	// 作用域 = **当前子 Tab**：把该子页的每一项写回出厂值，再整页重建以刷新控件；
	// 该子页没改过时按钮置灰、点击不做事（见 syncRestoreState）。
	restoreBtn = SettingUi::btnIconOutline(tabRow, Icon::Reset, [this]() {
		if (functionAtDefaults(tabIndex)) return;
		auto* s = Setting::get();
		switch (tabIndex) {
		case 0:  s->restoreFunctionScreenshotDefaults(); break;
		case 1:  s->restoreFunctionRecordDefaults();     break;
		case 2:
			s->restoreFunctionQuickFloatDefaults();
			break;
		case 3:
			s->restoreFunctionOcrDefaults();
			s->restoreFunctionTranslateDefaults();
			break;
		case 4:
			s->restoreFunctionOutputDefaults();
			WinSetting::applyHistoryMenuVisibility();
			break;
		default:
			s->restoreFunctionOtherDefaults();
			SettingUi::applyFeatureTipsVisibility();
			break;
		}
		rebuildTab(tabIndex);
		syncRestoreState();
	}, Lang::get(L"setting.restoreDefault"));
	restoreBtn->setMarginLeft(SettingTheme::sp2);

	// 注：滚动已由外层 WinSetting 的内容 ScrollerBox 统一管理，本页不再自建滚动容器。
	for (int i = 0; i < (int)tabs.size(); i++) {
		tabs[i] = makeChild<Ling::Node>();
		tabs[i]->setFlexDirection(Ling::FlexDirection::Column);
		tabs[i]->setWidthPercent(100.f);
	}
	buildBasic(tabs[0]);    SettingUi::trimTrailingGap(tabs[0]);
	buildRecord(tabs[1]);   SettingUi::trimTrailingGap(tabs[1]);
	buildQuickFloat(tabs[2]); SettingUi::trimTrailingGap(tabs[2]);
	buildRecognize(tabs[3]); SettingUi::trimTrailingGap(tabs[3]);
	buildOutput(tabs[4]);   SettingUi::trimTrailingGap(tabs[4]);
	buildOther(tabs[5]);    SettingUi::trimTrailingGap(tabs[5]);
	showTab(0);
}

void WinSettingFeatures::buildBasic(Ling::Node* p)
{
	auto* s = Setting::get();
	// 开机自启 + 以管理员身份运行：双栏（由外观设置 > 软件外观 迁移而来，样式与其他开关一致）。
	{
		auto* g = SettingUi::grid2(p);
		SettingUi::toggleRow(g, Lang::get(L"setting.autoStart"), s->getAutoStart(),
			[](bool on) { Setting::get()->setAutoStart(on); }, true);

		// 「以管理员身份运行」不用 toggleRow：它的开关状态由组件内部自己翻转，一旦遇到
		// "锁定为开" 或 "取消后回滚"，内部状态就和视觉对不上，表现为要点两下才轮到"关"。
		// 这里开关恒由 getRunAsAdmin() 决定，点击后按真实值重画，不依赖组件内部状态。
		{
			auto r = SettingUi::optionRow(g, Lang::get(L"setting.runAsAdmin"), L"", true, SettingUi::kToggleH);
			auto* btn = r.ctrlBox->makeChild<Ling::Button>();
			SettingUi::styleToggle(btn, s->getRunAsAdmin());
			const bool locked = Util::isBuiltinAdminAccount();
			btn->onClick.add([this, btn, locked](Ling::Button*) {
				if (locked) {
					// 内置 Administrator 账户天然就是管理员：开关锁定为开，点它只弹通知、不翻转
					SettingUi::ConfirmDialog::ask(this->win, Lang::get(L"setting.runAsAdminLockedTip"),
						[](bool) {});
					return;
				}
				auto* set = Setting::get();
				if (set->getRunAsAdmin()) {                        // 开 → 关：只落配置
					set->setRunAsAdmin(false);
					SettingUi::styleToggle(btn, set->getRunAsAdmin());
					return;
				}
				if (Util::isElevated()) {                          // 开且已是管理员：只落配置
					set->setRunAsAdmin(true);
					SettingUi::styleToggle(btn, set->getRunAsAdmin());
					return;
				}
				// 开且当前是普通权限：确认后立即以管理员身份重启
				SettingUi::ConfirmDialog::ask(this->win, Lang::get(L"setting.runAsAdminConfirm"),
					[btn](bool ok) {
						if (!ok) return;                           // 取消：状态没变，视觉本就不用动
						Setting::get()->setRunAsAdmin(true);
						SettingUi::styleToggle(btn, Setting::get()->getRunAsAdmin());
						// 先投递到调度队列再重启：不要在弹窗自身的点击回调中同步退出进程
						if (auto* a = Ling::App::get()) a->dq.TryEnqueue([] { ::App::restartAsAdmin(); });
						else ::App::restartAsAdmin();
					});
			});
		}
		SettingUi::grid2Cells(g);
	}
	SettingUi::groupLabel(p, Lang::get(L"setting.fnGrpCapture"));
	{
		auto* g = SettingUi::grid2(p);
		SettingUi::toggleRow(g, Lang::get(L"setting.findWindowElements"), s->getFindWindowElements(),
			[](bool on) { Setting::get()->setFindWindowElements(on); }, true);
		SettingUi::selectRow(g, Lang::get(L"setting.trayClickAction"),
			{ Lang::get(L"setting.trayClickCapture"), Lang::get(L"setting.trayClickSetting"), Lang::get(L"setting.trayClickNone") }, s->getTrayClickAction(),
			[](int i, const std::wstring&) { Setting::get()->setTrayClickAction(i); }, true);
		// 保存组已取消，其内容并入截图组
		SettingUi::toggleRow(g, Lang::get(L"setting.autoSaveAfterCapture"), s->getAutoSaveAfterCapture(),
			[](bool on) { Setting::get()->setAutoSaveAfterCapture(on); }, true);
		// 名称 + 落地扩展名
		const std::vector<std::wstring> fmts = {
			L"PNG (*.png)", L"JPEG (*.jpg)", L"WebP (*.webp)", L"BMP (*.bmp)"
		};
		int fi = 0;
		for (int i = 0; i < (int)fmts.size(); i++)
			if (fmts[i] == s->getSaveFormat()) fi = i;
		SettingUi::selectRow(g, Lang::get(L"setting.saveFormat"), fmts, fi,
			[fmts](int i, const std::wstring&) {
				if (i >= 0 && i < (int)fmts.size()) Setting::get()->setSaveFormat(fmts[i]);
			}, true);
		// 右列三行都是下拉：托盘单击行为 / 保存格式 / 截图完成执行，视觉上对齐
		SettingUi::toggleRow(g, Lang::get(L"setting.cancelConfirmDialog"), s->getCancelConfirmDialog(),
			[](bool on) { Setting::get()->setCancelConfirmDialog(on); }, true);
		const std::vector<std::wstring> finishOpts{
			Lang::get(L"setting.finishSaveCopyImage"),
			Lang::get(L"setting.finishSaveCopyFile"),
			Lang::get(L"setting.finishSaveCutFile"),
			Lang::get(L"setting.finishCopyOnly") };
		SettingUi::selectRow(g, Lang::get(L"setting.captureFinishAction"), L"", finishOpts,
			std::clamp(s->getCaptureFinishAction(), 0, 3),
			[](int i, const std::wstring&) { Setting::get()->setCaptureFinishAction(i); }, true,
			Lang::get(L"setting.captureFinishActionTip"));
		SettingUi::grid2Cells(g);
	}

	SettingUi::groupLabel(p, Lang::get(L"setting.fnGrpPin"));
	{
		auto* g = SettingUi::grid2(p);
		// 顺序：自动文本识别在前，「滚动后执行」紧随其后（用户要求）。
		SettingUi::toggleRow(g, Lang::get(L"setting.pinAutoOcr"), s->getPinAutoOcr(),
			[](bool on) { Setting::get()->setPinAutoOcr(on); }, true);
		SettingUi::selectRow(g, Lang::get(L"setting.pinWheelAction"), L"",
			{ Lang::get(L"setting.pinWheelZoomAtCursor"),
			  Lang::get(L"setting.pinWheelZoomEdge"),
			  Lang::get(L"setting.pinWheelOpacity") },
			std::clamp(s->getPinWheelAction(), 0, 2),
			[](int i, const std::wstring&) { Setting::get()->setPinWheelAction(i); }, true,
			Lang::get(L"setting.pinWheelActionTip"));
		SettingUi::toggleRow(g, Lang::get(L"setting.pinAutoFit"), s->getPinAutoFit(),
			[](bool on) { Setting::get()->setPinAutoFit(on); }, true);
		// 展示顺序：切换缩略图 / 关闭并复制贴图 / 关闭贴图 / 销毁贴图。
		// 向下拉传入的是展示下标，写回配置时换成稳定的动作值（老配置 1=关闭、2=销毁 不受影响）。
		static constexpr Setting::PinDoubleClickAction kPinDoubleActions[] = {
			Setting::PinDoubleClickAction::ToggleThumbnail,
			Setting::PinDoubleClickAction::CopyAndClose,
			Setting::PinDoubleClickAction::Close,
			Setting::PinDoubleClickAction::Destroy,
		};
		constexpr int kPinDoubleActionCount =
			(int)(sizeof(kPinDoubleActions) / sizeof(kPinDoubleActions[0]));
		const int pinDoubleSaved = s->getPinDoubleClickAction();
		int pinDoubleCurrent = 0;
		for (int i = 0; i < kPinDoubleActionCount; i++) {
			if ((int)kPinDoubleActions[i] == pinDoubleSaved) {
				pinDoubleCurrent = i;
				break;
			}
		}
		SettingUi::selectRow(g, Lang::get(L"setting.pinDoubleClick"),
			{ Lang::get(L"setting.pinDoubleThumb"), Lang::get(L"setting.pinDoubleCopyClose"),
			  Lang::get(L"setting.pinDoubleClose"), Lang::get(L"setting.pinDoubleDestroy") },
			pinDoubleCurrent,
			[](int i, const std::wstring&) {
				if (i >= 0 && i < kPinDoubleActionCount)
					Setting::get()->setPinDoubleClickAction((int)kPinDoubleActions[i]);
			}, true);
		SettingUi::grid2Cells(g);
	}

	SettingUi::groupLabel(p, Lang::get(L"setting.fnGrpDemo"));
	{
		auto* g = SettingUi::grid2(p);
		SettingUi::selectRow(g, Lang::get(L"setting.demoDefaultTool"),
			{ Lang::get(L"setting.demoFadeBrush"), Lang::get(L"setting.demoBrush"), Lang::get(L"setting.demoNone") }, s->getDemoDefaultTool(),
			[](int i, const std::wstring&) { Setting::get()->setDemoDefaultTool(i); }, true);
		SettingUi::selectRow(g, Lang::get(L"setting.demoEdge"), L"",
			{ Lang::get(L"setting.demoEdgeSnap"), Lang::get(L"setting.demoEdgeHide"), Lang::get(L"setting.demoNone") },
			std::clamp(s->getDemoEdgeBehavior(), 0, 2),
			[](int i, const std::wstring&) { Setting::get()->setDemoEdgeBehavior(i); }, true,
			Lang::get(L"setting.demoEdgeTip"));
		SettingUi::grid2Cells(g);
	}
}

void WinSettingFeatures::buildRecord(Ling::Node* p)
{
	auto* s = Setting::get();
	auto* g = SettingUi::grid2(p);
	SettingUi::selectRow(g, Lang::get(L"setting.fnRecQuality"),
		{ L"480P", L"720P", L"1080P", L"2K", L"4K" }, s->getVideoQuality(),
		[](int i, const std::wstring&) { Setting::get()->setVideoQuality(i); }, true);
	SettingUi::selectRow(g, Lang::get(L"setting.fnRecFps"),
		{ L"24", L"30", L"60", L"15", L"10", L"5" }, s->getVideoFps(),
		[](int i, const std::wstring&) { Setting::get()->setVideoFps(i); }, true);
	SettingUi::selectRow(g, Lang::get(L"setting.fnRecGifQuality"),
		{ L"480P", L"720P", L"1080P" }, s->getGifQuality(),
		[](int i, const std::wstring&) { Setting::get()->setGifQuality(i); }, true);
	SettingUi::selectRow(g, Lang::get(L"setting.fnRecGifFps"),
		{ L"10", L"15", L"24" }, s->getGifFps(),
		[](int i, const std::wstring&) { Setting::get()->setGifFps(i); }, true);
	SettingUi::selectRow(g, Lang::get(L"setting.fnRecGifFormat"),
		{ L"GIF (*.gif)", L"WebP (*.webp)", L"APNG (*.png)" }, std::clamp(s->getGifFormat(), 0, 2),
		[](int i, const std::wstring&) { Setting::get()->setGifFormat(i); }, true);
	SettingUi::selectRow(g, Lang::get(L"setting.fnRecMic"),
		{ Lang::get(L"setting.fnRecMicDefault"), Lang::get(L"setting.fnRecMicOff") }, s->getRecordMic(),
		[](int i, const std::wstring&) { Setting::get()->setRecordMic(i); }, true);
	// 顺序按用户指定：编码模式 → 编码线程 → 编码质量 → 硬件加速 → 记录操作按键
	// → 鼠标穿透 → 鼠标轨迹效果 → 排除工具栏 → 鼠标单击效果 → 选框鼠标跟随
	{
		// 自动 / H.264 都走 H.264，选项上不再区分；H.265 按本机能力补「不可用 / 无法播放」。
		std::vector<std::wstring> encOpts{
			Lang::get(L"setting.fnRecEncoderAuto"), L"H.264", L"H.265" };
		const bool hevcEncoder = CapVideo::hasHevcEncoder();
		const bool hevcDecoder = CapVideo::hasHevcDecoder();
		if (!hevcEncoder) encOpts[2] += Lang::get(L"setting.fnRecHevcUnavailable");
		// 能编不等于能播：没有 HEVC 解码器的系统（Win11 LTSC / 精简版）录出来在本机是绿屏花屏，
		// 在选格式的地方直接标出来，不让用户自己踩。
		else if (!hevcDecoder) encOpts[2] += Lang::get(L"setting.fnRecHevcNoDecoder");
		SettingUi::selectRow(g, Lang::get(L"setting.fnRecEncoder"), encOpts, s->getVideoEncoder(),
			[](int i, const std::wstring&) { Setting::get()->setVideoEncoder(i); }, true);
	}
	// 软件编码线程数（沿用原「工具栏贴边隐藏」位置）：默认不限制（MFT 自动），可选 2 / 4 / 6 或自定义。
	{
		auto r = SettingUi::optionRow(g, Lang::get(L"setting.fnRecEncoderThreads"), L"", true,
			SettingTheme::ctrlH, Lang::get(L"setting.fnRecEncoderThreadsTip"));
		const std::vector<int> values{ 0, 2, 4, 6, kEncoderThreadsCustom };
		const std::vector<std::wstring> labels{
			Lang::get(L"setting.fnRecEncoderThreadsUnlimited"),
			formatEncoderThreadCount(2),
			formatEncoderThreadCount(4),
			formatEncoderThreadCount(6),
			Lang::get(L"setting.fnRecEncoderThreadsCustom") };
		const auto initial = encoderThreadsDdlState(s->getSoftwareEncoderThreads(), values, labels);
		auto ddlHolder = std::make_shared<Ling::Button*>(nullptr);
		auto* ddl = SettingUi::selectDdl(r.ctrlBox, labels, initial.first,
			[this, ddlHolder, values, labels](int i, const std::wstring&) {
				if (i < 0 || i >= static_cast<int>(values.size())) return;
				const int v = values[static_cast<size_t>(i)];
				const auto restoreDdl = [ddlHolder, values, labels]() {
					if (!*ddlHolder) return;
					const auto live = encoderThreadsDdlState(
						Setting::get()->getSoftwareEncoderThreads(), values, labels);
					SettingUi::setSelectDdlCurrent(*ddlHolder, live.first);
					SettingUi::setSelectDdlDisplay(*ddlHolder, live.second);
				};
				if (v != kEncoderThreadsCustom) {
					Setting::get()->setSoftwareEncoderThreads(v);
					this->syncRestoreState();
					return;
				}
				// 选「自定义」先退回当前有效值；确认合法输入后才保存并显示新值。
				restoreDdl();
				auto weak = getWeakThis();
				auto openDialog = [this, weak, values, labels, restoreDdl, ddlHolder]() {
					if (!weak.lock()) return;
					showNumberInputDialog(win,
						Lang::get(L"setting.fnRecEncoderThreadsCustomTitle"),
						Lang::get(L"setting.fnRecEncoderThreadsPlaceholder"),
						[this, weak, values, labels, restoreDdl, ddlHolder](const std::wstring& text) {
							if (!weak.lock()) return;
							int threads = 0;
							if (!parseEncoderThreadCount(text, threads)) {
								restoreDdl();
								return;
							}
							Setting::get()->setSoftwareEncoderThreads(threads);
							const auto live = encoderThreadsDdlState(
								Setting::get()->getSoftwareEncoderThreads(), values, labels);
							if (*ddlHolder) {
								SettingUi::setSelectDdlCurrent(*ddlHolder, live.first);
								SettingUi::setSelectDdlDisplay(*ddlHolder, live.second);
							}
							this->syncRestoreState();
						},
						[weak, restoreDdl]() { if (weak.lock()) restoreDdl(); });
				};
				if (auto* app = Ling::App::get()) app->dq.TryEnqueue(openDialog);
				else openDialog();
			}, false, {}, initial.first >= 0 ? L"" : initial.second);
		*ddlHolder = ddl;
		ddl->setWidth(SettingTheme::dropdownWidth);
		ddl->setFlexShrink(0.f);
	}
	SettingUi::selectRow(g, Lang::get(L"setting.fnRecBitrate"),
		{ Lang::get(L"setting.fnRecBitrateLow"), Lang::get(L"setting.fnRecBitrateMid"), Lang::get(L"setting.fnRecBitrateHigh") }, s->getEncodeSpeed(),
		[](int i, const std::wstring&) { Setting::get()->setEncodeSpeed(i); }, true);
	SettingUi::toggleRow(g, Lang::get(L"setting.fnRecHwAccel"), s->getHwAccel(),
		[](bool on) { Setting::get()->setHwAccel(on); }, true);
	// 「记录操作按键」：位置可选 视窗左侧 / 视窗右侧 / 视窗中心（底部中心）/ 无（无 = 关闭，默认）。
	// 配置值兼容旧版：0 左、1 右、2 无；新增的底部中心使用 3，下拉选项顺序单独映射。
	// 显示与分体式绘制见 WinCap::paintKeyOverlay
	const int overlayPos = s->getKeyOverlayPos();
	const int overlayChoice = overlayPos == Setting::kKeyOverlayLeft ? 0
		: overlayPos == Setting::kKeyOverlayRight ? 1
		: overlayPos == Setting::kKeyOverlayCenter ? 2 : 3;
	SettingUi::selectRow(g, Lang::get(L"setting.fnRecKeystrokes"), L"",
		{ Lang::get(L"setting.fnRecKeyOverlayLeft"), Lang::get(L"setting.fnRecKeyOverlayRight"),
		  Lang::get(L"setting.fnRecKeyOverlayCenter"), Lang::get(L"setting.fnRecKeyOverlayNone") },
		overlayChoice,
		[](int i, const std::wstring&) {
			Setting::get()->setKeyOverlayPos(i == 0 ? Setting::kKeyOverlayLeft
				: i == 1 ? Setting::kKeyOverlayRight
				: i == 2 ? Setting::kKeyOverlayCenter
				: Setting::kKeyOverlayNone);
		}, true,
		Lang::get(L"setting.fnRecKeystrokesTip"));
	// 录屏默认开启鼠标穿透（开录即穿，录制中可临时开关）
	SettingUi::toggleRow(g, Lang::get(L"setting.fnRecMousePierce"), L"", s->getRecordDefaultPierce(),
		[](bool on) { Setting::get()->setRecordDefaultPierce(on); }, true,
		Lang::get(L"setting.fnRecMousePierceTip"));
	// 「鼠标轨迹效果」：高亮提醒（原来的鼠标高亮）/ 线条跟随（变短渐隐的画笔）/ 无（默认）。
	// 选中效果后整张卡片都生效：悬停卡片即在预览层里跟着光标画出来（见 WinCap::paintMouseTrail）。
	// 色块在下拉左侧，只在用色时出现：高亮提醒 / 线条跟随；点开是系统调色板。
	{
		auto r = SettingUi::optionRow(g, Lang::get(L"setting.fnRecMouseTrail"), L"", true,
			SettingTheme::ctrlH, Lang::get(L"setting.fnRecMouseTrailTip"));
		// 这一行比普通设置多一个色块：只把标题和控件之间的空隙收窄几像素，
		// 字号保持和其他设置一致，标题就不会被挤成两行。
		if (r.labelBox) r.labelBox->setMarginRight(6.f);

		auto* swatch = r.ctrlBox->makeChild<Ling::Button>();
		swatch->setSize(18.f, 18.f);
		swatch->setBorderRadius(2.f);   // 与外观页各颜色色块统一圆角 2
		swatch->setMarginRight(4.f);
		swatch->setText(L"");
		swatch->onClick.add([this, swatch](Ling::Button*) { pickMouseFxColor(swatch); });
		trailSwatch_ = swatch;

		auto* ddl = SettingUi::selectDdl(r.ctrlBox,
			{ Lang::get(L"setting.fnRecMouseTrailHighlight"),
			  Lang::get(L"setting.fnRecMouseTrailLine"),
			  Lang::get(L"setting.fnRecMouseTrailMagnifier"),
			  Lang::get(L"setting.fnRecMouseTrailNone") },
			trailIndexFromEffect(s->getMouseTrailEffect()),
			[this](int i, const std::wstring&) {
				Setting::get()->setMouseTrailEffect(trailEffectFromIndex(i));
				// 录制中用快捷键临时叠加的镜头：下拉一改就作废，按新选择来
				if (auto* cap = WinCap::get()) cap->onTrailEffectChanged();
				// 功能演示的鼠标效果宿主也要立刻按新设置刷新（否则之前的临时
				// 放大镜开关会压住新选择，出现“选了局部放大却不马上出现”）。
				if (auto* fx = WinCap::effectsHost()) fx->onTrailEffectChanged();
				updateSwatchVisibility();
				if (!FeatureDemo::isShowing()) MagLens::get().hide();
			});
		// 与其他设置统一宽度；色块在左侧，半栏仍放得下
		ddl->setWidth(SettingTheme::dropdownWidth);
		ddl->setFlexShrink(0.f);
		trailPreviewArea_ = r.row;
	}
	SettingUi::toggleRow(g, Lang::get(L"setting.fnRecHideToolbar"), s->getHideToolbarInRecord(),
		[](bool on) { Setting::get()->setHideToolbarInRecord(on); }, true);
	// 「鼠标单击效果」：单色波纹 / 光标放大 / 无（默认）。单击卡片任意位置直接预览。
	// 单色波纹用色，色块在下拉左侧；光标放大只是把光标短暂放大，没有颜色可调，故不显示色块。
	{
		auto r = SettingUi::optionRow(g, Lang::get(L"setting.fnRecMouseClick"), L"", true,
			SettingTheme::ctrlH, Lang::get(L"setting.fnRecMouseClickTip"));
		if (r.labelBox) r.labelBox->setMarginRight(6.f);

		auto* swatch = r.ctrlBox->makeChild<Ling::Button>();
		swatch->setSize(18.f, 18.f);
		swatch->setBorderRadius(2.f);   // 与外观页各颜色色块统一圆角 2
		swatch->setMarginRight(4.f);
		swatch->setText(L"");
		swatch->onClick.add([this, swatch](Ling::Button*) { pickMouseFxColor(swatch); });
		clickSwatch_ = swatch;

		auto* ddl = SettingUi::selectDdl(r.ctrlBox,
			{ Lang::get(L"setting.fnRecMouseClickRipple"),
			  Lang::get(L"setting.fnRecMouseClickZoom"),
			  Lang::get(L"setting.fnRecMouseClickCombo"),
			  Lang::get(L"setting.fnRecMouseClickNone") },
			clickIndexFromEffect(s->getMouseClickEffect()),
			[this](int i, const std::wstring&) {
				Setting::get()->setMouseClickEffect(clickEffectFromIndex(i));
				updateSwatchVisibility();
				restorePreviewCursor();   // 换成非「光标放大/组合」时立刻把系统光标放回来
			});
		ddl->setWidth(SettingTheme::dropdownWidth);
		ddl->setFlexShrink(0.f);
		clickPreviewArea_ = r.row;
	}
	// 行为见 WinCap::updateSelFollowCursor（录制中 + 穿透态）
	SettingUi::toggleRow(g, Lang::get(L"setting.fnRecSelFollowMouse"), L"", s->getSelFollowMouse(),
		[](bool on) { Setting::get()->setSelFollowMouse(on); }, true,
		Lang::get(L"setting.fnRecSelFollowMouseTip"));
	syncColorSwatches();
	updateSwatchVisibility();
	SettingUi::grid2Cells(g);
}

void WinSettingFeatures::buildOutput(Ling::Node* p)
{
	auto* s = Setting::get();
	const std::wstring defDir = Util::defaultOutputDir().wstring();

	// 标题列宽按当前语言的实际文字宽度算：中文标题比英文短，输入框能多占一点；
	// 上限 170，避免英文长标题把输入框挤得太窄。
	{
		float labelW = 110.f;
		float dpi = win->dpi > 0.f ? win->dpi : 1.f;
		auto measure = [&](const wchar_t* key) {
			const std::wstring text = Lang::get(key);
			if (auto layout = Ling::D2D::get()->makeTextLayout(text, SettingTheme::fontBase * dpi)) {
				DWRITE_TEXT_METRICS m{};
				if (SUCCEEDED(layout->GetMetrics(&m)))
					labelW = (std::max)(labelW, m.width / dpi);
			}
		};
		measure(L"setting.manualSaveFmt");
		measure(L"setting.autoSaveFmt");
		measure(L"setting.videoRecordFmt");
		measure(L"setting.fnScreenshotDir");
		measure(L"setting.fnRecordDir");
		measure(L"setting.cachePath");
		gOutputLabelW = (std::min)(labelW + 10.f, 170.f);
	}

	// 顶部：历史相关——文件保留天数 / 停用截图历史
	{
		auto* g = SettingUi::grid2(p);
		// 1 天档取消：预设档位 + 自定义，永久保留固定放最下面；0 = 取消（不改设置）。
		const std::vector<std::wstring> retOpts = {
			Lang::get(L"setting.retention3d"),
			Lang::get(L"setting.retention7d"),
			Lang::get(L"setting.retention30d"),
			Lang::get(L"setting.retentionCustom"),
			Lang::get(L"setting.retentionForever"),
		};
		const std::vector<int> retValues = { 3, 7, 30, -2, -1 };   // -2 = 自定义输入；-1 = 永久保留（最后）
		const auto retState = retentionDdlState(s->getHistoryRetentionDays(), retValues, retOpts, 4);
		const int retIdx = retState.first;
		const std::wstring retCurrentDisplay = retState.second;
		const std::wstring retDisplay = retIdx >= 0 ? L"" : retCurrentDisplay;
		auto retDdlHolder = std::make_shared<Ling::Button*>(nullptr);
		{
			auto r = SettingUi::optionRow(g, Lang::get(L"setting.retentionDays"), L"", true, SettingTheme::ctrlH);
			auto* ddl = SettingUi::selectDdl(r.ctrlBox, retOpts, retIdx,
				[this, retDdlHolder, retValues, retOpts](int i, const std::wstring&) {
					if (i < 0 || i >= (int)retValues.size()) return;
					const int days = retValues[i];
					if (days == -2) {
						// 下拉已把触发框改成「自定义」：先按当前设置恢复显示，等输入结果再定。
						// 用设置值实时算，避免先选过别的档位后回退成建页时的旧显示。
						const auto live = retentionDdlState(
							Setting::get()->getHistoryRetentionDays(), retValues, retOpts, 4);
						if (*retDdlHolder) {
							SettingUi::setSelectDdlCurrent(*retDdlHolder, live.first);
							SettingUi::setSelectDdlDisplay(*retDdlHolder, live.second);
						}
						showRetentionCustomDialog(retDdlHolder, retValues, retOpts, live.first, live.second,
							[](int days) {
								Setting::get()->setHistoryRetentionDays(days);
								Setting::get()->pruneExpiredHistory();
							});
						return;
					}
					Setting::get()->setHistoryRetentionDays(days);
					Setting::get()->pruneExpiredHistory();
					this->syncRestoreState();
				}, false, {}, retDisplay);
			*retDdlHolder = ddl;
			ddl->setWidth(SettingTheme::dropdownWidth);
			ddl->setFlexShrink(0.f);
		}
		SettingUi::toggleRow(g, Lang::get(L"setting.disableHistory"), s->getDisableCaptureHistory(),
			[](bool on) {
				Setting::get()->setDisableCaptureHistory(on);
				WinSetting::applyHistoryMenuVisibility();
			}, true);
		SettingUi::grid2Cells(g);
	}

	// 格式与路径合并成一组
	SettingUi::groupLabel(p, Lang::get(L"setting.formatAndPath"), Lang::get(L"setting.outputSectionTip"));
	outputRow(p, Lang::get(L"setting.manualSaveFmt"),
		s->getManualSaveFormat(), Setting::defaultManualSaveFormat(), OutputRowKind::Format,
		[](const std::wstring& v) { Setting::get()->setManualSaveFormat(v); });
	outputRow(p, Lang::get(L"setting.autoSaveFmt"),
		s->getAutoSaveFormat(), Setting::defaultAutoSaveFormat(), OutputRowKind::Format,
		[](const std::wstring& v) { Setting::get()->setAutoSaveFormat(v); });
	outputRow(p, Lang::get(L"setting.videoRecordFmt"),
		s->getVideoRecordFormat(), Setting::defaultVideoRecordFormat(), OutputRowKind::Format,
		[](const std::wstring& v) { Setting::get()->setVideoRecordFormat(v); });
	outputRow(p, Lang::get(L"setting.fnScreenshotDir"), s->getScreenshotDir(), defDir,
		OutputRowKind::Dir,
		[](const std::wstring& v) { Setting::get()->setScreenshotDir(v); }, L"");
	outputRow(p, Lang::get(L"setting.fnRecordDir"), s->getRecordDir(), defDir,
		OutputRowKind::Dir,
		[](const std::wstring& v) { Setting::get()->setRecordDir(v); }, L"");
	// 缓存文件路径：默认 LocalAppData\SnowAir\Cache，可自定义
	outputRow(p, Lang::get(L"setting.cachePath"), s->getCacheDir(), s->getDefaultCacheRoot().wstring(),
		OutputRowKind::Dir,
		[](const std::wstring& v) { Setting::get()->setCacheDir(v); },
		L"", L"setting.cacheDirTip");   // 只保留标题后的「?」提示，输入框不再重复
}

// 识别模型：不再分「识别组 / 翻译组」，也不再单独显示「模型规格」。
// 识别模型下拉直接列 PP-OCRv6 标准 / 轻量 / 系统 OCR；下面按功能顺序铺两列：
//   识别模型 | 识别结果版式
//   翻译服务 | 字典模式
//   贴图复制文字 | 始终新会话
//   自动复制结果
void WinSettingFeatures::buildRecognize(Ling::Node* p)
{
	auto* s = Setting::get();
	mcpCopyBtn_ = nullptr;
	win->killTimer(kMcpCopyTimerId);
	// 只列已装好的离线档位。旧包仍可加载（isInstalled 口径和原识别模型下拉一致）。
	std::vector<OcrPackVariant> installed;
	for (int i = 0; i < OcrPack::kCount; ++i) {
		const auto v = OcrPack::clampVariant(i);
		const bool modelOk = OcrModelManager::instance().isInstalled(v)
			|| OcrModelManager::instance().hasOutdated(v);
		const bool runtimeOk = OcrRuntimeManager::instance().isInstalled(v)
			|| OcrRuntimeManager::instance().hasOutdated(v);
		if (modelOk && runtimeOk)
			installed.push_back(v);
	}

	struct ModelChoice { std::wstring label; int engine; int variant; };
	std::vector<ModelChoice> choices;
	// 档位顺序：标准在前、轻量在后（与用户熟悉的产品命名一致）。只有一档时也只列它。
	for (int i = OcrPack::kCount - 1; i >= 0; --i) {
		const auto v = OcrPack::clampVariant(i);
		if (std::find(installed.begin(), installed.end(), v) == installed.end()) continue;
		choices.push_back({ OcrPack::label(v), 0, (int)v });
	}
	choices.push_back({ Lang::get(L"setting.fnOcrSystem"), 4, 0 });
	std::vector<std::wstring> modelLabels;
	modelLabels.reserve(choices.size());
	for (const auto& c : choices) modelLabels.push_back(c.label);
	int curModel = 0;
	for (int i = 0; i < (int)choices.size(); ++i) {
		const auto& c = choices[i];
		if (c.engine == s->getOcrEngine()
			&& (c.engine != 0 || c.variant == s->getOcrPackVariant())) {
			curModel = i;
			break;
		}
	}

	// 第一行：识别模型 | 识别结果版式
	auto* row1 = halfRow(p);
	SettingUi::selectRow(halfCol(row1, false), Lang::get(L"setting.fnOcrModel"),
		modelLabels, curModel,
		[choices](int i, const std::wstring&) {
			if (i < 0 || i >= (int)choices.size()) return;
			auto* st = Setting::get();
			if (!st) return;
			const ModelChoice c = choices[i];
			const bool variantChanged = c.engine == 0 && st->getOcrPackVariant() != c.variant;
			st->setOcrEngine(c.engine);
			if (c.engine == 0) st->setOcrPackVariant(c.variant);
			if (variantChanged) LwPpOcrEngine::release();   // 换档要重建引擎
		}, true);
	SettingUi::selectRow(halfCol(row1, true), Lang::get(L"setting.fnOcrResultMode"),
		{ Lang::get(L"setting.fnOcrResultOverlay"), Lang::get(L"setting.fnOcrResultReflow") },
		std::clamp(s->getOcrResultMode(), 0, 1),
		[](int i, const std::wstring&) { Setting::get()->setOcrResultMode(i); }, true);

	// 第二行：翻译服务 | 字典模式
	std::vector<std::wstring> svcLabs, svcIds;
	for (int i = 0; i < kTranslateProviderCount; i++) {
		const auto& it = kTranslateProviders[i];
		svcLabs.push_back(Lang::get(it.labKey));
		svcIds.push_back(it.id);
	}
	int si = 0;
	const auto curP = s->getTranslateProvider();
	for (int i = 0; i < (int)svcIds.size(); i++)
		if (_wcsicmp(svcIds[i].c_str(), curP.c_str()) == 0) si = i;
	auto* row2 = halfRow(p);
	SettingUi::selectRow(halfCol(row2, false), Lang::get(L"setting.fnTransService"),
		svcLabs, si,
		[svcIds](int i, const std::wstring&) {
			if (i >= 0 && i < (int)svcIds.size())
				Setting::get()->setTranslateProvider(svcIds[i]);
		}, true);
	SettingUi::toggleRow(halfCol(row2, true), Lang::get(L"setting.fnDictMode"),
		s->getTranslateDictMode(),
		[](bool on) { Setting::get()->setTranslateDictMode(on); }, true);

	// 第三行：贴图复制文字 | 始终新会话
	auto* row3 = halfRow(p);
	SettingUi::toggleRow(halfCol(row3, false), Lang::get(L"setting.pinCopyOcrText"), L"",
		s->getPinCopyOcrText(),
		[](bool on) { Setting::get()->setPinCopyOcrText(on); }, true,
		Lang::get(L"setting.pinCopyOcrTextTip"));
	SettingUi::toggleRow(halfCol(row3, true), Lang::get(L"setting.quickNewSession"),
		s->getQuickTranslateNewSession(),
		[](bool on) { Setting::get()->setQuickTranslateNewSession(on); }, true);

	// 第四行：自动复制结果（左）| MCP 服务（右）
	auto* row4 = halfRow(p);
	SettingUi::toggleRow(halfCol(row4, false), Lang::get(L"setting.ocrAutoCopyResult"), L"",
		s->getOcrAutoCopyResult(),
		[](bool on) { Setting::get()->setOcrAutoCopyResult(on); }, true,
		Lang::get(L"setting.ocrAutoCopyResultTip"));

	// MCP 服务（本机 stdio，由 AI 客户端拉起；不监听网络）。
	// 「复制 MCP 配置」按钮放在开关左侧，且只在 MCP 打开时显示。
	bool mcpOn = s->getMcpEnabled();
	auto mcpRow = SettingUi::optionRow(halfCol(row4, true), Lang::get(L"setting.mcpEnabled"), L"",
		true, SettingUi::kToggleH, Lang::get(L"setting.mcpTip"));
	auto* mcpCopyBtn = SettingUi::btnGhost(mcpRow.ctrlBox, Lang::get(L"setting.mcpCopyConfig"), [this]() {
		if (!McpServer::CopyTextToClipboard(McpServer::ClientConfigJson()) || !mcpCopyBtn_) return;
		if (auto* st = Setting::get()) st->markOwnClipboardWrite();
		// 按钮自身反馈：文案改「复制成功」并短暂变绿（连同悬停色，点击后鼠标还停在按钮上）
		mcpCopyBtn_->setText(Lang::get(L"setting.mcpCopied"));
		mcpCopyBtn_->setColor(SettingTheme::accentGreen);
		mcpCopyBtn_->setHoverColor(SettingTheme::accentGreen);
		win->killTimer(kMcpCopyTimerId);
		win->setTimer(kMcpCopyFlashMs, kMcpCopyTimerId);
	});
	mcpCopyBtn_ = mcpCopyBtn;
	// 无边框次要操作：默认灰字，悬停才变亮（白）
	mcpCopyBtn->setColor(SettingTheme::mutedForeground);
	mcpCopyBtn->setHoverColor(SettingTheme::foreground);
	mcpCopyBtn->setMarginRight(SettingTheme::sp2);
	mcpCopyBtn->setVisible(mcpOn);
	auto* mcpSwitch = mcpRow.ctrlBox->makeChild<Ling::Button>();
	SettingUi::styleToggle(mcpSwitch, mcpOn);
	mcpSwitch->onClick.add([mcpSwitch, mcpCopyBtn, mcpOn](Ling::Button*) mutable {
		mcpOn = !mcpOn;
		SettingUi::styleToggle(mcpSwitch, mcpOn);
		if (auto* st = Setting::get()) st->setMcpEnabled(mcpOn);
		mcpCopyBtn->setVisible(mcpOn);
	});
}


void WinSettingFeatures::showTrailDepthDialog(std::function<void(int)> onConfirm,
	std::function<void()> onCancel)
{
	auto weak = getWeakThis();
	showNumberInputDialog(win,
		Lang::get(L"setting.captureTrailCustomTitle"),
		Lang::get(L"setting.captureTrailCustomPlaceholder"),
		[this, weak, onConfirm, onCancel](const std::wstring& text) {
			if (!weak.lock()) return;
			auto restore = [onCancel]() { if (onCancel) onCancel(); };
			// 空 / 非数字：按“取消”处理，不改设置。
			if (text.empty()) { restore(); return; }
			for (wchar_t ch : text) {
				if (ch < L'0' || ch > L'9') { restore(); return; }
			}
			// 只要判断“0 / 1-3333 / 超过 3333”三档；提前截断，避免超长数字溢出。
			unsigned long long value = 0;
			for (wchar_t ch : text) {
				value = value * 10ull + static_cast<unsigned long long>(ch - L'0');
				if (value > 3333ull) break;
			}
			// 0 = 无；1-3333 = 自定义数量；超过 3333 = 不限制。
			const int depth = value == 0ull ? 0
				: (value > 3333ull ? -1 : static_cast<int>(value));
			Setting::get()->setCaptureTrailDepth(depth);
			syncRestoreState();
			if (onConfirm) onConfirm(depth);
		},
		[weak, onCancel]() { if (weak.lock() && onCancel) onCancel(); });
}

// 「自定义保留天数」：输入 0 等同点击「取消」（不改设置、恢复原显示）；1-3333 中正好是
// 预设档位就直接选中该选项，否则显示成「N 天」的自定义值；超过 3333 按永久保留。
// 与截图回溯的自定义一样，确认/取消后都把下拉的选中项与显示恢复/更新。
void WinSettingFeatures::showRetentionCustomDialog(
	std::shared_ptr<Ling::Button*> ddlHolder,
	const std::vector<int>& presetValues,
	const std::vector<std::wstring>& presetLabels,
	int restoreIndex,
	const std::wstring& restoreDisplay,
	std::function<void(int)> applyDays)
{
	auto weak = getWeakThis();
	auto restoreDdl = [ddlHolder, restoreIndex, restoreDisplay]() {
		if (!*ddlHolder) return;
		SettingUi::setSelectDdlCurrent(*ddlHolder, restoreIndex);
		SettingUi::setSelectDdlDisplay(*ddlHolder, restoreDisplay);
	};
	// 打开 Modal 会增删宿主事件订阅：与截图回溯一样排到当前事件之后再开。
	auto task = [this, weak, ddlHolder, presetValues, presetLabels, restoreDdl, applyDays]() {
		if (!weak.lock()) return;
		showNumberInputDialog(win,
			Lang::get(L"setting.retentionCustomTitle"),
			Lang::get(L"setting.captureTrailCustomPlaceholder"),
			[this, weak, ddlHolder, presetValues, presetLabels, applyDays, restoreDdl](const std::wstring& text) {
				if (!weak.lock()) return;
				bool ok = false;
				const int days = parseRetentionDays(text, &ok);
				if (!ok) { restoreDdl(); return; }   // 空 / 非数字 = 取消
				if (applyDays) applyDays(days);
				// 与截图回溯一致：输入值正好是预设档位就直接选中它，否则显示实际天数。
				int preset = -1;
				for (size_t i = 0; i < presetValues.size(); ++i) {
					if (presetValues[i] == days) { preset = static_cast<int>(i); break; }
				}
				if (*ddlHolder) {
					if (preset >= 0) {
						SettingUi::setSelectDdlCurrent(*ddlHolder, preset);
						SettingUi::setSelectDdlDisplay(*ddlHolder, presetLabels[preset]);
					}
					else {
						SettingUi::setSelectDdlCurrent(*ddlHolder, -1);
						SettingUi::setSelectDdlDisplay(*ddlHolder, formatRetentionDays(days));
					}
				}
				this->syncRestoreState();
			},
			[weak, restoreDdl]() { if (weak.lock()) restoreDdl(); });
	};
	if (auto* app = Ling::App::get()) app->dq.TryEnqueue(task);
	else task();
}

// 快捷浮窗：顶部为悬停预览 / 记住浮窗尺寸；下面「剪切板」分组依次是
// 内容加密、保留时长、双击输出开关与输出模式（连续 / 合并）。
void WinSettingFeatures::buildQuickFloat(Ling::Node* p)
{
	// 开关的点击状态以 Setting 当前值为准（而非构建该行时捕获的值），
	// 避免「恢复默认」程序化改写设置后，下一次点击仍按过期状态取反而失效
	auto mkStateToggle = [&](Ling::Node* parent, const std::wstring& labelKey,
		std::function<bool()> get,
		std::function<void(bool)> set,
		std::function<void(bool)> after,
		const std::wstring& helpKey = L"") -> Ling::Button* {
			auto r = SettingUi::optionRow(parent, Lang::get(labelKey), L"", true, SettingUi::kToggleH,
				helpKey.empty() ? L"" : Lang::get(helpKey));
			r.row->setMarginBottom(0.f);   // 行距交给外层，保持与 grid2Cells 卡片一致
			auto* sw = r.ctrlBox->makeChild<Ling::Button>();
			SettingUi::styleToggle(sw, get());
			sw->onClick.add([this, sw, get, set, after](Ling::Button*) {
				const bool next = !get();
				set(next);
				SettingUi::styleToggle(sw, next);
				if (after) after(next);
				this->syncRestoreState();
				});
			return sw;
		};

	// 顶部两项：左「悬停预览」，右「记住浮窗尺寸」
	auto* rowTop = halfRow(p);
	mkStateToggle(halfCol(rowTop, false), L"setting.hoverPreview",
		[] { return Setting::get()->getHoverPreview(); },
		[](bool on) {
			Setting::get()->setHoverPreview(on);
			PluginHost::instance().onSettingChanged(L"hoverPreview");
		}, {},
		L"setting.hoverPreviewTip");
	mkStateToggle(halfCol(rowTop, true), L"setting.rememberFloatSize",
		[] { return Setting::get()->getRememberFloatSize(); },
		[](bool on) { Setting::get()->setRememberFloatSize(on); }, {},
		L"setting.rememberFloatSizeTip");

	// 分组：剪切板
	SettingUi::groupLabel(p, Lang::get(L"setting.fnGrpClipboard"));

	// 剪切板第一行：左「内容加密」，右「保留时长」
	auto* row1 = halfRow(p);
	{
		// 左列：内容加密（即剪切板独立存储；切换涉及 local.json ↔ local.fow 的数据迁移，需确认）
		auto r = SettingUi::optionRow(halfCol(row1, false), Lang::get(L"setting.clipboardEncrypt"), L"", true,
			SettingUi::kToggleH, Lang::get(L"setting.clipboardEncryptTip"));
		r.row->setMarginBottom(0.f);
		auto* sw = r.ctrlBox->makeChild<Ling::Button>();
		SettingUi::styleToggle(sw, Setting::get()->getClipboardEncrypt());
		sw->onClick.add([this, sw](Ling::Button*) {
			auto* s = Setting::get();
			const bool next = !s->getClipboardEncrypt();
			const std::wstring message = Lang::get(next
				? L"setting.clipboardEncryptOnConfirm"
				: L"setting.clipboardEncryptOffConfirm");
			SettingUi::ConfirmDialog::ask(this->win, message, [this, sw, s, next](bool ok) {
				if (!ok) return;
				std::wstring error;
				if (!s->setClipboardEncrypt(next, &error)) {
					SettingUi::ConfirmDialog::ask(this->win,
						Lang::get(L"setting.clipboardEncryptFailed"), [](bool) {}, L"", L"", true);
					return;
				}
				SettingUi::styleToggle(sw, s->getClipboardEncrypt());
				this->syncRestoreState();
			});
		});
	}
	{
		auto r = SettingUi::optionRow(halfCol(row1, true),
			Lang::get(L"setting.clipboardRetention"), L"", true,
			SettingTheme::ctrlH, Lang::get(L"setting.clipboardRetentionTip"));
		r.row->setMarginBottom(0.f);
		const std::vector<std::wstring> labels{
			Lang::get(L"setting.clipboardRetention7"),
			Lang::get(L"setting.clipboardRetention30"),
			Lang::get(L"setting.clipboardRetention60"),
			Lang::get(L"setting.retentionCustom"),
			Lang::get(L"setting.clipboardRetentionPermanent") };
		const std::vector<int> values{ 7, 30, 60, -2, -1 };   // -2 = 自定义输入；-1 = 永久保留（最后）
		const auto state = retentionDdlState(Setting::get()->getClipboardRetentionDays(), values, labels, 4);
		const int cur = state.first;
		const std::wstring currentDisplay = state.second;
		const std::wstring display = cur >= 0 ? L"" : currentDisplay;
		auto ddlHolder = std::make_shared<Ling::Button*>(nullptr);
		auto* ddl = SettingUi::selectDdl(r.ctrlBox, labels, cur,
			[this, ddlHolder, values, labels](int i, const std::wstring&) {
				if (i < 0 || i >= (int)values.size()) return;
				const int v = values[i];
				if (v == -2) {
					const auto live = retentionDdlState(
						Setting::get()->getClipboardRetentionDays(), values, labels, 4);
					if (*ddlHolder) {
						SettingUi::setSelectDdlCurrent(*ddlHolder, live.first);
						SettingUi::setSelectDdlDisplay(*ddlHolder, live.second);
					}
					showRetentionCustomDialog(ddlHolder, values, labels, live.first, live.second,
						[](int days) { Setting::get()->setClipboardRetentionDays(days); });
					return;
				}
				Setting::get()->setClipboardRetentionDays(v);
				this->syncRestoreState();
			}, false, {}, display);
		*ddlHolder = ddl;
		ddl->setWidth(SettingTheme::dropdownWidth);
		ddl->setFlexShrink(0.f);
	}

	// 剪切板第二行：左「双击输出」开关，右「输出模式」（连续输出 / 合并输出）
	auto* row2 = halfRow(p);
	row2->setMarginTop(SettingTheme::optionGap);
	// 双击输出：bit1 = 0 关闭（单击直接输出）/ 1 开启（双击才输出）；bit0（输出模式）保持不动
	mkStateToggle(halfCol(row2, false), L"setting.clipboardDoubleClickOutput",
		[] { return (Setting::get()->getClipboardOutputMode() & 2) != 0; },
		[](bool on) {
			auto* s = Setting::get();
			s->setClipboardOutputMode((s->getClipboardOutputMode() & 1) | (on ? 2 : 0));
		}, {},
		L"setting.clipboardDoubleClickOutputTip");
	{
		auto r = SettingUi::optionRow(halfCol(row2, true),
			Lang::get(L"setting.clipboardOutput"), L"", true,
			SettingTheme::ctrlH, Lang::get(L"setting.clipboardOutputTip"));
		r.row->setMarginBottom(0.f);
		const std::vector<std::wstring> labels{
			Lang::get(L"setting.clipboardOutputContinuous"),
			Lang::get(L"setting.clipboardOutputMerged") };
		// clipboardOutputMode 沿用旧编码：bit0 = 0 连续 / 1 合并，bit1 = 0 单击输出 / 1 双击输出。
		// 开关与下拉各改自己那一位，另一位保持当前设置。
		const int cur = Setting::get()->getClipboardOutputMode() & 1;
		auto* ddl = SettingUi::selectDdl(r.ctrlBox, labels, cur,
			[this](int i, const std::wstring&) {
				if (i < 0 || i > 1) return;
				auto* s = Setting::get();
				s->setClipboardOutputMode((s->getClipboardOutputMode() & ~1) | i);
				this->syncRestoreState();
			});
		ddl->setWidth(SettingTheme::dropdownWidth);
		ddl->setFlexShrink(0.f);
	}

	// 剪切板最末一项：呼出位置只作用于剪切板浮窗（快捷翻译始终固定在光标右上方）。
	// 下拉展示顺序：默认 / 中上 ↑ / 中下 ↓ / 右上 ↗ / 右下 ↘；
	// 配置值沿用 0 默认 / 1 中下 / 2 中上 / 3 右上 / 4 右下，所以这里做一次展示序号映射。
	auto* rowPos = halfRow(p);
	rowPos->setMarginTop(SettingTheme::optionGap);
	SettingUi::selectRow(halfCol(rowPos, false), Lang::get(L"setting.clipboardFloatPosition"),
		{ Lang::get(L"setting.clipboardFloatPositionDefault"),
		  Lang::get(L"setting.clipboardFloatPositionAbove"),
		  Lang::get(L"setting.clipboardFloatPositionBelow"),
		  Lang::get(L"setting.clipboardFloatPositionUpperRight"),
		  Lang::get(L"setting.clipboardFloatPositionLowerRight") },
		ClipboardPlacement::positionToUiIndex(Setting::get()->getClipboardFloatPosition()),
		[this](int i, const std::wstring&) {
			Setting::get()->setClipboardFloatPosition(ClipboardPlacement::uiIndexToPosition(i));
			this->syncRestoreState();
		}, true);

	// 每页加载条数：首屏一页，滚动到底按同样数量继续取下一页。
	{
		auto r = SettingUi::optionRow(halfCol(rowPos, true),
			Lang::get(L"setting.clipboardPageSize"), L"", true,
			SettingTheme::ctrlH, Lang::get(L"setting.clipboardPageSizeTip"));
		r.row->setMarginBottom(0.f);
		const std::vector<int> values{ 10, 50, 100, ClipboardPaging::kUnlimitedPageSize, kPageSizeCustom };
		const std::vector<std::wstring> labels{
			formatClipboardPageCount(10),
			formatClipboardPageCount(50),
			formatClipboardPageCount(100),
			Lang::get(L"setting.clipboardPageSizeUnlimited"),
			Lang::get(L"setting.clipboardPageSizeCustom") };
		const auto initial = clipboardPageDdlState(Setting::get()->getClipboardFloatPageSize(), values, labels);
		auto ddlHolder = std::make_shared<Ling::Button*>(nullptr);
		auto* ddl = SettingUi::selectDdl(r.ctrlBox, labels, initial.first,
			[this, ddlHolder, values, labels](int i, const std::wstring&) {
				if (i < 0 || i >= static_cast<int>(values.size())) return;
				const int v = values[static_cast<size_t>(i)];
				const auto restoreDdl = [ddlHolder, values, labels]() {
					if (!*ddlHolder) return;
					const auto live = clipboardPageDdlState(
						Setting::get()->getClipboardFloatPageSize(), values, labels);
					SettingUi::setSelectDdlCurrent(*ddlHolder, live.first);
					SettingUi::setSelectDdlDisplay(*ddlHolder, live.second);
				};
				if (v != kPageSizeCustom) {
					Setting::get()->setClipboardFloatPageSize(v);
					this->syncRestoreState();
					return;
				}
				// 选“自定义”时，下拉先退回当前实际值；确认合法输入后才更新并显示新值。
				restoreDdl();
				auto weak = getWeakThis();
				auto openDialog = [this, weak, values, labels, restoreDdl, ddlHolder]() {
					if (!weak.lock()) return;
					showNumberInputDialog(win,
						Lang::get(L"setting.clipboardPageSizeCustomTitle"),
						Lang::get(L"setting.clipboardPageSizePlaceholder"),
						[this, weak, values, labels, restoreDdl, ddlHolder](const std::wstring& text) {
							if (!weak.lock()) return;
							int pageSize = 0;
							if (ClipboardPaging::parsePageSize(text, pageSize) == ClipboardPaging::ParseResult::Invalid) {
								restoreDdl();
								SettingUi::ConfirmDialog::ask(win,
									Lang::get(L"setting.clipboardPageSizeInvalid"),
									[](bool) {}, L"", L"", true);
								return;
							}
							Setting::get()->setClipboardFloatPageSize(pageSize);
							const auto live = clipboardPageDdlState(
								Setting::get()->getClipboardFloatPageSize(), values, labels);
							if (*ddlHolder) {
								SettingUi::setSelectDdlCurrent(*ddlHolder, live.first);
								SettingUi::setSelectDdlDisplay(*ddlHolder, live.second);
							}
							this->syncRestoreState();
						},
						[weak, restoreDdl]() { if (weak.lock()) restoreDdl(); });
				};
				if (auto* app = Ling::App::get()) app->dq.TryEnqueue(openDialog);
				else openDialog();
			}, false, {}, initial.first >= 0 ? L"" : initial.second);
		*ddlHolder = ddl;
		ddl->setWidth(SettingTheme::dropdownWidth);
		ddl->setFlexShrink(0.f);
	}
}


// 其他功能：顺序按用户指定 —— 功能提示 / 快捷键提示 / 静默截图 / 记忆工具样式 /
// 全屏参考线 / 全屏停用热键 / 以图片复制 / 图片自动识别 / 保存窗口名 / 鼠标状态模拟 / 截图回溯。
// 剪切板 / 浮窗尺寸 / 悬停预览相关项在「快捷浮窗」。
void WinSettingFeatures::buildOther(Ling::Node* p)
{
	auto* grid = SettingUi::grid2(p);
	// 开关的点击状态以 Setting 当前值为准（而非构建该行时捕获的值），
	// 避免「恢复默认」程序化改写设置后，下一次点击仍按过期状态取反而失效
	auto mkStateToggle = [&](Ling::Node* parent, const std::wstring& labelKey,
		std::function<bool()> get,
		std::function<void(bool)> set,
		std::function<void(bool)> after,
		const std::wstring& helpKey = L"") -> Ling::Button* {
			auto r = SettingUi::optionRow(parent, Lang::get(labelKey), L"", true, SettingUi::kToggleH,
				helpKey.empty() ? L"" : Lang::get(helpKey));
			r.row->setMarginBottom(0.f);   // 行距交给外层，保持与 grid2Cells 卡片一致
			auto* sw = r.ctrlBox->makeChild<Ling::Button>();
			SettingUi::styleToggle(sw, get());
			sw->onClick.add([this, sw, get, set, after](Ling::Button*) {
				const bool next = !get();
				set(next);
				SettingUi::styleToggle(sw, next);
				if (after) after(next);
				this->syncRestoreState();
				});
			return sw;
		};
	// 1. 功能提示
	mkStateToggle(grid, L"setting.featureTips",
		[] { return Setting::get()->getFeatureTips(); },
		[](bool on) { Setting::get()->setFeatureTips(on); },
		[](bool) {
			// 立刻把已经创建出来的「?」一起显示/隐藏，不用退出设置页才生效
			SettingUi::applyFeatureTipsVisibility();
		});
	// 2. 快捷键提示：开关只影响之后弹出的停悬气泡（已显示的提示仍带旧文字，属预期）
	mkStateToggle(grid, L"setting.hotkeyTip",
		[] { return Setting::get()->getHotkeyTip(); },
		[](bool on) { Setting::get()->setHotkeyTip(on); }, {});
	// 3. 静默截图：关闭后，全屏 / 重复截图 / 焦点窗口截图恢复工具栏，需手动点完成
	mkStateToggle(grid, L"setting.silentCapture",
		[] { return Setting::get()->getSilentCapture(); },
		[](bool on) { Setting::get()->setSilentCapture(on); }, {},
		L"setting.silentCaptureTip");
	// 4. 记忆工具样式：记住上次标注工具样式（如大箭头），下次截图自动复用；默认关闭
	mkStateToggle(grid, L"setting.rememberToolStyle",
		[] { return Setting::get()->getRememberToolStyle(); },
		[](bool on) { Setting::get()->setRememberToolStyle(on); }, {});
	// 5. 全屏参考线：截图框选时显示贯穿全屏的十字参考线
	mkStateToggle(grid, L"setting.captureGuideLines",
		[] { return Setting::get()->getCaptureGuideLines(); },
		[](bool on) { Setting::get()->setCaptureGuideLines(on); },
		[](bool) {
			// 截图会话正好开着：立刻重画一次，否则要等下一次鼠标移动才看得到参考线
			if (auto* cap = WinCap::get()) cap->refresh();
		},
		L"setting.captureGuideLinesTip");
	// 6. 全屏停用热键：录屏 / 全屏应用时临时让出全局热键
	mkStateToggle(grid, L"setting.pauseHotkeysFullscreen",
		[] { return Setting::get()->getPauseHotkeysFullscreen(); },
		[](bool on) { Setting::get()->setPauseHotkeysFullscreen(on); }, {},
		L"setting.pauseHotkeysFullscreenTip");
	// 7. 以图片复制：翻译完成后复制 / 贴图输出译文画面，而非识别文字或原图
	mkStateToggle(grid, L"setting.fnTransCopyImage",
		[] { return Setting::get()->getTranslateCopyImage(); },
		[](bool on) { Setting::get()->setTranslateCopyImage(on); }, {},
		L"setting.fnTransCopyImageTip");
	// 8. 图片自动识别：复制或截图后后台快速 OCR，只提炼隐藏搜索标签
	mkStateToggle(grid, L"setting.clipboardAutoOcr",
		[] { return Setting::get()->getClipboardAutoOcr(); },
		[](bool on) { Setting::get()->setClipboardAutoOcr(on); }, {},
		L"setting.clipboardAutoOcrTip");
	SettingUi::grid2Cells(grid);

	// 倒数第二行：左「保存窗口名」，右「鼠标状态模拟」
	{
		auto* rowLast = halfRow(p);
		rowLast->setMarginTop(SettingTheme::optionGap);
		// 9. 保存窗口名
		mkStateToggle(halfCol(rowLast, false), L"setting.saveWindowName",
			[] { return Setting::get()->getSaveWindowName(); },
			[](bool on) { Setting::get()->setSaveWindowName(on); }, {},
			L"setting.saveWindowNameTip");
		// 10. 鼠标状态模拟：全局开启 / 场景开启 / 关闭（默认关闭）
		auto* keyCol = halfCol(rowLast, true);
		SettingUi::selectRow(keyCol, Lang::get(L"setting.keySimulation"), L"", {
				Lang::get(L"setting.keySimGlobal"),
				Lang::get(L"setting.keySimScene"),
				Lang::get(L"setting.keySimOff") },
			Setting::get()->getKeySimulationMode(),
			[this](int i, const std::wstring&) {
				Setting::get()->setKeySimulationMode(i);
				this->syncRestoreState();
			}, true, Lang::get(L"setting.keySimulationTip"));
		// optionRow 默认带一段 optionGap 的底边距；格子布局里这段由外层行间距负责。
		// 不归零会和下一行（截图回溯）的 marginTop 叠加，出现双倍行距。
		if (!keyCol->children.empty()) keyCol->children.front()->setMarginBottom(0.f);
	}

	// 最后一行两栏：截图回溯在左；安装了功能演示插件时，右栏同一行并排【功能演示】。
	{
		auto* rowTrail = halfRow(p);
		rowTrail->setMarginTop(SettingTheme::optionGap);
		// 11. 截图回溯
		auto r = SettingUi::optionRow(halfCol(rowTrail, false), Lang::get(L"setting.captureTrail"), L"", true,
			SettingTheme::ctrlH, Lang::get(L"setting.captureTrailTip"));
		r.row->setMarginBottom(0.f);
		const std::vector<std::wstring> labels{
			Lang::get(L"setting.captureTrailNone"),
			Lang::get(L"setting.captureTrail3"),
			Lang::get(L"setting.captureTrail5"),
			Lang::get(L"setting.captureTrail10"),
			Lang::get(L"setting.captureTrailCustom"),
			Lang::get(L"setting.captureTrailUnlimited") };
		const std::vector<int> values{ 0, 3, 5, 10, -2, -1 };
		const auto init = trailDdlState(Setting::get()->getCaptureTrailDepth(), values, labels);
		const int cur = init.first;
		const std::wstring currentDisplay = init.second;
		const std::wstring display = cur >= 0 ? L"" : currentDisplay;
		auto ddlHolder = std::make_shared<Ling::Button*>(nullptr);
		auto* ddl = SettingUi::selectDdl(r.ctrlBox, labels, cur,
			[this, values, labels, ddlHolder](int i, const std::wstring&) {
				if (i < 0 || i >= (int)values.size()) return;
				const int v = values[i];
				if (v == -2) {
					// 下拉弹层自己会收回；排到当前事件之后再开输入卡片。
					// 用当前设置实时算显示：取消 / 输入 0 时回到最新的值，而不是建页时的旧值。
					const auto live = trailDdlState(
						Setting::get()->getCaptureTrailDepth(), values, labels);
					if (*ddlHolder) {
						SettingUi::setSelectDdlCurrent(*ddlHolder, live.first);
						SettingUi::setSelectDdlDisplay(*ddlHolder, live.second);
					}
					auto weak = this->getWeakThis();
					if (auto* app = Ling::App::get()) {
						app->dq.TryEnqueue([this, weak, ddlHolder, live, values, labels]() {
							if (!weak.lock()) return;
							showTrailDepthDialog(
								[ddlHolder, values, labels](int n) {
									if (!*ddlHolder) return;
									if (n == 0) {
										SettingUi::setSelectDdlCurrent(*ddlHolder, 0);
										SettingUi::setSelectDdlDisplay(
											*ddlHolder, Lang::get(L"setting.captureTrailNone"));
									}
									else if (n < 0) {
										SettingUi::setSelectDdlCurrent(*ddlHolder, 5);
										SettingUi::setSelectDdlDisplay(
											*ddlHolder, Lang::get(L"setting.captureTrailUnlimited"));
									}
									else {
										// 输入的正好是已有档位（3 / 5 / 10）时直接选中该选项，
										// 不要落成「自定义」。
										int preset = -1;
										for (size_t k = 0; k < values.size(); ++k) {
											if (values[k] == n) { preset = static_cast<int>(k); break; }
										}
										if (preset >= 0) {
											SettingUi::setSelectDdlCurrent(*ddlHolder, preset);
											SettingUi::setSelectDdlDisplay(*ddlHolder, labels[preset]);
										}
										else {
											SettingUi::setSelectDdlCurrent(*ddlHolder, -1);
											SettingUi::setSelectDdlDisplay(
												*ddlHolder, std::to_wstring(n) + L" 张");
										}
									}
								},
								[ddlHolder, live]() {
									if (*ddlHolder) {
										SettingUi::setSelectDdlCurrent(*ddlHolder, live.first);
										SettingUi::setSelectDdlDisplay(*ddlHolder, live.second);
									}
								});
						});
					}
					return;
				}
				Setting::get()->setCaptureTrailDepth(v);
				this->syncRestoreState();
			}, false, {}, display);
		*ddlHolder = ddl;
		ddl->setWidth(SettingTheme::dropdownWidth);
		ddl->setFlexShrink(0.f);
		// 截图回溯占左栏；有功能演示插件时，右栏直接放【功能演示】开关，构成同一行两栏。
		if (FeatureDemo::pluginAvailable()) {
			auto rDemo = SettingUi::optionRow(halfCol(rowTrail, true), L"功能演示", L"", true,
				SettingUi::kToggleH, L"打开后在全局热键中设置“功能演示”；演示期间用热键启动的截图（含长截图）、录屏与演示画布只模拟界面，不产生实际输出；贴图、快捷浮窗、图片编辑器等独立功能照常真实执行。");
			rDemo.row->setMarginBottom(0.f);
			auto* sw = rDemo.ctrlBox->makeChild<Ling::Button>();
			SettingUi::styleToggle(sw, Setting::get()->getFeatureDemoEnabled());
			sw->onClick.add([this, sw](Ling::Button*) {
				const bool next = !Setting::get()->getFeatureDemoEnabled();
				FeatureDemo::setEnabled(next);
				SettingUi::styleToggle(sw, next);
				this->syncRestoreState();
			});
		}
	}
}
