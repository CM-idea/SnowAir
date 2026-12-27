#pragma once
#include <include/Ling.h>
#include <string>
#include <vector>
#include <functional>
#include <memory>
#include <windows.h>

namespace SettingUi { class HoverTip; }

class ImageEditCollage;
class ImageEditMerge;
class ImageEditAnnotHost;
class ImageEditColorPicker;
class ShapeBase;
class ToolSub;
class ColorSwatchCanvas;

// 图片编辑窗口：左列画布 + 底部素材条（拼图模式）+ 右列模式胶囊/尺寸行/属性区/保存。
// 画布与文档内容分别由 ImageEditCollage（拼图）与 ImageEditMerge（合并文档）承载，
// 本窗口只负责外壳、模式切换、尺寸行与入口。
class WinImageEdit : public Ling::WinBase
{
public:
	static constexpr uint64_t kTag = 1ull << 2;
	virtual uint64_t typeMask() const override { return kTag | Ling::WinBase::kTag; }
    enum class Mode { Collage = 0, DocMerge = 1 };

    ~WinImageEdit();

    static void init();
    static void dispose();
    static WinImageEdit* get();
    // 「软件主题」切换后立即把已打开的图片编辑器切到新主题（保留当前画布内容 / 撤销栈）。
    static void onAppThemeChanged();

    Mode mode() const { return mode_; }
    void setMode(Mode mode);
    // 用指定图片新建一张编辑画布（供插件右键「图片编辑」使用）。
    void openImage(const std::wstring& path);
    // 导入图片，并把贴图里已有的矢量标注一起搬进来（可在编辑器里继续选中/修改）。
    // shapes 使用整张导入图片（含烘焙装饰）的像素坐标；width/height 是导入图片像素尺寸。
    // contentRect 非空时是底图内真实内容区域（同一像素坐标），用于水印等内容裁剪。
    void importImageWithShapes(const std::wstring& path,
        std::vector<std::unique_ptr<ShapeBase>> shapes, int width, int height,
        const D2D1_RECT_F* contentRect = nullptr, float contentCornerRadius = 0.f);
    bool hasContent() const;
    // 当前是否处于「贴图导入 + 编辑器激活」的置顶状态（标注属性栏据此跟随）
    bool pinAwareTopmostActive() const;
    // 标注状态变化后刷新工具栏图标：水印图标的亮灭看"属性栏开着，或输入过自定义文字"
    // （由 ImageEditAnnotHost 在水印层出现/消失时调用）
    void refreshToolbarIconState();
    // 标注工具状态变了（载入选中标注的样式、面板改值后下发）：右栏属性面板跟着回填
    void onAnnotToolStateChanged() { syncToolProps(); }
    // 锚点模式：开启后自定义形状的锚点可直接拖拽/框选多个一起移动；
    // 关闭时选中形状只做整体拖移与选框缩放/旋转（与其它标注一致）
    bool anchorMode() const { return anchorMode_; }

    // —— 工具属性栏位（复用截图属性栏 ToolSub，把它嵌进右栏）——
    // 栏位逻辑宽度（= 右栏宽 206）
    float toolPropSlotWidth() const { return 206.f; }
    // 属性栏宿主容器：属性栏的控件直接建在这个节点里（真内嵌，不是独立窗口）
    Ling::Node* toolPropHost() const { return toolHost_; }

    // —— 标注（工具属性栏 / 画布标注）——
    // 客户区坐标 → 画板像素 / 画板像素 → 客户区（标注坐标 = 画板内像素）
    POINT annotClientToImage(POINT p) const;
    D2D1_POINT_2F annotImageToClient(float ax, float ay) const;
    D2D1_RECT_F annotArtRect() const;
    // 底部工具栏的屏幕矩形；btnCenterX 返回当前工具按钮中心相对工具栏左边的距离
    RECT toolbarScreenRect(float* btnCenterX = nullptr) const;

    // 收起当前标注工具（右键逐层退出的最后一层）：工具栏选中态与属性栏一起复位
    void exitAnnotTool();

    // 图片编辑器内嵌属性栏的颜色行（工具颜色 / 文字描边色）：用内嵌取色板，
    // anchor 是右栏那一整行色块按钮。截图工具栏不经过这里。
    void openToolColorPicker(bool stroke, Ling::Button* anchor);
    // 取色板 UI 立即建好，鼠标监听延后一拍挂上（避免开面板的那次按下被当成点外面）。
    void scheduleColorPickerInput(ImageEditColorPicker* picker);
    // 收起内嵌取色板（点外面 / 再点同一行 / 切工具 / 切模式）
    void closeColorPicker();
    // 该窗口坐标是否落在取色板上（画布/合并页据此让开鼠标，避免面板下面的内容被误操作）
    bool colorPickerHit(POINT pos) const;

