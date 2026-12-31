#pragma once
#include <include/Ling.h>
#include <d2d1_1.h>
#include <dwrite_3.h>
#include <wincodec.h>
#include <memory>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>
#include "../Setting.h"

// 剪切板浮层（默认全局热键 Alt+V）。
//
// 定位：像晾衣架的信封气泡一样，是一个独立的置顶小窗；但**不抢焦点** ——
//   · 窗口带 WS_EX_NOACTIVATE，呼出时前台仍是原来的程序，光标也不会离开；
//   · 键盘输入靠浮层期间挂的 WH_KEYBOARD_LL 接管（Esc / ↑↓ / Enter / 直接输入搜索）；
//   · 点搜索框才临时激活窗口（为了中文输入法），关闭/复制后把焦点还给原来的窗口；
//   · **关面板只有三种途径**：标题栏 ×（或 Esc）、点面板外的空白处、再按一次 Alt+V。
//     点卡片正文 = 把这条内容直接贴进前台窗口的输入栏（先写剪贴板再补 Ctrl+V），
//     右上角的复制·置顶·删除 / Enter 也都只做事，不会把面板收掉；
//     以前点卡片就等于「复制并关闭」，误点一下面板就没了；
//   · 标题栏「窗口固定」后连「点外」也不收（失焦也不收），直到点关闭、Esc 或再按 Alt+V。
//     固定面板会长期保留，因此点击卡片 / 按钮同样不应抢前台：只有点击搜索框或打开
//     分类弹窗时才临时摘掉 WS_EX_NOACTIVATE，失焦或归还焦点后立即恢复；否则下一次
//     点击卡片会先激活面板，Ctrl+V 将落到面板而不是原输入框。
//
// 外观：与晾衣架信封气泡同一套视觉 —— 标题栏 + 搜索框 + 分类设置（漏斗图标）+ 分类胶囊 + 卡片列表
//   （卡片：顶部时间 / 右上悬停操作 / 正文预览 / 图片缩略图 / 文件信息 / 底部类型与标签）。
class ClipTipWindow;   // 悬停提示气泡：独立置顶小窗，可以画到面板外面
class ClipTagWindow;   // 标签编辑弹窗：独立置顶小窗，贴合在面板里（见 ClipTagWindow.h）
class ShotPreview;     // 停悬预览大图 / 文字（与历史记录页共用，见 ShotPreview.h）

class WinClipboard : public Ling::WinBase
{
private:
	struct Entry;
	struct Category;

public:
	~WinClipboard();

	// 全局热键入口：已打开就关掉，否则以鼠标为中心展开
	static void toggle();
	// 启动后预热一次：提前把首次呼出要读的数据库 / 历史索引 / 首屏条目热进内存与系统缓存
	static void warmupOnce();
	static void closeIfOpenUnlessPinned();
	static bool isOpen();
	// 后台自动识别更新了某条的隐藏搜索标签：面板开着就刷新该条，关着只靠数据库。
	static void onSearchTagsUpdated(const std::wstring& id, const std::vector<std::wstring>& tags,
		const std::wstring& ocrText);
	// 截图历史的隐藏搜索数据更新了：面板开着就重读历史条目，让刚识别的文字马上能搜到。
	static void onHistoryOcrUpdated();
	// 软件主题切换：浮窗开着就立即换色重绘（常驻的 Ling 控件也要同步换色）。
	static void onAppThemeChanged();

private:
	WinClipboard();

	void onCreated() override;
	void layout() override;

	// —— 窗口生命周期 ——
	void OpenPanel();
	void ShowAtCursor();
	void RequestClose(bool restoreFocus);
	void StartFadeIn();
	void StartFadeOut(bool restoreFocus);
	void DoClose(bool restoreFocus);
	void ActivateForInput(bool focusInput = true);
	// WS_EX_NOACTIVATE 只在需要真实键盘焦点（搜索框 / 分类弹窗）时临时摘掉，
	// 面板失焦或归还焦点后立即恢复：固定面板会长期保留，若未恢复，下一次点击
	// 卡片时 Windows 会先激活面板，补发的 Ctrl+V 将落到面板而不是原输入框。
	void SetNoActivate(bool on);
	void RestorePreviousFocus();
	void InstallHooks();
	void UninstallHooks();
	void applyThemeToControls();

