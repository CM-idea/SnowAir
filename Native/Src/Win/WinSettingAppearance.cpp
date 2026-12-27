#include "pch.h"
#include <algorithm>
#include <cmath>
#include <fstream>
#include "../Lang.h"
#include "../Tool/DesignKeys.h"
#include "../Setting.h"
#include "WinSetting.h"
#include "WinSettingAppearance.h"
#include "WinCap.h"
#include "WinPin.h"                 // 贴图边框改完立即推给已开着的贴图
#include "ClipPin.h"                // 贴屏卡片同理（「显示边框」走的是同一套贴图边框样式）
#include "WinImageEdit.h"           // 软件主题切换时让已打开的图片编辑器立即跟随
#include "WinClipboard.h"           // 软件主题切换时让已打开的剪切板浮窗立即跟随
#include "SettingTheme.h"
#include "../Plugin/PluginHost.h"
#include "../Ocr/PluginPaths.h"
#include "SettingWidgets.h"
#include "../Tool/IconCodes.h"
#include "../Tool/ToolbarTheme.h"   // 预览条镜像实际工具栏用的同一套常量
#include "../Tool/ToolInitialDefs.h"  // 初始属性默认形态表（设置页 / 预览条 / 工具栏共用）
#include "../Tool/ToolIconCompose.h"   // 复合图标（马赛克切模糊时叠两层）
#include "../Tip.h"                  // chip 悬停文字（系统 tooltip）
#include "../TrayIcon.h"             // 托盘图标样式（预览上色 / 应用）
#include <commdlg.h>
#include <shobjidl.h>

namespace {
	// 延迟销毁弹层：popup 常在宿主 onMouseDown 事件订阅回调 / 全局鼠标钩子回调中被关闭
	// （点击浮层外部、或点击触发按钮切换当前下拉）。若在这里同步 reset()，会在事件/钩子回调
	// 中途触发 Popup 析构 → UnhookWindowsHookEx + DestroyWindow + host->onMouseDown.remove(当前 token)，
	// 使 winrt::event 订阅列表迭代器失效并造成 Win32 重入，表现为 UI 线程未响应、多次重复后崩溃。
	// 把所有权移入 pending 推迟到调度队列再真正析构，避开事件迭代期间的自我销毁。
	void deferPopupReset(std::unique_ptr<SettingUi::Popup>& popup)
	{
		if (!popup) return;
		if (auto* app = Ling::App::get()) {
			auto pending = std::make_shared<std::unique_ptr<SettingUi::Popup>>();
			*pending = std::move(popup);
			app->dq.TryEnqueue([pending]() { pending->reset(); });
		} else {
			popup.reset();   // 无调度队列时兜底：同步析构（正常路径不会走到）
		}
	}
	bool tbIsSplitId(const std::wstring& id) { return id.rfind(L"split", 0) == 0; }
	void tbVecErase(std::vector<std::wstring>& v, const std::wstring& id)
	{
		for (auto it = v.begin(); it != v.end();) {
			if (*it == id) it = v.erase(it); else ++it;
		}
	}
	bool tbVecHas(const std::vector<std::wstring>& v, const std::wstring& id)
	{
		for (auto& s : v) if (s == id) return true;
		return false;
	}
	// 隐藏区固定格式：split-extra 模板在首位 + 其余工具（不含分隔符）
	std::vector<std::wstring> tbNormalizeInactive(std::vector<std::wstring> list)
	{
		std::vector<std::wstring> tools;
		for (auto& id : list) if (!tbIsSplitId(id)) tools.push_back(id);
		std::vector<std::wstring> out{ L"split-extra" };
		for (auto& t : tools) out.push_back(t);
		return out;
	}
	uint32_t tbSlotColor(const ToolbarStore::Colors& c, int slot)
	{
		// 5 个色槽：背景 / 停悬 / 图标 / 选中 / 框选（原先的"停悬图标"已并入"图标"）
		switch (slot) {
		case 0: return c.primary;
		case 1: return c.hover;
		case 2: return c.icon;
		case 3: return c.accent;
		case 4: return c.selection;
		}
		return 0;
	}

	// 轻雪晾衣架「显示位置」的屏幕清单：按虚拟桌面坐标从左到右、从上到下排序。
	// 下拉里的「屏幕 N」与插件端用同一套排序编号（rack.display_screen：-1 跟随鼠标，0..N-1 指定屏幕）。
	std::vector<HMONITOR> rackMonitorHandles()
	{
		struct Entry { HMONITOR handle; RECT rect; };
		std::vector<Entry> entries;
		EnumDisplayMonitors(nullptr, nullptr,
			[](HMONITOR monitor, HDC, LPRECT, LPARAM lParam) -> BOOL {
				auto* list = reinterpret_cast<std::vector<Entry>*>(lParam);
				MONITORINFO info{};
				info.cbSize = sizeof(info);
				if (GetMonitorInfoW(monitor, &info)) list->push_back({ monitor, info.rcMonitor });
				return TRUE;
			}, reinterpret_cast<LPARAM>(&entries));
		std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
			if (a.rect.left != b.rect.left) return a.rect.left < b.rect.left;
			if (a.rect.top != b.rect.top) return a.rect.top < b.rect.top;
			if (a.rect.right != b.rect.right) return a.rect.right < b.rect.right;
			return a.rect.bottom < b.rect.bottom;
		});
		std::vector<HMONITOR> out;
		out.reserve(entries.size());
		for (const auto& entry : entries) out.push_back(entry.handle);
		return out;
	}

	// 晾衣架的预览图（theme_0..3.png）新版编在 rack.dll 的 RCDATA 资源里；旧版
	// （如 0.1.15）还没有这些资源，图片仍放在 rack/assets/theme_i.png。两条路都要兼容：
	// Ling::ImageBox 只接受文件路径，所以新版资源按需写一份到缓存目录再加载，旧版直接读原图。
	std::wstring rackThemePreviewPath(int idx)
	{
		wchar_t name[32]{};
		swprintf_s(name, L"theme_%d.png", idx);
		const auto dll = PluginPaths::root() / L"rack" / L"rack.dll";
		HMODULE module = GetModuleHandleW(dll.c_str());
		const bool temporary = module == nullptr;
		if (!module) module = LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE);
		if (!module) return {};
		const HRSRC resource = FindResourceW(module, MAKEINTRESOURCEW(1020 + idx), RT_RCDATA);
		const DWORD size = resource ? SizeofResource(module, resource) : 0;
		const HGLOBAL loaded = resource ? LoadResource(module, resource) : nullptr;
		const void* data = loaded ? LockResource(loaded) : nullptr;
		std::wstring out;
		if (data && size > 0) {
			auto* s = Setting::get();
			if (s) {
				std::error_code ec;
				const auto dir = s->getCacheRoot() / L"RackThemePreview";
				std::filesystem::create_directories(dir, ec);
				const auto file = dir / name;
				if (!ec) {
					std::ofstream f(file, std::ios::binary | std::ios::trunc);
					if (f) {
						f.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
						if (f.good()) out = file.wstring();
					}
				}
			}
		}
		if (temporary) FreeLibrary(module);
		if (out.empty()) {
			// 兼容没有内置预览图的旧版插件：它仍把 theme_i.png 随包放在 assets 目录里。
			std::error_code ec;
			const auto legacy = PluginPaths::root() / L"rack" / L"assets" / name;
			if (std::filesystem::is_regular_file(legacy, ec)) out = legacy.wstring();
		}
		return out;
	}
}

WinSettingAppearance::WinSettingAppearance(Ling::WinBase* parent) :Ling::Node(parent)
{
    // 悬停文字（系统 tooltip，需要 hwnd）。必须在构建各 Tab 之前建好：
    // tbBuildTheme 在构建期就会给自定义色块 bind，若此刻 tbTip_ 还是空，bind 被跳过 → 色块永远没有提示。
    tbTip_ = std::make_unique<Tip>(win);
    // 子 Tab：工具栏外观 / 软件外观；安装「轻雪晾衣架」组件后追加轻雪晾衣架
    //（分段胶囊滑动 + 右侧横排「恢复默认/预览效果」）
    rackAvailable = PluginHost::instance().rackInstalled();
    auto tabRow = makeChild<Ling::Node>();
    tabRow->setFlexDirection(Ling::FlexDirection::Row);
    tabRow->setWidthPercent(100.f);
    tabRow->setAlignItems(Ling::Align::Center);
    tabRow->setMarginBottom(SettingTheme::blockGap);
    buildSegTabs(tabRow);
    // 胶囊自适应宽度 + 中间弹性空白，把右侧「恢复默认/预览效果」推到最右
    auto* spacer = tabRow->makeChild<Ling::Node>();
    spacer->setFlexGrow(1.f);
    spacer->setFlexShrink(1.f);
    buildTabActions(tabRow);
    tabHost = makeChild<Ling::Node>();
    tabHost->setFlexGrow(1.f);
    tabHost->setWidthPercent(100.f);
    tabHost->setPositionType(Ling::Position::Relative);

    tabs[0] = tabHost->makeChild<Ling::Node>();
    tabs[0]->setFlexGrow(1.f); tabs[0]->setWidthPercent(100.f);
    tabs[1] = tabHost->makeChild<Ling::Node>();
    tabs[1]->setFlexGrow(1.f); tabs[1]->setWidthPercent(100.f);
    if (rackAvailable) {
        tabs[2] = tabHost->makeChild<Ling::Node>();
        tabs[2]->setFlexGrow(1.f); tabs[2]->setWidthPercent(100.f);
    }
    buildToolbarTab(tabs[0]);
    buildAppTab(tabs[1]);
    if (rackAvailable && tabs[2]) buildRackTab(tabs[2]);
    showTab(0);
    // 内容区只有外层 content 提供底部留白：清掉各 tab 末尾元素的 marginBottom，使底部与左右一致。
    SettingUi::trimTrailingGap(tabs[0]);
    SettingUi::trimTrailingGap(tabs[1]);
    if (tabs[2]) SettingUi::trimTrailingGap(tabs[2]);

    // 拖拽幽灵：绝对定位浮块（不占布局），跟手显示被拖的图标；随本页一起销毁
    tbGhost = makeChild<Ling::Node>();
    tbGhost->setPositionType(Ling::Position::Absolute);
    tbGhost->setSize(36.f, 36.f);
    tbGhost->setBg(SettingTheme::cardBg);
    tbGhost->setBorder(1.f, SettingTheme::border);
    tbGhost->setBorderRadius(SettingTheme::radiusSm);
    tbGhost->setFlexDirection(Ling::FlexDirection::Row);
    tbGhost->setAlignItems(Ling::Align::Center);
    tbGhost->setJustifyContent(Ling::Justify::Center);
    tbGhostIcon = tbGhost->makeChild<Ling::Label>();
    tbGhostIcon->setFontFamily(Icon::Family);
    tbGhostIcon->setFontSize(Icon::SizeSm);
    tbGhostIcon->setColor(SettingTheme::textPrimary);
    tbGhost->hide();
    // chip 右上角红叉（页级共享、绝对定位）：放在 tabs 之后创建 → 初始即在最上层
    tbChipClose = makeChild<Ling::Button>();
    tbChipClose->setPositionType(Ling::Position::Absolute);
    tbChipClose->setSize(14.f, 14.f);
    tbChipClose->setBorderRadius(SettingTheme::radiusFull);
    tbChipClose->setBg(0xFF383CFF);
    tbChipClose->setHoverBg(0xFF383CFF);
    // 用图标字库的"取消/叉"字形（图标字形在 em 框里居中，比 UI 字体的 × 更居中）
    tbChipClose->setText(Icon::Cancel);
    tbChipClose->setFontFamily(Icon::Family);
    tbChipClose->setFontSize(9.f);
    tbChipClose->setColor(0xFFFFFFFF);
    tbChipClose->setHoverColor(0xFFFFFFFF);
    tbChipClose->setFlexDirection(Ling::FlexDirection::Row);
    tbChipClose->setJustifyContent(Ling::Justify::Center);
    tbChipClose->setAlignItems(Ling::Align::Center);
    tbChipClose->onClick.add([this](Ling::Button*) {
        if (tbChipCloseId.empty() || tbLocked(tbChipCloseId)) return;
        // 复用拖拽的"移到隐藏区"逻辑：把该工具挪出去
        tbDragId = tbChipCloseId;
        tbDragFrom = 0;
        tbDragTo = 1;
        tbDropIndex = (int)tbActive.size();
        tbHideChipClose();
        tbDrop();
        });
    // 鼠标挪到叉自己身上时（它有一半在图标外，chip 会先报 onLeave）保持显示
    tbChipClose->onEnter.add([this](Ling::Button*) { if (tbChipClose) tbChipClose->setVisible(true); });
    tbChipClose->onLeave.add([this](Ling::Button*) { this->tbHideChipClose(); });
    tbChipClose->setVisible(false);

    auto weakThis = getWeakThis();
    win->onDestroy.add([this, weakThis]() {
        if (!weakThis.lock()) return;
        this->hideSelectBox();
        });

    // 初始属性：形态"拖拽替换"（按住右侧其他形态，拖到左侧选中项上松手）
    tbInitDownTok = win->onMouseDown.add([this](POINT pos, bool right) {
        if (!right) tbInitDragDown(pos);
        });
    tbInitMoveTok = win->onMouseMove.add([this](POINT pos) { tbInitDragMove(pos); });
    tbInitUpTok = win->onMouseUp.add([this](POINT pos, bool right) {
        if (!right) tbInitDragUp(pos);
        });
    // 显隐 / 拖拽排序：chip 命中检测（按下即检测，拖拽/点击在 move/up 阶段分流）
    tbDownTok = win->onMouseDown.add([this, weakThis](POINT pos, bool right) {
        if (!weakThis.lock()) return;
        this->tbOnDown(pos, right);
        });
}

WinSettingAppearance::~WinSettingAppearance()
{
    SettingUi::closeColorPicker(win);
    PluginHost::instance().setRackPreview(false);
    selectPopup.reset();
    tbKindPopup.reset();
    win->onMouseDown.remove(tbInitDownTok);
    win->onMouseMove.remove(tbInitMoveTok);
    win->onMouseUp.remove(tbInitUpTok);
    win->onMouseDown.remove(tbDownTok);
    win->onMouseMove.remove(tbMoveTok);
    win->onMouseUp.remove(tbUpTok);
}

void WinSettingAppearance::buildTabActions(Ling::Node* row)
{
    // 与子 Tab 同行的右侧操作：初始属性 / 预览效果 / 恢复默认（方形图标按钮）
    auto mkOutline = [](Ling::Node* p, const std::wstring& text) {
        auto* b = p->makeChild<Ling::Button>();
        b->setText(text);
        b->setHeight(32.f);
        b->setPadding(12.f, 0, 12.f, 0);
        b->setBorderRadius(SettingTheme::radiusSm);
        b->setBorder(1.f, SettingTheme::input);
        b->setBg(SettingTheme::cardBg);
        b->setColor(SettingTheme::textPrimary);
        b->setHoverBg(SettingTheme::outlineHoverBg);
        b->setHoverColor(SettingTheme::textPrimary);
        b->setFlexDirection(Ling::FlexDirection::Row);
        b->setJustifyContent(Ling::Justify::Center);
        b->setAlignItems(Ling::Align::Center);
        b->setMarginLeft(8.f);
        return b;
        };
    tbInitialBtn = mkOutline(row, Lang::get(L"setting.tbInitial"));
    tbInitialBtn->onClick.add([this](Ling::Button*) { this->tbToggleInitialEditor(); });
    tbInitialBtn->hide();   // 只在「工具栏外观」子页显示
    tbPreviewBtn = mkOutline(row, Lang::get(L"setting.tbPreview"));
    tbPreviewBtn->onClick.add([this](Ling::Button*) { this->tbTogglePreview(); });
    tbRestoreBtn = SettingUi::btnIconOutline(row, Icon::Reset,
        [this]() { this->tbRestoreDefaults(); }, Lang::get(L"setting.tbRestore"));
    tbRestoreBtn->setMarginLeft(8.f);
}

// 「初始属性 / 预览效果 / 恢复默认」三按钮的选中态（停悬背景常驻）
void WinSettingAppearance::tbRefreshActionState()
{
    const uint32_t selBg = SettingTheme::isDark() ? SettingTheme::primary : SettingTheme::border;   // #E5E5E5
    // 选中底是浅灰：深色主题下文字必须转深色，否则白字压在浅灰上几乎看不见
    const uint32_t selFg = SettingTheme::isDark() ? SettingTheme::primaryForeground : SettingTheme::textPrimary;
    auto apply = [selBg, selFg](Ling::Button* b, bool on) {
        if (!b) return;
        if (on) {
            // 选中态是浅灰实心胶囊：去掉 1px 描边。深色主题下深描边压在浅底圆角上
            // 会露出一圈深色毛边（描边与背景各自抗锯齿），去掉后只剩填充的圆角裁剪
            b->setBorder(0.f, 0);
            b->setBg(selBg);
            b->setHoverBg(selBg);
            b->setColor(selFg);
            b->setHoverColor(selFg);
        }
        else {
            b->setBorder(1.f, SettingTheme::input);
            b->setBg(SettingTheme::cardBg);
            b->setHoverBg(SettingTheme::outlineHoverBg);
            b->setColor(SettingTheme::textPrimary);
            b->setHoverColor(SettingTheme::textPrimary);
        }
        };
    apply(tbInitialBtn, tbInitialOpen);
    apply(tbPreviewBtn, tbPreviewShown);
}