    // 文件拖放（WM_DROPFILES 子类化后转发到这里，clientPos 为窗口客户区坐标）
    void onFilesDropped(const std::vector<std::wstring>& paths, POINT clientPos);
    // Ctrl+V：把系统剪贴板里的图片贴进画布（位图或资源管理器里复制的图片文件）。
    // 内部会转成文件路径再走 onFilesDropped，和拖放/点击导入是同一条路。
    // 返回 false = 剪贴板里没有图片（或当前正在输入文字，这次 Ctrl+V 归输入框）。
    bool pasteFromClipboard();
    // 焦点在某个输入框里（右栏的文字输入框等）：字符与按键由输入框自己处理，
    // 不能再转给画布上的文字编辑，否则同一个字符会被插两次。
    bool textInputFocused() const;

private:
    WinImageEdit();
    void onCreated() override;
    // 排版结束后再校正右栏滚动高度：内嵌工具属性栏的高度由内容撑开，只有排完版才知道
    void layout() override;

    void buildUi();
    // 主题切换：只重建外壳控件，保留正在编辑的拼图 / 合并文档对象和标注历史。
    void rebuildChromeForTheme();
    void buildLeftColumn();
    void buildRightColumn();
    void buildToolbar();
    void buildTopCapsule();
    void buildCollageProps();
    void buildDocProps();

    // 右侧属性行：支持拖动整行、悬停滚轮或点击数值输入来改值。
    struct TrackRow {
        Ling::Node* owner{ nullptr };   // 所属属性区（串图 / 合并），用来过滤当前模式
        Ling::Node* track{ nullptr };
        Ling::Node* pill{ nullptr };
        Ling::Label* pillText{ nullptr };
        Ling::TextBox* box{ nullptr };
        Ling::Label* unit{ nullptr };
        float minV{ 0.f }, maxV{ 100.f }, value{ 0.f };
        std::function<void(float)> apply;
    };
    TrackRow& buildTrackRow(Ling::Node* parent, const std::wstring& label, float top,
        float minV, float maxV, TrackRow& out, std::function<void(float)> apply,
        const wchar_t* unitText = L"Px");
    void syncTrackRow(TrackRow& r);                 // 值 → 输入框（不动回调）
    // 按当前值更新滑条的亮色已填充部分
    void updateTrackFill(TrackRow& r);
    void applyTrackRow(TrackRow& r, float v, bool writeBox);
    TrackRow* trackRowAt(POINT pos, bool includeBox);
    void onPropDragDown(POINT pos);
    void onPropDragMove(POINT pos);
    void onPropDragUp();
    std::vector<TrackRow*> trackRows_;
    TrackRow* dragRow_{ nullptr };
    float dragStartX_{ 0.f }, dragStartV_{ 0.f };
    bool propDragged_{ false };

    // 颜色行：色块 + #RRGGBB + 右侧百分比（透明度）；整行点开自绘取色窗
    struct ColorRow {
        Ling::Node* track{ nullptr };
        Ling::Button* swatchBtn{ nullptr };
        ColorSwatchCanvas* swatch{ nullptr };
        Ling::TextBox* hex{ nullptr };   // 色号：可直接编辑
        Ling::TextBox* alpha{ nullptr };
        Ling::Label* unit{ nullptr };
        uint32_t color{ 0xFFFFFFFF };
        int percent{ 100 };
        std::function<void(uint32_t, int)> apply;
    };
    ColorRow& buildColorRow(Ling::Node* parent, float top, ColorRow& out,
        std::function<void(uint32_t, int)> apply);
    void updateColorRow(ColorRow& r);
    void openColorPicker(ColorRow& r, std::function<void(uint32_t, int)> apply);
    ColorRow bgRowCollage_;
    ColorRow bgRowDoc_;
    // 内嵌取色板（窗口内节点，不是独立弹窗）与它的浮层容器
    ImageEditColorPicker* colorPicker_{ nullptr };
    Ling::Button* colorPickerAnchor_{ nullptr };
    Ling::Node* colorLayer_{ nullptr };

    void syncToolProps();        // 「布局」块与工具属性栏位互斥 + 右栏内容高度
    std::vector<ColorRow*> colorRows_;