	// —— 数据 ——
	void ReloadItems();
	// 捕获到新的剪切板内容：浮层开着就即时重载当前剪切板分页。
	// 面板自己的复制 / 改标签 / 置顶 / 删除已有局部更新，不走这条路径。
	void OnClipboardContentAdded();
	void RefreshAfterClipboardContentAdded();
	void RebuildShown();
	bool MatchesFilter(const Entry& item) const;
	// 是否属于某个内置分类（0 全部 / 1 截图 / 2 文字 / 3 图片 / 4 文件 / 5 录屏 / 6 其他 /
	// 7 贴图 / 8 收藏 / 9 色值 / 10 链接）。分类筛选和「关键词命中分类名」共用。
	bool InBuiltinCategory(const Entry& item, int builtin) const;
	bool MatchesQuery(const Entry& item, const std::wstring& needleLower) const;
	bool CopyItem(const Entry& item);
	int InternalItemCount(const Entry& item) const;
	bool CopyEntryItem(const Entry& item, size_t index);
	// 分区输出：part 0 = 整体（文字 + 图），1 = 只要文字，2 = 只要图。
	// 只有「文字条目附带一张图」才有分区，其余条目一律按整体处理。
	bool CopyItemPart(const Entry& item, int part);
	bool PinItem(const Entry& item);
	bool CopyShown(int shownIndex, bool flash = true);
	bool CopyShownPart(int shownIndex, int part, bool flash = true);
	// 单击卡片内容输出（复制/粘贴）后：先让绿描边提示完整显示，再收起面板。
	// 固定面板（pinned_）不参与这个自动关闭。
	void ScheduleOutputClose();
	void CancelOutputClose();
	// 点卡片 / 色值行输出后共用的收尾：安排面板收起、把焦点还给原窗口、稍后补一次 Ctrl+V。
	// secondShown >= 0：图文卡整体输出时先粘一部分（按原始顺序），
	// 随后后台再补粘另一部分（secondPart：1 = 文字，2 = 图片）。
	// 有些接收端一次粘贴只认图片或只认文字，分开两次粘两边都能收到。
	void BeginPaste(int secondShown = -1, std::vector<int> secondParts = {});
	void PasteShown(int shownIndex, bool flash = true);
	void PasteShownPart(int shownIndex, int part, bool flash = true);
	void PasteText(const std::wstring& text, int shownIndex, int lineIndex);   // 色值卡：点 HEX/RGB 那一行，输出对应格式
	// 卡片内容的点击入口：单击输出模式下直接输出；双击输出模式下判断双击输出还是单击切换临时预览。
	// part 0 = 整体，1 = 文字，2 = 图片；line >= 0 表示点中色值行。
	void HandleCardOutputClick(int shownIndex, int part, int line, const std::wstring* lineText, POINT pos);
	// 自适应托边：拖窗口边缘改大小，内容按栏数重排（不是把单栏等比拉宽）。
	// 面板是自绘的，没有原生边框：边缘命中自己算，缩放用 SetCapture 跟手。
	int ResizeEdgesAt(POINT pos) const;   // 1 左 / 2 右 / 4 上 / 8 下，边角按位或
	void BeginResize(POINT pos, int edges);
	void UpdateResize();
	void EndResize();
	float ColorLineFlashFactor() const;   // 色值行文字变绿的强度 0..1
	int ColorLineAt(POINT pos) const;
	void PasteSelected();
	void DeleteShown(int shownIndex);
	// 自适应用：正文按当前栏内容宽折行（逻辑像素），不是按固定的面板宽。
	// widthLogical > 0 时按这个正文宽量（带图的文字卡右侧要给缩略图让位）；0 = 用卡片正文宽
	int MeasurePreviewLines(const std::wstring& text, float* outHeight = nullptr,
		float widthLogical = 0.f);
	// 估算正文行数（不建 DWrite layout）：打开面板时给所有卡一个高度，实测只做可见行。
	int EstimatePreviewLines(const std::wstring& text, float contentW) const;
	// 可见行的正文实测并回填（含后续行 top 的前缀和修正），返回修正后的卡高。
	float MeasureVisibleRow(int shownIndex);
	float CardHeightLogical(const Entry& item, float textContentH) const;
	// 图文卡里单张图片的缩略图尺寸（逻辑像素）：按原图比例装进 80×80 以内，
	// 极端扁 / 窄的图给一个最小边，保证还点得中。
	D2D1_SIZE_F AttachedThumbSize(int w, int h) const;
	// 图文卡某一块的文字：老数据只有整段正文可用，优先取按需补全的全文。
	const std::wstring& PartText(const Entry& item, size_t index) const;
	bool HasImageParts(const Entry& item) const;
	// 未实测时按字符宽度粗估整张图文卡的内容高度（逻辑像素）。
	float EstimatePartsHeight(const Entry& item) const;
	// 图文卡仍是「图片在左、文字在右」：这些量出左侧缩略图列宽 / 高（逻辑像素）。
	float PartsImageColumnWidth(const Entry& item) const;
	float PartsImageColumnHeight(const Entry& item) const;
	// 按当前窗口尺寸算头部/列表矩形、栏数与栏宽；宽度变化时作废旧的字号测量。
	void UpdateMetrics();
	// 只算栏数 / 栏宽 / 卡片正文宽（头部与卡片重排共用同一份）。
	void ComputeColumns();
	// 依 shown_ 与当前栏宽重排所有卡的列位置与高（行优先瀑布流：第 k 张进第 k%栏 栏，
	// 第一行从左到右就是第 1、2、3 张；各栏独立向下堆，列尾高低不齐）。
	void RelayoutRows();
	void ClampScroll();
	float ContentHeightLogical() const;
	int RowAt(POINT pos) const;
	int ChipAt(POINT pos) const;
	void EnsureChipVisible(int chip);   // 点中被裁掉的导航胶囊：自动横向滚动让它完整露出
	void SelectCategory(int chip);      // 点导航胶囊：切分类、清标签筛选、回到顶部
	int ActionAt(POINT pos, int row) const;
	D2D1_RECT_F TagPlusRectForShown(int shownIndex) const;
	D2D1_RECT_F TagPinRectForShown(int shownIndex) const;
	D2D1_RECT_F RowRectForShown(int shownIndex) const;
	// 停悬预览（大图 / 文字 / 文件）：和设置页历史记录的停悬预览同一套窗口
	void UpdateHoverPreview();
	void HideHoverPreview(bool clearClickPreview = true);

