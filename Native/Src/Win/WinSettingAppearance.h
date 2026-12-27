#pragma once
#include <include/Ling.h>
#include <array>
#include <string>
#include <unordered_map>
#include <vector>
#include "SettingWidgets.h"
#include "../Tool/ToolbarStore.h"
/**
 * 外观设置页（2 个固定 Tab：工具栏外观 / 软件外观）。
 * 安装「轻雪晾衣架」组件后，导航条额外显示「轻雪晾衣架」Tab。
 * Tab 0 工具栏外观：工具栏类型切换 / 显隐 / 拖拽排序 /
 * 恢复默认 / 预览效果 / 主题色板（4 模式 + 6 色槽自定义）。
 * 数据层（布局+色板）走 ToolbarStore，纯 C++ 与 UI 解耦，运行时工具栏后续直接消费。
 */
class WinSettingAppearance:public Ling::Node
{
public:
	WinSettingAppearance(Ling::WinBase* parent);
	~WinSettingAppearance();
	void hideSelectBox(); // 保留：语言下拉浮层仍然挂在 body 下
private:
	// 「初始属性」工具行的按钮缓存：点选工具时只改选中样式，不整行重建（避免图标集体闪一下）
	struct InitialToolBtn {
		Ling::Button* btn{ nullptr };
		std::wstring id;
		Ling::Node* overlay{ nullptr };   // 复合图标（马赛克→模糊）的叠层
	};
	void showTab(int index);
	void buildTabActions(Ling::Node* row);
	void buildSegTabs(Ling::Node* row);        // 顶部分段胶囊（Tab0 为「标题+▾下拉」组合）
	void segHighlight(int index);              // 程序化高亮选中段（不触发 onChange）
	void tbShowKindMenu();                     // Tab0 ▾ 下拉：工具栏类型菜单
	void tbUpdateKindTitle();                  // 刷新 Tab0 标题（××工具栏外观）

	void buildToolbarTab(Ling::Node* host);    // Tab 0
	void buildRackTab(Ling::Node* host);       // Tab 2（仅安装晾衣架组件时存在）
	void setRackTheme(int theme);
	void styleRackThemeButtons();
	void buildAppTab(Ling::Node* host);        // Tab 1：自启+语言+主题+贴图边框

	// Tab 1 内部子组件
	void initAutoStartCtrls(Ling::Node* p);
	void initLangCtrls(Ling::Node* p);
	void initThemeCtrls(Ling::Node* p);
	void initPinBorderCtrls(Ling::Node* p);
	void initTrayCtrls(Ling::Node* p);
	void refreshPinPreview();      // 贴图边框预览：按当前颜色/粗细/圆角重绘
	void pickPinColor();           // 贴图边框颜色：自绘取色板
	void refreshTrayRadios();      // 托盘样式单选：按当前样式刷新选中态
	void refreshTrayPreviews();    // 托盘图标预览：自定义颜色/自定义图标两格的刷新
	void pickTrayColor();          // 自定义颜色：自绘取色板
	void pickTrayIcon();           // 自定义图标：选文件
	void setAutoStartBtn(Ling::Button* btn);
	void showSelectBox(Ling::Button* btn);