    // 右栏纵向滚动（窗口矮时内容超高）
    void updateRightViewBounds();
    void setRightScroll(float y);
    float rightMaxScroll() const;
    Ling::Node* rightView_{ nullptr };
    Ling::Node* rightTrack_{ nullptr };
    // 工具属性栏宿主（rightTrack_ 下，y=356；高度由属性栏内容自动撑开）
    Ling::Node* toolHost_{ nullptr };
    float rightScrollY_{ 0.f };
    float rightContentH_{ 0.f };
    Ling::Button* btnSizeLock_{ nullptr };   // 「尺寸」标题右侧的长宽比锁
    bool aspectLocked_{ false };
    void updateSizeLockButton();

    Ling::Node* buildFieldRow(Ling::Node* parent, const std::wstring& caption,
        float left, float top, float width, Ling::TextBox*& outBox, Ling::Label** outLabel = nullptr,
        Ling::Label** outUnit = nullptr, Ling::Button** outUnitHit = nullptr);
    Ling::Node* addDivider(Ling::Node* parent, float top);
    Ling::Button* buildLayoutCard(Ling::Node* parent, int preset);
    void setActiveTool(int index);
    // 无条件取消当前标注工具（收起属性栏 + 图标复位）。右键逐层退出用它：
    // 水印还在画面上时"再点同一工具"只收栏，不能靠它退出工具。
    void deactivateActiveToolNow();
    void applyToolColors();        // 按当前选中工具/可用性刷新工具栏图标颜色（分割不可用时置灰）
    void updateToolAvailability(); // 选中变化时刷新分割工具可用性
    // 滚轮在输入框上微调：尺寸 / 行列 / 边框·间距·圆角（滚轮一次 ±1）
    void onWheelAdjust(POINT pos, float space);
    void bumpSizeBox(Ling::TextBox* box, int dir);
    void bumpCountBox(Ling::TextBox* box, int dir);
    int splitToolIndex_{ -1 };
    bool splitAvailable_{ true };
    void syncCollageProps();
    void syncBgRows();      // 背景颜色行回填（串图/合并各一行）

    // 右侧合并文档属性区
    void syncDocProps();

    // 图层面板
    void buildCanvasBar();          // 画布左上角小工具栏：图层 / 画板
    void buildLayerPanel();         // 左侧浮层图层面板（默认收起）
    void updateLayerPanelBounds();  // 窗口尺寸变化后重算面板高度
    void rebuildLayers();           // 内容变化：重建图层项
    void applyLayerStyles();        // 只刷新选中描边（结构没变时不重建节点，避免闪烁）
    void updateLayerSelection();    // 刷新选中态，并把选中项滚动到可见
    void setLayerPanelOpen(bool open);
    void updateBoardButton();       // 画板按钮的锁定态配色
    void updateAnchorButton();      // 锚点模式按钮的开启态配色
    void toggleAnchorMode();        // 锚点模式开关（按钮点击 / 轻按 Ctrl 共用）
    float layerMaxScroll() const;
    void setLayerScroll(float y);
    int layerIndexAt(POINT pos) const;   // 命中图层行，-1 = 未命中
    int layerPlusIndexAt(POINT pos) const;   // 命中空格子的「+」热区，-1 = 未命中
    void setLayerPlusHover(int index);
    void toggleLayerGroup(int group);
    void ensureLayerVisible(int cell);
    void onLayerMouseDown(POINT pos, bool right);
    void onLayerMouseMove(POINT pos);
    void onLayerMouseUp(POINT pos, bool right);

    // 顶部胶囊 / 历史按钮
    void updateCapsule();
    void updateHistoryButtons();

    void rebuildForMode();       // 销毁旧模式页面，按 mode_ 新建 ImageEditCollage / ImageEditMerge
    void applyModeUi();          // 素材条/工具栏/属性区显隐、模式胶囊、尺寸行
    void updateModeCapsule();
    void updateSizeRow();
    void updateSizeUnit(bool percent);   // 只改单位标签的文案/颜色（缓存状态，避免重复重排）
    void updateEmptyState();
    void switchModeDeferred(Mode mode);
    // source = 触发提交的输入框（只应用该轴；nullptr = 两个轴都按当前文本应用）
    void syncCanvasSizeFromEditors(Ling::TextBox* source = nullptr);
    void syncAnnotContent();     // 画板内容 → 标注宿主底图（滤镜取样 / 视口范围）

    void onSaveClicked();        // M1 先留空实现
    void onCancelClicked();      // 关闭窗口