	// —— 分类设置（漏斗图标）——
	void BuildCategories();
	// 内置分类的当前显示名：用户改过就用改后的，否则跟语言走
	std::wstring BuiltinName(int builtin) const;
	// 首个可见分类 = 默认分类；任何排序/隐藏后都保证至少有一个可见分类。
	int FirstVisibleCategory() const;
	void EnsureVisibleCategory();
	void LoadCategoryPrefs();
	void SaveCategoryPrefs();
	void ToggleCategorySettings();
	void ToggleTagFilter();
	void SetFilterOpen(bool open);
	void ReloadTagFilterData();                     // 重新收集筛选胶囊（名称 + 条数）
	int TagFilterRowAt(POINT pos) const;
	D2D1_RECT_F TagFilterCloseRect(const D2D1_RECT_F& chip) const;   // 悬停时右上角的删除小 ×
	int TagFilterCloseAt(POINT pos) const;          // 命中删除小 × 的胶囊下标
	void DeleteTagEverywhere(const std::wstring& name);   // 从所有条目（及自定义分类）里删掉标签
	// 新建分类：name 为空时什么都不做；icon 为空表示不选图标（禁止），此时一定显示文字
	void CreateCategory(const std::wstring& name, const std::wstring& icon = L"", bool showTitle = true);
	void DeleteCategory(int index);
	// 删除分类：空分类直接删；分类下还有条目时先弹确认
	int CountCategoryItems(int index) const;
	void BeginDeleteCategory(int index);
	void CancelDeleteCategory();
	int ManagerChipAt(POINT pos) const;
	bool IsAddCategoryAt(POINT pos) const;
	bool ManagerDeleteAt(int index, POINT pos) const;
	// 按当前鼠标位置重算分类拖拽的落点/分区；mouse move 与 mouse up 共用，
	// 避免快速拖拽松开时用的是上一次移动留下的旧落点。
	void UpdateManagerDrop(POINT pos);
	void MoveCategory(int from, int dropIndex, bool dropAfter, bool dropHidden);
	void ClearManagerDrag();
	void ShowManagerGhost(int categoryIndex, POINT pos);
	void MoveManagerGhost(POINT pos);
	void HideManagerGhost();

	// —— 卡片标签 / 标签输入 ——
	// 标签编辑器是面板里的一层独立小窗（ClipTagWindow），不再被面板客户区裁掉；
	// 「新建分类 / 重命名分类」仍然是小号的输入模态，留在面板内。
	void OpenTagEditor(int shownIndex);
	void CloseTagEditor(bool save, bool restoreFocus = true);
	// 统一「临时层」判断与关闭：标签编辑窗 / 分类弹窗 / 筛选卡片。
	// 面板内点击只收临时层；面板外未固定时一起收面板，固定时只收临时层。
	bool HasTransientUi() const;
	bool DismissTransientUi();
	bool TagEditorOpen() const;
	void OpenCategoryModal();
	void CloseModal(bool save);
	void SaveModal();
	void LayoutModal();
	int ModalButtonAt(POINT pos) const;
	// 图标选择层里点中的 emoji 下标（-1 = 没点中；0 = 禁止/无图标）
	int ModalEmojiAt(POINT pos) const;
	// 图标选择层：把分组 emoji 排进选择层（只记录可见的格子），并算出总高度
	void LayoutEmojiGrid();
	// 当前系统的 emoji 字体是否有这个 emoji 的字形（老版本 Windows 缺新 emoji，避免画成方框）
	bool EmojiGlyphAvailable(const std::wstring& emoji) const;
	// 画一个 emoji（尺寸可调；color=false 时按单色字形画，颜色用 brush）
	void DrawEmojiGlyph(ID2D1DeviceContext* ctx, const std::wstring& emoji,
		const D2D1_RECT_F& rect, ID2D1Brush* brush, float size, bool color = true);
	int TagAt(POINT pos) const;

	// —— 交互 ——
	void SetQuery(const std::wstring& query);
	// 搜索框与右侧清除按钮的显隐保持同步（分类弹窗/标签编辑/设置页会临时收起搜索框）。
	void SetSearchVisible(bool visible);
	void SyncSearchClearVisibility();
	// 搜索防抖到点时真正执行查询；回车 / 点击卡片前也会先调一次，保证用的是最新关键词
	void FlushPendingQuery();
	void MoveSelection(int delta);
	bool MoveInternalSelection(int delta);
	// 方向键 / Home / End 选中的条目：显示绿色描边并启动自动退出定时器。
	void SetKeyboardSelection(int index);
	// 退出键盘选中。restoreHover=true 时把选中项交还给鼠标当前悬停的卡片。
	void ClearKeyboardSelection(bool restoreHover);
	void EnsureSelectionVisible();
	void ScrollBy(float delta);
	void UpdateHover(POINT pos);
	void UpdateTip(POINT pos);
	void ShowTip(const std::wstring& text, const D2D1_RECT_F& anchorInClient);
	void HideTip();
	// 当前悬停目标对应的提示文案 / 锚点；没有则返回 false
	bool currentTip(std::wstring& text, D2D1_RECT_F& anchor) const;
	void HandleWheel(POINT pos, float space);   // 滚轮统一入口（钩子 + 窗口事件都走它）
	float FlashAlpha() const;   // 绿描边当前的透明度（缓入缓出）
	void SyncSearchText();
	bool HandleCapturedKey(UINT vk, bool down, bool repeat);
	bool IsImeComposing() const;
	void TogglePin();

