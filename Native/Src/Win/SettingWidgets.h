#pragma once
#include <include/Ling.h>
#include "SettingTheme.h"
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// ============================================================================
//  SettingUi 构件库 · 现代扁平风格（严格对齐组件文档）
//
//  涵盖组件：
//    sectionHeader / groupCard        → 页面级标题 + 分组卡片
//    optionRow / descRow / toggleRow / selectRow / textRow
//                                    → 通用 Settings Row（label + 可选 desc + 控件）
//    inputField / textareaField       → Input / Textarea
//    subTabs                           → Tabs（TabsList + TabsTrigger）
//    card / separator                  → Card / 水平分割线
//    pill                              → Badge（variant: default / outline / secondary）
//    staticBox                         → 只读展示框（不是按钮 → 悬停不给手型）
//    dashedAdd                         → dashed 幽灵按钮 "＋ 添加项"
//    btnPrimary / btnOutline / btnGhost / btnDestructive → Button 四变体
//    callout                           → Callout 提示卡
//    closePopup / hasPopup             → 全局下拉浮层管理
// ============================================================================

namespace SettingUi {

// 版本标记：免费版在版本号后面带「Lite」，与将来的专业版区分。改这一处，全局生效。
// 只影响「显示用」的版本串（设置页左下角 / 关于页）；exe 的数字版本(0.1.0.0)不带它，更新器要靠它比对。
inline constexpr const wchar_t* kEditionTag{ L" - Lite" };

// ─── 浮层管理（所有下拉/弹层共享同一个 gPopup，互斥显示） ──────────────
void closePopup(Ling::WinBase* win);
bool hasPopup();

// ─── 独立浮层窗口：下拉/弹层用独立 WS_POPUP 顶层窗口承载 ──────────────
//   原实现把 ScrollerBox 挂到宿主 win->body 下，会被窗口客户区裁剪（下拉项靠近
//   底部时被迫上拉、且内容被截断）。改用独立顶层窗口后不再受宿主客户区裁剪，
//   可正常超出界面显示、完整展示所有选项。生命周期由持有者负责（全局 gPopup 或
//   页面成员 unique_ptr），关闭需先 close()（销毁 HWND）再 delete；析构内自动完成。
class Popup : public Ling::WinBase {
public:
    // host：宿主设置窗口；pw/totalH：浮层逻辑尺寸（body 物理尺寸响应窗口缩放）。
    Popup(Ling::WinBase* host, float pw, float totalH);
    ~Popup();
    // 点击宿主窗口（弹层之外）→ 关闭自身。持有者应把它设为销毁本弹层的回调
    // （全局 gPopup 设为 destroyPopup，页面成员弹层设为 reset 对应 unique_ptr）。
    std::function<void()> onDismiss;
    // 内容容器：调用方往里面挂子节点（选项列表 / 色板 / 自定义面板）。
    // 需要自定义外框时可在 body 下另建内容根并 setContentRoot()，之后 box() 返回该内容根。
    Ling::Node* box() const { return contentRoot ? contentRoot : listBox; }
    void setContentRoot(Ling::Node* node) { contentRoot = node; }
    // 宿主窗口（供 closePopup(host) 判断归属）。
    Ling::WinBase* hostWindow() const { return host; }
    // 指定锚定按钮：place() 会把浮层定到按钮正下方（不因靠近底部而上拉）。
    void setAnchor(Ling::Button* a) { anchor = a; }
    // 顶部吸附模式：浮层顶到锚定按钮上缘（与按钮同宽、同高起算）把按钮盖住，与按钮连成一整块面板
    // （下拉"一体展开"效果）；不再做靠近屏幕底部的向上翻转。
    void setAttachTop(bool on) { attachTop = on; }
    // 吸附模式下把浮层顶部 px（物理像素，= 被盖住的触发框高度）对命中测试设为透明：
    //  该区域的点击直接落到宿主窗口的触发框上 → "再点一次触发框收回"的行为与未展开时完全一致
    //  （否则点击落在浮层窗口自身，交互/激活路径跟点选项时不同）。
    void setHitTransparentTop(float px) { hitTransparentTop = px; }
    // 当前锚定按钮（供绑定方做"点击同一触发按钮即开关"的切换判断）。
    Ling::Button* anchorButton() const { return anchor; }
    // 指定触发按钮：默认即 anchor。当"触发下拉的按钮"与"视觉锚定按钮"不一致时
    // （如 Tab ▾ 触发、菜单却左对齐胶囊整体），须分别设置：anchor 决定浮层位置，
    // trigger 让全局钩子识别"点击触发按钮不算点击外部"，从而把开关切换留给按钮 onClick。
    void setTrigger(Ling::Button* t) { trigger = t; }
    // 按 anchor 当前可见位置重定位（滚动宿主内容时调用，屏幕坐标）。
    // 虚函数：取色窗这类内嵌浮层要自定义落点（摆在右栏左侧的内容区，而不是行下方）。
    virtual void place();
    // 只改高度（宽度不变）：搜索过滤后按结果行数收缩/展开，弹层跟着变高变矮。
    void resizeHeight(float newTotalH);
    // 完成 setSize + place + show + refresh 的打开流程。
    void open();
protected:
    void onCreated() override;
    LRESULT onHitTest(const POINT pos) override;
private:
    void removeHostHooks();
    void installHook();
    void uninstallHook();
    // 全局低级鼠标钩子：点击浮层窗口之外的任何位置（其他进程窗口/宿主空白/桌面）都关闭浮层。
    // 不依赖宿主是否持有焦点/激活，是"点击外部即关闭"的确定性实现（下拉互斥，同一时刻仅一个）。
    static Popup* sOpen;
    static LRESULT CALLBACK lowLevelProc(int code, WPARAM wParam, LPARAM lParam);
    HHOOK mouseHook{ nullptr };
    Ling::WinBase* host;
    Ling::Button*  anchor{ nullptr };
    Ling::Button*  trigger{ nullptr };
    bool attachTop{ false };
    float attachInset{ 1.f };   // 一体式展开时窗口相对锚点的回退量（面板外环宽度）
    float hitTransparentTop{ 0.f };   // >0：该高度（物理像素）内对命中测试返回 HTTRANSPARENT
    Ling::ScrollerBox* listBox{ nullptr };
    Ling::Node* contentRoot{ nullptr };
    float pw, totalH;
    winrt::event_token mouseTok{}, wheelTok{};
};

// 统一下拉弹层外观：outer 铺卡片描边色作 1px 外环，内层铺 popover 底并留同心圆角。
// 返回的节点是真正放搜索框/选项的内容根；InlinePopup 调用方接着 setContentRoot() 即可。
// 普通设置项下拉、快捷翻译下拉都走这一份，避免各写一套描边/底色/圆角。
Ling::Node* frameDropdownBox(Ling::Node* outer, float dpi);

// 下拉菜单统一度量（逻辑像素）：普通下拉行高 / 紧凑下拉行高、行距、菜单内边距、
// 选项文字左右内边距。设置项与快捷翻译的下拉都从这里取，避免各自微调后对不齐。
inline constexpr float kDdlItemH{ 32.f };
inline constexpr float kDdlCompactItemH{ 24.f };
inline constexpr float kDdlItemGap{ 4.f };
inline constexpr float kDdlCompactItemGap{ 2.f };
inline constexpr float kDdlListPad{ 4.f };
inline constexpr float kDdlItemPadX{ 8.f };

// 4× 超采样圆形底：圆按钮/胶囊开关用 Composition 圆角裁剪时，1× 圆边抗锯齿会有明显台阶。
// 这里在 4× D2D 位图上画实心圆，再高质量缩小贴回，边缘过渡与胶囊开关一致。
// 只负责画底圆，图标由调用方叠在 Canvas 上方（Canvas 设为绝对铺满即可）。
class SoftCircleCanvas : public Ling::Canvas
{
public:
    explicit SoftCircleCanvas(Ling::WinBase* w) : Ling::Canvas(w) {}
    uint32_t fillColor{ 0x34C759FF };
    void layout() override;
    void paint();
};

// ─── 自绘颜色选择器浮层 ──────────────────────────────────────────────────
//   设置页 / 演示画布里的「自定义颜色」统一走这一套：复用图片编辑器的取色板
//   （色板 / 色相 / 透明度 / 色号 / 吸管 / 预设色），独立 WS_POPUP 顶层窗口，
//   锚定到触发的色块；点浮层外 / Esc / 再次点同一色块即关闭。
//   与 SettingUi::Popup 同一套宿主归属、不抢激活策略；色板内改动实时回调 onApply。
//   返回值：true=已打开；false=这次调用把同一个色块上已打开的浮层关掉了（开关切换）。
bool openColorPicker(Ling::WinBase* host, Ling::Button* anchor,
    uint32_t rgba, int percent, int minPercent, int maxPercent,
    std::function<void(uint32_t rgba, int percent)> onApply);
// 关闭浮层。host 非空时只在浮层属于该宿主时关闭（切页 / 关窗清理用）。
void closeColorPicker(Ling::WinBase* host = nullptr);
// 是否有取色浮层打开（可只判断指定宿主 / 指定触发色块）。
bool isColorPickerOpen(Ling::WinBase* host = nullptr, Ling::Button* anchor = nullptr);

// 窗口内下拉层：与触发按钮同属一个 HWND，搜索框可直接获得真实键盘焦点，
// 因而 TextBox 的光标、选区和 IME 候选框都按正常输入框工作。
class InlinePopup {
public:
    InlinePopup(Ling::WinBase* host, Ling::Node* anchor, float pw, float totalH);
    ~InlinePopup();
    // 默认直接返回外层承载面板；需要「描边外环 + 内底」时，调用方可在 panel 下再建一层
    // 并调用 setContentRoot()，此后 box() 与选项构建都落到内层。
    Ling::Node* box() const { return contentRoot ? contentRoot : panel; }
    void setContentRoot(Ling::Node* node) { contentRoot = node; }
    Ling::WinBase* hostWindow() const { return host; }
    Ling::Node* anchorNode() const { return anchor; }
    void setAttachTop(bool on) { attachTop = on; }
    void setAttachInset(float px) { attachInset = px; }
    // 与锚点之间的间距（逻辑像素）：非 attachTop 时生效，向下/向上展开都留出这段空隙
    void setGap(float px) { gap = px; }
    void open();
    void hide();
    void place();
    void resizeHeight(float newTotalH);
    void refresh();
    std::function<void()> onDismiss;
    std::function<void(UINT)> onKeyDown;
private:
    void installHooks();
    Ling::WinBase* host{ nullptr };
    Ling::Node* anchor{ nullptr };
    Ling::Node* panel{ nullptr };
    Ling::Node* contentRoot{ nullptr };
    float pw{ 0.f }, totalH{ 0.f };
    float attachInset{ 1.f };
    bool attachTop{ false };
    float gap{ 0.f };
    bool active{ false };
    bool hooksInstalled{ false };
    winrt::event_token mouseTok{}, wheelTok{}, keyTok{}, blurTok{};
};

// ─── 弹层里的「搜索框 + 选项列表」──────────────────────────────────────
//   给自建弹层（如快捷翻译的语言栏）复用：选项多时固定只露 maxRows 行，其余滚轮查看；
//   searchable 时顶部加搜索框，输入即过滤（子串 + 汉字拼音首字母 + searchKeys）。
//   height：先算高度再建弹层（Popup 的尺寸在构造时定死）。
float popupOptionListHeight(int itemCount, float itemH, float itemGap, int maxRows, bool searchable,
    float searchRowH = 0.f);

struct PopupOptionList {
    float height{ 0.f };          // 本段占用的高度（搜索框 + 列表区）
};
// popup：宿主窗口内的下拉层（自适应高度要改它的层尺寸）。
// extraH：除「搜索框 + 列表」之外的高度（首行 + 内边距），过滤后算总高用。
// onPick：点击 / 回车选中；onCancel：Esc（可为空）。
PopupOptionList popupOptionList(InlinePopup* popup, float extraH,
    const std::vector<std::wstring>& items, int current,
    float itemH, float itemGap, int maxRows, bool searchable,
    const std::wstring& placeholder, const std::vector<std::wstring>& searchKeys,
    std::function<void(int)> onPick, std::function<void()> onCancel,
    float searchRowH = 0.f, float searchArrowSize = 0.f);
// 独立顶层下拉窗（可越出宿主窗口，按屏幕工作区自适应上/下展开）复用同一套选项列表。
PopupOptionList popupOptionList(Popup* popup, float extraH,
    const std::vector<std::wstring>& items, int current,
    float itemH, float itemGap, int maxRows, bool searchable,
    const std::wstring& placeholder, const std::vector<std::wstring>& searchKeys,
    std::function<void(int)> onPick, std::function<void()> onCancel,
    float searchRowH = 0.f, float searchArrowSize = 0.f);

// 搜索框那一行：和选项行同高、同左右留白（插件页/快捷翻译共用）。
// 返回 TextBox（真实键盘焦点、插入光标、选区和 IME 都由控件自身处理）。
struct SearchRow {
    Ling::Node* wrap{ nullptr };
    Ling::TextBox* box{ nullptr };
};
SearchRow makeSearchRow(Ling::Node* parent, float rowH, float sidePad, float textPad,
    const std::wstring& placeholder, std::function<void()> onArrow = {},
    float arrowFontSize = 0.f);

// 搜索框右侧的「×」清除按钮：只输入内容时由调用方显示，点击后由调用方清空输入框。
// rightPad 是距父容器右边的逻辑像素（下拉搜索行默认 34）；其它输入框可覆盖。
Ling::Button* makeSearchClearButton(Ling::Node* parent, float rowH, float rightPad = 34.f);

// ─── HoverTip：悬停气泡（复用工具栏停悬气泡外壳：圆角矩形 + 底部小三角）───
//   独立 WS_POPUP 顶层窗口承载，不走系统 tooltip（没有等待延迟/淡入淡出）：
//   鼠标进入控件立刻显示、离开立刻消失；文本过长时自动折行，气泡随内容自适应。
//   小三角指向锚定控件上缘中点；上方放不下时自动翻到控件下方（三角朝上）。
class HoverTip : public Ling::WinBase
{
public:
    // host：锚定控件所在的宿主窗口（坐标换算与滚动跟随都基于它）。
    explicit HoverTip(Ling::WinBase* host);
    ~HoverTip();
    // 绑定到按钮：进入即弹、离开即收。气泡在按钮上方，小三角朝下指向按钮。
    // 一个实例可绑定任意多个按钮（当前锚点/文本在每次悬停时确定）。
    void bind(Ling::Button* btn, const std::wstring& text);
    // 手动指定锚点与文本显示（供自定义悬停场景，如文件输出预览）；owner 可为任意 Node。
    // noWrap=true：气泡按文本自然宽度展开，不折行（文件名预览这类短文本用）。
    void showFor(Ling::Node* owner, const std::wstring& text, bool noWrap = false);
    // 仅当当前锚点就是 owner 时收起（避免误关别人的气泡）。
    void hideFor(Ling::Node* owner);
    // 立刻收起（未显示时是空操作）。
    void hideTip();
    // 当前是否正显示着（调用方据此决定要不要跟着复位自己的状态）
    bool isShown() const { return isVisible; }
    // 离开锚点就收（不等光标移到气泡上）：
    // 卡片网格这类密集控件用——气泡会盖住旁边控件，缓冲只会让提示"粘住"。
    void setDismissOnLeave(bool on) { dismissOnLeave_ = on; }
    // 气泡被收起时回调（任何路径收起都会触发一次）
    std::function<void()> onHidden;
    // 自定义内容：build 往内容区塞节点（图片 + 文字等），contentW/contentH 是内容区的逻辑尺寸。
    // 外壳（圆角 + 小三角）、DPI、定位全部复用文本气泡那一套；内容只建一次。
    void showCustom(Ling::Node* owner, float contentW, float contentH,
        std::function<void(Ling::Node*)> build);
private:
    void onCreated() override;
    void layout() override;
    // 量出文本占位 → 定窗口逻辑尺寸 → 定位 → 显示。
    void showNow();
    // 首次显示前把气泡搬到锚点所在屏，让 dpi 落定再量尺寸。
    void settleAtAnchor();
    // 光标是否停在气泡窗口上（custom 内容里有可点元素时，离开锚点先不急着收）。
    // inflate：向外放宽的逻辑像素。锚点与气泡之间有一两个像素的缝，
    // 跨缝的瞬间按"已经在气泡上"处理，才能顺利移到气泡里。
    bool cursorOverTip(float inflate = 0.f) const;
    // 自定义内容的气泡内边距：小三角占的那一侧多让出 caret，四周视觉留白保持相同
    void applyCustomContentPad();
    // 定尺寸 → 定位 → 显示：文本气泡与自定义内容气泡共用这一段。
    void present(float boxW, float boxH);
    // 按锚定控件当前可见位置重定位（屏幕物理坐标；含上下翻转判断）。
    void place();
private:
    Ling::WinBase* host{ nullptr };
    Ling::Node* anchor{ nullptr };
    Ling::Node* content{ nullptr };
    Ling::Label* label{ nullptr };
    Ling::Canvas* canvas{ nullptr };
    std::wstring text;
    float arrowX{ 0.f };     // 小三角在窗口内的物理横坐标
    bool tipDown{ true };    // true：气泡在锚定控件上方、三角朝下
    bool isVisible{ false };
    // 光标进过气泡窗口没有：只有进过再离开才立刻收。
    // 气泡刚弹出时光标还在外面，此时收到的"离开"不能当作用户走了。
    bool enteredTip_{ false };
    bool customBuilt_{ false };   // 自定义内容是否已经建过（只建一次）
    bool custom_{ false };        // 当前显示的是自定义内容（内边距按四边等宽算）
    bool noWrap_{ false };        // 本次文本气泡是否强制单行（不按 kTipW 折行）
    bool dismissOnLeave_{ false };   // 离开锚点立即收（不留"光标移到气泡上"的缓冲）
    float customPad_{ 12.f };     // 自定义内容的视觉内边距（气泡边缘到内容）
    // 气泡与锚点的间距：文本气泡留 4px；自定义内容（如用户交流二维码）贴紧锚点，
    // 这样光标从锚点上移能直接进到气泡里，离开则立刻收，不需要任何缓冲定时器。
    float gap_{ 4.f };
    winrt::event_token moveTok{};
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushBg;
};

// ─── Modal：统一模态遮罩 ──────────────────────────────────────────────
//   两种作用域（设置页 = 菜单区 + 内容区）：
//     Window  —— 独立顶层窗口，覆盖宿主客户区（菜单 + 内容），由系统做命中测试；
//     Content —— 挂在宿主内容卡片里的页内遮罩，配合宿主输入门消费点击，
//                宿主保持激活（标题栏不变灰），左侧菜单保持可点。
//   点卡片外 / Esc = 取消；点卡片内交给卡片控件。同一时刻只允许一个 Modal。
enum class ModalScope { Window, Content };

struct ModalOptions {
    ModalScope scope{ ModalScope::Window };
    std::wstring title;                    // 空则不画标题
    std::wstring message;                  // 空则不画正文
    std::wstring confirmText;              // 空 = 默认「确定」
    std::wstring cancelText;               // 空 = 不显示取消按钮（只提示 / 只确认）
    float width{ 320.f };
    float paddingX{ 20.f }, paddingY{ 18.f };
    float buttonWidth{ 80.f };
    float buttonsTop{ 18.f };
    bool blurBackdrop{ false };            // true：抓宿主截图做毛玻璃底；false：纯压暗
    bool confirmOnEnter{ false };
    // 是否从屏幕捕获/录屏里排除。确认框保持 true；设置页内容弹窗允许被截进去。
    bool excludeFromCapture{ false };
    // 自定义内容：在标题/正文之后、按钮行之前挂到 card。card 由 Modal 创建。
    std::function<void(Ling::Node* card)> build;
    // 显示并拿到焦点后回调（通常用来 focus 自定义输入框）。
    std::function<void()> onShown;
    // 关闭后回调，true=确定，false=取消（含 Esc / 点空白 / 失焦）。
    std::function<void(bool)> onResult;
    // 自定义按键处理：返回 true 表示已消费；Esc 仍由 Modal 统一处理。
    std::function<bool(UINT)> onKey;
    // 内部标记：ConfirmDialog::isOpen 只认确认框，不认内容弹窗。
    bool confirmDialogKind{ false };
};

class Modal : public Ling::WinBase {
public:
    // host 必须有效；已有 Modal 打开时返回 nullptr（调用方按"未打开"处理）。
    static Modal* open(Ling::WinBase* host, ModalOptions options);
    static bool isOpen();
    static bool isOpenFor(Ling::WinBase* host);
    static bool isConfirmDialogOpen();
    // 静默关闭：不触发 onResult。切页 / 窗口销毁时用。
    static void dismissFor(Ling::WinBase* host);
private:
    Modal(Ling::WinBase* host, ModalOptions options);
    ~Modal();
    void place();
    void prepareBackdrop();
    void requestConfirm();
    void requestCancel();
    void finish(bool ok, bool notify);
    void removeHostHooks();
    bool hitCard(POINT pos) const;
    bool hitContentArea(POINT pos) const;
    // Content 作用域：页内遮罩（宿主保持激活，不抢标题栏）；Window 作用域：独立窗口。
    void buildContentLayer();
    void updateInputBlocker();
    void teardownContent();
    Ling::Node* buildCard(Ling::Node* root, float radius);
protected:
    void onCreated() override;
    void layout() override;
private:
    Ling::WinBase* host_{ nullptr };
    ModalOptions options_;
    Ling::Node* card_{ nullptr };
    Ling::Node* layer_{ nullptr };   // Content 作用域的页内遮罩根节点
    std::weak_ptr<bool> layerAlive_{};   // 宿主先销毁时防止 teardown 回访悬垂 layer
    Ling::Canvas* blurCanvas_{ nullptr };
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> blurBmp_;
    bool done_{ false };
    // Content：结果回调要等宿主鼠标/键盘事件派发结束再执行（回调可能重建页面），
    // 但此时 layer/输入框还必须活着，所以由 teardown 先回调、再移除 layer。
    bool resultPending_{ false };
    bool resultOk_{ false };
    winrt::event_token downTok_{}, keyTok_{}, blurTok_{}, winDestroyTok_{};
    winrt::event_token hostDownTok_{}, hostKeyTok_{}, hostBlurTok_{};
    winrt::event_token hostMoveTok_{}, hostSizeTok_{}, hostDpiTok_{}, hostDestroyTok_{};
    static Modal* s_open;
};

// ─── ConfirmDialog：确认弹窗（Modal 的 Window 作用域预设）──────────────
//   保留原静态 API 与外观（毛玻璃 + 压暗 + 居中卡片）；内部走统一 Modal。
//   同一时刻只允许一个；Esc / 点卡片外的压暗区域 = 取消。
class ConfirmDialog {
public:
    static void ask(Ling::WinBase* host, const std::wstring& message,
        std::function<void(bool)> onResult,
        std::wstring confirmText = L"", std::wstring cancelText = L"",
        bool noticeOnly = false);   // noticeOnly = 只提示：不显示「取消」，只有一个确定按钮
    static bool isOpen();
};

// ─── 挂接裸节点（等价于 makeChild<T> 的后半段）。
//   用途：当外部 `new T(win)` 得到一个 Node*，但因模板约束无法走 Node::makeChild<T>()
//   时，调用 adoptChild(parent, child) 完成父-子挂接 + 所有权转移。
void adoptChild(Ling::Node* parent, Ling::Node* child);

// ─── Section Header：页面标题 + 描述 ────────────────────────────────────
//   PageHeader → h1(22/28 bold) + p(muted)
Ling::Node* sectionHeader(Ling::Node* parent,
    const std::wstring& title,
    const std::wstring& desc = L"",
    const std::wstring& tip = L"",
    // 非空时回写标题行（[标题][?] 那一行），供调用方在其右端追加页面级操作按钮
    Ling::Node** outTitleRow = nullptr);

// ─── Group Card：卡片分组容器（带可选 cardHeader / cardContent）──
//   白底 + zinc-200 描边 + radiusLg(10px) + 16px pad
Ling::Node* groupCard(Ling::Node* parent,
    const std::wstring& cardTitle = L"",
    const std::wstring& cardDesc  = L"");

// ─── Group Label：card 内分组小标题（粗 13 zinc-900 + marginTop）───────
Ling::Label* groupLabel(Ling::Node* parent, const std::wstring& text);
Ling::Label* groupLabelFirst(Ling::Node* parent, const std::wstring& text);
//   带说明的版本：标题右侧多一个「?」，悬停显示 tip
Ling::Label* groupLabel(Ling::Node* parent, const std::wstring& text, const std::wstring& tip);

// ─── 功能提示（问号说明）───────────────────────────────────────────────
//   设置项旁的「?」：悬停出工具栏那套停悬气泡（HoverTip）。由设置窗口在 onCreated 里
//   把它的 HoverTip 实例注册进来（HoverTip 需要宿主 hwnd，只能在窗口创建后构造）。
void attachHelpTip(HoverTip* tip);
//   按「功能提示」总开关立即显示/隐藏已创建的所有「?」（不需要重建页面）
void applyFeatureTipsVisibility();
//   造一个「?」按钮：parent 通常是选项标题所在的行容器。文本为空 / 总开关关着时返回 nullptr。
Ling::Button* helpTipButton(Ling::Node* parent, const std::wstring& text);
//   取当前注册的说明气泡（未注册返回 nullptr）；供子页做自定义悬停提示（如文件输出预览）。
HoverTip* helpTip();

// ─── Separator：水平 1px zinc-200 分割线 ────────────────────────────────
Ling::Node* separator(Ling::Node* parent, float marginTop = 12.f, float marginBottom = 12.f);

// ─── 末尾留白修剪：沿"视觉最底边"逐层清空最后一个子节点的底部 margin ──
//   各构件（card/groupCard/optionRow/grid2Cells/dashedAdd 等）用 marginBottom 做元素
//   之间的间距，但页面最后一个元素会额外把内容区底部垫高（20+12/16），与左右间距(20)不一致。
//   页面构建完成后调用本函数，把最底边链上的每个末尾 margin 归零，让底部留白只由外层
//   content 的 contentPadYBottom(20) 提供。对带 Tab 的页面需逐 tab 调用。
void trimTrailingGap(Ling::Node* content);

// ─── Option Row：通用行容器（左 label/desc 区 + 右控件区） ──────────────
//   chrome=false → 纯行（无卡片背景/描边），放在 groupCard 里与 separator 搭配
//   chrome=true  → 独立行（白底 + 描边 + radiusMd）
//   结构：Row[ LabelBox[ Label / Desc(可选) ], ControlBox[ 控件 ] ]
struct OptionRowRef {
    Ling::Node* row;        // 整行
    Ling::Node* labelBox;   // 左 label 区（column）
    Ling::Node* labRow;     // 标题行（row，含标题与「?」）；标题右侧的附加内容挂这里
    Ling::Node* ctrlBox;    // 右控件区（row, right align）
    Ling::Label* label;     // 主标题
    Ling::Label* desc;      // 副标题（可能为nullptr）
    // 便捷访问：允许 auto r = optionRow(p); r->makeChild<T>() 直接把自定义子节点挂到 row 上（与 labelBox/ctrlBox 同级，flex=row）。
    Ling::Node* operator->() const noexcept { return row; }
};
OptionRowRef optionRow(Ling::Node* parent,
    const std::wstring& label = L"",
    const std::wstring& desc  = L"",
    bool chrome = false,
    float ctrlH = SettingTheme::ctrlH,   // 行内控件实际高度：决定右侧内边距（与控件上下留白取齐）
    // 非空时覆盖该标签在 optionTipFor 里的通用「?」说明（同名标签在不同页面含义不同时用）
    const std::wstring& helpText = L"");
// ─── 双栏网格容器：把多个 optionRow/toggleRow/selectRow 以 2 列排布 ───
//   视觉：每个选项 = 独立白底描边圆角卡片，两两一行（两列网格）。
//   用法：auto* g = SettingUi::grid2(p); 然后往 g 里连续 add toggleRow/selectRow(..., chrome=true)，
//   最后调用 SettingUi::grid2Cells(g)。grid 为 Column，grid2Cells 把子行按两两一组塞进
//   独立 Row，行内两列用 flexGrow(1)+widthPercent(0) 严格等分剩余空间，右列右缘恰好贴
//   行右缘，因此双栏总占宽（两列 + 列间距）与单栏 100% 宽度精确一致。
//   ★ 落单的最后一项会被 flexGrow 拉满整行。只放一个控件时不要用它：按「识别模型 →
//     模型规格」那套写法，用 halfRow + halfCol(..., false) 让它只占单栏（半栏）宽度。
Ling::Node* grid2(Ling::Node* parent);
void grid2Cells(Ling::Node* grid);

// 半栏布局：整行 100%，列固定 50% − 半个列距；落单时也保持半宽
//（grid2Cells 按 flex 分配，单项会被拉满整行）
Ling::Node* halfRow(Ling::Node* parent);
Ling::Node* halfCol(Ling::Node* row, bool right);

// ─── Toggle Row：Switch 行 ──────────────────────────────────────────────
// 胶囊开关高度（比 ctrlH 矮，行的右内边距要按它算才与上下留白一致）
inline constexpr float kToggleH{ 24.f };
//   重载 1（详尽）: toggleRow(parent, label, desc, on, onChange [, chrome])
Ling::Button* toggleRow(Ling::Node* parent,
    const std::wstring& label,
    const std::wstring& desc,
    bool on,
    std::function<void(bool)> onChange,
    bool chrome = false,
    // 非空时覆盖「?」说明（同名标签在不同页面含义不同时用）
    const std::wstring& helpText = L"");
//   重载 2（简明，无 desc）: toggleRow(parent, label, on, onChange)
inline Ling::Button* toggleRow(Ling::Node* parent,
    const std::wstring& label,
    bool on,
    std::function<void(bool)> onChange)
{
    return toggleRow(parent, label, L"", on, std::move(onChange), false);
}
//   重载 3（带 chrome，无 desc）: toggleRow(parent, label, on, onChange, chrome)
inline Ling::Button* toggleRow(Ling::Node* parent,
    const std::wstring& label,
    bool on,
    std::function<void(bool)> onChange,
    bool chrome)
{
    return toggleRow(parent, label, L"", on, std::move(onChange), chrome);
}
void styleToggle(Ling::Button* btn, bool on, float height = kToggleH);

// ─── Select Row：Dropdown Select 行 ─────────────────────────────────────
//   重载 1（详尽）: selectRow(parent, label, desc, options, current, onChange [, chrome])
Ling::Button* selectRow(Ling::Node* parent,
    const std::wstring& label,
    const std::wstring& desc,
    const std::vector<std::wstring>& options,
    int current,
    std::function<void(int, const std::wstring&)> onChange,
    bool chrome = false,
    // 非空时覆盖该标签的「?」说明
    const std::wstring& helpText = L"");
//   重载 2（简明，无 desc）: selectRow(parent, label, options, current, onChange)
inline Ling::Button* selectRow(Ling::Node* parent,
    const std::wstring& label,
    const std::vector<std::wstring>& options,
    int current,
    std::function<void(int, const std::wstring&)> onChange)
{
    return selectRow(parent, label, L"", options, current, std::move(onChange), false);
}
//   重载 3（简明 + chrome）: selectRow(parent, label, options, current, onChange, chrome)
inline Ling::Button* selectRow(Ling::Node* parent,
    const std::wstring& label,
    const std::vector<std::wstring>& options,
    int current,
    std::function<void(int, const std::wstring&)> onChange,
    bool chrome)
{
    return selectRow(parent, label, L"", options, current, std::move(onChange), chrome);
}
// 下拉浮层的可选增强（默认都不启用，行为与历史版本完全一致）。
// 用于「选项很多、还要能找」的下拉（如离线翻译的语言包列表）。
struct DdlPopupOptions {
    // >0：选项区最多显示这么多行，其余用滚轮查看（弹层高度固定，搜索时不会一跳一跳）。
    int maxVisibleRows{ 0 };
    // 顶部加一个搜索框：输入即按选项文字过滤（子串 + 汉字拼音首字母）。
    bool searchable{ false };
    // 搜索框占位文案；空 = 用通用的「搜索…」。
    std::wstring searchPlaceholder;
    // 可选：与 options 等长的附加搜索键（如下拉项对应的语言包 id）。命中即显示，
    // 让中文界面里输入 en / fr 这类短代码也能搜到。
    std::vector<std::wstring> searchKeys;
    // 搜索无命中时的文案键；空 = 通用的 setting.noMatch。
    std::wstring noMatchKey;
};

// 下拉按钮本体（不包含行容器/标签，用于自定义布局）
// compact=true：更矮的选项行、居中文字，用于状态行里的小号下拉
// hints（可选，与 options 等长）：选项行右侧的灰色附注（如下载包体积「≈45 MB」），
//   空串表示该行不显示；compact 模式下不参与排版（居中文字优先）。
Ling::Button* selectDdl(Ling::Node* parent,
    const std::vector<std::wstring>& options,
    int current,
    std::function<void(int, const std::wstring&)> onChange,
    bool compact = false,
    const std::vector<std::wstring>& hints = {},
    const std::wstring& displayOverride = L"",
    const DdlPopupOptions& popupOptions = {});
void setSelectDdlDisplay(Ling::Button* ddl, const std::wstring& text);
void setSelectDdlCurrent(Ling::Button* ddl, int current);

// 方形图标下拉：外观同 Outline 按钮，只显示一个图标；点击弹出选项列表
Ling::Button* selectDdlIcon(Ling::Node* parent,
    const std::wstring& glyph,
    const std::vector<std::wstring>& options,
    int current,
    std::function<void(int, const std::wstring&)> onChange);

// ─── Text Row：单行 Input 行 ────────────────────────────────────────────
//   重载 1（详尽）: textRow(parent, label, desc, value, placeholder, onChange [, chrome])
Ling::TextBox* textRow(Ling::Node* parent,
    const std::wstring& label,
    const std::wstring& desc,
    const std::wstring& value,
    const std::wstring& placeholder,
    std::function<void(const std::wstring&)> onCommit,
    bool chrome = false);
//   重载 2（简明，placeholder 作为 value 后的描述字段）: textRow(parent, label, hint, value, onChange)
inline Ling::TextBox* textRow(Ling::Node* parent,
    const std::wstring& label,
    const std::wstring& hint,
    const std::wstring& value,
    std::function<void(const std::wstring&)> onCommit)
{
    return textRow(parent, label, hint, value, L"", std::move(onCommit), false);
}

// ─── Textarea Field（多行 Prompt 大文本框，独立 block）─────────────────
Ling::TextBox* textareaField(Ling::Node* parent,
    const std::wstring& label,
    const std::wstring& hint,
    const std::wstring& value,
    std::function<void(const std::wstring&)> onCommit);

// ─── Input Field（独立文本输入框，不带行容器，带 label 和 hint）────────
Ling::TextBox* inputField(Ling::Node* parent,
    const std::wstring& label,
    const std::wstring& hint,
    const std::wstring& value,
    const std::wstring& placeholder,
    std::function<void(const std::wstring&)> onCommit,
    float height = 0.f);

// ─── Sub Tabs：页签样式 ────────────────────────────────────────
//   variant="solid"（默认）: active = primary(黑底白字) / inactive = white+border
//   支持 onRight 回调（行尾自定义操作按钮区，右侧对齐）
std::vector<Ling::Button*> subTabs(Ling::Node* parent,
    const std::vector<std::wstring>& labels,
    int current,
    std::function<void(int)> onChange,
    std::function<void(Ling::Node* row)> onRight = nullptr);
void styleSubTab(Ling::Button* btn, bool on);

// ─── Segmented Pills：分段胶囊（选中段高亮卡片，自适应宽度）──────────────
//   视觉：轨道 secondary(zinc100) + 常规圆角(radiusLg)；每段按内容自适应宽度。
//   选中段：primary(黑) 背景 + primaryForeground 文字；未选中：透明 + textPrimary。
//   交互：点击段落 → 即时切换选中段（无定时器/绝对定位滑动 → 无卡死与滑块丢失问题）。
//   注意：返回的 ref 需由调用方持有以维持状态存活；select() 仅供外部程序化同步。
struct SegmentedPillsRef {
    Ling::Node* row{ nullptr };               // 轨道容器
    std::vector<Ling::Button*> btns;          // 分段按钮
    std::shared_ptr<void> state;              // 内部状态（保持存活）
    std::function<void(int)> select;          // 程序化切换选中段（不触发 onChange，用于外部同步）
    Ling::Node* operator->() const noexcept { return row; }
};
SegmentedPillsRef segmentedPills(Ling::Node* parent,
    const std::vector<std::wstring>& labels,
    int current,
    std::function<void(int)> onChange);

// ─── Card：通用白底卡片容器（不带 header，纯 content box）───────────────
Ling::Node* card(Ling::Node* parent);

// ─── Pill / Badge：标签胶囊（selected=default / unselected=outline）─────
Ling::Button* pill(Ling::Node* row, const std::wstring& label, bool selected);
void stylePill(Ling::Button* btn, bool selected);

// ─── Static Box：只读展示框（不可点）────────────────────────────────────
//   外观与同尺寸的「键位框 / 输入框」一致（白底 + 1px 描边 + radiusCtl + 文字居中），
//   用于"只展示、不可点"的值（只读键位、功能开发中…）。**故意不用 Button**：
//   Button 悬停一律切手型光标，没有可点的东西时手型是误导。
Ling::Node* staticBox(Ling::Node* parent, const std::wstring& text,
    float w, float h = SettingTheme::ctrlH);

// ─── Dashed Add：虚线添加按钮 ────────────────────────────────────────────
Ling::Button* dashedAdd(Ling::Node* parent, const std::wstring& label,
    std::function<void()> onClick);

// ─── Button 四大变体（直接创建按钮） ─────────────────────────────
//   Primary: 黑底白字（zinc-900 / zinc-50）
//   Outline: 白底 + border(zinc-200) + 黑字，hover→zinc-100
//   Ghost:   无背无边，黑字，hover→zinc-100
//   Destructive: red-500底白字，hover→red-600
Ling::Button* btnPrimary(Ling::Node* parent, const std::wstring& text,
    std::function<void()> onClick, float w = 0.f);
Ling::Button* btnOutline(Ling::Node* parent, const std::wstring& text,
    std::function<void()> onClick, float w = 0.f);
// 方形图标按钮（Outline 变体）：高宽同 ctrlH，只显示图标字体里的一个字形。
// tip 非空时绑定设置页的公共悬停气泡（纯图标按钮没有文字，说明靠它给出）。
Ling::Button* btnIconOutline(Ling::Node* parent, const std::wstring& glyph,
    std::function<void()> onClick, const std::wstring& tip = L"");
Ling::Button* btnGhost(Ling::Node* parent, const std::wstring& text,
    std::function<void()> onClick, float w = 0.f);
Ling::Button* btnDestructive(Ling::Node* parent, const std::wstring& text,
    std::function<void()> onClick, float w = 0.f);

// ─── Callout：提示卡（variant=default/green/red/yellow）─
enum class CalloutVariant { Info, Success, Warning, Destructive };
Ling::Node* callout(Ling::Node* parent,
    const std::wstring& message,
    CalloutVariant variant = CalloutVariant::Info,
    const std::wstring& title = L"");

} // namespace SettingUi