    // —— 系统按键（与截图共用 CommandKeys 那张表）——
    // 只派发图片编辑器确实支持的命令；其余返回 false，仍走窗口原有的硬编码分支。
    bool commandKey(UINT key);
    bool runCommand(const std::wstring& id);
    void undoStep();             // 撤销：标注优先，其次拼图（工具栏撤销键也走这里）
    void redoStep();             // 重做：标注栈优先，其次拼图
    // 连点合并：累计次数 → 一次调度里走完 N 步，再统一刷新（避免重活叠在一帧里卡死）
    void queueHistoryStep(bool undo);
    void flushHistorySteps();
    void undoOnce();
    void redoOnce();
    int pendingUndoSteps_{ 0 };
    int pendingRedoSteps_{ 0 };
    bool historyStepQueued_{ false };
    bool historyBatching_{ false };      // 正在批量走撤销/重做：期间不跑整套内容刷新
    bool collageContentDirty_{ false };  // 批量期间内容变过：结束后补一次
    void onCollageContentChanged();      // 拼图内容变化后的整套刷新
    void resetCanvas();          // 重置画布：清标注 + 拼图内容（工具栏重置键与 Ctrl+X 共用）
    void cycleAnnotTool();       // Tab：在标注工具之间循环
    bool pickAnnotTool(const std::wstring& id);   // 1…0 直选工具

    // 贴图导入的编辑器要能盖住置顶贴图：激活时临时置顶，切走后恢复普通层
    void applyPinAwareTopmost(bool active);

    static LRESULT CALLBACK dropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

private:
    static WinImageEdit* s_instance;
    static WNDPROC s_oldProc;
    unsigned long long uid_{ 0 };

    Mode mode_{ Mode::Collage };

    // 左列
    Ling::Node* leftCol_{ nullptr };
    Ling::Node* canvasHost_{ nullptr };   // #171717、圆角 20
    ImageEditCollage* collage_{ nullptr };
    ImageEditMerge* merge_{ nullptr };
    std::unique_ptr<ImageEditAnnotHost> annot_;   // 隐藏的标注宿主（工具属性栏 + 画布标注）
    Ling::Node* emptyRow_{ nullptr };        // 空态一行：提示文字 + 合并模式的「添加图片」按钮
    Ling::Label* emptyLabel_{ nullptr };
    Ling::Button* emptyAddBtn_{ nullptr };   // 合并模式空态的「添加图片」（M3 用）
    // 图层栏（浮层）：宽度 102，高度铺满工作区（底部留 19），纵向滚动
    Ling::Node* canvasBar_{ nullptr };
    Ling::Button* btnLayer_{ nullptr };
    Ling::Button* btnBoard_{ nullptr };
    Ling::Button* btnAnchor_{ nullptr };
    bool anchorMode_{ false };
    bool ctrlTapPending_{ false };   // 轻按 Ctrl（期间没按别的键）= 切换锚点模式
    Ling::Node* layerPanel_{ nullptr };
    Ling::Node* layerView_{ nullptr };     // 视口：直角裁剪
    Ling::Node* layerTrack_{ nullptr };    // 纵向内容轨道
    // 图层行：单格 84×55 / 布局组标题 84×22 / 组内图片 68×50
    struct LayerRow {
        int cell{ -1 };        // 代表格子（组 = 首个格）
        int group{ -1 };       // -1 = 单格
        int unit{ -1 };
        int kind{ 0 };         // 1 布局组 / 2 分割组（按自由布局）
        int layoutType{ 0 };   // 0 自由 / 1 上下 / 2 左右
        bool header{ false };
        bool empty{ false };
        bool selected{ false };
        bool unitAll{ false };  // 整个单位（组内全部格子）都被选中：整块描一个外框
        bool chevron{ false }; // 组内有图片才显示下拉
        bool expanded{ false };
        std::wstring path;
        float y{ 0.f };        // 内容坐标（逻辑像素）
        float h{ 0.f };
    };
    std::vector<LayerRow> layerRows_;
    std::vector<Ling::Node*> layerRowNodes_;
    std::vector<Ling::Node*> layerUnitBoxes_;   // 每个分组单位的大卡片（整组选中时改它的描边）
    std::vector<Ling::Node*> layerPlusNodes_;   // 与 layerRows_ 对应的「+」热区（非空卡片为 nullptr）
    int layerHoverPlus_{ -1 };
    std::vector<bool> layerUnitAll_;
    std::vector<std::wstring> layerSig_;        // 结构签名：一样就只更新样式
    int layerLastScrollCell_{ -1 };             // 上一次滚动定位到的格子（避免每帧重复滚动）
    std::vector<int> layerExpanded_;   // 已展开的布局组 id
    // 拖动排序：跟手的半透明卡片 + 插入光标（与合并文档的拖拽手感一致）
    Ling::Node* layerGhost_{ nullptr };
    Ling::ImageBox* layerGhostImg_{ nullptr };
    Ling::Node* layerCaret_{ nullptr };
    float layerContentH_{ 0.f };
    float layerScrollY_{ 0.f };
    bool layerPanelOpen_{ false };
    // 图层拖动排序
    bool layerPressed_{ false };
    bool layerDragMoved_{ false };
    POINT layerPressPos_{};
    int layerPressIndex_{ -1 };
    int layerDropSlot_{ -1 };          // 插入位置（行下标，== 行数表示放到最后）
    Ling::Node* toolbar_{ nullptr };      // 底部工具栏（宽度自适应）
    Ling::Node* toolbarRail_{ nullptr };  // 贴底轨道：水平居中工具栏
    std::vector<Ling::Button*> toolBtns_;
    std::vector<std::wstring> toolIds_;
    int activeTool_{ -1 };
    Ling::Button* btnUndo_{ nullptr };
    Ling::Button* btnReset_{ nullptr };
    Ling::Node* topCapsule_{ nullptr };
    std::vector<Ling::Button*> capsuleBtns_;
    bool capsuleLocked_{ false };