	// —— 绘制 ——
	bool EnsureFormats();
	void PaintPanel();
	void DrawTextInRect(ID2D1DeviceContext* ctx, const std::wstring& text,
		IDWriteTextFormat* format, const D2D1_RECT_F& rect, ID2D1Brush* brush,
		DWRITE_TEXT_ALIGNMENT align, DWRITE_PARAGRAPH_ALIGNMENT paraAlign, bool wrap,
		float lineSpacing = 0.f, DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL);
	float MeasureTextWidth(const std::wstring& text, IDWriteTextFormat* format);
	void DrawIconGlyph(ID2D1DeviceContext* ctx, const wchar_t* glyph,
		const D2D1_RECT_F& rect, ID2D1Brush* brush, float size);
	ID2D1Bitmap* ThumbnailFor(ID2D1DeviceContext* ctx, const std::wstring& path, int& outW, int& outH);
	// .lnk 按真实目标判断类型/画缩略图；原始名称仍用于显示。结果按快捷方式路径缓存。
	std::wstring ResolvedFileTarget(const std::wstring& path);
	// 复制文件列表前把有效快捷方式替换成目标路径，避免把无用的 .lnk 本体贴出去。
	std::vector<std::wstring> ResolvedFileList(const std::vector<std::wstring>& paths);
	// 来源应用图标（按 exe 路径缓存；取不到返回 nullptr）
	ID2D1Bitmap* SourceIconFor(ID2D1DeviceContext* ctx, const std::wstring& path);

	static LRESULT CALLBACK KeyboardHookProc(int code, WPARAM wParam, LPARAM lParam);
	static LRESULT CALLBACK MouseHookProc(int code, WPARAM wParam, LPARAM lParam);

private:
	unsigned long long uid_{ 0 };
	Ling::Canvas* canvas_{ nullptr };
	Ling::TextBox* search_{ nullptr };
	Ling::Button* searchClear_{ nullptr };
	bool searchShown_{ true };
	float searchClearRightPad_{ -1.f };
	Ling::Node* managerGhost_{ nullptr };
	Ling::Label* managerGhostLabel_{ nullptr };
	float managerGhostW_{ 0.f };

	enum class ModalKind { None, Category };
	ModalKind modalKind_{ ModalKind::None };
	Ling::TextBox* modalEdit_{ nullptr };
	D2D1_RECT_F modalCardRect_{};
	D2D1_RECT_F modalFieldRect_{};
	D2D1_RECT_F modalCancelRect_{};
	// 「新建分类 / 重命名」小弹窗：标题（右侧胶囊开关）+ 图标按钮 + 输入框 + 取消/确定
	D2D1_RECT_F modalTitleRect_{};
	D2D1_RECT_F modalEditRect_{};
	D2D1_RECT_F modalIconRect_{};
	D2D1_RECT_F modalSwitchRect_{};
	D2D1_RECT_F modalSaveRect_{};
	int hoverModalButton_{ 0 };
	// 标题右侧的「显示标题」开关（复用设置页的胶囊开关，尺寸小一号）
	Ling::Button* modalSwitchBtn_{ nullptr };
	// 弹窗里的图标 / 标题显示状态（确定时写回分类）
	std::wstring modalIcon_;
	bool modalShowTitle_{ true };
	bool hoverModalIcon_{ false };
	bool hoverModalSwitch_{ false };
	int hoverModalEmoji_{ -1 };   // 图标选择层里悬停的格子（modalEmojiRects_ 下标，-1 = 无）
	// 图标选择层（分组 emoji + 第一个「禁止/无图标」格子）
	bool modalEmojiOpen_{ false };
	float modalEmojiScroll_{ 0.f };
	D2D1_RECT_F modalEmojiPanelRect_{};
	float modalEmojiContentH_{ 0.f };
	float modalEmojiViewH_{ 0.f };   // 选择层可视高度（滚轮/滚动条共用）
	std::vector<D2D1_RECT_F> modalEmojiRects_;        // 与 modalEmojiTexts_ 对齐（可见格子）
	std::vector<std::wstring> modalEmojiTexts_;       // 空 = 禁止/无图标
	std::vector<std::pair<D2D1_RECT_F, std::wstring>> modalEmojiHeaders_;

	std::vector<int> shown_;
	std::vector<float> rowHeights_;   // 逻辑像素
	std::vector<float> rowTops_;      // 逻辑像素
	std::vector<float> rowTextH_;     // 文本条目正文实测高度（逻辑像素，已夹到 3 行），与 shown_ 对齐