void WinSettingAppearance::showTab(int index)
{
    if (index < 0 || index > 2) return;
    // 未安装晾衣架组件时不存在 Tab2，兜底回到工具栏外观
    if (index == 2 && (!rackAvailable || !tabs[2])) index = 0;
    PluginHost::instance().setRackPreview(index == 2);
    tabIndex = index;
    // 同步胶囊选中态（不触发 onChange，避免点击后递归）
    segHighlight(index);
    // 「预览效果」只属于工具栏外观页：切到软件外观或晾衣架时隐藏
    if (tbPreviewBtn) {
        if (index == 0) tbPreviewBtn->show(); else tbPreviewBtn->hide();
    }
    if (tbInitialBtn) {
        if (index == 0) tbInitialBtn->show();
        else {
            tbInitialBtn->hide();
            // 离开工具栏页时收起编辑器，回来保持收起状态
            if (tbInitialOpen) {
                tbInitialOpen = false;
                if (tbInitialWrap) tbInitialWrap->hide();
                if (tbActiveCard) tbActiveCard->show();
                if (tbInactiveCard) tbInactiveCard->show();
            }
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (!tabs[i]) continue;
        if (i == index) tabs[i]->show(); else tabs[i]->hide();
    }
    // 「恢复默认」的可用态跟随当前子页
    tbRefreshRestore();
    tbRefreshActionState();
}

// 顶部分段胶囊：保留现有「选中 primary 黑底白字 / 未选中透明黑字 + hover 高亮」样式，
// Tab0 为「标题 + ▾下拉」组合，用于切换工具栏类型；安装晾衣架组件后追加独立胶囊。
void WinSettingAppearance::buildSegTabs(Ling::Node* row)
{
    auto* track = row->makeChild<Ling::Node>();
    track->setFlexDirection(Ling::FlexDirection::Row);
    track->setHeight(SettingTheme::ctrlH);
    track->setBorderRadius(SettingTheme::radiusLg);
    track->setBg(SettingTheme::secondary);

    // Tab0：胶囊容器（标题按钮 + ▾按钮），整体按胶囊样式绘制，选中态由 segHighlight 画 primary 底
    seg0Box = track->makeChild<Ling::Node>();
    seg0Box->setHeight(SettingTheme::ctrlH);
    seg0Box->setBorderRadius(SettingTheme::radiusLg);
    seg0Box->setFlexDirection(Ling::FlexDirection::Row);
    seg0Box->setAlignItems(Ling::Align::Center);
    seg0Box->setJustifyContent(Ling::Justify::Center);
    seg0Box->setBg(0);   // 未选中：透明，露出轨道 secondary

    // Tab0 整条 = 一个按钮（标题 + ▾）：左 12 文字留白 / 右 8 箭头外距，
    // 配合箭头 marginLeft 8 → 箭头左右各 8，间距一致。
    seg0TitleBtn = seg0Box->makeChild<Ling::Button>();
    seg0TitleBtn->setHeight(SettingTheme::ctrlH);
    seg0TitleBtn->setPadding(12.f, 0, 8.f, 0);
    seg0TitleBtn->setBorderRadius(SettingTheme::radiusLg);
    seg0TitleBtn->setFlexDirection(Ling::FlexDirection::Row);
    seg0TitleBtn->setJustifyContent(Ling::Justify::Center);
    seg0TitleBtn->setAlignItems(Ling::Align::Center);
    // 整条都是下拉触发：已是当前页 → 弹类型菜单；否则先切到该页
    seg0TitleBtn->onClick.add([this](Ling::Button*) {
        if (tabIndex == 0) this->tbShowKindMenu();
        else this->showTab(0);
    });
    // ▾ 图标：按钮内的一个 Label（不单独成按钮），左右各留 8px
    seg0Arrow = seg0TitleBtn->makeChild<Ling::Label>();
    seg0Arrow->setText(Icon::Dropdown);
    seg0Arrow->setFontFamily(Icon::Family);
    seg0Arrow->setFontSize(Icon::DropSize);
    seg0Arrow->setMarginLeft(8.f);
    seg0Arrow->setFlexShrink(0.f);

    // Tab1：软件外观；Tab2：轻雪晾衣架（仅安装组件时创建）
    auto makeSeg = [&](const std::wstring& text) -> Ling::Button* {
        auto* b = track->makeChild<Ling::Button>();
        b->setText(text);
        b->setHeight(SettingTheme::ctrlH);
        b->setPadding(SettingTheme::sp4, 0, SettingTheme::sp4, 0);
        b->setFontSize(SettingTheme::fontBase);
        b->setBorderRadius(SettingTheme::radiusLg);
        b->setFlexDirection(Ling::FlexDirection::Row);
        b->setJustifyContent(Ling::Justify::Center);
        b->setAlignItems(Ling::Align::Center);
        return b;
    };
    segBtn1 = makeSeg(Lang::get(L"setting.appTab"));
    segBtn1->onClick.add([this](Ling::Button*) { this->showTab(1); });
    if (rackAvailable) {
        segRackBtn = makeSeg(Lang::get(L"setting.rackNav"));
        segRackBtn->onClick.add([this](Ling::Button*) { this->showTab(2); });
    }

    tbUpdateKindTitle();
    segHighlight(0);
}

void WinSettingAppearance::segHighlight(int index)
{
    if (index < 0 || index > 2) index = 0;
    // Tab0 胶囊容器：整块画 primary 底（选中）或透明（未选中）
    if (seg0Box) {
        bool on = (index == 0);
        seg0Box->setBg(on ? SettingTheme::primary : 0);
        if (seg0TitleBtn) {
            seg0TitleBtn->setBorder(0.f, 0);
            seg0TitleBtn->setBg(0);
            seg0TitleBtn->setHoverBg(on ? SettingTheme::primary : SettingTheme::accent);
            seg0TitleBtn->setColor(on ? SettingTheme::primaryForeground : SettingTheme::textPrimary);
            seg0TitleBtn->setHoverColor(on ? SettingTheme::primaryForeground : SettingTheme::textPrimary);
        }
        // ▾ 图标跟随选中态取色（选中=深色上的浅字，未选中=次级灰）
        if (seg0Arrow) {
            seg0Arrow->setColor(on ? SettingTheme::primaryForeground : SettingTheme::textMuted);
        }
    }
    // Tab1 / Tab2 独立胶囊按钮
    auto styleBtn = [](Ling::Button* btn, bool on) {
        if (!btn) return;
        btn->setBorder(0.f, 0);
        if (on) {
            btn->setBg(SettingTheme::primary);
            btn->setHoverBg(SettingTheme::primary);
            btn->setColor(SettingTheme::primaryForeground);
            btn->setHoverColor(SettingTheme::primaryForeground);
        } else {
            btn->setBg(0);
            btn->setHoverBg(SettingTheme::accent);
            btn->setColor(SettingTheme::textPrimary);
            btn->setHoverColor(SettingTheme::textPrimary);
        }
    };
    styleBtn(segBtn1, index == 1);
    styleBtn(segRackBtn, index == 2);
}

// 刷新 Tab0 标题：××工具栏外观（× = 当前工具栏类型）
void WinSettingAppearance::tbUpdateKindTitle()
{
    if (!seg0TitleBtn) return;
    std::wstring key = L"setting.tbKind" + std::to_wstring(tbKind);
    seg0TitleBtn->setText(Lang::get(key) + Lang::get(L"setting.tbKindAppend"));
}

// Tab0 ▾ 下拉：弹出工具栏类型菜单，选中后切换编辑区内容并刷新标题（不切换 Tab）
void WinSettingAppearance::tbShowKindMenu()
{
    if (tbKindPopup) { deferPopupReset(tbKindPopup); return; }   // 已打开则切换为关闭
    SettingUi::closePopup(win);
    std::vector<std::wstring> options = {
        Lang::get(L"setting.tbKind0"), Lang::get(L"setting.tbKind1"),
        Lang::get(L"setting.tbKind2"), Lang::get(L"setting.tbKind3")
    };
    const float itemH = 32.f;
    const float itemGap = 4.f;   // 选项之间 4px 间距
    const float itemN = (float)options.size();
    const float totalH = std::min(280.f, itemH * itemN + itemGap * std::max(0.f, itemN - 1.f) + 8.f);
    // 下拉宽度 = 导航胶囊宽度（与触发条等宽）
    float pw = SettingTheme::dropdownWidth;
    if (seg0TitleBtn && seg0TitleBtn->w > 0.f && win->dpi > 0.f) pw = seg0TitleBtn->w / win->dpi;
    // 与设置页其它下拉统一：1px 描边改用「外环 + 内底」两层实心圆角块叠出
    // （圆角节点直接 setBorder 会让描边外沿与圆角 clip 二次抗锯齿，四角糊出灰噪点）。
    // 窗口四周各多留 edge 个逻辑像素当外环，面板内容随之内缩。
    const float edge = (win->dpi > 0.f) ? 1.f / win->dpi : 1.f;
    tbKindPopup = std::make_unique<SettingUi::Popup>(win, pw + edge * 2.f, totalH + edge * 2.f);
    auto* box = tbKindPopup->box();
    box->setBg(SettingTheme::border);   // 外壳填描边色：内底内缩后露出一圈 1px 外环
    box->setBorder(0.f, 0);
    box->setBorderRadius(SettingTheme::radiusCtl);
    box->setPadding(edge, edge, edge, edge);

    auto* panel = box->makeChild<Ling::Node>();   // 内底：浮层真正的底色与圆角
    panel->setWidthPercent(100.f);
    panel->setBg(SettingTheme::popover);
    panel->setBorderRadius(SettingTheme::radiusCtl - edge);
    panel->setFlexDirection(Ling::FlexDirection::Column);
    panel->setFlexShrink(1.f);
    panel->setPadding(4.f, 4.f, 4.f, 4.f);
    auto weakThis = getWeakThis();
    for (int i = 0; i < (int)options.size(); i++) {
        auto* item = panel->makeChild<Ling::Button>();
        item->setText(options[i]);
        item->setHeight(itemH);
        item->setWidthPercent(100.f);
        item->setFlexDirection(Ling::FlexDirection::Row);
        item->setJustifyContent(Ling::Justify::Start);
        item->setAlignItems(Ling::Align::Center);
        item->setPadding(8.f, 0, 8.f, 0);
        item->setBorderRadius(SettingTheme::radiusInner);   // 内层小框：与外框(8)同心
        if (i + 1 < (int)options.size()) item->setMarginBottom(itemGap);
        bool isCurrent = (i == tbKind);
        // 当前项与悬停项同底色、文字恒为浮层文字色 → 悬停不产生任何变化。
        item->setColor(SettingTheme::popupFg);
        item->setHoverColor(SettingTheme::popupFg);
        item->setBg(isCurrent ? SettingTheme::popupSelBg : 0);
        item->setHoverBg(SettingTheme::popupSelBg);
        int idx = i;
        item->onClick.add([this, weakThis, idx](Ling::Button*) {
            if (!weakThis.lock()) return;
            this->tbSetKind(idx);
            this->tbUpdateKindTitle();
            if (this->tbKindPopup) this->tbKindPopup.reset();
        });
    }
    // 菜单左对齐胶囊整体（标题按钮贴胶囊左侧），避免跟随最右 ▾ 按钮导致偏右。
    // 锚定与触发都是整条胶囊：全局钩子在"点击触发按钮时"不当作外部点击先关闭，
    // 收起/展开交给按钮 onClick 自己切换（与其它下拉一致）。
    tbKindPopup->setAnchor(seg0TitleBtn);
    tbKindPopup->setTrigger(seg0TitleBtn);
    tbKindPopup->onDismiss = [this]() { deferPopupReset(this->tbKindPopup); };
    // 延迟 open：本回调运行在宿主 onMouseDown 派发循环内，推迟到调度队列避免增删订阅崩溃。
    auto* app = Ling::App::get();
    if (app) {
        auto* popup = tbKindPopup.get();
        app->dq.TryEnqueue([popup]() { popup->open(); });
    } else {
        tbKindPopup->open();
    }
}

void WinSettingAppearance::buildToolbarTab(Ling::Node* host)
{
    // 工具栏外观：类型切换 / 预览 / 初始属性 / 显隐拖拽排序 / 主题色板
    host->setFlexDirection(Ling::FlexDirection::Column);
    tbScroller = host->makeChild<Ling::ScrollerBox>();
    tbScroller->setFlexGrow(1.f);
    tbScroller->setWidthPercent(100.f);
    tbScroller->setScrollBarVisible(false);
    Ling::Node* content = tbScroller;

    // 预览条（与「初始属性」互斥，默认收起）：与「初始属性」里那条工具栏共用同一套 ToolbarTheme
    tbPreviewWrap = content->makeChild<Ling::Node>();
    tbPreviewWrap->setWidthPercent(100.f);
    tbPreviewWrap->setAlignItems(Ling::Align::FlexStart);   // 预览条按内容自适应宽度，不拉满
    tbPreviewWrap->hide();

    // 初始属性编辑器（默认收起，点顶部「初始属性」展开）
    tbInitialWrap = content->makeChild<Ling::Node>();
    tbInitialWrap->setWidthPercent(100.f);
    tbInitialWrap->setFlexDirection(Ling::FlexDirection::Column);
    tbInitialWrap->hide();
    // 内容懒构建：点「初始属性」第一次展开时才创建

    // 显示区（无标题，仅卡片分区；内容区统一不描边）
    tbActiveCard = SettingUi::card(content);
    tbActiveCard->setBorderRadius(SettingTheme::radiusRow);
    tbActiveBox = tbActiveCard->makeChild<Ling::Node>();
    tbActiveBox->setFlexDirection(Ling::FlexDirection::Row);
    tbActiveBox->setFlexWrap(Ling::Wrap::Wrap);
    tbActiveBox->setAlignItems(Ling::Align::Center);

    // 隐藏区（无标题；空时由 tbBuildChips 追加居中的预留提示文字；不描边）
    tbInactiveCard = SettingUi::card(content);
    tbInactiveCard->setBorderRadius(SettingTheme::radiusRow);
    tbInactiveBox = tbInactiveCard->makeChild<Ling::Node>();
    tbInactiveBox->setFlexDirection(Ling::FlexDirection::Row);
    tbInactiveBox->setFlexWrap(Ling::Wrap::Wrap);
    tbInactiveBox->setAlignItems(Ling::Align::Center);

    // 主题色板
    tbBuildTheme(content);

    // 初始数据（当前工具栏类型）
    auto st = ToolbarStore::loadLayout(tbKind);
    tbActive = st.active;
    tbInactive = st.inactive;
    tbRebuildZones();
}

void WinSettingAppearance::buildRackTab(Ling::Node* host)
{
    host->setFlexDirection(Ling::FlexDirection::Column);

    SettingUi::groupLabel(host, Lang::get(L"setting.rackThemeGroup"));
    static const wchar_t* kNames[4] = {
        L"setting.rackTheme0", L"setting.rackTheme1",
        L"setting.rackTheme2", L"setting.rackTheme3"
    };
    auto* themeGrid = SettingUi::grid2(host);
    std::array<Ling::Node*, 4> themeCells{};
    for (int idx = 0; idx < 4; ++idx) {
        auto* cell = themeGrid->makeChild<Ling::Button>();
        themeCells[idx] = cell;
        cell->setText(L"");
        cell->setWidthPercent(100.f);
        cell->setFlexDirection(Ling::FlexDirection::Row);
        cell->setAlignItems(Ling::Align::Center);
        cell->setJustifyContent(Ling::Justify::Start);
        cell->setBg(SettingTheme::card);
        cell->setHoverBg(SettingTheme::card);
        cell->setBorder(1.f, SettingTheme::border);
        cell->setBorderRadius(SettingTheme::radiusRow);
        cell->setPadding(SettingTheme::sp2, 0, SettingTheme::sp4, 0);
        cell->onClick.add([this, idx](Ling::Button*) { this->setRackTheme(idx); });

        auto* preview = cell->makeChild<Ling::ImageBox>();
        preview->setSize(116.f, 52.f);
        preview->setFlexShrink(0.f);
        preview->setMarginRight(SettingTheme::sp3);
        preview->setBorderRadius(0.f);
        const std::wstring previewPath = rackThemePreviewPath(idx);
        if (!previewPath.empty()) preview->loadImg(previewPath, 232.f * win->dpi, 104.f * win->dpi);

        auto* name = cell->makeChild<Ling::Label>();
        name->setText(Lang::get(kNames[idx]));
        name->setFontSize(SettingTheme::fontBase);
        name->setColor(SettingTheme::textPrimary);
        name->setFlexGrow(1.f);
        name->setFlexShrink(1.f);

        auto* radio = cell->makeChild<Ling::Button>();
        radio->setSize(16.f, 16.f);
        radio->setBorderRadius(SettingTheme::radiusFull);
        radio->setBorderWidth(0.f);
        radio->setBg(SettingTheme::input);
        radio->setHoverBg(SettingTheme::input);
        radio->setAlignItems(Ling::Align::Center);
        radio->setJustifyContent(Ling::Justify::Center);
        radio->setFlexShrink(0.f);
        radio->setMarginLeft(SettingTheme::sp3);
        auto* hole = radio->makeChild<Ling::Node>();
        hole->setSize(12.f, 12.f);
        hole->setBorderRadius(SettingTheme::radiusFull);
        hole->setBg(SettingTheme::card);
        hole->setAlignItems(Ling::Align::Center);
        hole->setJustifyContent(Ling::Justify::Center);
        hole->setFlexShrink(0.f);
        auto* dot = hole->makeChild<Ling::Node>();
        dot->setSize(6.f, 6.f);
        dot->setBorderRadius(SettingTheme::radiusFull);
        dot->setBg(0);
        dot->setFlexShrink(0.f);
        rackThemeRadios[idx] = radio;
        rackThemeDots[idx] = dot;
        radio->onClick.add([this, idx](Ling::Button*) { this->setRackTheme(idx); });
    }
    SettingUi::grid2Cells(themeGrid);
    for (auto* cell : themeCells) {
        if (cell) cell->setHeight(72.f);
    }
    styleRackThemeButtons();

    SettingUi::groupLabel(host, Lang::get(L"setting.rackCollectGroup"));
    /* 这里的顺序就是设置页里的顺序（双栏，每两个一行）：
       截图自动上绳 / 快速贴屏上绳 / 隐藏信封 / 隐藏篮子 / 显示方式 / 衣架尺寸 / 显示位置 / 卡片数量。 */
    auto* optionGrid = SettingUi::grid2(host);
    auto* s = Setting::get();
    SettingUi::toggleRow(optionGrid, Lang::get(L"setting.rackAutoCapture"),
        s->getRackFlag(L"rack.auto_capture", true),
        [](bool on) {
            Setting::get()->setRackFlag(L"rack.auto_capture", on);
            PluginHost::instance().onSettingChanged(L"rack.auto_capture");
        }, true);
    SettingUi::toggleRow(optionGrid, Lang::get(L"setting.rackQuickPinHang"),
        s->getRackFlag(L"rack.quick_pin_hang", false),
        [](bool on) {
            Setting::get()->setRackFlag(L"rack.quick_pin_hang", on);
        }, true);
    SettingUi::toggleRow(optionGrid, Lang::get(L"setting.rackHideEnvelope"),
        s->getRackFlag(L"rack.hide_envelope", false),
        [](bool on) {
            Setting::get()->setRackFlag(L"rack.hide_envelope", on);
            PluginHost::instance().onSettingChanged(L"rack.hide_envelope");
        }, true);
    SettingUi::toggleRow(optionGrid, Lang::get(L"setting.rackHideBasket"),
        s->getRackFlag(L"rack.hide_basket", false),
        [](bool on) {
            Setting::get()->setRackFlag(L"rack.hide_basket", on);
            PluginHost::instance().onSettingChanged(L"rack.hide_basket");
        }, true);

    // 收起行为与衣架尺寸：接着上面的双栏网格排。
    int displayMode = s->getRackInt(L"rack.display_mode", -1);
    if (displayMode < 0) {
        // 老版本只有「自动收回」开关：true → 悬停展开，false → 常驻显示。
        displayMode = s->getRackFlag(L"rack.auto_retract", true) ? 0 : 2;
        s->setRackInt(L"rack.display_mode", displayMode);
    }
    displayMode = std::clamp(displayMode, 0, 2);
    rackDisplayModeDdl = SettingUi::selectRow(
        optionGrid, Lang::get(L"setting.rackDisplayMode"), L"",
        { Lang::get(L"setting.rackDisplayModeHover"),
          Lang::get(L"setting.rackDisplayModeHotkey"),
          Lang::get(L"setting.rackDisplayModeAlways") },
        displayMode,
        [](int i, const std::wstring&) {
            const int mode = std::clamp(i, 0, 2);
            auto* st = Setting::get();
            st->setRackInt(L"rack.display_mode", mode);
            // 旧版插件只认这个布尔值，一并同步，升级/回退都不至于失效。
            st->setRackFlag(L"rack.auto_retract", mode == 0);
            PluginHost::instance().onSettingChanged(L"rack.display_mode");
        }, true);
    SettingUi::selectRow(optionGrid, Lang::get(L"setting.rackSize"),
        { Lang::get(L"setting.rackSizeSmall"), Lang::get(L"setting.rackSizeMedium"),
          Lang::get(L"setting.rackSizeLarge") },
        std::clamp(s->getRackInt(L"rack.size", 1), 0, 2),
        [](int i, const std::wstring&) {
            Setting::get()->setRackInt(L"rack.size", std::clamp(i, 0, 2));
            PluginHost::instance().onSettingChanged(L"rack.size");
        }, true);
    {
        // 显示位置：-1 = 跟随鼠标（默认，在指针所在屏幕展开）；0..N-1 = 指定屏幕。
        // 单屏只给「跟随鼠标」「目前的屏幕」两项；多屏按虚拟桌面坐标列出「屏幕 1..N」。
        const auto monitors = rackMonitorHandles();
        const int stored = s->getRackInt(L"rack.display_screen", -1);
        std::vector<std::wstring> labels{ Lang::get(L"setting.rackDisplayPositionFollow") };
        if (monitors.size() <= 1) {
            labels.push_back(Lang::get(L"setting.rackDisplayPositionCurrent"));
        }
        else {
            const std::wstring word = Lang::get(L"setting.rackDisplayPositionScreen");
            for (size_t i = 0; i < monitors.size(); ++i)
                labels.push_back(word + L" " + std::to_wstring(i + 1));
        }
        int current = 0;
        if (stored >= 0 && stored < (int)monitors.size()) current = stored + 1;
        rackDisplayPositionDdl = SettingUi::selectRow(optionGrid, Lang::get(L"setting.rackDisplayPosition"), L"",
            labels, current,
            [this](int i, const std::wstring&) {
                auto* st = Setting::get();
                st->setRackInt(L"rack.display_screen", i <= 0 ? -1 : i - 1);
                PluginHost::instance().onSettingChanged(L"rack.display_screen");
                this->tbRefreshRestore();
            }, true);
    }
    SettingUi::selectRow(optionGrid, Lang::get(L"setting.rackMaxMode"), L"",
        { Lang::get(L"setting.rackMaxModeAuto"),
          Lang::get(L"setting.rackMaxModeUnlimited") },
        std::clamp(s->getRackInt(L"rack.max_mode", 0), 0, 1),
        [](int i, const std::wstring&) {
            Setting::get()->setRackInt(L"rack.max_mode", std::clamp(i, 0, 1));
            PluginHost::instance().onSettingChanged(L"rack.max_mode");
        }, true);
    SettingUi::grid2Cells(optionGrid);
}

void WinSettingAppearance::setRackTheme(int theme)
{
    theme = std::clamp(theme, 0, 3);
    if (auto* s = Setting::get()) s->setRackInt(L"rack.theme", theme);
    PluginHost::instance().applyRackTheme(theme);
    styleRackThemeButtons();
    tbRefreshRestore();
}

void WinSettingAppearance::styleRackThemeButtons()
{
    constexpr uint32_t kGreen = 0x34C759FFu;
    const int current = Setting::get() ? Setting::get()->getRackInt(L"rack.theme", 0) : 0;
    for (int i = 0; i < 4; ++i) {
        auto* radio = rackThemeRadios[i];
        if (!radio) continue;
        const bool on = i == current;
        const uint32_t ring = on ? kGreen : SettingTheme::input;
        radio->setBg(ring);
        radio->setHoverBg(ring);
        if (rackThemeDots[i]) rackThemeDots[i]->setBg(on ? kGreen : 0u);
    }
}

void WinSettingAppearance::buildAppTab(Ling::Node* host)
{
    // 内容滚动容器：软件外观控件超出窗口高度时可滚动
    host->setFlexDirection(Ling::FlexDirection::Column);
    auto* sc = host->makeChild<Ling::ScrollerBox>();
    sc->setFlexGrow(1.f);
    sc->setWidthPercent(100.f);
    sc->setScrollBarVisible(false);
    {
        // 软件主题 + 软件语言：双栏卡片（各自白底描边独立卡片）
        auto* g = SettingUi::grid2(sc);
        initThemeCtrls(g);
        initLangCtrls(g);
        SettingUi::grid2Cells(g);
        // grid2Cells 会把末行底部 margin 归零（给 trimTrailingGap 用的），但这里后面还有卡片，
        // 所以要自己补一个块间距，否则「软件主题/语言」与下面的卡片贴死。
        g->setMarginBottom(SettingTheme::blockGap);
    }
    initPinBorderCtrls(sc);
    initTrayCtrls(sc);
}

// ---- 软件语言下拉：与其他下拉选项样式一致（标准 selectRow） ----
void WinSettingAppearance::initLangCtrls(Ling::Node* p)
{
    auto langs = Lang::get()->getSupportedLang();
    std::vector<std::wstring> names{ Lang::get(L"setting.langFollowSystem") };
    std::vector<std::wstring> codes{ L"auto" };
    for (auto& pair : langs) {
        names.push_back(pair.first);
        codes.push_back(pair.second);
    }
    const bool autoOn = Setting::get()->getLangAuto();
    int cur = autoOn ? 0 : 1;
    if (!autoOn) {
        for (int i = 1; i < (int)codes.size(); i++)
            if (codes[i] == Setting::get()->getLang()) { cur = i; break; }
    }
    SettingUi::selectRow(p, Lang::get(L"setting.softwareLang"), names, cur,
        [this, codes](int i, const std::wstring&) {
            if (i < 0 || i >= (int)codes.size()) return;
            std::wstring code = codes[i];
            Ling::App::get()->dq.TryEnqueue([this, code]() {
                Setting::get()->setLangAuto(code == L"auto");
                Setting::get()->setLang(code == L"auto" ? Lang::systemLangCode() : code);
                win->close();
                Ling::App::get()->dq.TryEnqueue([]() { WinSetting::init(); });
            });
        }, true);
}

// ---- 软件主题下拉：跟随系统/浅色/深色 ----
void WinSettingAppearance::initThemeCtrls(Ling::Node* p)
{
    const int cur = Setting::get()->getAppTheme();
    SettingUi::selectRow(p, Lang::get(L"setting.theme"),
        { Lang::get(L"setting.themeFollow"), Lang::get(L"setting.themeLight"), Lang::get(L"setting.themeDark") },
        cur < 0 || cur > 2 ? 0 : cur,
        [this](int i, const std::wstring&) {
            Setting::get()->setAppTheme(i);
            // 换主题要整窗重建：各子页在构建时就把语义色读进了控件，改色板不会自动回溯。
            // 延迟到浮层关闭后再执行，避免与 destroyPopup 的 body 访问冲突（同语言切换）。
            Ling::App::get()->dq.TryEnqueue([this]() {
                SettingTheme::apply(Setting::get()->getAppTheme());
                WinImageEdit::onAppThemeChanged();
                WinClipboard::onAppThemeChanged();
                if (win) win->close();
                Ling::App::get()->dq.TryEnqueue([]() { WinSetting::init(3); });
            });
        }, true);
}

// ---- 贴图边框卡（颜色 + 滑条 + 右侧效果预览） ----
void WinSettingAppearance::initPinBorderCtrls(Ling::Node* p)
{
    auto* card = SettingUi::card(p);
    card->setBorderRadius(SettingTheme::radiusRow);   // 与本页「软件主题/软件语言」卡片同款大圆角(14)

    // 标题行：标题 + 右侧「默认启用」开关（开关只决定新建贴图是否带边框，下方样式/预览始终可改）
    auto* head = card->makeChild<Ling::Node>();
    head->setFlexDirection(Ling::FlexDirection::Row);
    head->setAlignItems(Ling::Align::Center);
    head->setWidthPercent(100.f);
    head->setMarginBottom(SettingTheme::blockGap);
    auto* title = head->makeChild<Ling::Label>();
    title->setText(Lang::get(L"setting.pinBorder"));
    title->setFontSize(13.f);
    title->setColor(SettingTheme::textPrimary);
    auto* headGrow = head->makeChild<Ling::Node>();
    headGrow->setFlexGrow(1.f);
    auto* sw = head->makeChild<Ling::Button>();
    pinBorderSw = sw;
    SettingUi::styleToggle(sw, Setting::get()->getPinBorderDefaultEnabled());
    sw->onClick.add([this, sw](Ling::Button*) {
        const bool on = !Setting::get()->getPinBorderDefaultEnabled();
        Setting::get()->setPinBorderDefaultEnabled(on);
        SettingUi::styleToggle(sw, on);
        this->tbRefreshRestore();
        });

    // 主体：左列（颜色 + 粗细 + 圆角）+ 右侧效果预览
    auto* body = card->makeChild<Ling::Node>();
    body->setFlexDirection(Ling::FlexDirection::Row);
    body->setAlignItems(Ling::Align::FlexEnd);
    body->setWidthPercent(100.f);

    auto* left = body->makeChild<Ling::Node>();
    left->setFlexDirection(Ling::FlexDirection::Column);
    left->setFlexGrow(1.f);
    left->setFlexShrink(1.f);
    left->setMarginRight(SettingTheme::blockGap);

    constexpr float labW = 56.f;
    // 滑条左右各留了 7 逻辑像素给滑块圆点（见 Ling::Slider 的 thumbR），
    // 可见轨道因此比滑条控件本身右移 7。色块也右移同样的量，才能和下方滑条左缘对齐。
    constexpr float sliderTrackInset = 7.f;

    // 颜色行：标签 + 色块 + #hex
    {
        auto* row = left->makeChild<Ling::Node>();
        row->setFlexDirection(Ling::FlexDirection::Row);
        row->setAlignItems(Ling::Align::Center);
        row->setWidthPercent(100.f);
        row->setMarginBottom(10.f);   // 行距 10
        auto* lab = row->makeChild<Ling::Label>();
        lab->setText(Lang::get(L"setting.pinBorderColor"));
        lab->setFontSize(13.f);
        lab->setColor(SettingTheme::textPrimary);
        lab->setWidth(labW);
        lab->setFlexShrink(0.f);
        const uint32_t col = Setting::get()->getPinBorderColor();
        auto* swatch = row->makeChild<Ling::Button>();
        swatch->setSize(18.f, 18.f);
        swatch->setBorderRadius(2.f);
        swatch->setMarginLeft(sliderTrackInset);
        swatch->setBg(col);
        swatch->setHoverBg(col);
        swatch->setFlexShrink(0.f);
        swatch->onClick.add([this](Ling::Button*) { this->pickPinColor(); });
        pinColorSwatch = swatch;
        auto* hex = row->makeChild<Ling::Label>();
        wchar_t buf[16];
        swprintf_s(buf, L"#%02X%02X%02X", (col >> 24) & 0xFF, (col >> 16) & 0xFF, (col >> 8) & 0xFF);
        hex->setText(buf);
        hex->setFontSize(11.f);
        hex->setColor(SettingTheme::textTertiary);
        hex->setMarginLeft(8.f);
        pinColorHex = hex;
    }

    // 滑条行：标签 + 拖动条 + 数值（Npx）
    auto addSliderRow = [left, labW](const std::wstring& name, int val, int max, Ling::Label** outVal) -> Ling::Slider* {
        auto* row = left->makeChild<Ling::Node>();
        row->setFlexDirection(Ling::FlexDirection::Row);
        row->setAlignItems(Ling::Align::Center);
        row->setWidthPercent(100.f);
        row->setMarginBottom(10.f);   // 行距 10
        auto* lab = row->makeChild<Ling::Label>();
        lab->setText(name);
        lab->setFontSize(13.f);
        lab->setColor(SettingTheme::textPrimary);
        lab->setWidth(labW);
        lab->setFlexShrink(0.f);
        auto* sl = row->makeChild<Ling::Slider>();
        sl->setFlexGrow(1.f);
        sl->setFlexShrink(1.f);
        sl->setHeight(20.f);
        sl->setRange(0.f, (float)max);
        sl->setStep(1.f);
        sl->setValue((float)val);
        // 滑条配色：浅色=浅槽 + 深柄 + 绿色已选段（白柄在浅底上会看不见）
        sl->setTrackColor(SettingTheme::input);
        sl->setFillColor(0x34C759FFu);
        sl->setThumbColor(SettingTheme::primary);
        sl->setHoverThumbColor(SettingTheme::primary);
        auto* v = row->makeChild<Ling::Label>();
        v->setText(std::to_wstring(val) + L"px");
        v->setFontSize(12.f);
        v->setColor(SettingTheme::textTertiary);
        v->setWidth(36.f);
        v->setFlexShrink(0.f);
        v->setMarginLeft(8.f);
        *outVal = v;
        return sl;
        };

    auto* wSlider = addSliderRow(Lang::get(L"setting.pinBorderWidth"),
        Setting::get()->getPinBorderWidth(), 12, &pinWidthVal);
    auto* rSlider = addSliderRow(Lang::get(L"setting.pinBorderRadius"),
        Setting::get()->getPinBorderRadius(), 24, &pinRadiusVal);
    pinWidthSlider = wSlider;
    pinRadiusSlider = rSlider;
    wSlider->onValueChanged.add([this](Ling::Slider*, float v) {
        const int iv = (int)(v + 0.5f);
        Setting::get()->setPinBorderWidth(iv);
        if (this->pinWidthVal) this->pinWidthVal->setText(std::to_wstring(iv) + L"px");
        this->refreshPinPreview();
        WinPin::refreshBorderAppearance();
        ClipPin::refreshBorderAppearance();
        this->tbRefreshRestore();
        });
    rSlider->onValueChanged.add([this](Ling::Slider*, float v) {
        const int iv = (int)(v + 0.5f);
        Setting::get()->setPinBorderRadius(iv);
        if (this->pinRadiusVal) this->pinRadiusVal->setText(std::to_wstring(iv) + L"px");
        this->refreshPinPreview();
        WinPin::refreshBorderAppearance();
        ClipPin::refreshBorderAppearance();
        this->tbRefreshRestore();
        });

    // 右侧效果预览（宽 136；高度改矮，与左侧三行齐平，避免卡片被撑高）
    auto* preview = body->makeChild<Ling::Node>();
    preview->setSize(136.f, 80.f);
    preview->setFlexShrink(0.f);
    preview->setAlignItems(Ling::Align::Center);
    preview->setJustifyContent(Ling::Justify::Center);
    pinPreview = preview;
    auto* plab = preview->makeChild<Ling::Label>();
    plab->setText(Lang::get(L"setting.pinPreview"));
    plab->setFontSize(11.f);
    plab->setColor(SettingTheme::textTertiary);
    plab->setFlexShrink(1.f);

    refreshPinPreview();
}

void WinSettingAppearance::refreshPinPreview()
{
    if (!pinPreview) return;
    const uint32_t col = Setting::get()->getPinBorderColor();
    const int w = Setting::get()->getPinBorderWidth();
    const int r = Setting::get()->getPinBorderRadius();
    pinPreview->setBorderRadius((float)r);
    pinPreview->setBg(SettingTheme::card);   // 白底：靠描边区分边界
    // 粗细 0 = 不显示边框，预览也跟着去掉（不再画 1px 示意线）
    pinPreview->setBorder(w > 0 ? (float)w : 0.f, w > 0 ? col : 0u);
}

void WinSettingAppearance::pickPinColor()
{
    auto* s = Setting::get();
    if (!s || !pinColorSwatch) return;
    const uint32_t cur = s->getPinBorderColor();
    const int pct = std::clamp((int)std::lround(((cur & 0xFFu) * 100.0) / 255.0), 10, 100);
    // 自绘取色板（色板 / 色相 / 透明度 / 色号 / 吸管 / 预设色），不再走系统颜色对话框
    SettingUi::openColorPicker(win, pinColorSwatch, cur, pct, 10, 100,
        [this](uint32_t v, int) {
            auto* st = Setting::get();
            if (!st) return;
            st->setPinBorderColor(v);
            if (pinColorSwatch) { pinColorSwatch->setBg(v); pinColorSwatch->setHoverBg(v); }
            if (pinColorHex) {
                wchar_t buf[16];
                swprintf_s(buf, L"#%02X%02X%02X", (v >> 24) & 0xFF, (v >> 16) & 0xFF, (v >> 8) & 0xFF);
                pinColorHex->setText(buf);
            }
            refreshPinPreview();
            WinPin::refreshBorderAppearance();
            ClipPin::refreshBorderAppearance();
            tbRefreshRestore();
        });
}

// ---- 托盘图标卡（开关 + 5 样式预览 + 单选 + 上传） ----
void WinSettingAppearance::initTrayCtrls(Ling::Node* p)
{
    auto* card = SettingUi::card(p);
    card->setBorderRadius(SettingTheme::radiusRow);   // 与本页「软件主题/软件语言」卡片同款大圆角(14)

    // 标题行：标题 + ? + 右侧开关（是否显示系统托盘）
    auto* head = card->makeChild<Ling::Node>();
    head->setFlexDirection(Ling::FlexDirection::Row);
    head->setAlignItems(Ling::Align::Center);
    head->setWidthPercent(100.f);
    head->setMarginBottom(SettingTheme::blockGap);
    auto* title = head->makeChild<Ling::Label>();
    title->setText(Lang::get(L"setting.trayIcon"));
    title->setFontSize(13.f);
    title->setColor(SettingTheme::textPrimary);
    SettingUi::helpTipButton(head, Lang::get(L"setting.trayTip"));
    auto* headGrow = head->makeChild<Ling::Node>();
    headGrow->setFlexGrow(1.f);
    auto* sw = head->makeChild<Ling::Button>();
    trayEnableSw = sw;
    SettingUi::styleToggle(sw, Setting::get()->getTrayEnabled());
    sw->onClick.add([this, sw](Ling::Button*) {
        const bool on = !Setting::get()->getTrayEnabled();
        Setting::get()->setTrayEnabled(on);
        SettingUi::styleToggle(sw, on);
        TrayIcon::apply();
        this->tbRefreshRestore();
        });

    auto* grid = card->makeChild<Ling::Node>();
    grid->setFlexDirection(Ling::FlexDirection::Column);
    grid->setWidthPercent(100.f);

    static const wchar_t* kKeys[4] = {
        L"setting.trayFollow", L"setting.trayTheme",
        L"setting.trayCustomColor", L"setting.trayCustomIcon"
    };

    // 单选外圈（实心圆）+ 白色内圆成环 + 中心绿点（与工具栏主题同一套做法，无描边噪点）
    auto makeRadio = [this](Ling::Node* parent, int idx) {
        auto* r = parent->makeChild<Ling::Button>();
        r->setSize(16.f, 16.f);
        r->setBorderRadius(SettingTheme::radiusFull);
        r->setBg(SettingTheme::input);
        r->setHoverBg(SettingTheme::input);
        r->setAlignItems(Ling::Align::Center);
        r->setJustifyContent(Ling::Justify::Center);
        r->setFlexShrink(0.f);
        auto* hole = r->makeChild<Ling::Node>();
        hole->setSize(12.f, 12.f);
        hole->setBorderRadius(SettingTheme::radiusFull);
        hole->setBg(SettingTheme::card);
        hole->setAlignItems(Ling::Align::Center);
        hole->setJustifyContent(Ling::Justify::Center);
        hole->setFlexShrink(0.f);
        auto* dot = hole->makeChild<Ling::Node>();
        dot->setSize(6.f, 6.f);
        dot->setBorderRadius(SettingTheme::radiusFull);
        dot->setBg(0);
        dot->setFlexShrink(0.f);
        r->onClick.add([this, idx](Ling::Button*) {
            if (idx == 3 && Setting::get()->getTrayCustomIconPath().empty()) {
                this->pickTrayIcon();   // 还没有图 → 直接弹选文件
                return;
            }
            Setting::get()->setTrayIconStyle(idx);
            TrayIcon::apply();
            this->refreshTrayRadios();
            this->refreshTrayPreviews();
            this->tbRefreshRestore();
            });
        this->trayRadios[idx] = r;
        this->trayDots[idx] = dot;
        };

    for (int rowIdx = 0; rowIdx < 2; rowIdx++) {
        auto* row = grid->makeChild<Ling::Node>();
        row->setFlexDirection(Ling::FlexDirection::Row);
        row->setWidthPercent(100.f);
        if (rowIdx < 1) row->setMarginBottom(8.f);
        for (int colIdx = 0; colIdx < 2; colIdx++) {
            const int i = rowIdx * 2 + colIdx;
            if (i > 3) break;
            auto* cell = row->makeChild<Ling::Node>();
            cell->setFlexGrow(1.f);
            cell->setFlexShrink(1.f);
            cell->setWidthPercent(0.f);
            if (colIdx == 1) cell->setMarginLeft(8.f);
            cell->setFlexDirection(Ling::FlexDirection::Row);
            cell->setAlignItems(Ling::Align::Center);
            cell->setPadding(8.f, 8.f, 12.f, 8.f);          // 内边距 (8,8,12,8)
            cell->setBorderRadius(SettingTheme::radiusCtl); // 8
            cell->setBorder(1.f, SettingTheme::border);

            // 图标槽：内置样式 = 上色 Logo 字形（字形本身自带方框，不再叠描边，免得显得又小又糊）
            auto* iconBox = cell->makeChild<Ling::Node>();
            iconBox->setSize(34.f, 34.f);
            iconBox->setAlignItems(Ling::Align::Center);
            iconBox->setJustifyContent(Ling::Justify::Center);
            iconBox->setFlexShrink(0.f);
            iconBox->setMarginRight(8.f);

            if (i == 2) {
                // 自定义颜色：图标本身可点 → 弹系统取色器
                auto* cb = iconBox->makeChild<Ling::Button>();
                cb->setSize(34.f, 34.f);
                cb->setText(Icon::Logo);
                cb->setFontFamily(Icon::Family);
                cb->setFontSize(34.f);
                cb->setColor(Setting::get()->getTrayCustomColor());
                cb->setHoverColor(Setting::get()->getTrayCustomColor());
                cb->setBg(0);
                cb->setHoverBg(0);
                cb->setFlexShrink(0.f);
                cb->onClick.add([this](Ling::Button*) { this->pickTrayColor(); });
                this->trayColorGlyph = cb;
            }
            else if (i == 3) {
                auto* img = iconBox->makeChild<Ling::ImageBox>();
                img->setSize(32.f, 32.f);
                img->setBorderRadius(SettingTheme::radiusInner);
                img->setFlexShrink(0.f);
                img->hide();
                this->trayCustomImg = img;
                auto* up = iconBox->makeChild<Ling::Button>();
                up->setSize(34.f, 34.f);
                up->setPositionType(Ling::Position::Absolute);
                up->setPosition(Ling::Edge::Left, 0.f);
                up->setPosition(Ling::Edge::Top, 0.f);
                up->setText(Lang::get(L"setting.trayUpload"));
                up->setFontSize(10.f);
                up->setColor(SettingTheme::textMuted);
                up->setBg(SettingTheme::secondary);
                up->setHoverBg(SettingTheme::secondary);
                up->setBorderRadius(SettingTheme::radiusInner);
                up->setBorder(1.f, SettingTheme::border);
                up->setFlexShrink(0.f);
                up->onClick.add([this](Ling::Button*) { this->pickTrayIcon(); });
                this->trayUploadBtn = up;
            }
            else {
                uint32_t tint = 0;
                TrayIcon::tintFor(i, tint);
                auto* g = iconBox->makeChild<Ling::Label>();
                g->setText(Icon::Logo);
                g->setFontFamily(Icon::Family);
                g->setFontSize(34.f);   // 撑满 34px 槽（字形 em 盒留白，20 显得比系统图标小）
                g->setColor(tint);
                g->setFlexShrink(0.f);
            }

            auto* lab = cell->makeChild<Ling::Label>();
            lab->setText(Lang::get(kKeys[i]));
            lab->setFontSize(13.f);
            lab->setColor(SettingTheme::textPrimary);
            lab->setFlexShrink(1.f);
            if (i == 3) SettingUi::helpTipButton(cell, Lang::get(L"setting.trayUploadTip"));
            auto* grow = cell->makeChild<Ling::Node>();
            grow->setFlexGrow(1.f);

            makeRadio(cell, i);
        }
    }

    refreshTrayRadios();
    refreshTrayPreviews();
}

void WinSettingAppearance::refreshTrayRadios()
{
    constexpr uint32_t kGreen = 0x34C759FFu;
    const int cur = Setting::get()->getTrayIconStyle();
    for (int i = 0; i < 4; i++) {
        if (!trayRadios[i]) continue;
        const bool on = (i == cur);
        const uint32_t ring = on ? kGreen : SettingTheme::input;
        trayRadios[i]->setBg(ring);
        trayRadios[i]->setHoverBg(ring);
        if (trayDots[i]) trayDots[i]->setBg(on ? kGreen : 0u);
    }
}

void WinSettingAppearance::refreshTrayPreviews()
{
    // 「自定义颜色」格：字形染成用户所选颜色
    if (trayColorGlyph) {
        const uint32_t c = Setting::get()->getTrayCustomColor();
        trayColorGlyph->setColor(c);
        trayColorGlyph->setHoverColor(c);
    }
    // 「自定义图标」格：有图直接显示图（预览本身可点，点了重新选图），没图显示「上传」
    if (!trayCustomImg || !trayUploadBtn) return;
    const std::wstring path = Setting::get()->getTrayCustomIconPath();
    const bool has = !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (has) {
        trayCustomImg->loadImg(path);
        trayCustomImg->show();
        trayUploadBtn->setSize(32.f, 32.f);
        trayUploadBtn->setPosition(Ling::Edge::Left, 1.f);
        trayUploadBtn->setPosition(Ling::Edge::Top, 1.f);
        trayUploadBtn->setText(Icon::Add);
        trayUploadBtn->setFontFamily(Icon::Family);
        trayUploadBtn->setFontSize(18.f);
        trayUploadBtn->setColor(0);
        trayUploadBtn->setHoverColor(0xFFFFFFFFu);
        trayUploadBtn->setBg(0);
        trayUploadBtn->setHoverBg(0x00000099u);
        trayUploadBtn->setBorder(0.f, 0);
    }
    else {
        trayCustomImg->hide();
        trayUploadBtn->setSize(34.f, 34.f);
        trayUploadBtn->setPosition(Ling::Edge::Left, 0.f);
        trayUploadBtn->setPosition(Ling::Edge::Top, 0.f);
        trayUploadBtn->setText(Lang::get(L"setting.trayUpload"));
        trayUploadBtn->setFontFamily(L"");
        trayUploadBtn->setFontSize(10.f);
        trayUploadBtn->setColor(SettingTheme::textMuted);
        trayUploadBtn->setHoverColor(SettingTheme::textMuted);
        trayUploadBtn->setBg(SettingTheme::secondary);
        trayUploadBtn->setHoverBg(SettingTheme::secondary);
        trayUploadBtn->setBorder(1.f, SettingTheme::border);
    }
}

void WinSettingAppearance::pickTrayColor()
{
    auto* s = Setting::get();
    if (!s || !trayColorGlyph) return;
    const uint32_t cur = s->getTrayCustomColor();
    const int pct = std::clamp((int)std::lround(((cur & 0xFFu) * 100.0) / 255.0), 10, 100);
    SettingUi::openColorPicker(win, trayColorGlyph, cur, pct, 10, 100,
        [this](uint32_t v, int) {
            auto* st = Setting::get();
            if (!st) return;
            st->setTrayCustomColor(v);
            st->setTrayIconStyle((int)TrayIcon::Style::CustomColor);   // 选色即切到「自定义颜色」
            TrayIcon::apply();
            refreshTrayRadios();
            refreshTrayPreviews();
            tbRefreshRestore();
        });
}

void WinSettingAppearance::pickTrayIcon()
{
    static const COMDLG_FILTERSPEC kFilter[]{
        { L"图片 (*.png;*.jpg;*.bmp;*.gif;*.ico)", L"*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.ico" }
    };
    std::wstring path = win->openFileDialog(kFilter);
    if (path.empty()) return;
    Setting::get()->setTrayCustomIconPath(path);
    Setting::get()->setTrayIconStyle((int)TrayIcon::Style::CustomIcon);   // 上传即切到「自定义图标」
    TrayIcon::apply();
    refreshTrayRadios();
    refreshTrayPreviews();
    tbRefreshRestore();
}

void WinSettingAppearance::setAutoStartBtn(Ling::Button* btn)
{
    auto setting = Setting::get();
    auto isAutoStart = setting->getAutoStart();
    if (isAutoStart) {
        btn->setText(Icon::Done);
        btn->setColor(SettingTheme::brand);
        btn->setHoverColor(SettingTheme::brand);
    }
    else {
        btn->setText(Icon::Cancel);
        btn->setColor(SettingTheme::textMuted);
        btn->setHoverColor(SettingTheme::textMuted);
    }
}

void WinSettingAppearance::hideSelectBox()
{
    if (!selectPopup) return;
    deferPopupReset(selectPopup);   // 延迟销毁，避免在钩子/事件回调内重入析构
}

void WinSettingAppearance::showSelectBox(Ling::Button* btn)
{
    auto weakThis = getWeakThis();
    if (selectPopup) selectPopup.reset();

    auto langs = Lang::get()->getSupportedLang();
    auto itemH{ 30.f };
    const float itemGap = 4.f;   // 选项之间 4px 间距
    const float itemN = (float)(langs.size() + 1);   // 语言项 + 末尾「获取更多语言」
    auto totalH = std::min(320.f, itemH * itemN + itemGap * std::max(0.f, itemN - 1.f));

    // 独立 WS_POPUP 弹层：宽度取锚定按钮宽度，不再被宿主客户区裁剪 / 底部上拉规避。
    auto pw = btn->w / win->dpi;
    selectPopup = std::make_unique<SettingUi::Popup>(win, pw, totalH);
    auto* box = selectPopup->box();
    box->setBg(SettingTheme::popover);
    box->setBorder(1.f, SettingTheme::border);
    box->setBorderRadius(SettingTheme::radius);
    box->setPadding(4.f, 4.f, 4.f, 4.f);
    auto curName = selectBtn->getText();
    for (auto& pair : langs)
    {
        auto it = box->makeChild<Ling::Button>();
        it->setText(pair.first);
        it->setHeight(itemH);
        it->setWidthPercent(100.f);
        it->setFlexDirection(Ling::FlexDirection::Row);
        it->setJustifyContent(Ling::Justify::Start);
        it->setAlignItems(Ling::Align::Center);
        it->setPadding(10.f, 0, 10.f, 0);
        it->setBorderRadius(SettingTheme::radiusInner);   // 内层小框：与外框(10)同心
        it->setMarginBottom(itemGap);   // 与后一项（含末尾「获取更多语言」）之间留 4px
        bool isCurrent = (pair.first == curName);
        // 当前项：底色取与其它项 hover 相同的浅灰，hover 底色/文字色取同值 → 悬停不产生任何变化。
        it->setColor(SettingTheme::textPrimary);
        it->setBg(isCurrent ? SettingTheme::accent : 0);
        it->setHoverBg(SettingTheme::accent);
        if (isCurrent) it->setHoverColor(SettingTheme::textPrimary);
        it->onClick.add([this, weakThis](Ling::Button* b) {
            if (!weakThis.lock()) return;
            auto lang = Lang::get();
            auto langName = b->getText();
            auto langs = lang->getSupportedLang();
            for (auto& pair : langs)
            {
                if (pair.first == langName) {
                    Setting::get()->setLang(pair.second);
                    this->hideSelectBox();
                    win->close();
                    Ling::App::get()->dq.TryEnqueue([this]() {
                        WinSetting::init();
                        });
                    break;
                }
            }
            });
    }
    auto lastItem = box->makeChild<Ling::Button>();
    lastItem->setText(Lang::get(L"setting.getMoreLang"));
    lastItem->setHeight(itemH);
    lastItem->setWidthPercent(100.f);
    lastItem->setFlexDirection(Ling::FlexDirection::Row);
    lastItem->setJustifyContent(Ling::Justify::Start);
    lastItem->setAlignItems(Ling::Align::Center);
    lastItem->setPadding(10.f, 0, 10.f, 0);
    lastItem->setBorderRadius(SettingTheme::radiusInner);   // 内层小框：与外框(10)同心
    lastItem->setHoverBg(SettingTheme::accent);
    lastItem->setHoverColor(SettingTheme::textPrimary);
    lastItem->setColor(SettingTheme::textSecondary);
    lastItem->onClick.add([this, weakThis](Ling::Button*) {
        if (!weakThis.lock()) return;
        this->hideSelectBox();
        std::wstring downloadUrl{ L"https://github.com/CM-idea/SnowAir/tree/main/Native/Lang" };
        ShellExecute(win->hwnd, L"open", downloadUrl.data(), nullptr, nullptr, SW_SHOWNORMAL);
        });
    selectPopup->setAnchor(btn);
    selectPopup->onDismiss = [this]() { hideSelectBox(); };
    selectPopup->open();
}

// ==================== 工具栏外观 ====================

void WinSettingAppearance::tbSetKind(int kind)
{
    if (kind < 0 || kind >= ToolbarStore::kindCount) return;
    if (kind == tbKind) return;
    tbKind = kind;
    auto st = ToolbarStore::loadLayout(kind);
    tbActive = st.active;
    tbInactive = st.inactive;
    tbRebuildZones();
}

void WinSettingAppearance::tbRebuildZones()
{
    if (!tbActiveBox || !tbInactiveBox) return;
    tbHideChipClose();   // chip 重建：先收起旧的叉（它引用的 chip 即将销毁）
    tbBuildChips(tbActiveBox, tbActive, true);
    tbBuildChips(tbInactiveBox, tbInactive, false);
    tbRefreshRestore();
    tbRefreshPreview();
}

void WinSettingAppearance::tbPersist()
{
    ToolbarStore::saveLayout(tbKind, ToolbarStore::LayoutState{ tbActive, tbInactive });
    tbRefreshRestore();   // 布局改动后同步「恢复默认」的可用态
}

// 当前子页是否全部为默认值：各子页共用同一判据，决定「恢复默认」是否置灰
bool WinSettingAppearance::appearanceAtDefaults() const
{
    auto* s = Setting::get();
    if (tabIndex == 1) {
        return s->getPinBorderDefaultEnabled()
            && s->getPinBorderColor() == 0x34C759FFu
            && s->getPinBorderWidth() == 2 && s->getPinBorderRadius() == 6
            && s->getTrayEnabled()
            && s->getTrayIconStyle() == (int)TrayIcon::Style::Theme
            && s->getTrayCustomIconPath().empty();
    }
    if (tabIndex == 2) {
        // 「轻雪晾衣架」页
        int displayMode = s->getRackInt(L"rack.display_mode", -1);
        if (displayMode < 0) {
            displayMode = s->getRackFlag(L"rack.auto_retract", true) ? 0 : 2;
        }
        return s->getRackInt(L"rack.theme", 0) == 0 && displayMode == 0
            && s->getRackInt(L"rack.display_screen", -1) < 0;
    }
    // 「工具栏外观」页：布局与初始属性都为默认值
    auto def = ToolbarStore::defaultLayout(tbKind);
    return !s->hasAnyToolDesign() && tbActive == def.active && tbInactive == def.inactive
        && s->getCaptureToolbarAlign() == 0
        && s->getToolInitColor() == 0xFF272CFFu && !s->getToolColorLink();
}

void WinSettingAppearance::tbRefreshRestore()
{
    if (!tbRestoreBtn) return;
    const bool isDef = appearanceAtDefaults();
    tbRestoreBtn->setColor(isDef ? SettingTheme::textMuted : SettingTheme::textPrimary);
    tbRestoreBtn->setHoverColor(isDef ? SettingTheme::textMuted : SettingTheme::textPrimary);
}

void WinSettingAppearance::tbRestoreDefaults()
{
    // 已是默认值：按钮置灰，点击不产生任何改动（各子页规则一致）
    if (appearanceAtDefaults()) return;
    // 「轻雪晾衣架」页
    if (tabIndex == 2) {
        setRackTheme(0);
        auto* s = Setting::get();
        s->setRackInt(L"rack.display_mode", 0);
        s->setRackFlag(L"rack.auto_retract", true);
        s->setRackInt(L"rack.display_screen", -1);
        if (rackDisplayModeDdl) {
            rackDisplayModeDdl->setText(Lang::get(L"setting.rackDisplayModeHover"));
        }
        if (rackDisplayPositionDdl) {
            rackDisplayPositionDdl->setText(Lang::get(L"setting.rackDisplayPositionFollow"));
        }
        PluginHost::instance().onSettingChanged(L"rack.display_mode");
        tbRefreshRestore();
        return;
    }
    // 「软件外观」页：恢复贴图边框与托盘图标到默认值，并回写控件显示
    if (tabIndex == 1) {
        auto* s = Setting::get();
        const uint32_t defColor = 0x34C759FF;   // 默认主题绿
        s->setPinBorderDefaultEnabled(true);
        s->setPinBorderColor(defColor);
        s->setPinBorderWidth(2);
        s->setPinBorderRadius(6);
        s->setTrayEnabled(true);
        s->setTrayIconStyle((int)TrayIcon::Style::Theme);
        s->setTrayCustomIconPath(L"");
        if (pinBorderSw) SettingUi::styleToggle(pinBorderSw, true);
        if (pinColorSwatch) { pinColorSwatch->setBg(defColor); pinColorSwatch->setHoverBg(defColor); }
        if (pinColorHex) {
            wchar_t buf[16];
            swprintf_s(buf, L"#%02X%02X%02X", (defColor >> 24) & 0xFF, (defColor >> 16) & 0xFF, (defColor >> 8) & 0xFF);
            pinColorHex->setText(buf);
        }
        if (pinWidthSlider) pinWidthSlider->setValue(2.f);
        if (pinWidthVal) pinWidthVal->setText(L"2px");
        if (pinRadiusSlider) pinRadiusSlider->setValue(6.f);
        if (pinRadiusVal) pinRadiusVal->setText(L"6px");
        refreshPinPreview();
        WinPin::refreshBorderAppearance();
        ClipPin::refreshBorderAppearance();
        if (trayEnableSw) SettingUi::styleToggle(trayEnableSw, true);
        TrayIcon::apply();
        refreshTrayRadios();
        refreshTrayPreviews();
        tbRefreshRestore();
        win->refresh();
        return;
    }
    // 「工具栏外观」页：布局回到默认 + 清空初始属性（编辑器回到默认值显示）
    ToolbarStore::restoreDefaults(tbKind);
    Setting::get()->clearToolDesign();
    Setting::get()->setToolInitColor(0xFF272CFFu);   // 初始颜色也回默认（色板首色）
    Setting::get()->setToolColorLink(false);
    Setting::get()->setCaptureToolbarAlign(0);
    if (auto* cap = WinCap::get()) cap->layoutTools();
    auto st = ToolbarStore::loadLayout(tbKind);
    tbActive = st.active;
    tbInactive = st.inactive;
    tbRebuildZones();
    tbRefreshInitialToolbar();
    tbRefreshInitialEditor();
}

namespace {
	// 「初始属性」：默认形态表见 Tool/ToolInitialDefs.h（设置页 / 预览条 / 工具栏共用同一份）
	using ToolInitial::InitialChoice;
	using ToolInitial::InitialNum;
	using ToolInitial::InitialToolDef;
	using ToolInitial::kPolyNums;
	using ToolInitial::kStarNums;
	using ToolInitial::kMarkerNums;
	const InitialToolDef* initialDefOf(const std::wstring& id) { return ToolInitial::find(id); }
	// 「初始颜色」不是工具，用一个保留 id 走同一套「点选 → 卡片2 编辑」流程
	constexpr const wchar_t* kInitColorSlot{ L"color" };
	// "#RRGGBB" / "RRGGBB" → 0xRRGGBB（不足 6 位或非法返回 false）
	bool tbParseHex6(const std::wstring& text, uint32_t& out)
	{
		std::wstring hex;
		for (wchar_t ch : text) {
			if (ch == L'#') continue;
			const bool digit = (ch >= L'0' && ch <= L'9')
				|| (ch >= L'a' && ch <= L'f') || (ch >= L'A' && ch <= L'F');
			if (!digit) return false;
			hex += ch;
		}
		if (hex.size() != 6) return false;
		out = (uint32_t)wcstoul(hex.c_str(), nullptr, 16);
		return true;
	}
	// —— 顶部工具栏：只列"有初始属性"的工具，顺序跟随实际工具栏（不在工具栏里的排在最后）——
	int initialLayoutPos(const std::vector<std::wstring>& active, const wchar_t* defId)
	{
		auto findId = [&](const wchar_t* id) -> int {
			for (size_t i = 0; i < active.size(); ++i)
				if (active[i] == id) return (int)i;
			return -1;
		};
		// 渐隐画笔：固定在画笔后面
		if (wcscmp(defId, L"laser") == 0) {
			const int pp = findId(L"pen");
			return (pp >= 0 ? pp * 8 : (1 << 20)) + 1;
		}
		// 标注：固定排在箭头后面
		if (wcscmp(defId, L"line") == 0) {
			const int ap = findId(L"arrow");
			const int base = (ap >= 0 ? ap : 4) * 8;
			return base + 1;
		}
		const wchar_t* toolId = defId;
		if (wcscmp(defId, L"number") == 0) toolId = L"serial-number";
		const int p = findId(toolId);
		return p >= 0 ? p * 8 : (1 << 20);
	}
	std::vector<const InitialToolDef*> initialDefsInLayoutOrder(const std::vector<std::wstring>& active)
	{
		std::vector<const InitialToolDef*> out;
		for (auto& d : ToolInitial::kInitialToolDefs) out.push_back(&d);
		std::stable_sort(out.begin(), out.end(), [&](const InitialToolDef* a, const InitialToolDef* b) {
			return initialLayoutPos(active, a->id) < initialLayoutPos(active, b->id);
		});
		return out;
	}
}

void WinSettingAppearance::tbToggleInitialEditor()
{
	if (!tbInitialWrap) return;
	tbInitialOpen = !tbInitialOpen;
	if (tbInitialOpen) {
		// 每次展开都回到"没选任何工具"的初始状态。
		// 选中态只是"我此刻在编辑哪个工具"的临时 UI 状态，值早就落盘了；
		// 跨会话保留会让上一条还亮着、卡片还停在它上面，看起来像上次的修改没完成。
		tbInitialSlot.clear();
		tbInitFormSel = -1;
		// 懒构建：第一次展开时才建卡片内容，避免进入设置页就构造一整棵无用子树
		if (!tbInitialBuilt) {
			tbInitialBuilt = true;
			tbBuildInitialEditor(tbInitialWrap);
		}
		else {
			// 已经建过：按清空后的选中态重画工具行和属性卡片（卡片回到占位提示）
			tbRefreshInitialToolbar();
			tbRefreshInitialEditor();
		}
		// 与「预览效果」互不干扰：两者可同时展开
		// 展开初始属性时，暂时隐藏「显示区/隐藏区」两张卡片
		tbHideChipClose();
		if (tbActiveCard) tbActiveCard->hide();
		if (tbInactiveCard) tbInactiveCard->hide();
		tbInitialWrap->show();
	}
	else {
		tbInitialWrap->hide();
		if (tbActiveCard) tbActiveCard->show();
		if (tbInactiveCard) tbInactiveCard->show();
	}
	tbRefreshActionState();
}

void WinSettingAppearance::tbBuildInitialEditor(Ling::Node* wrap)
{
	wrap->setMarginBottom(SettingTheme::blockGap);
	// 工具行（不加外框，直接贴在页面上）
	tbInitialBarBox = wrap->makeChild<Ling::Node>();
	tbInitialBarBox->setFlexDirection(Ling::FlexDirection::Row);
	tbInitialBarBox->setAlignItems(Ling::Align::Center);
	tbInitialBarBox->setMarginBottom(SettingTheme::blockGap);
	// 卡片2：选中工具的初始属性（未选中时是空卡片）
	tbInitialEditorBox = SettingUi::card(wrap);
	tbInitialEditorBox->setBorderRadius(SettingTheme::radiusRow);
	tbInitialEditorBox->setMarginBottom(0.f);

	// 拖拽替换时跟手的幽灵（绝对定位，随本页销毁）
	tbDragGhost = makeChild<Ling::Node>();
	tbDragGhost->setPositionType(Ling::Position::Absolute);
	tbDragGhost->setSize(36.f, 36.f);
	tbDragGhost->setBg(SettingTheme::cardBg);
	tbDragGhost->setBorder(1.f, SettingTheme::border);
	tbDragGhost->setBorderRadius(SettingTheme::radiusSm);
	tbDragGhost->setFlexDirection(Ling::FlexDirection::Row);
	tbDragGhost->setAlignItems(Ling::Align::Center);
	tbDragGhost->setJustifyContent(Ling::Justify::Center);
	tbDragGhostIcon = tbDragGhost->makeChild<Ling::Label>();
	tbDragGhostIcon->setFontFamily(Icon::Family);
	tbDragGhostIcon->setFontSize(Icon::SizeSm);
	tbDragGhostIcon->setColor(SettingTheme::textPrimary);
	// 复合图标（马赛克 → 模糊）的叠字形：与 chip 内部一样叠一层，拖拽预览才不会只剩一张空卡片
	tbDragGhostOverlay = tbDragGhost->makeChild<Ling::Label>();
	tbDragGhostOverlay->setFontFamily(Icon::Family);
	tbDragGhostOverlay->setFontSize(Icon::SizeSm);
	tbDragGhostOverlay->setColor(SettingTheme::textPrimary);
	tbDragGhostOverlay->setPositionType(Ling::Position::Absolute);
	tbDragGhostOverlay->setPosition(Ling::Edge::Left, 0.f);
	tbDragGhostOverlay->setPosition(Ling::Edge::Right, 0.f);
	tbDragGhostOverlay->setPosition(Ling::Edge::Top, 0.f);
	tbDragGhostOverlay->setPosition(Ling::Edge::Bottom, 0.f);
	tbDragGhostOverlay->setJustifyContent(Ling::Justify::Center);
	tbDragGhostOverlay->setAlignItems(Ling::Align::Center);
	tbDragGhostOverlay->hide();
	tbDragGhost->hide();

	tbInitialSlot.clear();   // 初始为"未选中"→ 第二张卡片显示占位提示
	tbInitFormSel = -1;
	tbRefreshInitialToolbar();
	tbRefreshInitialEditor();
}

void WinSettingAppearance::tbRefreshInitialToolbar()
{
	if (!tbInitialBarBox) return;
	ToolbarTheme::refresh();   // 选中色（iconActive）跟随工具栏主题
	const float kBtnSide = 36.f, kBtnGap = 6.f;

	// —— 工具行：跟「显示区」同款卡片 + 白色 chip，多行自动换行 ——
	tbInitialBarBox->removeAllChildren();
	tbInitialToolBtns.clear();
	tbInitColorBarBtn = nullptr;
	tbInitColorBarRing = nullptr;
	tbInitColorBarRingInner = nullptr;
	tbInitColorBarDot = nullptr;
	auto* bar = SettingUi::card(tbInitialBarBox);
	bar->setMarginBottom(0.f);   // 与下方属性卡片的间距由 tbInitialBarBox 负责
	bar->setFlexDirection(Ling::FlexDirection::Row);
	bar->setFlexWrap(Ling::Wrap::Wrap);
	bar->setAlignItems(Ling::Align::Center);
	for (auto* d : initialDefsInLayoutOrder(ToolbarStore::defaultLayout(0).active)) {
		const std::wstring id = d->id;
		auto* b = bar->makeChild<Ling::Button>();
		b->setSize(kBtnSide, kBtnSide);
		b->setBorderRadius(SettingTheme::radiusSm);
		b->setFontFamily(Icon::Family);
		b->setFontSize(Icon::SizeSm);
		// 图标体现当前默认形态（文案不变）。高亮例外：工具栏槽位用它自己的马克笔字形，
		// 矩形/椭圆形态只在属性栏里区分，这里不能跟着默认形态换成矩形。
		const std::wstring slotIcon = ToolInitial::iconForSlot(id);
		b->setText(slotIcon.empty() ? std::wstring(d->icon) : slotIcon);
		b->setMargin(0.f, 0.f, kBtnGap, kBtnGap);
		b->setFlexShrink(0.f);
		b->setJustifyContent(Ling::Justify::Center);
		b->setAlignItems(Ling::Align::Center);
		// 马赛克切到「模糊」：图标换成模糊复合图标，停悬文字也改成「模糊」
		const bool mosaicBlur = (wcscmp(d->id, L"mosaic") == 0 && ToolInitial::isMosaicBlur());
		if (tbTip_) tbTip_->bind(b, Lang::get(mosaicBlur ? L"tool.blur" : d->nameKey));
		b->onClick.add([this, id](Ling::Button*) { this->tbSelectInitialSlot(id); });
		tbInitialToolBtns.push_back({ b, id, nullptr });
		tbStyleInitialToolBtn(tbInitialToolBtns.back());
		// 「显示光标」右边：整体的初始颜色色块（点选后在下方卡片里设置）
		if (id == L"show-cursor") {
			auto* sw = bar->makeChild<Ling::Button>();
			sw->setSize(kBtnSide, kBtnSide);
			sw->setBorderRadius(SettingTheme::radiusSm);
			sw->setMargin(0.f, 0.f, kBtnGap, kBtnGap);
			sw->setFlexShrink(0.f);
			sw->setJustifyContent(Ling::Justify::Center);
			sw->setAlignItems(Ling::Align::Center);
			if (tbTip_) tbTip_->bind(sw, Lang::get(L"setting.tbInitColor"));
			sw->onClick.add([this](Ling::Button*) { this->tbSelectInitialSlot(kInitColorSlot); });
			// 色块：18×18、圆角 2，纯色填充、不描边。
			// 选中态用「外环实心绿 + 内底实心挖空」两层叠出 1px 圆环，而不是给色块 setBorder：
			// 描边外沿和圆角 clip 边缘重合会被二次抗锯齿，四个角会糊出小尖角/噪点。
			auto* ring = sw->makeChild<Ling::Node>();
			ring->setSize(22.f, 22.f);
			ring->setBorderRadius(4.f);
			ring->setAlignItems(Ling::Align::Center);
			ring->setJustifyContent(Ling::Justify::Center);
			ring->setFlexShrink(0.f);
			auto* hole = ring->makeChild<Ling::Node>();
			hole->setSize(20.f, 20.f);
			hole->setBorderRadius(3.f);   // 同心：外环圆角(4) − 环宽(1)
			hole->setAlignItems(Ling::Align::Center);
			hole->setJustifyContent(Ling::Justify::Center);
			hole->setFlexShrink(0.f);
			auto* dot = hole->makeChild<Ling::Node>();
			dot->setSize(18.f, 18.f);
			dot->setBorderRadius(2.f);
			dot->setFlexShrink(0.f);
			tbInitColorBarBtn = sw;
			tbInitColorBarRing = ring;
			tbInitColorBarRingInner = hole;
			tbInitColorBarDot = dot;
			tbStyleInitialColorBtn();
			tbRefreshInitialColorRow();
		}
	}
}

// 工具行里的「初始颜色」色块：选中 = 浅灰底 + 色块外一圈 1px 绿环（纯色块叠出，不用描边）
void WinSettingAppearance::tbStyleInitialColorBtn()
{
	if (!tbInitColorBarBtn) return;
	const bool on = (tbInitialSlot == kInitColorSlot);
	const uint32_t chipBg = on ? SettingTheme::secondary : SettingTheme::cardBg;
	tbInitColorBarBtn->setBg(chipBg);
	tbInitColorBarBtn->setBorder(1.f, on ? SettingTheme::input : SettingTheme::border);
	// 悬停不变底色：外环/内底的挖空色必须与按钮底同色，否则会露出一块补丁
	tbInitColorBarBtn->setHoverBg(chipBg);
	// 选中态：色块外周一圈绿色描边（与属性栏色块选中态同款）
	if (tbInitColorBarRing)
		tbInitColorBarRing->setBg(on ? 0x34C759FFu : chipBg);
	if (tbInitColorBarRingInner) tbInitColorBarRingInner->setBg(chipBg);
}

// 只刷新工具行按钮的选中样式：不 removeAllChildren，点选时不会整行图标一起闪
void WinSettingAppearance::tbStyleInitialToolBtn(InitialToolBtn& item)
{
	if (!item.btn) return;
	const bool on = (tbInitialSlot == item.id);
	item.btn->setBg(on ? SettingTheme::secondary : SettingTheme::cardBg);
	item.btn->setBorder(1.f, on ? SettingTheme::input : SettingTheme::border);
	item.btn->setColor(on ? ToolbarTheme::iconActive : SettingTheme::textPrimary);
	item.btn->setHoverBg(SettingTheme::accent);
	item.btn->setHoverColor(on ? ToolbarTheme::iconActive : SettingTheme::textPrimary);
	// 马赛克切「模糊」时是复合图标：选中态换绿色要重建叠层（只有这一颗按钮会动）
	const bool mosaicBlur = (item.id == L"mosaic" && ToolInitial::isMosaicBlur());
	if (!mosaicBlur) return;
	const uint32_t c = on ? ToolbarTheme::iconActive : SettingTheme::textPrimary;
	if (item.overlay) { item.btn->removeChild(item.overlay); item.overlay = nullptr; }
	item.btn->setText(L"");
	item.overlay = ToolIcon::overlayGlyph(item.btn, Icon::Blur2, Icon::Blur, Icon::SizeSm,
		c, ToolIcon::withAlpha(c, 0x40));
}

void WinSettingAppearance::tbSelectInitialSlot(const std::wstring& slot)
{
	// 再点一次同一图标 = 取消选中（回到占位提示），不强制持续选中
	tbInitialSlot = (tbInitialSlot == slot) ? std::wstring{} : slot;
	tbInitFormSel = -1;   // 换工具：形态选择回到该工具的默认形态
	// 只改已有按钮的选中样式，避免整行 removeAllChildren 造成"所有图标一起闪"
	for (auto& item : tbInitialToolBtns) tbStyleInitialToolBtn(item);
	tbStyleInitialColorBtn();
	tbRefreshInitialEditor();
}

void WinSettingAppearance::tbRefreshInitialEditor()
{
	if (!tbInitialEditorBox) return;
	auto* box = tbInitialEditorBox;
	box->removeAllChildren();
	tbInitChips.clear();      // 先失效旧 chip 指针，避免占位态残留悬空引用
	tbChipGlyphs.clear();
	tbInitRow = nullptr;
	tbInitCursor = nullptr;
	tbInitDragIdx = -1;
	tbInitDropIdx = -1;
	// 卡片每次重建：初始颜色行的控件指针一并作废
	tbInitColorSwatch = nullptr;
	tbInitColorHex = nullptr;
	tbInitColorAlpha = nullptr;
	box->show();
	// 固定卡片高度：占位与属性态一致，切换时不跳动
	box->setHeight(SettingTheme::cardPadY * 2.f + 36.f);
	box->setJustifyContent(Ling::Justify::Center);
	// 占位态：没点图标（或该工具无可配项）时显示提示文字
	auto renderHint = [box]() {
		auto* hint = box->makeChild<Ling::Label>();
		hint->setText(Lang::get(L"setting.tbInitHint"));
		hint->setFontSize(12.f);
		hint->setColor(SettingTheme::textMuted);
	};
	const InitialToolDef* def = initialDefOf(tbInitialSlot);
	auto* s = Setting::get();
	if (tbInitialSlot == kInitColorSlot) {
		if (!s) { renderHint(); return; }
		// 一行：左「颜色同步」文字 + 开关，右（色块 + #RRGGBB + 百分比）
		auto* row = box->makeChild<Ling::Node>();
		row->setWidthPercent(100.f);
		row->setFlexDirection(Ling::FlexDirection::Row);
		row->setAlignItems(Ling::Align::Center);

		auto* linkLab = row->makeChild<Ling::Label>();
		linkLab->setText(Lang::get(L"setting.tbInitColorLink"));
		linkLab->setFontSize(12.f);
		// 与其他开关项的标签保持同一套主文字色
		linkLab->setColor(SettingTheme::textPrimary);
		linkLab->setMarginRight(10.f);
		linkLab->setFlexShrink(0.f);

		auto* linkSw = row->makeChild<Ling::Button>();
		linkSw->setFlexShrink(0.f);
		SettingUi::styleToggle(linkSw, s->getToolColorLink());
		linkSw->onClick.add([this, linkSw](Ling::Button*) {
			auto* st = Setting::get();
			const bool next = !st->getToolColorLink();
			st->setToolColorLink(next);
			SettingUi::styleToggle(linkSw, next);
			this->tbRefreshRestore();
			this->win->refresh();
			});

		auto* grow = row->makeChild<Ling::Node>();
		grow->setFlexGrow(1.f);

		auto* hexRow = row->makeChild<Ling::Node>();
		hexRow->setSize(122.f, 28.f);
		hexRow->setBg(SettingTheme::secondary);
		hexRow->setBorderRadius(6.f);
		hexRow->setFlexShrink(0.f);
		auto* swatch = hexRow->makeChild<Ling::Button>();
		swatch->setPositionType(Ling::Position::Absolute);
		swatch->setPosition(Ling::Edge::Left, 5.f);
		swatch->setPosition(Ling::Edge::Top, 5.f);
		swatch->setSize(18.f, 18.f);
		swatch->setBorderRadius(2.f);   // 圆角 2；纯色块不描边（圆角描边会糊出噪点）
		swatch->setFlexShrink(0.f);
		swatch->onClick.add([this](Ling::Button*) { this->tbPickInitialColor(); });
		tbInitColorSwatch = swatch;

		auto* hex = hexRow->makeChild<Ling::TextBox>();
		hex->setPositionType(Ling::Position::Absolute);
		hex->setPosition(Ling::Edge::Left, 29.f);
		hex->setPosition(Ling::Edge::Top, 0.f);
		hex->setSize(88.f, 28.f);
		hex->setBg(0);
		hex->setPadding(0.f);
		hex->setSingleLine(true);
		hex->setVerticalCenter(true);
		hex->setFontSize(12.f);
		hex->setColor(SettingTheme::textPrimary);
		hex->setSelectionBgColor(0x34C75966u);
		hex->onTextChanged.add([this](Ling::TextBox*, const std::wstring& t) {
			if (tbInitColorUpdating) return;
			uint32_t rgb = 0;
			if (!tbParseHex6(t, rgb)) return;   // 不满 6 位：等输完，失焦再收回
			auto* st = Setting::get();
			const uint32_t next = (rgb << 8) | (st->getToolInitColor() & 0xFFu);   // 透明度单独设
			if (next == st->getToolInitColor()) return;
			st->setToolInitColor(next);
			this->tbRefreshInitialColorRow();
			this->win->refresh();
			});
		hex->onFocusChanged.add([this](Ling::TextBox*, bool focused) {
			if (!focused) this->tbRefreshInitialColorRow();   // 输入不完整：失焦收回当前色号
			});
		tbInitColorHex = hex;

		auto* alphaRow = row->makeChild<Ling::Node>();
		alphaRow->setSize(42.f, 28.f);
		alphaRow->setMarginLeft(10.f);
		alphaRow->setBg(SettingTheme::secondary);
		alphaRow->setBorderRadius(6.f);
		alphaRow->setFlexShrink(0.f);
		auto* alpha = alphaRow->makeChild<Ling::TextBox>();
		alpha->setPositionType(Ling::Position::Absolute);
		alpha->setPosition(Ling::Edge::Left, 5.f);
		alpha->setPosition(Ling::Edge::Top, 0.f);
		alpha->setSize(22.f, 28.f);
		alpha->setBg(0);
		alpha->setPadding(0.f);
		alpha->setSingleLine(true);
		alpha->setVerticalCenter(true);
		alpha->setFontSize(12.f);
		alpha->setColor(SettingTheme::textPrimary);
		alpha->setSelectionBgColor(0x34C75966u);
		alpha->onTextChanged.add([this](Ling::TextBox*, const std::wstring& t) {
			if (tbInitColorUpdating) return;
			const int pct = std::clamp(t.empty() ? 100 : _wtoi(t.c_str()), 10, 100);
			auto* st = Setting::get();
			const uint32_t a = (uint32_t)std::lround(255.0 * pct / 100.0);
			const uint32_t next = (st->getToolInitColor() & 0xFFFFFF00u) | (a & 0xFFu);
			if (next == st->getToolInitColor()) return;
			st->setToolInitColor(next);
			this->tbRefreshInitialColorRow();
			this->win->refresh();
			});
		alpha->onFocusChanged.add([this](Ling::TextBox*, bool focused) {
			if (!focused) this->tbRefreshInitialColorRow();
			});
		tbInitColorAlpha = alpha;

		auto* unit = alphaRow->makeChild<Ling::Label>();
		unit->setPositionType(Ling::Position::Absolute);
		unit->setPosition(Ling::Edge::Right, 3.f);
		unit->setPosition(Ling::Edge::Top, 7.f);
		unit->setSize(12.f, 14.f);
		unit->setText(L"%");
		unit->setFontSize(10.f);
		unit->setJustifyContent(Ling::Justify::End);
		unit->setColor(SettingTheme::textTertiary);

		tbRefreshInitialColorRow();
		return;
	}
	if (!def || !s) { renderHint(); return; }

	// 单行 chip：沿用原工具栏拖拽区的外观；选中态 = 浅灰实心，正在编辑的形态图标变绿
	auto makeChip = [this](Ling::Node* row, const InitialChoice& c, bool on) {
		const bool selected = (c.value == tbInitFormSel);
		auto* b = row->makeChild<Ling::Button>();
		if (c.icon) {
			b->setSize(36.f, 36.f);
			b->setFontFamily(Icon::Family);
			b->setFontSize(Icon::SizeSm);
		}
		else {
			b->setSize(52.f, 36.f);
			b->setFontSize(12.f);
		}
		b->setBorderRadius(SettingTheme::radiusSm);
		if (c.overlayGlyph) {
			// 复合图标：底字形 + 半透明叠字形（同实际属性栏的「模糊」按钮）
			auto* stack = b->makeChild<Ling::Node>();
			stack->setPositionType(Ling::Position::Absolute);
			stack->setPosition(Ling::Edge::Left, 0.f);
			stack->setPosition(Ling::Edge::Right, 0.f);
			stack->setPosition(Ling::Edge::Top, 0.f);
			stack->setPosition(Ling::Edge::Bottom, 0.f);
			auto addGlyph = [&](const wchar_t* code, uint32_t color) {
				auto* lb = stack->makeChild<Ling::Label>();
				lb->setText(code);
				lb->setFontFamily(Icon::Family);
				lb->setFontSize(Icon::SizeSm);
				lb->setColor(color);
				lb->setPositionType(Ling::Position::Absolute);
				lb->setPosition(Ling::Edge::Left, 0.f);
				lb->setPosition(Ling::Edge::Right, 0.f);
				lb->setPosition(Ling::Edge::Top, 0.f);
				lb->setPosition(Ling::Edge::Bottom, 0.f);
				lb->setJustifyContent(Ling::Justify::Center);
				lb->setAlignItems(Ling::Align::Center);
			};
			const uint32_t base = selected ? ToolbarTheme::iconActive : SettingTheme::textPrimary;
			addGlyph(c.glyph, base);
			addGlyph(c.overlayGlyph, (base & 0xFFFFFF00u) | 0x40u);   // 叠字形 25% 透明
		}
		else b->setText(c.glyph);
		b->setMarginRight(6.f);
		b->setFlexShrink(0.f);
		b->setJustifyContent(Ling::Justify::Center);
		b->setAlignItems(Ling::Align::Center);
		b->setBg(on ? SettingTheme::secondary : SettingTheme::cardBg);
		b->setBorder(1.f, on ? SettingTheme::input : SettingTheme::border);
		b->setColor(selected ? ToolbarTheme::iconActive : SettingTheme::textPrimary);
		b->setHoverBg(SettingTheme::accent);
		b->setHoverColor(selected ? ToolbarTheme::iconActive : SettingTheme::textPrimary);
		if (tbTip_ && c.tipKey) tbTip_->bind(b, Lang::get(c.tipKey));
		// 记下这个 chip 的图标字形（复合图标没有文本，拖拽预览要照抄这两层字形）
		tbChipGlyphs[b] = { c.glyph ? c.glyph : L"", c.overlayGlyph ? c.overlayGlyph : L"" };
		return b;
	};

	const bool hasForms = def->formKey && def->forms && !def->forms->empty();
	const int curForm = hasForms
		? s->getToolDesignInt(def->designId, def->formKey, def->forms->front().value)
		: 0;
	// 形态编辑选中项：形状工具的多边形(2)/星形(3)、画笔工具的荧光笔(3)可单击选中；
	// 其他情况 -1 = 没有形态级选中，显示通用的线宽滑条
	bool formSelOk = false;
	if (hasForms && wcscmp(def->designId, L"rect") == 0)
		formSelOk = (tbInitFormSel == 2 || tbInitFormSel == 3);
	else if (hasForms && wcscmp(def->designId, L"pen") == 0)
		formSelOk = (tbInitFormSel == 3);
	if (!formSelOk) tbInitFormSel = -1;

	// 「显示光标」：只有一个胶囊开关（默认关闭 = 会话默认不显示光标）
	if (wcscmp(def->id, L"show-cursor") == 0) {
		auto* row = box->makeChild<Ling::Node>();
		row->setWidthPercent(100.f);
		row->setFlexDirection(Ling::FlexDirection::Row);
		row->setAlignItems(Ling::Align::Center);
		auto* lb = row->makeChild<Ling::Label>();
		lb->setText(Lang::get(def->nameKey));
		lb->setFontSize(12.f);
		lb->setColor(SettingTheme::textPrimary);
		lb->setFlexShrink(0.f);
		lb->setMarginRight(10.f);
		auto* sw = row->makeChild<Ling::Button>();
		sw->setFlexShrink(0.f);
		SettingUi::styleToggle(sw, s->getToolDesignInt(ToolKey::ShowCursor, DesignKey::Enabled, 0) != 0);
		sw->onClick.add([this, sw](Ling::Button*) {
			auto* st = Setting::get();
			const bool next = st->getToolDesignInt(ToolKey::ShowCursor, DesignKey::Enabled, 0) == 0;
			st->setToolDesignInt(ToolKey::ShowCursor, DesignKey::Enabled, next ? 1 : 0);
			SettingUi::styleToggle(sw, next);
			this->tbRefreshRestore();
			this->win->refresh();
			});
		return;
	}

	// 该工具的默认数值：
	// · 默认形态本身就是多边形/星形/荧光笔 → 形态专属项 + 线宽（两条滑条）
	// · 单击的是非默认的多边形/星形/荧光笔 → 只显示形态专属项（线宽是通用项，不并排）
	// · 其他情况 → 通用线宽
	const bool isRectTool = (wcscmp(def->designId, L"rect") == 0);
	const bool isPenTool = (wcscmp(def->designId, L"pen") == 0);
	const bool explicitSel = (isRectTool && (tbInitFormSel == 2 || tbInitFormSel == 3))
		|| (isPenTool && tbInitFormSel == 3);
	const int editForm = explicitSel ? tbInitFormSel : curForm;
	const bool specialForm = (isRectTool && (editForm == 2 || editForm == 3))
		|| (isPenTool && editForm == 3);
	std::vector<InitialNum> nums;
	if (specialForm) {
		if (isRectTool)
			nums.push_back(editForm == 2 ? kPolyNums.front() : kStarNums.front());
		else
			nums.push_back(kMarkerNums.front());   // 荧光笔：透明度（存在 marker 下）
		// 默认形态：宽度是通用项，和形态专属项并排显示
		if (editForm == curForm && def->nums)
			nums.insert(nums.end(), def->nums->begin(), def->nums->end());
	}
	else if (def->nums) {
		nums = *def->nums;
	}
	// 没有可配项（例如「显示光标」）→ 卡片保持占位提示
	if (!hasForms && nums.empty()) { renderHint(); return; }

	// —— 一行：形态 chip（可拖拽排序）｜ 滑动条 ——
	auto* row = box->makeChild<Ling::Node>();
	row->setWidthPercent(100.f);
	row->setFlexDirection(Ling::FlexDirection::Row);
	// 形态 + 两条滑条必须留在一行：空间不够时缩短滑条，而不是换行把卡片撑高
	row->setFlexWrap(Ling::Wrap::NoWrap);
	row->setAlignItems(Ling::Align::Center);
	tbInitRow = row;

	if (hasForms) {
		// 形态顺序：存过 order 就按它排，首个 = 默认形态
		std::vector<InitialChoice> forms = *def->forms;
		const std::wstring order = s->getToolDesignStr(def->designId, L"order", L"");
		if (!order.empty()) {
			std::vector<InitialChoice> sorted;
			std::vector<bool> used(forms.size(), false);
			size_t pos = 0;
			while (pos < order.size()) {
				const size_t comma = order.find(L',', pos);
				const std::wstring tok = order.substr(pos, comma == std::wstring::npos ? std::wstring::npos : comma - pos);
				const int v = tok.empty() ? -1 : _wtoi(tok.c_str());
				for (size_t i = 0; i < forms.size(); ++i) {
					if (!used[i] && forms[i].value == v) { used[i] = true; sorted.push_back(forms[i]); break; }
				}
				if (comma == std::wstring::npos) break;
				pos = comma + 1;
			}
			for (size_t i = 0; i < forms.size(); ++i) if (!used[i]) sorted.push_back(forms[i]);
			forms.swap(sorted);
		}
		// 默认形态始终排在首位
		for (size_t i = 1; i < forms.size(); ++i) {
			if (forms[i].value == curForm) { std::swap(forms[0], forms[i]); break; }
		}
		tbInitDesignId = def->designId;
		tbInitFormKey = def->formKey;
		for (size_t i = 0; i < forms.size(); ++i) {
			auto* b = makeChip(row, forms[i], i == 0);
			tbInitChips.push_back({ b, forms[i].value });
			if (i == 0 && forms.size() > 1) {
				auto* sep = row->makeChild<Ling::Node>();
				sep->setSize(1.f, 20.f);
				sep->setBg(SettingTheme::border);
				sep->setMarginLeft(4.f);
				sep->setMarginRight(10.f);
				sep->setFlexShrink(0.f);
			}
		}
	}

	// 拖拽插入提示：绿色竖条（绝对定位，不参与布局）
	tbInitCursor = row->makeChild<Ling::Node>();
	tbInitCursor->setPositionType(Ling::Position::Absolute);
	tbInitCursor->setSize(2.f, 28.f);
	tbInitCursor->setBg(0x34C759FF);
	tbInitCursor->setBorderRadius(SettingTheme::radius);
	tbInitCursor->hide();

	// 水印：左列输入框（右缘与下面「工具栏尺寸」下拉框的右缘对齐），右列字号滑条。
	// 与尺寸/对齐那一行同款 50% + optionGap/2 分栏，保证右缘严格对齐。
	const bool isWatermarkTool = (wcscmp(def->designId, L"watermark") == 0);
	Ling::Node* numsParent = row;
	if (isWatermarkTool) {
		auto* inputCol = row->makeChild<Ling::Node>();
		inputCol->setWidthPercent(50.f);
		inputCol->setPaddingRight(SettingTheme::optionGap * 0.5f);
		inputCol->setFlexDirection(Ling::FlexDirection::Row);
		inputCol->setAlignItems(Ling::Align::Center);

		auto* numsCol = row->makeChild<Ling::Node>();
		numsCol->setWidthPercent(50.f);
		numsCol->setPaddingLeft(SettingTheme::optionGap * 0.5f);
		numsCol->setFlexDirection(Ling::FlexDirection::Row);
		numsCol->setAlignItems(Ling::Align::Center);
		numsParent = numsCol;

		auto* wi = inputCol->makeChild<Ling::TextBox>();
		wi->setWidthPercent(100.f);
		wi->setHeight(SettingTheme::ctrlH);   // 与设置页常规下拉/输入框同高（32）
		wi->setBorderRadius(SettingTheme::radiusCtl);
		wi->setBorder(1.f, SettingTheme::input);
		wi->setBg(SettingTheme::inputBg);
		wi->setColor(SettingTheme::textPrimary);
		wi->setPadding(8.f, 0.f, 8.f, 0.f);
		wi->setFontSize(12.f);
		wi->setVerticalCenter(true);
		wi->setScrollBarVisible(false);
		wi->setSelectionBgColor(0x34C75966u);
		wi->setPlaceholder(Lang::get(L"setting.tbInitialWmText"));
		wi->setText(s->getToolDesignStr(ToolKey::Watermark, DesignKey::Text, L""));
		wi->onTextChanged.add([this](Ling::TextBox*, const std::wstring& t) {
			// 与属性栏同一个上限：最多 20 个字符
			const std::wstring v = t.size() > 20 ? t.substr(0, 20) : t;
			Setting::get()->setToolDesignStr(ToolKey::Watermark, DesignKey::Text, v);
			this->win->refresh();
			});
	}

	// —— 滑动条 ——
	if (!nums.empty()) {
		// 两条滑条（多边形边数/星形角数 + 线宽）要留在一行：标签与滑条都收窄一点，
		// 空间实在不够时由滑条自己缩，不再把整组换到下一行。
		const bool compact = nums.size() > 1;
		auto* numsBox = numsParent->makeChild<Ling::Node>();
		numsBox->setFlexGrow(1.f);
		numsBox->setFlexShrink(1.f);
		numsBox->setFlexDirection(Ling::FlexDirection::Row);
		numsBox->setAlignItems(Ling::Align::Center);
		// 输入框固定在左列；字号滑条保持原来的位置：整组靠右（不跟着输入框走）
		numsBox->setJustifyContent(Ling::Justify::End);
		for (size_t i = 0; i < nums.size(); ++i) {
			auto& n = nums[i];
			auto* lb = numsBox->makeChild<Ling::Label>();
			lb->setText(Lang::get(n.labelKey));
			lb->setFontSize(12.f);
			lb->setColor(SettingTheme::textSecondary);
			lb->setFlexShrink(0.f);
			lb->setMarginLeft(i == 0 ? 0.f : 12.f);
			lb->setMarginRight(8.f);
			const std::wstring numDesignId = (n.designId && *n.designId) ? n.designId : def->designId;
			const int cur = std::clamp(s->getToolDesignInt(numDesignId, n.key, n.def), n.min, n.max);
			auto* sl = numsBox->makeChild<Ling::Slider>();
			// 两条滑条时长度 100；空间不够由 flexShrink 自己缩，绝不换行
			sl->setWidth(compact ? 100.f : 110.f);
			sl->setFlexShrink(compact ? 1.f : 0.f);
			sl->setHeight(20.f);
			sl->setRange((float)n.min, (float)n.max);
			sl->setStep(1.f);
			sl->setValue((float)cur);
			sl->setTrackColor(SettingTheme::input);
			sl->setFillColor(0x34C759FFu);
			sl->setThumbColor(SettingTheme::primary);
			sl->setHoverThumbColor(SettingTheme::primary);
			auto* val = numsBox->makeChild<Ling::TextBox>();
			val->setWidth(38.f);
			val->setHeight(30.f);   // 与「工具栏主题」四个选项行等高
			val->setFlexShrink(0.f);
			val->setMarginLeft(8.f);
			val->setBorderRadius(SettingTheme::radiusCtl);
			val->setBorder(1.f, SettingTheme::input);
			val->setBg(SettingTheme::inputBg);
			val->setColor(SettingTheme::textPrimary);
			val->setPadding(6.f, 0.f, 6.f, 0.f);
			val->setFontSize(12.f);
			val->setVerticalCenter(true);
			val->setTextAlignCenter(true);
			val->setScrollBarVisible(false);
			val->setSelectionBgColor(0x34C75966u);
			val->setSingleLine(true);   // 回车直接确认并结束编辑
			val->setText(std::to_wstring(cur));
			const std::wstring designId = numDesignId;
			const std::wstring key = n.key;
			const int mn = n.min, mx = n.max;
			// 输入框与滑条双向同步（sync 用于防止回环）。
			// 输入过程中不得回写输入框文本：逐字符夹紧并调用 setText 会改变正在输入的值，
			// 同时清除选区和光标。仅在失焦或按下回车时规范化文本；
			// 输入期间只将合法值实时同步给滑条与设置。
			auto sync = std::make_shared<bool>(false);
			auto applyVal = [this, val, sl, designId, key, mn, mx, sync](bool normalizeText) {
				if (*sync) return;
				std::wstring digits;
				for (wchar_t ch : val->getText()) if (ch >= L'0' && ch <= L'9') digits += ch;
				if (digits.empty()) {
					if (!normalizeText) return;   // 全选删空：等用户输入或失焦回落到最小值
					digits = std::to_wstring(mn);
				}
				const long long raw = _wtoi64(digits.c_str());
				const bool outOfRange = raw < mn || raw > mx;
				if (outOfRange && !normalizeText && raw < mn) return;   // 输入 "20" 途中的 "2"：先原样留着
				const int iv = (int)std::clamp<long long>(raw, mn, mx);
				Setting::get()->setToolDesignInt(designId, key, iv);
				*sync = true;
				if (normalizeText) val->setText(std::to_wstring(iv));
				sl->setValue((float)iv);
				*sync = false;
				this->tbRefreshRestore();
				};
			val->onTextChanged.add([applyVal](Ling::TextBox*, const std::wstring&) { applyVal(false); });
			val->onFocusChanged.add([applyVal, val](Ling::TextBox*, bool focused) {
				if (!focused) applyVal(true);   // 失焦 / 回车：夹紧并正规化显示
				});
			sl->onValueChanged.add([this, designId, key, mn, mx, val, sync](Ling::Slider*, float v) {
				if (*sync) return;
				const int iv = std::clamp((int)std::lround(v), mn, mx);
				Setting::get()->setToolDesignInt(designId, key, iv);
				*sync = true;
				if (!val->isFocused()) val->setText(std::to_wstring(iv));
				*sync = false;
				this->tbRefreshRestore();
				});
		}
	}
}

// 「初始颜色」行回填：色块颜色 / 色号 / 百分比，以及工具行里那颗色块的内圈。
// 正在编辑的输入框不回写文本（否则会清掉光标与选区）。
void WinSettingAppearance::tbRefreshInitialColorRow()
{
	auto* s = Setting::get();
	if (!s) return;
	const uint32_t c = s->getToolInitColor();
	if (tbInitColorBarDot) tbInitColorBarDot->setBg(c);
	if (tbInitColorSwatch) { tbInitColorSwatch->setBg(c); tbInitColorSwatch->setHoverBg(c); }
	tbInitColorUpdating = true;
	if (tbInitColorHex && !tbInitColorHex->isFocused()) {
		wchar_t buf[16];
		swprintf_s(buf, L"#%06X", (unsigned)((c >> 8) & 0xFFFFFF));
		tbInitColorHex->setText(buf);
	}
	if (tbInitColorAlpha && !tbInitColorAlpha->isFocused()) {
		const int pct = (int)std::lround(((c & 0xFFu) * 100.0) / 255.0);
		tbInitColorAlpha->setText(std::to_wstring(pct));
	}
	tbInitColorUpdating = false;
}

void WinSettingAppearance::tbPickInitialColor()
{
	auto* s = Setting::get();
	if (!s || !tbInitColorSwatch) return;
	const uint32_t cur = s->getToolInitColor();
	const int pct = std::clamp((int)std::lround(((cur & 0xFFu) * 100.0) / 255.0), 10, 100);
	// 自绘取色板：色号与透明度一起回写（与行内 #RRGGBB / % 输入框同一份设置）
	SettingUi::openColorPicker(win, tbInitColorSwatch, cur, pct, 10, 100,
		[this](uint32_t rgba, int) {
			auto* st = Setting::get();
			if (!st || rgba == st->getToolInitColor()) return;
			st->setToolInitColor(rgba);
			this->tbRefreshInitialColorRow();
			this->tbRefreshRestore();
			this->win->refresh();
		});
}

namespace {
	// 节点当前可见区域命中（ScrollerBox 滚动只平移视觉，节点 x/y 仍是未滚动坐标）。
	// 直接复用 Node::isPosIn：它会自己沿 parent 链补回祖先滚动偏移，
	// 入参必须是窗口客户区物理坐标（鼠标事件给的正是这个坐标系）。
	bool tbHitVisible(Ling::Node* n, POINT p)
	{
		return n && n->isPosIn(p);
	}
	// 页级绝对定位节点（拖拽幽灵 / 悬停红叉）挂在 page 自身下、不在滚动内容里，
	// 因此相对 page 的坐标 = 光标窗口坐标 − page 原点，再加回 page 自己祖先滚动区的偏移。
	float pageAncestorScrollY(const Ling::Node* node)
	{
		float sy = 0.f;
		for (auto* p = node->parent; p; p = p->parent)
			if (auto* sb = castAs<Ling::ScrollerBox>(p)) sy += sb->getScrollY();
		return sy;
	}
}

void WinSettingAppearance::tbInitDragGhostMove(POINT pos)
{
	if (!tbDragGhost) return;
	// 幽灵是 36×36 逻辑像素，居中对准光标：半边 18 也要按 dpi 换算成物理像素
	const float d = (win->dpi > 0.f) ? win->dpi : 1.f;
	// Node::setPosition 收的是逻辑像素（layout 时再乘 dpi），这里 pos/x 都是物理像素，
	// 必须先除 dpi；否则 125%/150% 缩放下幽灵会按比例越拖越偏。
	const float half = 18.f;
	tbDragGhost->setPosition(Ling::Edge::Left, ((float)pos.x - this->x) / d - half);
	tbDragGhost->setPosition(Ling::Edge::Top,
		((float)pos.y - this->y + pageAncestorScrollY(this)) / d - half);
}

void WinSettingAppearance::tbInitDragDown(POINT pos)
{
	if (!tbInitialOpen || tbInitChips.empty()) return;
	for (size_t i = 0; i < tbInitChips.size(); ++i) {
		auto* chip = tbInitChips[i].first;
		if (!tbHitVisible(chip, pos)) continue;
		tbInitDragging = true;
		tbInitDragMoved = false;
		tbInitDownPos = pos;
		tbInitDragIdx = (int)i;
		tbInitDropIdx = -1;
		if (tbDragGhost) tbDragGhost->hide();
		if (tbInitCursor) tbInitCursor->hide();
		if (tbDragGhost && tbDragGhostIcon) {
			auto it = tbChipGlyphs.find(chip);
			const bool composite = it != tbChipGlyphs.end() && !it->second.second.empty();
			if (it != tbChipGlyphs.end()) tbDragGhostIcon->setText(it->second.first);
			else tbDragGhostIcon->setText(chip->getText());
			// 复合图标（模糊）：把半透明叠字形也画上，否则预览就是一张空卡片
			if (tbDragGhostOverlay) {
				if (composite) {
					tbDragGhostOverlay->setText(it->second.second);
					tbDragGhostOverlay->setColor((SettingTheme::textPrimary & 0xFFFFFF00u) | 0x40u);
					tbDragGhostOverlay->show();
				}
				else {
					tbDragGhostOverlay->hide();
				}
			}
			// 只定位；拖出阈值后才显示，单击不会闪一下拖拽幽灵
			tbInitDragGhostMove(pos);
		}
		return;
	}
}

// 光标落在形态行内时，算出插入位（0..n）；不在行内返回 -1
int WinSettingAppearance::tbInitDropIndexAt(POINT pos) const
{
	if (!tbInitRow || tbInitChips.empty()) return -1;
	if (!tbHitVisible(tbInitRow, pos)) return -1;
	int idx = (int)tbInitChips.size();
	for (size_t i = 0; i < tbInitChips.size(); ++i) {
		auto* c = tbInitChips[i].first;
		if (!c) continue;
		if (pos.x < c->x + c->w / 2.f) { idx = (int)i; break; }
	}
	return idx;
}

void WinSettingAppearance::tbInitDragMove(POINT pos)
{
	if (!tbInitDragging) return;
	if (!tbInitDragMoved) {
		const int dx = std::abs(pos.x - tbInitDownPos.x);
		const int dy = std::abs(pos.y - tbInitDownPos.y);
		if (dx < 4 && dy < 4) return;   // 还没拖出阈值：仍按单击处理
		tbInitDragMoved = true;
		if (tbDragGhost) tbDragGhost->show();
	}
	tbInitDragGhostMove(pos);
	tbInitDropIdx = tbInitDropIndexAt(pos);
	if (tbInitCursor && tbInitRow) {
		if (tbInitDropIdx < 0) tbInitCursor->hide();
		else {
			float x = tbInitRow->x, y = tbInitRow->y;
			if (tbInitDropIdx >= (int)tbInitChips.size()) {
				auto* last = tbInitChips.back().first;
				if (last) { x = last->x + last->w + 3.f; y = last->y; }
			}
			else {
				auto* c = tbInitChips[tbInitDropIdx].first;
				if (c) { x = c->x - 3.f; y = c->y; }
			}
			const float d = (win->dpi > 0.f) ? win->dpi : 1.f;
			tbInitCursor->setPosition(Ling::Edge::Left, (x - tbInitRow->x) / d);
			tbInitCursor->setPosition(Ling::Edge::Top, (y - tbInitRow->y) / d + 4.f);
			tbInitCursor->show();
		}
	}
	win->refresh();
}

void WinSettingAppearance::tbInitDragUp(POINT pos)
{
	if (!tbInitDragging) return;
	tbInitDragging = false;
	const bool dragged = tbInitDragMoved;
	tbInitDragMoved = false;
	if (tbDragGhost) tbDragGhost->hide();
	if (tbInitCursor) tbInitCursor->hide();
	const int from = tbInitDragIdx;
	tbInitDragIdx = -1;
	tbInitDropIdx = -1;
	if (!dragged) {
		// 单击形态 chip：形状工具的多边形/星形、画笔工具的荧光笔可单击；
		// 再次单击同一个 = 取消选中。选中时右侧只显示边数/角数或透明度。
		if (from >= 0 && from < (int)tbInitChips.size()) {
			const int sel = tbInitChips[from].second;
			bool canSelect = false;
			if (tbInitDesignId == L"rect") canSelect = (sel == 2 || sel == 3);
			else if (tbInitDesignId == L"pen") canSelect = (sel == 3);
			if (canSelect) {
				tbInitFormSel = (tbInitFormSel == sel) ? -1 : sel;
				tbRefreshInitialEditor();
			}
		}
		win->refresh();
		return;
	}
	const int drop = tbInitDropIndexAt(pos);
	if (drop < 0 || from < 0 || tbInitDesignId.empty()) { win->refresh(); return; }
	int to = drop;
	if (from < to) --to;                     // 先移除再插入，插入位左移一格
	if (to == from) { win->refresh(); return; }

	// 当前展示顺序 = tbInitChips 的 value 顺序
	std::vector<int> order;
	order.reserve(tbInitChips.size());
	for (auto& c : tbInitChips) order.push_back(c.second);
	const int moved = order[from];
	order.erase(order.begin() + from);
	order.insert(order.begin() + to, moved);

	// 存顺序（首个 = 默认形态），并同步默认形态
	std::wstring seq;
	for (size_t i = 0; i < order.size(); ++i) {
		if (i) seq += L',';
		seq += std::to_wstring(order[i]);
	}
	auto* s = Setting::get();
	s->setToolDesignStr(tbInitDesignId, L"order", seq);
	if (!tbInitFormKey.empty() && !order.empty()) {
		const int newDefault = order.front();
		s->setToolDesignInt(tbInitDesignId, tbInitFormKey, newDefault);
		// 「记忆工具样式」开启时，旧记忆会压住刚改的默认形态：把记忆同步成新默认，
		// 否则把多边形拖到第一位后，下次截图仍会选中之前记忆的矩形。
		if (s->getRememberToolStyle())
			s->setToolLastInt(tbInitDesignId, tbInitFormKey, newDefault);
	}
	tbRefreshInitialToolbar();   // 工具行图标跟随新的默认形态
	tbRefreshInitialEditor();
	tbRebuildZones();            // 显示区/隐藏区 chip + 预览条同步
}

void WinSettingAppearance::tbTogglePreview()
{
    if (!tbPreviewWrap) return;
    tbPreviewShown = !tbPreviewShown;
    // 与「初始属性」互不干扰：只切换预览条本身
    if (tbPreviewShown) tbPreviewWrap->show();
    else tbPreviewWrap->hide();
    tbRefreshPreview();
    tbRefreshActionState();
}

void WinSettingAppearance::tbRefreshPreview()
{
    if (!tbPreviewWrap) return;
    tbPreviewWrap->removeAllChildren();
    if (!tbPreviewShown) return;
    ToolbarTheme::refresh();   // 预览条与实际工具栏共用同一套运行时色板
    const int sizeMode = Setting::get() ? Setting::get()->getToolbarSize() : 1;
    const float previewBtn = (sizeMode == 0) ? 36.f : (sizeMode == 2 ? 27.f : 30.f);
    // 预览图标也按按钮一半缩，和实际工具栏（48/42/38 → 24/21/19）同一比例；
    // 之前图标固定 18，选小号时预览会显得图标挤在一起。
    const float previewIcon = previewBtn * 0.5f;
    // 预览条**镜像实际工具栏**（同一套 ToolbarTheme 常量）——所见即所得：
    // 实际是白底就画白底，另加 1px 描边（白底叠在白色卡片上才看得出边界）。
    auto* bar = tbPreviewWrap->makeChild<Ling::Node>();
    bar->setFlexDirection(Ling::FlexDirection::Row);
    bar->setAlignItems(Ling::Align::Center);
    bar->setBg(ToolbarTheme::background);
    bar->setBorder(ToolbarTheme::borderWidth, ToolbarTheme::border);
    bar->setBorderRadius(ToolbarTheme::borderRadius);
    // 左右留白比上下更大，右端更宽松，模拟真实工具栏（12 / 24）的收尾留白
    bar->setPadding(10.f, 6.f, 14.f, 6.f);
    bar->setMarginBottom(SettingTheme::blockGap);
    for (auto& id : tbActive) {
        if (tbIsSplitId(id)) {
            auto* s = bar->makeChild<Ling::Node>();
            s->setSize(1.f, 16.f);
            s->setBg(ToolbarTheme::splitter);
            s->setMargin(4.f, 0.f, 4.f, 0.f);
            continue;
        }
        auto* b = bar->makeChild<Ling::Button>();
        b->setSize(previewBtn, previewBtn);
        b->setBorderRadius(SettingTheme::radius);
        b->setBg(0);
        b->setHoverBg(ToolbarTheme::hoverBg);
        b->setMarginRight(2.f);
        // 图标配色同实际工具栏：取消=红，确认=绿，其余=主题图标色（正常/停悬两态）
        const bool actCancel = (id == L"cancel" || id == L"close");
        const bool actDone = (id == L"confirm" || id == L"clipboard");
        b->setColor(actCancel ? Icon::ColorCancel : actDone ? Icon::ColorDone : ToolbarTheme::iconNormal);
        b->setHoverColor(actCancel ? Icon::ColorCancel : actDone ? Icon::ColorDone : ToolbarTheme::iconNormal);
        if (id == L"record-time") {
            b->setText(L"00:00");
            b->setFontSize(11.f);
        }
        else {
            // 图标体现该工具的默认形态（如箭头默认换成趣味箭头 → 显示趣味箭头图标）
            auto ic = ToolInitial::iconForSlot(id);
            if (ic.empty()) ic = ToolbarStore::iconOf(id);
            b->setText(ic.empty() ? L"·" : ic);
            b->setFontFamily(Icon::Family);
            b->setFontSize(previewIcon);
            if (ToolInitial::isMosaicBlur() && ToolInitial::defIdOfSlot(id) == L"mosaic") {
                b->setText(L"");
                ToolIcon::overlayGlyph(b, Icon::Blur2, Icon::Blur, previewIcon,
                    ToolbarTheme::iconNormal, ToolIcon::withAlpha(ToolbarTheme::iconNormal, 0x40));
            }
        }
    }
}

// ==================== 显示区 / 隐藏区（chip 拖拽排序） ====================

Ling::Button* WinSettingAppearance::tbMakeChip(const std::wstring& id, bool active)
{
    auto* box = active ? tbActiveBox : tbInactiveBox;
    auto* b = box->makeChild<Ling::Button>();
    bool split = tbIsSplitId(id);
    b->setMargin(0.f, 0.f, 6.f, 6.f);
    b->setBorderRadius(SettingTheme::radiusSm);
    if (split) {
        // 分隔符：方形 chip + 居中的 1px 竖线（自绘，水平居中 → 悬停底色左右对称）
        b->setSize(16.f, 36.f);
        auto* line = b->makeChild<Ling::Node>();
        line->setPositionType(Ling::Position::Absolute);
        line->setPosition(Ling::Edge::Left, 7.5f);   // (16-1)/2：精确居中
        line->setPosition(Ling::Edge::Top, 8.f);
        line->setSize(1.f, 20.f);
        line->setBg(0x33333359u);                    // #333 @ 35%
    }
    else {
        // 工具图标统一方形
        b->setSize(36.f, 36.f);
        if (id == L"record-time") {
            b->setText(L"00:00");
            b->setFontSize(10.f);
        }
        else {
            // 图标体现该工具的默认形态（与预览条 / 实际工具栏一致）
            auto ic = ToolInitial::iconForSlot(id);
            if (ic.empty()) ic = ToolbarStore::iconOf(id);
            b->setText(ic.empty() ? L"·" : ic);
            b->setFontFamily(Icon::Family);
            b->setFontSize(Icon::SizeSm);
            if (ToolInitial::isMosaicBlur() && ToolInitial::defIdOfSlot(id) == L"mosaic") {
                b->setText(L"");
                ToolIcon::overlayGlyph(b, Icon::Blur2, Icon::Blur, Icon::SizeSm,
                    SettingTheme::textPrimary, ToolIcon::withAlpha(SettingTheme::textPrimary, 0x40));
            }
        }
    }
    tbStyleChip(b, id, active);
    // 悬停文字提示
    if (tbTip_) {
        std::wstring tip = tbTipText(id);
        if (!tip.empty()) tbTip_->bind(b, tip);
    }
    // 显示区可移除的工具：悬停时右上角浮出一个红叉。
    // 叉**不能挂在 chip 下**（chip 有圆角 clip，会把伸到角外的部分裁掉），
    // 所以用页级共享的 tbChipClose，由这里在悬停时把它挪到本 chip 的角上。
    if (active && !split && !tbLocked(id) && id != L"record-time") {
        b->onEnter.add([this, b, id](Ling::Button*) { this->tbShowChipClose(b, id); });
        b->onLeave.add([this](Ling::Button*) { this->tbHideChipClose(); });
    }
    return b;
}

// 把共享红叉移到 chip 的右上角外侧（跨在角上）
void WinSettingAppearance::tbShowChipClose(Ling::Button* chip, const std::wstring& id)
{
    if (!tbChipClose || !chip) return;
    tbChipCloseId = id;
    const float d = (win->dpi > 0.f) ? win->dpi : 1.f;
    const float scrollY = pageAncestorScrollY(this);
    // chip->x/y 是"未滚动"的窗口绝对坐标；红叉挂在本页下，坐标只需换成页内坐标
    // （本页自身不随栏内滚动平移，补页祖先滚动即可）。
    // 贴紧右上角：只外伸 4px（14px 圆点 → 10px 压在图标上、4px 探出去），别悬得太远
    // chip/this 的 x/y 是物理像素，setPosition 还会再乘 dpi：先除回逻辑像素。
    // 之前直接把物理差值传给 setPosition，非 100% 缩放下红叉会按比例偏到别的格子上。
    const float chipRight = chip->x + chip->w;
    tbChipClose->setPosition(Ling::Edge::Left, (chipRight - this->x) / d - 10.f);
    tbChipClose->setPosition(Ling::Edge::Top, (chip->y - this->y + scrollY) / d - 4.f);
    // 提到最前：chip 是在叉之后创建的，不提升会被 chip 盖住
    for (auto it = children.begin(); it != children.end(); ++it) {
        if (it->get() == tbChipClose) {
            auto owned = std::move(*it);
            children.erase(it);
            children.push_back(std::move(owned));
            break;
        }
    }
    tbChipClose->setVisible(true);
    win->refresh();
}

void WinSettingAppearance::tbHideChipClose()
{
    if (tbChipClose) tbChipClose->setVisible(false);
}

// chip 悬停文字
std::wstring WinSettingAppearance::tbTipText(const std::wstring& id) const
{
    if (id == L"record-time") return L"录制时长";
    if (tbIsSplitId(id)) return (id == L"split-extra") ? L"拖入工具栏添加分隔符" : L"分隔符";
    // 马赛克切到「模糊」时，槽位文案跟着改名
    if (const wchar_t* nk = ToolInitial::nameKeyForSlot(id)) return Lang::get(nk);
    struct M { const wchar_t* id; const wchar_t* key; };
    static const M kMap[] = {
        { L"show-cursor", L"tool.showCursor" },
        { L"rect", L"tool.rect" },
        { L"ellipse", L"tool.ellipse" },
        { L"arrow", L"tool.arrow" },
        { L"pen", L"tool.pen" },
        { L"text", L"tool.text" },
        { L"serial-number", L"tool.number" },
        { L"mosaic", L"tool.mosaic" },
        { L"eraser", L"tool.eraser" },
        { L"undo", L"tool.undo" },
        { L"extra", L"cap.video" },
        { L"fixed", L"tool.pin" },
        { L"ocr", L"cap.ocr" },
        { L"translate", L"tool.translate" },
        { L"scroll-screenshot", L"cap.long" },
        { L"snapshot", L"tool.snapshot" },
        { L"save", L"tool.save" },
        { L"cancel", L"tool.cancel" },
        { L"confirm", L"tool.clipboard" },
        { L"video-play", L"video.startRecord" },
        { L"video-audio", L"video.recordSystem" },
        { L"video-mic", L"video.recordMic" },
        { L"video-gif", L"video.outputGif" },
        { L"laser-pointer", L"tool.fadePen" },
        { L"reset-canvas", L"tool.resetCanvas" },
        { L"mouse-through", L"tool.mouseThrough" },
        { L"whiteboard", L"tool.whiteboard" },
        { L"show-border", L"pin.showBorder" },
        { L"opacity", L"pin.opacityTool" },
    };
    for (const auto& m : kMap) if (id == m.id) return Lang::get(m.key);
    return {};
}

// 拖拽幽灵：跟手显示被拖的图标（绝对定位在本页内；坐标从窗口客户区换算到页内）
void WinSettingAppearance::tbShowGhost(const std::wstring& id, POINT pos)
{
    if (!tbGhost || !tbGhostIcon) return;
    if (tbIsSplitId(id)) {
        tbGhostIcon->setText(L"｜");
        tbGhostIcon->setFontFamily(L"");
        tbGhostIcon->setFontSize(14.f);
    }
    else if (id == L"record-time") {
        tbGhostIcon->setText(L"00:00");
        tbGhostIcon->setFontFamily(L"");
        tbGhostIcon->setFontSize(10.f);
    }
    else {
        auto ic = ToolInitial::iconForSlot(id);
        if (ic.empty()) ic = ToolbarStore::iconOf(id);
        tbGhostIcon->setText(ic.empty() ? L"·" : ic);
        tbGhostIcon->setFontFamily(Icon::Family);
        tbGhostIcon->setFontSize(Icon::SizeSm);
    }
    const float d = (win->dpi > 0.f) ? win->dpi : 1.f;
    const float half = 18.f;
    // 幽灵挂在本页下（不在滚动内容里）：不能用栏内滚动量补偿，只补页自身祖先滚动
    const float scrollY = pageAncestorScrollY(this);
    tbGhost->setPosition(Ling::Edge::Left, ((float)pos.x - this->x) / d - half);
    tbGhost->setPosition(Ling::Edge::Top, ((float)pos.y - this->y + scrollY) / d - half);
    tbGhost->show();
    win->refresh();
}

void WinSettingAppearance::tbHideGhost()
{
    if (tbGhost) {
        tbGhost->hide();
        win->refresh();
    }
}

void WinSettingAppearance::tbStyleChip(Ling::Button* b, const std::wstring& id, bool active)
{
    bool split = tbIsSplitId(id);
    bool locked = active && tbLocked(id);
    if (split) {
        b->setBorder(0, 0);
        b->setBg(0);
        b->setColor(SettingTheme::textTertiary);
    }
    else {
        b->setBorder(1.f, locked ? SettingTheme::input : SettingTheme::border);
        b->setBg(locked ? SettingTheme::secondary : SettingTheme::cardBg);
        // 取消=红、完成=绿（同实际工具栏与预览条），其余常规灰
        b->setColor((id == L"cancel" || id == L"close") ? Icon::ColorCancel
            : (id == L"confirm" || id == L"clipboard") ? Icon::ColorDone
            : (locked ? SettingTheme::textMuted : SettingTheme::textPrimary));
    }
    b->setHoverBg(SettingTheme::accent);
    b->setHoverColor(SettingTheme::textPrimary);
}

void WinSettingAppearance::tbBuildChips(Ling::Node* box,
    const std::vector<std::wstring>& ids, bool active)
{
    box->removeAllChildren();
    auto& list = active ? tbChips : tbHidden;
    list.clear();
    for (auto& id : ids) {
        list.push_back(tbMakeChip(id, active));
    }
    // 隐藏区：只要没有"分隔线以外"的工具出现，就显示居中的预留提示文字
    if (!active) {
        bool anyTool = false;
        for (auto& id : ids) if (!tbIsSplitId(id)) { anyTool = true; break; }
        if (!anyTool) {
            auto* hint = box->makeChild<Ling::Label>();
            hint->setText(Lang::get(L"setting.tbDropHint"));
            hint->setFontSize(12.f);
            hint->setColor(SettingTheme::textMuted);
            hint->setFlexGrow(1.f);
            hint->setJustifyContent(Ling::Justify::Center);
            hint->setMarginLeft(8.f);
        }
    }
    // 插入位置光标：绿色竖条，拖拽时显示；绝对定位，不参与 flex 布局
    auto* cursor = box->makeChild<Ling::Node>();
    cursor->setPositionType(Ling::Position::Absolute);
    cursor->setSize(2.f, 28.f);
    cursor->setBg(0x34C759FF);
    cursor->setBorderRadius(SettingTheme::radius);
    cursor->hide();
    if (active) tbCursorActive = cursor; else tbCursorInactive = cursor;
}

void WinSettingAppearance::tbOnDown(POINT pos, bool right)
{
    tbDragging = false;
    tbDragId.clear();
    if (right || !tbScroller) return;
    // 初始属性展开时两张卡片已隐藏：不响应 chip 命中（隐藏节点仍保有旧几何坐标）
    if (tbInitialOpen) return;
    // 其它弹层打开时（如类型下拉）不响应 chip
    if (SettingUi::hasPopup()) return;
    // 命中检测直接吃窗口客户区坐标：chip 在滚动内容里，isPosIn 会自己补滚动偏移
    //（之前先 +scrollY 再交给 isPosIn，滚动后等于补了两遍，按下的位置和看到的对不上）
    POINT c = pos;
    tbDragChip = nullptr;
    for (size_t i = 0; i < tbChips.size(); i++) {
        if (tbChips[i] && tbChips[i]->isPosIn(c)) {
            tbDragId = (i < tbActive.size()) ? tbActive[i] : std::wstring{};
            tbDragFrom = 0;
            tbDragChip = tbChips[i];
            break;
        }
    }
    if (tbDragId.empty()) {
        for (size_t i = 0; i < tbHidden.size(); i++) {
            if (tbHidden[i] && tbHidden[i]->isPosIn(c)) {
                tbDragId = (i < tbInactive.size()) ? tbInactive[i] : std::wstring{};
                tbDragFrom = 1;
                tbDragChip = tbHidden[i];
                break;
            }
        }
    }
    if (tbDragId.empty()) return;
    if (tbLocked(tbDragId)) { tbDragId.clear(); tbDragChip = nullptr; return; }
    tbDragStart = pos;
    tbDragLast = pos;
    tbDragTo = -1;
    tbDropIndex = -1;
    tbLiveDropTo = -1;
    tbLiveDropIndex = -1;
    tbHideGhost();
    tbHideChipClose();
    if (!tbDragHooked) {
        auto weakTb = getWeakThis();
        tbMoveTok = win->onMouseMove.add([this, weakTb](POINT p) {
            if (!weakTb.lock()) return;
            this->tbOnMove(p);
            });
        tbUpTok = win->onMouseUp.add([this, weakTb](POINT p, bool r) {
            if (!weakTb.lock()) return;
            this->tbOnUp(p, r);
            });
        tbDragHooked = true;
    }
}

void WinSettingAppearance::tbOnMove(POINT pos)
{
    if (tbDragId.empty()) return;
    tbDragLast = pos;
    if (!tbDragging) {
        int dx = std::abs(pos.x - tbDragStart.x);
        int dy = std::abs(pos.y - tbDragStart.y);
        if (dx + dy > 6) {
            tbDragging = true;   // 拖拽时原 chip 保持原样（跟手幽灵已足够）
        }
    }
    if (!tbDragging) return;
    // 实时计算落点（区 + 插入位），并高亮目标插槽
    POINT c = tbToContent(pos);
    // 区判定用窗口坐标（isPosIn 内部补滚动）；插入位与 chip->y 比较，需要内容坐标
    tbLiveDropTo = tbHitZone(pos, tbDragFrom);
    tbLiveDropIndex = tbComputeDropIndex(c, tbLiveDropTo);
    tbUpdateDropHint();
    // 跟手的拖拽幽灵（图标随光标走）
    tbShowGhost(tbDragId, pos);
}

int WinSettingAppearance::tbComputeDropIndex(POINT c, int toZone) const
{
    const auto& chips = (toZone == 0) ? tbChips : tbHidden;
    int index = 0;
    if (!chips.empty()) {
        int best = 0;
        float bestDy = 1e9f;
        for (size_t i = 0; i < chips.size(); i++) {
            if (!chips[i]) continue;
            float dy = std::fabs((chips[i]->y + chips[i]->h / 2.f) - c.y);
            if (dy < bestDy) { bestDy = dy; best = (int)i; }
        }
        float rowY = chips[best] ? chips[best]->y : 0.f;
        float rowH = chips[best] ? chips[best]->h : 0.f;
        index = (int)chips.size();
        for (size_t i = 0; i < chips.size(); i++) {
            if (!chips[i]) continue;
            if (std::fabs(chips[i]->y - rowY) >= rowH / 2.f) continue;
            if (c.x < chips[i]->x + chips[i]->w / 2.f) { index = (int)i; break; }
        }
    }
    // 隐藏区与 tbDrop 保持一致：工具恒落在模板分隔符之后（索引 >= 1）
    if (toZone == 1) index = std::max(1, index);
    return index;
}

void WinSettingAppearance::tbUpdateDropHint()
{
    // 先隐藏上一次的光标
    if (tbCursorActive) tbCursorActive->hide();
    if (tbCursorInactive) tbCursorInactive->hide();
    const auto& chips = (tbLiveDropTo == 0) ? tbChips : tbHidden;
    auto* cursor = (tbLiveDropTo == 0) ? tbCursorActive : tbCursorInactive;
    auto* hostBox = (tbLiveDropTo == 0) ? tbActiveBox : tbInactiveBox;
    if (!cursor || !hostBox) return;
    int idx = tbLiveDropIndex;
    if (idx < 0) return;
    // 在插入位（该 chip 左侧 / 列表末尾）显示绿色竖条，高度与图标行对齐。
    // chip->x/y 是"未滚动"的窗口绝对坐标，而 cursor 是 hostBox 的子节点（绝对定位相对 hostBox），
    // 所以这里必须减去 hostBox 的原点。
    float x = hostBox->x, y = hostBox->y;
    if (!chips.empty()) {
        if (idx >= (int)chips.size()) {
            auto* last = chips.back();
            if (!last) return;
            x = last->x + last->w + 3.f;
            y = last->y;
        }
        else {
            auto* c = chips[idx];
            if (!c) return;
            x = c->x - 3.f;
            y = c->y;
        }
    }
    const float d = (win->dpi > 0.f) ? win->dpi : 1.f;
    cursor->setPosition(Ling::Edge::Left, (x - hostBox->x) / d);
    cursor->setPosition(Ling::Edge::Top, (y - hostBox->y) / d + 4.f);
    cursor->setHeight(28.f);
    cursor->show();
}

void WinSettingAppearance::tbClearDropHint()
{
    // 隐藏插入光标 + 恢复被拖动 chip 的原始样式（此时 chip 仍存活，可安全改样式）
    if (tbCursorActive) tbCursorActive->hide();
    if (tbCursorInactive) tbCursorInactive->hide();
    tbHideGhost();
    if (tbDragChip && !tbDragId.empty()) {
        tbStyleChip(tbDragChip, tbDragId, tbDragFrom == 0);
    }
    tbDragChip = nullptr;
    tbLiveDropTo = -1;
    tbLiveDropIndex = -1;
}

void WinSettingAppearance::tbOnUp(POINT pos, bool right)
{
    if (tbDragId.empty()) return;
    bool wasDrag = tbDragging;
    int fromZone = tbDragFrom;
    if (tbDragHooked) {
        win->onMouseMove.remove(tbMoveTok);
        win->onMouseUp.remove(tbUpTok);
        tbDragHooked = false;
    }
    // 先清掉拖拽期间的插入高亮 / "被拿起"样式（chip 仍存活，安全），再走后续逻辑
    tbClearDropHint();
    if (right) { tbDragId.clear(); tbDragging = false; tbDragFrom = -1; return; }
    if (wasDrag) {
        POINT c = tbToContent(pos);
        // 与 tbOnMove 一致：区判定用窗口坐标，插入位用内容坐标
        int toZone = tbHitZone(pos, fromZone);
        tbDragTo = toZone;
        tbDropIndex = tbComputeDropIndex(c, toZone);
        tbDrop();
    }
    else {
        tbToggleItem();
    }
}

void WinSettingAppearance::tbToggleItem()
{
    if (tbDragId.empty()) return;
    // 点击行为：跨区移动；显示区分隔符点击删除；隐藏区模板点击无操作
    if (tbDragFrom == 1 && tbIsSplitId(tbDragId)) {
        tbDragId.clear(); tbDragging = false; tbDragFrom = -1;
        return;
    }
    tbDragTo = 1 - tbDragFrom;
    tbDropIndex = (tbDragTo == 1) ? (int)tbInactive.size() : (int)tbActive.size();
    tbDrop();
}

void WinSettingAppearance::tbDrop()
{
    if (tbDragId.empty()) return;
    std::wstring id = tbDragId;
    int fromZone = tbDragFrom;
    int toZone = tbDragTo;
    int insertIndex = tbDropIndex;
    // 清拖拽态
    tbDragId.clear();
    tbDragging = false;
    tbDragFrom = -1;
    tbDragTo = -1;
    tbDropIndex = -1;

    if (toZone == 1 && tbLocked(id)) return;
    if (toZone == 1 && id == L"split-extra" && fromZone == 1) return;
    int dropIndex = insertIndex;
    if (toZone == 1 && id != L"split-extra") dropIndex = std::max(1, dropIndex);

    // 模板分隔符拖入显示区：复制新分隔符
    if (fromZone == 1 && id == L"split-extra" && toZone == 0) {
        std::wstring movingId = tbNextSplitId();
        dropIndex = std::clamp(dropIndex, 0, (int)tbActive.size());
        tbActive.insert(tbActive.begin() + dropIndex, movingId);
        tbInactive = tbNormalizeInactive(tbInactive);
        tbPersist();
        tbRebuildZones();
        return;
    }
    // 显示区分隔符拖到隐藏区：只删除
    if (fromZone == 0 && tbIsSplitId(id) && toZone == 1) {
        tbVecErase(tbActive, id);
        tbInactive = tbNormalizeInactive(tbInactive);
        tbPersist();
        tbRebuildZones();
        return;
    }

    auto& fromList = (fromZone == 0) ? tbActive : tbInactive;
    int fromIndex = -1;
    for (size_t i = 0; i < fromList.size(); i++) {
        if (fromList[i] == id) { fromIndex = (int)i; break; }
    }
    if (fromIndex < 0) return;
    fromList.erase(fromList.begin() + fromIndex);

    if (fromZone == toZone) {
        int insertAt = (fromIndex < dropIndex) ? dropIndex - 1 : dropIndex;
        insertAt = (toZone == 1) ? std::max(1, insertAt) : std::max(0, insertAt);
        insertAt = std::min(insertAt, (int)fromList.size());
        fromList.insert(fromList.begin() + insertAt, id);
        if (toZone == 1) tbInactive = tbNormalizeInactive(fromList);
    }
    else {
        auto& toList = (toZone == 0) ? tbActive : tbInactive;
        int insertAt = std::clamp(dropIndex, 0, (int)toList.size());
        if (toZone == 1) insertAt = std::max(1, insertAt);
        toList.insert(toList.begin() + insertAt, id);
        if (toZone == 1) tbInactive = tbNormalizeInactive(toList);
        else tbInactive = tbNormalizeInactive(fromList);
    }
    tbPersist();
    tbRebuildZones();
}

bool WinSettingAppearance::tbLocked(const std::wstring& id) const
{
    switch (tbKind) {
    case 0: return id == L"cancel" || id == L"confirm";
    case 1: return id == L"video-play" || id == L"video-pause" || id == L"record-time"
                || id == L"cancel" || id == L"confirm";
    case 2: return id == L"cancel";
    case 3: return id == L"cancel" || id == L"confirm";
    }
    return false;
}

std::wstring WinSettingAppearance::tbNextSplitId()
{
    int i = 0;
    while (tbVecHas(tbActive, L"split-" + std::to_wstring(i))) ++i;
    return L"split-" + std::to_wstring(i);
}

POINT WinSettingAppearance::tbToContent(POINT pos) const
{
    if (tbScroller) pos.y += (int)tbScroller->getScrollY();
    return pos;
}

int WinSettingAppearance::tbHitZone(POINT p, int fallback) const
{
    if (tbActiveBox && tbActiveBox->isPosIn(p)) return 0;
    if (tbInactiveBox && tbInactiveBox->isPosIn(p)) return 1;
    return fallback;
}

// ==================== 工具栏主题色板 ====================

void WinSettingAppearance::tbBuildTheme(Ling::Node* host)
{
    // 工具栏尺寸 / 工具栏对齐同一行，左右各半。对齐原先在「功能设置 → 其他功能」，
    // 挪到外观设置后跟尺寸放在一起，改完能立刻看到工具栏重排。
    auto* sizeRow = host->makeChild<Ling::Node>();
    sizeRow->setFlexDirection(Ling::FlexDirection::Row);
    sizeRow->setWidthPercent(100.f);
    auto* sizeCol = sizeRow->makeChild<Ling::Node>();
    sizeCol->setWidthPercent(50.f);
    sizeCol->setPaddingRight(SettingTheme::optionGap * 0.5f);
    auto* alignCol = sizeRow->makeChild<Ling::Node>();
    alignCol->setWidthPercent(50.f);
    alignCol->setPaddingLeft(SettingTheme::optionGap * 0.5f);

    auto* sizeDdl = SettingUi::selectRow(sizeCol, Lang::get(L"setting.tbSize"),
        { Lang::get(L"setting.tbSizeLarge"), Lang::get(L"setting.tbSizeMedium"),
          Lang::get(L"setting.tbSizeSmall") },
        Setting::get()->getToolbarSize(),
        [this](int idx, const std::wstring&) {
            Setting::get()->setToolbarSize(idx);
            this->tbRefreshPreview();
        }, true);
    auto* alignDdl = SettingUi::selectRow(alignCol, Lang::get(L"setting.toolbarAlign"), L"",
        { Lang::get(L"setting.alignLeft"), Lang::get(L"setting.alignRight"),
          Lang::get(L"setting.alignCenter") },
        Setting::get()->getCaptureToolbarAlign(),
        [this](int idx, const std::wstring&) {
            Setting::get()->setCaptureToolbarAlign(idx);
            this->tbRefreshRestore();
            // 截图会话正开着：立即按新对齐重排（用户手动拖过工具栏时以手动位置为准）
            if (auto* cap = WinCap::get()) cap->layoutTools();
        }, true, Lang::get(L"setting.toolbarAlignTip"));
    // 与「全局热键」设置行同高，不再套一层大卡片。
    auto compactRow = [](Ling::Button* ddl) {
        if (!ddl || !ddl->parent || !ddl->parent->parent) return;
        auto* row = ddl->parent->parent;
        row->setHeight(SettingTheme::hotkeyRowH);
        row->setPadding(SettingTheme::sp4, 0,
            (SettingTheme::hotkeyRowH - SettingTheme::ctrlH) * 0.5f, 0);
    };
    compactRow(sizeDdl);
    compactRow(alignDdl);

    auto* card = SettingUi::card(host);
    card->setBorderRadius(SettingTheme::radiusRow);
    auto* title = card->makeChild<Ling::Label>();
    title->setText(Lang::get(L"setting.tbTheme"));
    title->setFontSize(13.f);
    title->setColor(SettingTheme::textPrimary);
    title->setMarginBottom(SettingTheme::blockGap);

    const wchar_t* labels[] = {
        L"setting.tbThemeFollow", L"setting.tbThemeDark",
        L"setting.tbThemeLight", L"setting.tbThemeCustom"
    };
    // 2 列网格：4 个主题项各占一半宽度，紧凑排布
    auto* grid = card->makeChild<Ling::Node>();
    grid->setFlexDirection(Ling::FlexDirection::Column);
    grid->setWidthPercent(100.f);
    const float cellGap = 8.f;
    auto buildCell = [this, cellGap, &labels](Ling::Node* row, int i, const ToolbarStore::Colors& colors) {
        auto* cell = row->makeChild<Ling::Node>();
        cell->setFlexGrow(1.f);            // 两列等分剩余空间
        cell->setFlexShrink(1.f);          // 允许收缩：窄窗口时压缩到可用宽度，配合内部色块换行，不被固定最小宽度剪裁
        cell->setWidthPercent(0.f);        // 基础宽度归零，配合 flexGrow 让两列严格等宽而非按内容长短分配
        cell->setMarginLeft((i % 2 == 1) ? cellGap : 0.f);   // 列间留缝；等分布局下右列右缘正好贴着卡片内容右缘，不溢出
        cell->setFlexDirection(Ling::FlexDirection::Row);
        cell->setAlignItems(Ling::Align::Center);
        cell->setPadding(6.f, 8.f, 6.f, 8.f);
        cell->setBorderRadius(SettingTheme::radiusSm);
        cell->setBorder(1.f, SettingTheme::border);

        auto* swatches = cell->makeChild<Ling::Node>();
        swatches->setFlexDirection(Ling::FlexDirection::Row);
        swatches->setAlignItems(Ling::Align::Center);
        swatches->setFlexGrow(1.f);
        swatches->setFlexShrink(1.f);      // 允许收缩
        swatches->setFlexWrap(Ling::Wrap::Wrap);   // 色块空间不足时自动换行，避免溢出卡片被剪裁
        // 色块：外圈 = 描边色「实心圆」，内圆 = 色槽色「实心圆」→ 叠出 1px 圆环。
        // 不用 setBorder 描边：1px 描边外沿与圆角 clip 边缘重合会被二次抗锯齿，正是"灰描边噪点"的来源。
        for (int s = 0; s < 5; s++) {   // 5 个色槽：背景 / 停悬 / 图标 / 选中 / 框选
            const bool editable = (i == 3);
            Ling::Node* ring = nullptr;
            if (editable) {
                auto* sw = swatches->makeChild<Ling::Button>();
                sw->setHoverBg(SettingTheme::border);   // 悬停不变色
                int slot = s;
            sw->onClick.add([this, slot, sw](Ling::Button*) { this->tbPickColor(slot, sw); });
                // 悬停文字提示：告诉用户点的是哪个颜色（背景颜色 / 图标颜色 …），与 chip 提示同一套 Tip
                if (tbTip_) tbTip_->bind(sw, std::wstring(ToolbarStore::slotName(s)) + L"颜色");
                ring = sw;
            }
            else {
                ring = swatches->makeChild<Ling::Node>();
            }
            ring->setSize(16.f, 16.f);
            ring->setBorderRadius(SettingTheme::radiusFull);   // 正圆
            ring->setBg(SettingTheme::border);
            ring->setAlignItems(Ling::Align::Center);
            ring->setJustifyContent(Ling::Justify::Center);
            ring->setFlexShrink(0.f);
            ring->setMarginRight(4.f);

            auto* inner = ring->makeChild<Ling::Node>();
            inner->setSize(14.f, 14.f);
            inner->setBorderRadius(SettingTheme::radiusFull);
            inner->setBg(tbSlotColor(colors, s));
            inner->setFlexShrink(0.f);
            if (editable) tbCustomSwatches[s] = inner;
        }

        auto* lab = cell->makeChild<Ling::Label>();
        lab->setText(Lang::get(labels[i]));
        lab->setFontSize(12.f);
        lab->setColor(SettingTheme::textPrimary);
        lab->setFlexShrink(1.f);       // 允许收缩：窄窗口时随可用宽度收缩，避免被固定最小宽度剪裁
        lab->setMarginRight(8.f);

        // 单选按钮「大圆套小圆」：外层实心圆（环色）+ 中层白色实心圆（挖空成圆环）+ 中心实心圆点。
        // 全程实心圆、不用描边 → 无描边/clip 双重抗锯齿噪点；选中态整体绿色（外环 + 内点）。
        auto* radio = cell->makeChild<Ling::Button>();
        radio->setSize(16.f, 16.f);
        radio->setBorderRadius(SettingTheme::radiusFull);   // 正圆
        radio->setBg(SettingTheme::input);
        radio->setHoverBg(SettingTheme::input);
        radio->setAlignItems(Ling::Align::Center);
        radio->setJustifyContent(Ling::Justify::Center);
        radio->setFlexShrink(0.f);
        auto* hole = radio->makeChild<Ling::Node>();        // 白色内圆 → 与外圈叠成圆环
        hole->setSize(12.f, 12.f);
        hole->setBorderRadius(SettingTheme::radiusFull);
        hole->setBg(SettingTheme::card);
        hole->setAlignItems(Ling::Align::Center);
        hole->setJustifyContent(Ling::Justify::Center);
        hole->setFlexShrink(0.f);
        auto* dot = hole->makeChild<Ling::Node>();          // 中心点（选中=绿）
        dot->setSize(6.f, 6.f);
        dot->setBorderRadius(SettingTheme::radiusFull);
        dot->setBg(0);
        dot->setFlexShrink(0.f);
        int idx = i;
        radio->onClick.add([this, idx](Ling::Button*) {
            ToolbarStore::setModeId(idx);
            this->tbRefreshTheme();
            this->tbRefreshPreview();
            });
        tbThemeRadios[i] = radio;
        tbThemeDots[i] = dot;
    };

    // 两行 × 两列
    for (int row = 0; row < 2; row++) {
        auto* rowNode = grid->makeChild<Ling::Node>();
        rowNode->setFlexDirection(Ling::FlexDirection::Row);
        rowNode->setWidthPercent(100.f);
        if (row == 0) rowNode->setMarginBottom(cellGap);
        for (int col = 0; col < 2; col++) {
            int i = row * 2 + col;
            auto colors = (i == 0) ? ToolbarStore::systemPreset()
                : (i == 1)          ? ToolbarStore::darkPreset()
                : (i == 2)          ? ToolbarStore::lightPreset()
                                    : ToolbarStore::custom();
            buildCell(rowNode, i, colors);
        }
    }
    tbRefreshTheme();
}

void WinSettingAppearance::tbRefreshTheme()
{
    // 主题变了 → 把新色板刷进 ToolbarTheme（预览条与后续工具栏共用同一套运行时颜色）
    ToolbarTheme::refresh();
    constexpr uint32_t kGreen = 0x34C759FFu;   // 与主题 accent/选中绿一致
    const int cur = ToolbarStore::modeId();
    for (int i = 0; i < 4; i++) {
        if (!tbThemeRadios[i]) continue;
        const bool on = (i == cur);
        const uint32_t ring = on ? kGreen : SettingTheme::input;
        // 大圆套小圆：外圈实心圆 = 环色；中心点 = 绿（选中）/ 透明（未选）。
        // 注意：Button::setBg 在 isHover(鼠标悬停) 时只更新内部缓存、不写入 visual，
        // 故把 hover 态也设成同一颜色，点击瞬间(必然悬停)即立刻刷新出选中外观。
        tbThemeRadios[i]->setBg(ring);
        tbThemeRadios[i]->setHoverBg(ring);
        if (tbThemeDots[i]) tbThemeDots[i]->setBg(on ? kGreen : 0u);
    }
    auto c = ToolbarStore::custom();
    for (int s = 0; s < 5; s++) {
        if (!tbCustomSwatches[s]) continue;
        tbCustomSwatches[s]->setBg(tbSlotColor(c, s));
    }
}

void WinSettingAppearance::tbPickColor(int slot, Ling::Button* anchor)
{
    if (slot < 0 || slot >= 5 || !anchor) return;
    SettingUi::closePopup(win);   // 先收起可能打开的其它弹层
    // 自绘取色板：设置页的工具主题自定义色与其它自定义颜色用同一套色板
    const uint32_t curCol = tbSlotColor(ToolbarStore::custom(), slot);
    const int pct = std::clamp((int)std::lround(((curCol & 0xFFu) * 100.0) / 255.0), 10, 100);
    SettingUi::openColorPicker(win, anchor, curCol, pct, 10, 100,
        [this, slot](uint32_t v, int) {
            auto c = ToolbarStore::custom();
            switch (slot) {
            case 0: c.primary = v; break;
            case 1: c.hover = v; break;
            case 2: c.icon = v; break;
            case 3: c.accent = v; break;
            case 4: c.selection = v; break;
            }
            ToolbarStore::applyCustom(c, true);
            tbRefreshTheme();
            tbRefreshPreview();
        });
}