	// —— 工具栏外观 ——
	void tbSetKind(int kind);
	void tbRebuildZones();                // 重建「显示区/隐藏区」两张卡片的 chip
	void tbPersist();                     // 布局写回配置
	bool appearanceAtDefaults() const;   // 当前子页是否全部为默认值（用于「恢复默认」置灰判定）
	void tbRefreshRestore();
	void tbRefreshActionState();         // 「初始属性 / 预览效果」按钮的选中态
	void tbRestoreDefaults();
	void tbTogglePreview();
	void tbRefreshPreview();
	// 显隐 / 拖拽排序（两张卡片）
	Ling::Button* tbMakeChip(const std::wstring& id, bool active);
	void tbStyleChip(Ling::Button* b, const std::wstring& id, bool active);
	std::wstring tbTipText(const std::wstring& id) const;   // chip 悬停文字
	void tbShowGhost(const std::wstring& id, POINT pos);    // 拖拽时跟手的浮动幽灵
	void tbHideGhost();
	// chip 右上角的红叉：**不能挂在 chip 下**（chip 有圆角 clip 会把它裁掉），
	// 改为页级共享的一个小按钮，悬停某 chip 时移到它的右上角外侧。
	void tbShowChipClose(Ling::Button* chip, const std::wstring& id);
	void tbHideChipClose();
	void tbBuildChips(Ling::Node* box, const std::vector<std::wstring>& ids, bool active);
	void tbOnDown(POINT pos, bool right);
	void tbOnMove(POINT pos);
	void tbOnUp(POINT pos, bool right);
	void tbDrop();
	void tbToggleItem();
	int tbComputeDropIndex(POINT c, int toZone) const;
	void tbUpdateDropHint();
	void tbClearDropHint();
	bool tbLocked(const std::wstring& id) const;
	std::wstring tbNextSplitId();
	POINT tbToContent(POINT pos) const;
	int tbHitZone(POINT p, int fallback) const;
	// 「初始属性」编辑器：入口切换 / 工具行 / 单工具默认属性
	void tbToggleInitialEditor();
	void tbBuildInitialEditor(Ling::Node* wrap);
	void tbRefreshInitialToolbar();
	void tbStyleInitialToolBtn(InitialToolBtn& item);
	// 「初始颜色」色块（工具行里紧跟「显示光标」的那一格）
	void tbStyleInitialColorBtn();
	void tbRefreshInitialColorRow();
	void tbPickInitialColor();
	void tbRefreshInitialEditor();
	void tbSelectInitialSlot(const std::wstring& id);
	// 形态"拖拽排序"：拖到目标位置松手，首个形态即默认形态（绿色插入提示）
	void tbInitDragDown(POINT pos);
	void tbInitDragMove(POINT pos);
	void tbInitDragUp(POINT pos);
	void tbInitDragGhostMove(POINT pos);
	int tbInitDropIndexAt(POINT pos) const;
	// —— 主题色板 ——
	void tbBuildTheme(Ling::Node* host);
	void tbRefreshTheme();
	void tbPickColor(int slot, Ling::Button* anchor);

private:
	Ling::Node* tabHost{ nullptr };
	Ling::Node* tabs[3]{ nullptr };
	bool rackAvailable{ false };   // 晾衣架组件已安装 → 才创建 Tab2 与对应胶囊
	std::array<Ling::Button*, 4> rackThemeRadios{};
	std::array<Ling::Node*, 4> rackThemeDots{};
	Ling::Button* rackDisplayModeDdl{ nullptr };
	Ling::Button* rackDisplayPositionDdl{ nullptr };
	int tabIndex{ 0 };

	// 顶部分段胶囊（Tab0 为「标题 + ▾下拉」组合，保留现有胶囊样式）
	Ling::Node* seg0Box{ nullptr };       // Tab0 胶囊容器
	// Tab0：整条既是"切到工具栏外观页"又是"工具栏类型下拉"：
	// 已是当前页 → 点击弹出类型菜单；否则先切到该页。▾ 是按钮内的一个 Label。
	Ling::Button* seg0TitleBtn{ nullptr };
	Ling::Label* seg0Arrow{ nullptr };    // 按钮内的 ▾ 图标（左右各留 8px）
	Ling::Button* segBtn1{ nullptr };     // Tab1 胶囊
	Ling::Button* segRackBtn{ nullptr };  // Tab2 胶囊（仅安装晾衣架组件时创建）
	// 工具栏类型下拉浮层（挂在 Tab0 ▾ 上）
	std::unique_ptr<SettingUi::Popup> tbKindPopup;