	struct Entry
	{
		Setting::HistoryItem item;
		// 剪贴板条目指向 clipStore_ 里已加载的那一页（deque：追加时地址稳定）：
		// 正文/文件列表不再逐条复制。指向的历史条目为 nullptr。
		const Setting::ClipboardItem* clip{ nullptr };
		std::wstring kind;        // screenshot / text / image / files / record
		std::wstring typeTag;     // 截图 / 文字 / 图片 / 文件 / 屏幕录制
		// 第二枚类型标签：图片文件同时又命中贴图 / 截图等来源时，与「图片」并列显示
		//（例如「图片」「贴图」）；没有就为空。
		std::wstring typeTag2;
		std::wstring imagePath;   // 图片/截图/录屏缩略图
		// 卡片显示优先用已生成的 ≤512px 缓存图（原图可能很大，每次呼出解码原图会卡）；
		// 不存在时回退 imagePath / attachedImage。复制/预览仍用原图路径。
		std::wstring thumbPath;
		std::wstring meta;        // 录屏/视频：1920×1080 · 00:32
		std::vector<std::wstring> tags;
		// 历史条目的隐藏 OCR 标签（只参与搜索，不显示）
		std::vector<std::wstring> searchTags;
		// 隐藏 OCR 全文（图片自动识别）：只参与搜索的包含匹配，不在卡片显示
		std::wstring ocrText;
		bool clipboard{ false };  // true: 标签/删除走 getClipboard*；false: 走 getHistory*
		// 置顶到列表顶部：剪贴板条目用库里的 pinned 标志，历史/截图条目用
		// Setting 的 pinned 列表（两者都允许置顶，图片卡也在内）。
		bool pinned{ false };
		// 动图录屏（GIF/动画 WebP）：分类上算「图片」，不算「文件」
		bool animatedRecord{ false };
		// 纯色值条目：卡片按「贴屏」的色值卡样式画（色块 + HEX/RGB 两行）
		bool isColor{ false };
		// 整段就是一条链接的文字条目：「链接」分类按它筛，类型标签也写「链接」
		bool isLink{ false };
		uint32_t colorRgb{ 0 };
		bool colorRgbFirst{ false };   // 原文是 rgb(...) 就把 RGB 放上面
		// 正文实测高度（逻辑像素，-1 = 还没量）。打开面板时只估算，滚动到可见再实测并回填。
		float measuredH{ -1.f };
		// 文字条目附带的一张图（同一次复制里既有文字又有位图）：卡片右侧画缩略图，
		// 点缩略图只复制图、点正文只复制文字、点卡片其余部分两者一起复制。
		std::wstring attachedImage;
		// 图文卡按原始复制顺序排列的内容块（文字 / 图片）；纯文字卡为空。
		// 新数据直接来自 ClipboardItem::parts；老的单图数据在这里按 imageFirst 合成两块。
		std::vector<Setting::ClipboardPart> parts;
		// 老数据（只有 text + imageFirst）的文字块取自可能被轻量分页截断的正文，
		// 需要显示 / 复制时改用 FullBody。
		bool partsTextFromBody{ false };
		// measuredH 是在哪个「卡片内容宽」下量的：栏宽变了就作废，否则会把上一档的
		// 折行高度带进新的栏宽里（窄栏正文被截掉、宽栏留一大片空）。
		float measuredW{ -1.f };
		// 图文卡各块（与 parts 对齐）在 measuredW 下缓存的文字实测高度（逻辑像素，图片块为 0）。
		std::vector<float> partH;

		const std::wstring& body() const { return clip ? clip->text : item.text; }
		// 轻量分页只加载了正文前 N 个字符：全文按需从库里补取后缓存在这里。
		mutable std::wstring fullBody;
		mutable bool fullBodyLoaded{ false };
	};
	std::vector<Entry> items_;
	// 已加载的剪切板页（deque：Entry.clip 指向的元素地址在追加时保持稳定）。
	// 打开面板只加载第一页；滚动到底再取下一页，搜索/分类/标签都在 SQL 里过滤。
	std::deque<Setting::ClipboardItem> clipStore_;
	std::vector<Entry> historyEntries_;      // 历史条目（数量小，整份常驻）
	std::unordered_map<std::wstring, std::wstring> sourceByPath_;   // 历史路径 → 来源（文件卡标签用）
	// 同一文件合并成一张卡后，该路径下的所有历史记录 id：删除卡片时一起清掉，
	// 不留下指向已删文件的死记录（见 RebuildEntries / DeleteShown）
	std::unordered_map<std::wstring, std::vector<std::wstring>> mergedIdsByPath_;
	Setting::ClipboardQuery clipQuery_;
	size_t clipTotal_{ 0 };        // 当前筛选/搜索下 SQL 里的总条数
	size_t droppedClipboardDupes_{ 0 };   // 本次 RebuildEntries 丢掉的「历史已有」剪贴板文件条目
	size_t clipScanOffset_{ 0 };   // 已从库里扫过的行数（含被丢弃的失效条目）
	size_t totalShown_{ 0 };       // 右下角「共 N 条」：SQL 总数 + 命中的历史条目数
	bool clipPaged_{ false };      // true = SQL 分页；false = 加密/库不可用时的整份回退
	bool clipHasMore_{ false };
	bool clipLoading_{ false };
	bool clipboardCategoryEmpty_{ false };   // 当前分类只有历史条目（截图/录屏/贴图/其他）
	// 新剪切板内容通知：窗口在构造时订阅、析构时退订；事件只标脏并合到下一拍，
	// 避免在剪贴板写入路径里同步重建列表。
	winrt::event_token clipboardContentToken_{};
	bool clipboardContentSubscribed_{ false };
	bool clipboardRefreshQueued_{ false };
	bool pruneDeferred_{ false };

	struct TagCache
	{
		std::wstring image, text, file, video, color, link;
		std::unordered_map<std::wstring, std::wstring> bySource;
	};
	Entry MakeClipboardEntry(const Setting::ClipboardItem& c, TagCache& tags);
	Entry MakeHistoryEntry(const Setting::HistoryItem& h,
		const std::vector<std::wstring>& itemTags, TagCache& tags);
	// 拿到能复制/预览的完整正文：轻量分页的条目只在第一次需要时按 id 从库里补取全文。
	const std::wstring& FullBody(const Entry& item) const;
	TagCache MakeTagCache() const;
	const std::wstring& SourceTagOf(TagCache& tags, const std::wstring& src) const;
	void BuildClipboardQuery();
	void ReloadClipboardPage();
	void RebuildEntries();
	// 剪贴板文件条目是否已被历史条目覆盖（本软件产出的截图 / 录屏）：
	// 是则面板不再重复显示文件名卡，只保留历史中带缩略图的那一张。
	bool ClipboardFileCoveredByHistory(const Entry& item) const;
	// 只把下一页原始条目追加到 clipStore_（不重建列表），供滚动加载和
	// 清空搜索后的批量回补复用；没有新增行时返回 false。
	bool AppendClipboardPage();
	void MaybeLoadMore();
	void RefreshForQueryChange();