    // 右列
    Ling::Node* rightCol_{ nullptr };
    Ling::Button* btnModeCollage_{ nullptr };
    Ling::Button* btnModeDoc_{ nullptr };
    Ling::TextBox* editW_{ nullptr };
    Ling::TextBox* editH_{ nullptr };
    Ling::Label* unitW_{ nullptr };      // 尺寸行单位标签：PX / %
    Ling::Label* unitH_{ nullptr };
    Ling::Button* unitHitW_{ nullptr };  // 单位点击热区：只有选中容器时才可点（PX ↔ %）
    Ling::Button* unitHitH_{ nullptr };
    Ling::Button* btnSwap_{ nullptr };
    Ling::Node* collageProps_{ nullptr };
    // 「布局」块（标题 + 3 张卡片 + 行/列）：与工具属性面板互斥显示；
    // 上方的尺寸 / 外边框 / 间距 / 圆角 / 背景色是固定区，永远显示。
    Ling::Node* collageLayoutGroup_{ nullptr };
    Ling::Node* docProps_{ nullptr };
    std::vector<Ling::Node*> layoutCardBgs_;   // 与 layoutCards_ 一一对应：48×48 图标底（选中常驻）

    // 拼图属性
    TrackRow collageBorder_;
    TrackRow collageGap_;
    TrackRow collageRadius_;
    int lastLayerClickCell_{ -1 };
    DWORD lastLayerClickTick_{ 0 };
    // 拖拽布局时的实时尺寸（预览期间尺寸行显示它）
    int liveSizeW_{ 0 }, liveSizeH_{ 0 };
    bool liveSizeValid_{ false };
    std::vector<Ling::Button*> layoutCards_;
    int layoutIndex_{ 0 };
    Ling::TextBox* rowsBox_{ nullptr };
    Ling::TextBox* colsBox_{ nullptr };
    Ling::Label* rowsLabel_{ nullptr };
    Ling::Label* colsLabel_{ nullptr };

    // 合并属性
    TrackRow docBorder_;
    TrackRow docQuality_;
    // 输出质量（1..100，默认 100）：合并文档导出图片 / PDF / PPTX 的编码质量
    int outputQuality_{ 100 };
    // 合并文档输出去向：PDF / PPTX，或图片（单文件存一张，多文件选文件夹按页导出）
    enum class DocOut { Pdf, Pptx, Png, Webp, Jpg, Icon };
    DocOut docOut_{ DocOut::Pdf };
    // 文件格式卡片（上排 PDF / PPTX，下排 PNG / WEBP / JPG / ICON）
    struct FormatCard {
        DocOut out{ DocOut::Pdf };
        Ling::Button* btn{ nullptr };
    };
    std::vector<FormatCard> formatCards_;
    void setDocOut(DocOut out);
    void updateDocFormatText();   // 只刷新卡片选中态

    bool syncingSize_{ false };
    // 由贴图「导入图片编辑」打开：激活期间临时置顶，才能盖住 WS_EX_TOPMOST 的贴图
    bool keepAbovePins_{ false };
    // 尺寸单位：单击「PX」在容器/布局尺寸上切到 %（相对画板），画板尺寸恒为 PX
    bool sizePercent_{ false };
    bool unitShownPercent_{ false };
    int lastGroupKey_{ -1 };   // 上一次回填到属性区的布局组信息（类型+行列）
    bool lastSplitSel_{ false };   // 上一次选中是否为已分割容器（控制行列输入框置灰）
    bool syncingProps_{ false };
    std::unique_ptr<SettingUi::HoverTip> hoverTip_;
};