	// 语言下拉浮层（独立 WS_POPUP 弹层窗口，不受宿主客户区裁剪 / 底部上拉规避）
	Ling::Button* selectBtn{ nullptr };
	std::unique_ptr<SettingUi::Popup> selectPopup;

	// —— 工具栏外观状态 ——
	Ling::Node* tbPreviewWrap{ nullptr };   // 预览条容器（默认展开，可用「预览效果」收起）
	Ling::Button* tbRestoreBtn{ nullptr };
	Ling::Button* tbPreviewBtn{ nullptr };   // 「预览效果」：仅工具栏外观页显示
	// 「初始属性」：卡片1 工具栏副本+气泡 / 卡片2 选中工具的默认属性
	Ling::Button* tbInitialBtn{ nullptr };
	Ling::Node* tbInitialWrap{ nullptr };
	Ling::Node* tbInitialBarBox{ nullptr };      // 工具栏：固定 12 个有初始属性的工具
	std::vector<InitialToolBtn> tbInitialToolBtns;   // 工具行按钮（点选时只刷新样式）
	Ling::Node* tbInitialEditorBox{ nullptr };   // 卡片2：选中工具的默认属性
	std::wstring tbInitialSlot;                  // 当前工具 id
	// 「初始颜色」：工具行里的色块 + 卡片2 里的联动开关 / 色值 + 百分比输入框
	Ling::Button* tbInitColorBarBtn{ nullptr };
	Ling::Node* tbInitColorBarRing{ nullptr };   // 色块外环：选中时描 1px 绿边
	Ling::Node* tbInitColorBarRingInner{ nullptr };   // 外环内底（挖空出 1px 绿环）
	Ling::Node* tbInitColorBarDot{ nullptr };
	Ling::Button* tbInitColorSwatch{ nullptr };
	Ling::TextBox* tbInitColorHex{ nullptr };
	Ling::TextBox* tbInitColorAlpha{ nullptr };
	bool tbInitColorUpdating{ false };   // 程序化回填色号/百分比时，输入框回调让路
	// 形态拖拽替换的状态
	Ling::Node* tbDragGhost{ nullptr };
	Ling::Label* tbDragGhostIcon{ nullptr };
	Ling::Label* tbDragGhostOverlay{ nullptr };   // 复合图标（马赛克→模糊）的叠字形
	bool tbInitDragging{ false };
	bool tbInitDragMoved{ false };              // 拖出阈值才算拖拽，否则按单击处理
	POINT tbInitDownPos{};                      // 按下位置（判断单击/拖拽）
	int tbInitFormSel{ -1 };                    // 初始属性里正在编辑的形态（-1 = 跟随默认形态）
	int tbInitDragIdx{ -1 };                    // 被拖 chip 在行内的下标
	int tbInitDropIdx{ -1 };                    // 实时插入位（0..n）
	Ling::Node* tbInitRow{ nullptr };           // 形态 chip 行（插入光标宿主）
	Ling::Node* tbInitCursor{ nullptr };        // 绿色插入提示竖条
	std::wstring tbInitDesignId, tbInitFormKey;
	std::vector<std::pair<Ling::Button*, int>> tbInitChips;   // 行内形态 chip（顺序 = 展示顺序）
	// chip → (底字形, 叠字形)：拖拽预览要照抄 chip 的图标（复合图标没有文本）
	std::unordered_map<Ling::Button*, std::pair<std::wstring, std::wstring>> tbChipGlyphs;
	winrt::event_token tbInitDownTok, tbInitMoveTok, tbInitUpTok;
	bool tbInitialOpen{ false };
	bool tbInitialBuilt{ false };
	// —— 显隐 / 拖拽排序（显示区 + 隐藏区两张卡片） ——
	Ling::ScrollerBox* tbScroller{ nullptr };
	Ling::Node* tbActiveCard{ nullptr };     // 显示区卡片（展开初始属性时暂时隐藏）
	Ling::Node* tbInactiveCard{ nullptr };   // 隐藏区卡片（同上）
	Ling::Node* tbActiveBox{ nullptr };
	Ling::Node* tbInactiveBox{ nullptr };
	std::vector<std::wstring> tbInactive;
	std::vector<Ling::Button*> tbChips;     // 与 tbActive 顺序同步
	std::vector<Ling::Button*> tbHidden;    // 与 tbInactive 顺序同步
	// 拖拽
	bool tbDragging{ false };
	bool tbDragHooked{ false };   // move/up 是否已挂载（懒挂载）
	POINT tbDragStart{};
	POINT tbDragLast{};
	std::wstring tbDragId;
	int tbDragFrom{ -1 };   // 0 active / 1 inactive
	int tbDragTo{ -1 };     // 落点区（tbDrop 用）
	int tbDropIndex{ -1 };  // 落点插入位（tbDrop 用）
	Ling::Button* tbDragChip{ nullptr };
	// 拖拽视觉：拖动中在"插入位置"显示一条绿色光标（竖条）
	int tbLiveDropTo{ -1 };   // 实时落点区（0 active / 1 inactive）
	int tbLiveDropIndex{ -1 };// 实时落点插入位
	Ling::Node* tbCursorActive{ nullptr };   // 显示区插入光标（绝对定位）
	Ling::Node* tbCursorInactive{ nullptr }; // 隐藏区插入光标
	// 拖拽幽灵：绝对定位浮块，跟手显示被拖的图标
	Ling::Node* tbGhost{ nullptr };
	Ling::Label* tbGhostIcon{ nullptr };
	// chip 右上角红叉（页级共享，绝对定位；不挂在 chip 下，避免被 chip 圆角裁掉）
	Ling::Button* tbChipClose{ nullptr };
	std::wstring tbChipCloseId;
	winrt::event_token tbDownTok;
	winrt::event_token tbMoveTok, tbUpTok;
	int tbKind{ 0 };
	std::vector<std::wstring> tbActive;     // 显示区布局（预览条镜像同一份数据）
	// chip 悬停文字（系统 tooltip，同截图工具栏）
	std::unique_ptr<class Tip> tbTip_;
	// 预览
	bool tbPreviewShown{ false };
	// 主题色板
	std::array<Ling::Button*, 4> tbThemeRadios{};   // 单选外圈（实心圆 → 叠白色内圆成圆环）
	std::array<Ling::Node*, 4> tbThemeDots{};       // 单选中心点（选中态绿色实心圆）
	std::array<Ling::Node*, 5> tbCustomSwatches{};  // 自定义色块内圆（外圈为描边色实心圆），5 个色槽