	struct Category
	{
		std::wstring name;
		// 0 全部 / 1 截图 / 2 文字 / 3 图片 / 4 文件 / 5 录屏 / 6 其他 / 7 贴图 / 8 收藏
		// 9 色值 / 10 链接；-1 = 自定义标签分类
		int builtin{ -1 };
		bool hidden{ false };
		// 分类图标：emoji / 空 = 没选图标（弹窗里显示禁止图标）。
		std::wstring icon;
		// 胶囊上是否显示分类文字；false = 只显示图标（此时 icon 一定非空，悬停气泡显示文字）。
		bool showTitle{ true };
	};
	std::vector<Category> categories_;
	std::vector<std::wstring> customCategories_;
	// 内置分类被改名后的显示名（未改名的走 Lang::get(BuiltinLangKey)）。
	// clipCategories.names 里按稳定 key 持久化，语言切换不影响用户改过的名字。
	std::unordered_map<int, std::wstring> renamedBuiltins_;

	int filter_{ 0 };                 // categories_ 下标
	std::wstring query_;
	// 搜索防抖：待应用的关键词与是否还有一次没执行的查询（见 SetQuery / FlushPendingQuery）
	std::wstring pendingQuery_;
	bool queryPending_{ false };
	// 关键词顺带命中的分类（见 BuildClipboardQuery）：SQL 与内存兜底都按它放行
	bool searchAll_{ false };         // 命中「全部」：不按关键词过滤
	std::vector<int> searchKinds_;    // 命中的内置分类（2/3/4/9/10）
	bool searchFavorites_{ false };   // 命中「收藏」
	bool syncingSearch_{ false };
	float scrollY_{ 0.f };            // 物理像素
	// 搜索前的滚动位置：<0 = 当前不在搜索会话中。进入搜索时暂存并临时滚到顶部，
	// 清空搜索词后恢复到用户原来的位置（见 RefreshForQueryChange）。
	float preSearchScrollY_{ -1.f };
	int sel_{ -1 };
	int selItem_{ -1 };                // 当前键盘选中的卡内项目下标（-1 = 整卡）
	int hover_{ -1 };
	bool pastePending_{ false };      // 已排好一次 Ctrl+V，等前台窗口切过去再发
	int pasteRetries_{ 0 };          // 前台仍是面板时的重试次数（有限次，超时放弃）
	int pendingSecondShown_{ -1 };    // 第一次粘完、稍后还要补粘另一部分的行号
	std::vector<int> pendingSecondParts_;   // 第一次粘完后按顺序补粘的块（part 编码，见 CopyItemPart）
	bool fadeIn_{ true };             // 当前这段动画是淡入还是淡出
	float fadeValue_{ 1.f };         // 根 Visual 的不透明度 0..1
	bool pendingRestoreFocus_{ false };   // 淡出结束后要不要把焦点还给原窗口
	int copiedShown_{ -1 };           // 刚复制过的行（绿描边，1.2s 后清掉）
	int copiedItem_{ -1 };            // 刚复制的卡内单项（>=0 时只闪该项；-1 = 整卡）
	bool keyboardSelActive_{ false }; // 方向键选中（绿色实心描边；闲置后自动退出）
	int hoverAction_{ 0 };            // 0 无 / 1 复制 / 2 收藏 / 3 置顶 / 4 删除
	int hoverChip_{ -1 };
	// 分类胶囊横向滚动（「全部」固定不动，其余可滚）
	float chipScroll_{ 0.f };
	float chipScrollMax_{ 0.f };
	D2D1_RECT_F chipsRowRect_{};
	D2D1_RECT_F filterCardRect_{};
	int managerLastClick_{ -1 };
	int renameCategory_{ -1 };
	ULONGLONG managerLastClickAt_{ 0 };
	float managerScroll_{ 0.f };   // 分类设置上卡：胶囊区纵向滚动
	float managerContentH_{ 0.f };
	float managerScrollHidden_{ 0.f };   // 下卡（隐藏分类）纵向滚动
	float managerContentHHidden_{ 0.f };      // 筛选视图的卡片（和分类设置卡片同一套几何）
	bool chipDragActive_{ false };
	bool chipDragMoved_{ false };
	POINT chipDragStart_{};
	float chipDragScroll_{ 0.f };
	int hoverManagerChip_{ -1 };
	int hoverTagPlus_{ -1 };
	int hoverTagPin_{ -1 };             // 悬停的「置顶」按钮（shown 下标，-1 无）
	bool hoverTagBar_{ false };         // 鼠标是否在悬停卡片的底部标签栏（置顶按钮只在标签栏悬停时显示）
	int hoverTagChip_{ -1 };           // 悬停的标签胶囊（rowTagRects_ 下标，-1 无）
	int hoverColorLine_{ -1 };         // 悬停的色值行（colorLineRects_ 下标，-1 无）
	bool hoverAddCategory_{ false };
	int hoverManagerDelete_{ -1 };
	// 删除分类确认（分类下还有条目时才出现）
	int categoryDeleteIndex_{ -1 };
	D2D1_RECT_F categoryDeleteCardRect_{};
	D2D1_RECT_F categoryDeleteCancelRect_{};
	D2D1_RECT_F categoryDeleteOkRect_{};
	int hoverCategoryDeleteButton_{ 0 };   // 0 无 / 1 取消 / 2 删除
	int managerDrag_{ -1 };
	bool managerDragging_{ false };
	POINT managerDragStart_{};
	int managerDrop_{ -1 };
	bool managerDropAfter_{ false };
	bool managerDropHidden_{ false };
	bool hoverPin_{ false };
	bool hoverClose_{ false };
	bool hoverFilterButton_{ false };
	bool hoverTagFilter_{ false };
	bool hoverSearch_{ false };
	bool settingsOpen_{ false };
	bool pinned_{ false };
	bool closeQueued_{ false };
	bool activated_{ false };
	// 点卡片内容输出后，宿主焦点会立刻还给上一个窗口；这段时间不要让 onBlur
	// 抢先 RequestClose，等绿描边提示走完再由定时器收面板。
	bool suppressBlurClose_{ false };
	// 点标签编辑窗外面只收弹窗时，目标窗口会激活、面板紧接着失焦；给这段切换一个
	// 极短的 onBlur 豁免，避免面板跟着被收掉。
	ULONGLONG suppressBlurUntil_{ 0 };
	HWND prevForeground_{ nullptr };
	// 呼出前实际拥有键盘焦点的子窗口（浏览器输入框通常是 Chrome_RenderWidgetHostHWND）。
	// 只记顶层窗口时，恢复焦点后 Ctrl+V 可能落到地址栏/菜单而不是原来的输入框。
	HWND prevFocus_{ nullptr };
	bool consumedKey_[256]{};
	// 面板自己的低级键盘钩子里按事件流维护的修饰键状态（MOD_*）：
	// 不能再用 GetAsyncKeyState——带 Win 的组合键会被全局热键钩子先吞掉 Win 按下，
	// GetAsyncKeyState 这时查不到 Win，面板就会把 V 当成搜索输入吞掉，热键也跟着失效。
	unsigned liveMods_{ 0 };

	// 命中区（物理像素，绘制时更新）
	D2D1_RECT_F searchRect_{};
	D2D1_RECT_F filterButtonRect_{};     // 筛选（漏斗）：自定义标签 + 数量
	D2D1_RECT_F settingsButtonRect_{};   // 插件集成图标：分类设置
	bool tagFilterOpen_{ false };
	std::wstring tagFilterTag_;   // 当前生效的标签筛选（空 = 不筛）
	std::vector<D2D1_RECT_F> tagFilterRects_;
	std::vector<std::wstring> tagFilterNames_;
	std::vector<int> tagFilterCounts_;
	std::vector<int> tagFilterIndices_;      // 与 tagFilterRects_ 对齐：可见胶囊对应的标签下标
	float tagFilterScrollV_{ 0.f };          // 筛选卡片纵向滚动
	float tagFilterContentH_{ 0.f };
	D2D1_RECT_F tagFilterPanelRect_{};
	int hoverTagFilterRow_{ -1 };
	// 筛选胶囊的删除确认（点悬停小 × 后出现）
	std::wstring tagDeleteName_;
	D2D1_RECT_F tagDeleteCardRect_{};
	D2D1_RECT_F tagDeleteCancelRect_{};
	D2D1_RECT_F tagDeleteOkRect_{};
	int hoverTagDeleteButton_{ 0 };       // 0 无 / 1 取消 / 2 删除
	D2D1_RECT_F pinButtonRect_{};
	D2D1_RECT_F closeButtonRect_{};
	D2D1_RECT_F visibleCardRect_{};
	D2D1_RECT_F hiddenCardRect_{};
	D2D1_RECT_F addCategoryRect_{};
	D2D1_RECT_F listRect_{};
	std::vector<D2D1_RECT_F> chipRects_;
	std::vector<int> chipIndices_;
	std::vector<D2D1_RECT_F> managerChipRects_;
	std::vector<int> managerChipIndices_;
	std::vector<D2D1_RECT_F> rowRects_;
	std::vector<int> rowRectIndex_;
	std::vector<D2D1_RECT_F> rowTagRects_;
	std::vector<int> rowTagOwners_;
	// 图文卡里每个内容块（文字 / 图片）的命中区：点哪块只输出哪块，
	// 悬停哪块只预览哪块；都没命中时点 / 停卡片其余部分按「整体」处理。
	std::vector<D2D1_RECT_F> rowPartRects_;
	std::vector<int> rowPartOwners_;
	std::vector<int> rowPartIndices_;
	// 多文件/多图卡的单个项目命中区（缩略图与文件名的实际范围）：
	// 点中只输出这一项，点卡片其余空白仍输出整卡。
	std::vector<D2D1_RECT_F> rowFileItemRects_;
	std::vector<int> rowFileItemOwners_;
	std::vector<int> rowFileItemIndices_;
	// 色值卡里的两行（HEX / RGB）：点哪行就输出哪一行的格式
	std::vector<D2D1_RECT_F> colorLineRects_;
	std::vector<std::wstring> colorLineTexts_;
	std::vector<int> colorLineOwners_;