	// —— 软件外观 · 贴图边框 ——
	Ling::Node* pinPreview{ nullptr };        // 右侧效果预览框
	Ling::Button* pinBorderSw{ nullptr };     // 「默认启用」开关
	Ling::Button* pinColorSwatch{ nullptr };
	Ling::Label* pinColorHex{ nullptr };
	Ling::Label* pinWidthVal{ nullptr };
	Ling::Label* pinRadiusVal{ nullptr };
	Ling::Slider* pinWidthSlider{ nullptr };
	Ling::Slider* pinRadiusSlider{ nullptr };
	// —— 软件外观 · 托盘图标 ——
	Ling::Button* trayEnableSw{ nullptr };       // 「显示托盘图标」开关
	std::array<Ling::Button*, 4> trayRadios{};   // 单选外圈（实心圆 → 叠白色内圆成圆环）
	std::array<Ling::Node*, 4> trayDots{};       // 单选中心点（选中态绿色实心圆）
	Ling::Button* trayColorGlyph{ nullptr };     // 「自定义颜色」格：可点字形（点开系统取色器）
	Ling::ImageBox* trayCustomImg{ nullptr };    // 「自定义图标」格的图片预览
	Ling::Button* trayUploadBtn{ nullptr };      // 「自定义图标」格的点击层（无图时显示「上传」）
};