	// 悬停提示气泡（独立窗口，不受面板边界裁剪）
	std::unique_ptr<ClipTipWindow> tip_;
	// 停悬预览（大图 / 文字 / 文件；独立窗口，和设置页历史记录共用实现）
	std::unique_ptr<ShotPreview> hoverPreview_;
	int hoverPreviewShown_{ -1 };
	int hoverPreviewPart_{ -1 };   // -1 = 整张卡；>=0 = 图文卡里的块下标
	int hoverPart_{ -1 };          // 当前鼠标停在该卡的第几块（-1 = 卡片空白 / 纯文字卡）
	// 双击输出模式下，单击卡片打开的临时预览（shown 下标）；与悬停预览开关无关。
	int clickPreviewShown_{ -1 };
	// 单击关闭临时预览后，鼠标还停在同一张卡上时不要立刻被「悬停预览」重新弹出来
	int suppressHoverPreviewRow_{ -1 };
	// 卡片点击的双击判定（按卡片、点击区域和屏幕位置判断）
	int lastCardClickShown_{ -1 };
	int lastCardClickPart_{ 0 };
	int lastCardClickLine_{ -1 };
	ULONGLONG lastCardClickAt_{ 0 };
	POINT lastCardClickPos_{};
	// 标签编辑弹窗（独立窗口，限制在面板范围内，标签再多也不会被面板裁掉）
	std::unique_ptr<ClipTagWindow> tagEditor_;
	std::wstring tipText_;
	D2D1_RECT_F tipAnchor_{};
	// 点击标题栏 / 卡片按钮后，这条提示先收起；光标离开该目标或换到别的提示前不再弹，
	// 与快捷翻译浮层同一套交互（600ms 静默期避开点击引发的布局刷新）
	std::wstring tipSuppressText_;
	ULONGLONG tipSuppressUntil_{ 0 };
	ULONGLONG flashStart_{ 0 };      // 绿描边开始的时间（GetTickCount64）
	int colorFlashLine_{ -1 };       // 刚点过的色值行（colorLineRects_ 下标，-1 无）
	ULONGLONG colorFlashStart_{ 0 }; // 色值行文字开始变绿的时间

	std::vector<D2D1_RECT_F> rowPlusRects_;
	std::vector<D2D1_RECT_F> rowPinRects_;
	D2D1_RECT_F actionRects_[4]{};
	// 滚动条（轨道用于命中，滑块用于绘制/拖拽）
	D2D1_RECT_F scrollTrackRect_{};
	D2D1_RECT_F scrollThumbRect_{};
	bool scrollDragging_{ false };
	float scrollDragGrab_{ 0.f };
	bool titleDragging_{ false };
	POINT titleDragStart_{};
	int titleDragWinX_{ 0 };
	int titleDragWinY_{ 0 };

	// —— 自适应托边（逻辑像素；绘制与命中共用同一套几何）——
	int cardCols_{ 1 };              // 当前栏数（1 / 2 / 3 …，随宽度增加）
	float cardColW_{ 0.f };          // 单栏宽
	float cardContentW_{ 0.f };      // 卡片正文可用宽（栏宽 - 左右内边距）
	float measuredContentW_{ -1.f }; // 正文精确测量时的内容宽；变宽/变窄后 measuredH 作废
	float cardsContentH_{ 0.f };     // 瀑布流内容总高 = 最长那一列的底
	float metricsPanelW_{ 0.f };     // 上次算几何时的面板逻辑宽（宽度变了才重排栏）
	bool headerSingleRow_{ false };  // 宽屏头部：搜索 / 分类 / 分类设置+筛选 并成一行
	float searchNodeW_{ 0.f };       // 搜索 TextBox 当前逻辑宽（没变就不碰节点，避免反复标脏）
	bool resizing_{ false };
	int resizeEdges_{ 0 };           // 1 左 / 2 右 / 4 上 / 8 下
	int hoverResizeEdges_{ 0 };      // 悬停在边缘时给缩放光标
	POINT resizeStartScreen_{};
	int resizeStartX_{ 0 }, resizeStartY_{ 0 };
	float resizeStartW_{ 0.f }, resizeStartH_{ 0.f };

	struct ThumbEntry
	{
		Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
		int width{ 0 };
		int height{ 0 };
	};
	std::unordered_map<std::wstring, ThumbEntry> thumbs_;
	std::unordered_map<std::wstring, std::wstring> resolvedFileTargets_;
	std::unordered_map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap>> sourceIcons_;   // 来源应用图标

	Microsoft::WRL::ComPtr<IDWriteTextFormat> titleFormat_;
	Microsoft::WRL::ComPtr<IDWriteTextFormat> bodyFormat_;
	Microsoft::WRL::ComPtr<IDWriteTextFormat> metaFormat_;
	Microsoft::WRL::ComPtr<IDWriteTextFormat> chipFormat_;
	Microsoft::WRL::ComPtr<IDWriteTextFormat> tagFormat_;
	Microsoft::WRL::ComPtr<IDWriteTextFormat> emojiFormat_;   // Segoe UI Emoji（分类图标 / 选择层）
	mutable Microsoft::WRL::ComPtr<IDWriteFont> emojiFont_;   // 系统 emoji 字体（判断字形是否可用）
	mutable std::unordered_map<std::wstring, bool> emojiAvailable_;   // emoji → 当前系统字体是否有字形
	IDWriteTextFormat* iconFormat_{ nullptr };
	float formatScale_{ 0.f };

	static HHOOK keyHook_;
	static HHOOK mouseHook_;
	static WinClipboard* hookOwner_;
};
