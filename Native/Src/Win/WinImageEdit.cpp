#include "pch.h"
#include <dwmapi.h>
#include "../App.h"
#include "../CommandKeys.h"
#include "../Lang.h"
#include "../Util.h"
#include "../Setting.h"
#include "../Export/ImageExport.h"
#include "../Export/PdfWriter.h"
#include "../Export/PptxWriter.h"
#include "SettingWidgets.h"
#include "SettingTheme.h"
#include "ImageEditTheme.h"
#include "ImageEditCollage.h"
#include "ImageEditAnnot.h"
#include "ImageEditMerge.h"
#include "ImageEditColorPopup.h"
#include "WinImageEdit.h"
#include "KeySimManager.h"
#include "../Shape/ShapeBase.h"
#include "../Tool/IconCodes.h"
#include "../Tool/ToolbarTheme.h"
#include "../Tool/ColorSwatch.h"
#include "../Tool/ToolSub.h"
#include <algorithm>
#include <cwctype>
#include <cmath>
#include <commdlg.h>
#include <shobjidl.h>
#include <cstdlib>
#include <string>

// 截图颜色面板的自定义色块图标（定义在 ToolColorPanel.cpp）；这里只复用绘制
void PaintCustomColorSwatch(Ling::Canvas* canvas, float dpi);

namespace {
    // 展开态箭头：复用设置页同一个「下拉」字形，只是垂直镜像（不换图标，避免字重/尺寸对不上）
    class LayerArrowLabel : public Ling::Label
    {
    public:
        explicit LayerArrowLabel(Ling::WinBase* w) : Ling::Label(w) {}
        bool flipped{ false };
    protected:
        void layout() override
        {
            Ling::Label::layout();
            if (flipped) {
                visual.CenterPoint({ w * 0.5f, h * 0.5f, 0.f });
                visual.Scale({ 1.f, -1.f, 1.f });
            }
        }
    };

    // 自定义颜色色块：直接复用截图颜色面板那颗“圆环彩虹”图标（Canvas 每次布局时重绘）
    class ColorWheelCanvas : public Ling::Canvas
    {
    public:
        explicit ColorWheelCanvas(Ling::WinBase* w) : Canvas(w) {}
        void layout() override
        {
            Canvas::layout();
            PaintCustomColorSwatch(this, win && win->dpi > 0.f ? win->dpi : 1.f);
        }
    };

}

// 图片编辑窗口：M1 只搭骨架与入口，画布内容由 ImageEditCollage / ImageEditMerge 自绘。
// 与 WinSetting 同样的「静态实例 + 延迟析构」写法：关闭时把对象放到调度队列里 reset，
// 避免在事件派发过程中销毁正在回调的节点。

std::unique_ptr<WinImageEdit> winImageEdit;

namespace {
    unsigned long long gImageEditUid = 0;   // 每建一个图片编辑窗 +1

    // 窗口里有没有输入框正在编辑：有的话 Ctrl+V 是往框里粘文字，不要再往画布贴图
    bool anyTextBoxFocused(Ling::Node* node)
    {
        if (!node) return false;
        if (auto* box = castAs<Ling::TextBox>(node); box && box->isFocused()) return true;
        for (auto& child : node->children)
            if (anyTextBoxFocused(child.get())) return true;
        return false;
    }

    // 本窗口配色取自 ImageEditTheme（跟随设置里的软件主题）
    // 背景预设色：无（0 表示透明）/ 白 / 黑 / 绿 / 蓝 / 黄
    constexpr uint32_t kBgNone{ 0x00000000u };
    const uint32_t kBgPresets[5]{ 0xFFFFFFFF, 0x0F0F0FFF, 0x00FF40FF, 0x1677FFFF, 0xFFCC00FF };

    // 保存对话框的默认文件名：与截图手动保存同一套模板（默认 SnowAir_2026-10-25_16-48-59），
    // 只取「手动保存文件名格式」的末段，不再用纯数字时间戳
    std::wstring saveDefaultName()
    {
        auto* st = Setting::get();
        std::wstring name = Util::previewFileName(
            st ? st->getManualSaveFormat() : L"", Setting::defaultManualSaveFormat(), L"");
        if (auto slash = name.find_last_of(L'/'); slash != std::wstring::npos)
            name = name.substr(slash + 1);
        return name;
    }

    // 容器（布局）尺寸 → 相对画板的百分比文本；最多一位小数，整数不带「.0」
    std::wstring percentText(int value, int base)
    {
        if (base <= 0) return L"";
        const int tenths = (int)std::lround(value * 1000.0 / base);   // 以 0.1% 为单位
        std::wstring s = std::to_wstring(tenths / 10);
        const int frac = tenths % 10;
        if (frac != 0) s += L"." + std::to_wstring(frac);
        return s;
    }

    constexpr float kTrackRailW{ 150.f };
    constexpr float kTrackNumGap{ 10.f };
    constexpr float kTrackNumW{ 42.f };

    // 颜色行把「#RRGGBB + 透明度%」合成一个 RGBA
    uint32_t withAlpha(uint32_t rgba, int percent)
    {
        const int a = std::clamp((int)std::lround(percent * 2.55), 0, 255);
        return (rgba & 0xFFFFFF00u) | (uint32_t)a;
    }

    int alphaPercent(uint32_t rgba)
    {
        return (int)std::lround((rgba & 0xFFu) / 2.55);
    }

    // "#RRGGBB" / "RRGGBB"：凑满 6 位十六进制才算有效（与取色窗同一口径）
    bool parseHex6(const std::wstring& text, uint32_t& outRgb)
    {
        wchar_t digits[7]{};
        int n = 0;
        for (wchar_t c : text) {
            if (c == L'#' || c == L' ' || c == L'\t') continue;
            const bool hex = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
            if (!hex || n >= 6) return false;
            digits[n++] = c;
        }
        if (n != 6) return false;
        unsigned v = 0;
        if (swscanf_s(digits, L"%6X", &v) != 1) return false;
        outRgb = v & 0xFFFFFFu;
        return true;
    }

    // 拼图输出固定 PNG（不支持透明以外的格式选择）

    // 合并文档输出格式文案（与 WinImageEdit::DocOut 的顺序一致）
    const wchar_t* docOutText(int ordinal)
    {
        switch (ordinal) {
        case 0: return L".PDF";
        case 1: return L".PPTX";
        case 3: return L".WEBP";
        case 4: return L".JPG";
        case 5: return L".ICON";
        default: return L".PNG";
        }
    }

    // 取路径的文件名（不含扩展名）：图片导出沿用原文件名
    std::wstring fileStem(const std::wstring& path)
    {
        const auto slash = path.find_last_of(L"\\/");
        std::wstring name = (slash == std::wstring::npos) ? path : path.substr(slash + 1);
        const auto dot = name.find_last_of(L'.');
        if (dot != std::wstring::npos) name = name.substr(0, dot);
        return name.empty() ? std::wstring(L"image") : name;
    }

    // 选择输出文件夹（取消返回空）
    std::wstring pickOutputFolder(HWND owner)
    {
        Microsoft::WRL::ComPtr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(dlg.GetAddressOf()))) || !dlg)
            return {};
        DWORD opts{};
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        const std::wstring title = Lang::get(L"imageEdit.chooseFolder");
        dlg->SetTitle(title.c_str());
        if (FAILED(dlg->Show(owner))) return {};   // 用户取消
        Microsoft::WRL::ComPtr<IShellItem> item;
        if (FAILED(dlg->GetResult(item.GetAddressOf())) || !item) return {};
        PWSTR raw{ nullptr };
        if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || !raw) return {};
        std::wstring out{ raw };
        CoTaskMemFree(raw);
        return out;
    }
}


WinImageEdit* WinImageEdit::s_instance = nullptr;
WNDPROC WinImageEdit::s_oldProc = nullptr;

WinImageEdit::WinImageEdit() : Ling::WinBase()
{
    uid_ = ++gImageEditUid;
    onDestroy.add([this, uid = uid_]() {
        // 属性栏 / 字体面板 / 颜色面板都是独立顶层窗口，不随主窗的子窗口规则一起隐藏。
        // 主窗关闭时先在 WM_DESTROY 里同步收掉它们，不能只等下面那个延后的对象回收，
        // 否则关掉图片编辑后属性栏还会留在屏幕上。
        if (annot_ && annot_->toolSub) annot_->toolSub->hideTools();
        Ling::App::get()->dq.TryEnqueue([uid]() {
            // 关闭后可能已经开了新窗口，旧回调不能把新实例 reset 掉
            if (!winImageEdit || winImageEdit->uid_ != uid) return;
            winImageEdit.reset();
            // 与 WinSetting 同策略：窗口全关后把空闲的图形设备放掉，并把工作集闲页换出去
            auto* app = Ling::App::get();
            if (app && app->windows.empty()) {
                Ling::D2D::dispose();
                SetProcessWorkingSetSize(GetCurrentProcess(),
                    static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
            }
            else if (KeySimManager::get().isOnlyBadgeWindow()) {
                SetProcessWorkingSetSize(GetCurrentProcess(),
                    static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
            }
            });
        });
    setTitle(Lang::get(L"imageEdit.title"));
    // 窗口最小宽 = 边距 19 + 最小工作区 980 + 18 + 右栏 206 + 16（外加边框）；工作区本身随窗口自适应
    setSize(1260, 807);
    setCenter();
    setMinSize(1260, 700);
    // 保留系统原生标题栏（拖动 / 最小化 / 最大化 / 关闭都由系统提供）
    createNativeWindow(NULL, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN);
    s_instance = this;
}

WinImageEdit::~WinImageEdit()
{
    if (annot_ && annot_->toolSub) annot_->toolSub->hideTools();
    if (s_instance == this) s_instance = nullptr;
}

void WinImageEdit::init()
{
    if (!winImageEdit || !winImageEdit->hwnd || !IsWindow(winImageEdit->hwnd))
        winImageEdit.reset(new WinImageEdit());

    HWND h = winImageEdit->hwnd;
    if (!h) return;
    // 恢复/显示并抢前台（SetForegroundWindow 被前台锁拒绝时借"临时置顶再取消置顶"兜底）
    ShowWindow(h, IsIconic(h) ? SW_RESTORE : SW_SHOW);
    SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    if (!SetForegroundWindow(h)) {
        SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(h);
    }
    SetFocus(h);
}

void WinImageEdit::dispose()
{
    // 先真正 DestroyWindow 再释放对象（退出时消息循环已结束，只 reset 会留下白板）
    if (winImageEdit && winImageEdit->hwnd) winImageEdit->close();
    winImageEdit.reset();
}

WinImageEdit* WinImageEdit::get()
{
    return winImageEdit.get();
}

void WinImageEdit::onAppThemeChanged()
{
    WinImageEdit* ed = winImageEdit.get();
    if (!ed || !ed->hwnd || !IsWindow(ed->hwnd)) return;

    // 先刷新全局语义色，再重建外壳。画布（拼图 / 合并文档）和标注历史是独立对象，
    // 重建时摘下来保留，内容、撤销栈、缩放位置都不会因为换主题丢失。
    SettingTheme::apply(Setting::get() ? Setting::get()->getAppTheme() : 0);
    ImageEditTheme::apply();
    BOOL dark = ImageEditTheme::dark ? TRUE : FALSE;
    DwmSetWindowAttribute(ed->hwnd, 20, &dark, sizeof(dark));
    ed->rebuildChromeForTheme();
}

void WinImageEdit::rebuildChromeForTheme()
{
    if (!hwnd || !body) return;

    // —— 1. 保存会话状态 ——
    const bool layerWasOpen = layerPanelOpen_;
    const float savedRightScroll = rightScrollY_;
    std::wstring activeToolId;
    if (activeTool_ >= 0 && activeTool_ < (int)toolIds_.size())
        activeToolId = toolIds_[activeTool_];

    closeColorPicker();
    if (annot_) {
        if (!activeToolId.empty()) annot_->deactivateTool();
        // 属性栏控件是嵌在旧右栏 toolHost_ 里的，先解绑再销毁旧外壳。
        if (annot_->toolSub) {
            annot_->toolSub->hideTools();
            annot_->toolSub->setEmbedHost(nullptr, nullptr);
        }
    }
    if (collage_) collage_->setToolById(L"");

    // —— 2. 摘下正在编辑的文档节点，稍后挂回新画布 ——
    std::unique_ptr<Ling::Node> keepContent;
    ImageEditCollage* keepCollage = nullptr;
    ImageEditMerge* keepMerge = nullptr;
    if (canvasHost_) {
        if (collage_) {
            keepCollage = collage_;
            keepContent = canvasHost_->detachChild(collage_);
        }
        else if (merge_) {
            keepMerge = merge_;
            keepContent = canvasHost_->detachChild(merge_);
        }
    }

    // —— 3. 丢掉旧外壳的指针 / 缓存（节点本身随 body 销毁；文档节点已摘下） ——
    leftCol_ = nullptr; canvasHost_ = nullptr; collage_ = nullptr; merge_ = nullptr;
    emptyRow_ = nullptr; emptyLabel_ = nullptr; emptyAddBtn_ = nullptr;
    canvasBar_ = nullptr; btnLayer_ = nullptr; btnBoard_ = nullptr; btnAnchor_ = nullptr;
    layerPanel_ = nullptr; layerView_ = nullptr; layerTrack_ = nullptr;
    layerCaret_ = nullptr; layerGhost_ = nullptr; layerGhostImg_ = nullptr;
    toolbar_ = nullptr; toolbarRail_ = nullptr; btnUndo_ = nullptr; btnReset_ = nullptr;
    topCapsule_ = nullptr;
    toolBtns_.clear(); toolIds_.clear(); capsuleBtns_.clear();
    layerRows_.clear(); layerRowNodes_.clear(); layerUnitBoxes_.clear();
    layerPlusNodes_.clear(); layerUnitAll_.clear(); layerSig_.clear();
    layerHoverPlus_ = -1; layerLastScrollCell_ = -1;
    layerPressed_ = false; layerDragMoved_ = false; layerPressIndex_ = -1;
    layerDropSlot_ = -1; lastLayerClickCell_ = -1; lastLayerClickTick_ = 0;
    layerPanelOpen_ = false;

    rightCol_ = nullptr; rightView_ = nullptr; rightTrack_ = nullptr; toolHost_ = nullptr;
    btnSizeLock_ = nullptr; btnModeCollage_ = nullptr; btnModeDoc_ = nullptr;
    editW_ = nullptr; editH_ = nullptr; unitW_ = nullptr; unitH_ = nullptr;
    unitHitW_ = nullptr; unitHitH_ = nullptr; btnSwap_ = nullptr;
    collageProps_ = nullptr; collageLayoutGroup_ = nullptr; docProps_ = nullptr;
    rowsBox_ = nullptr; colsBox_ = nullptr; rowsLabel_ = nullptr; colsLabel_ = nullptr;
    layoutCards_.clear(); layoutCardBgs_.clear();
    formatCards_.clear(); trackRows_.clear(); colorRows_.clear();
    colorPicker_ = nullptr; colorPickerAnchor_ = nullptr; colorLayer_ = nullptr;
    collageBorder_ = TrackRow{}; collageGap_ = TrackRow{}; collageRadius_ = TrackRow{};
    docBorder_ = TrackRow{}; docQuality_ = TrackRow{};
    bgRowCollage_ = ColorRow{}; bgRowDoc_ = ColorRow{};
    dragRow_ = nullptr; propDragged_ = false;
    activeTool_ = -1; splitToolIndex_ = -1; splitAvailable_ = true;
    lastGroupKey_ = -1; lastSplitSel_ = false;
    syncingSize_ = false; syncingProps_ = false; unitShownPercent_ = false;
    liveSizeValid_ = false;
    hoverTip_.reset();

    // —— 4. 销毁旧外壳，按新主题重建（文档对象保持存活） ——
    body->removeAllChildren();
    body->setBg(ImageEditTheme::windowBg);   // body 不随外壳重建，必须同步成新主题窗口底
    hoverTip_ = std::make_unique<SettingUi::HoverTip>(this);
    buildLeftColumn();
    buildRightColumn();

    if (keepContent) {
        SettingUi::adoptChild(canvasHost_, keepContent.release());
        collage_ = keepCollage;
        merge_ = keepMerge;
    }
    // 与 rebuildForMode 的层级一致：画布页在底，浮层按钮盖回上面。
    if (emptyRow_) canvasHost_->bringToFront(emptyRow_);
    if (toolbarRail_) canvasHost_->bringToFront(toolbarRail_);
    if (topCapsule_) canvasHost_->bringToFront(topCapsule_);
    if (canvasBar_) canvasHost_->bringToFront(canvasBar_);
    if (layerPanelOpen_ && layerPanel_) canvasHost_->bringToFront(layerPanel_);

    // 新外壳就位后，按当前文档状态回填所有动态样式 / 文案。
    applyToolColors();
    rebuildLayers();
    updateBoardButton();
    syncCollageProps();
    syncDocProps();
    updateHistoryButtons();
    syncAnnotContent();
    applyModeUi();
    updateEmptyState();
    updateCapsule();
    updateSizeRow();
    updateAnchorButton();

    // 取色板浮层容器（与 buildUi 相同：最后建，压在左右两栏之上）。
    colorLayer_ = body->makeChild<Ling::Node>();
    colorLayer_->setPositionType(Ling::Position::Absolute);
    colorLayer_->setPosition(Ling::Edge::Left, 0.f);
    colorLayer_->setPosition(Ling::Edge::Top, 0.f);
    colorLayer_->setSizePercent(100.f, 100.f);
    colorLayer_->setBg(0);

    // 保留打开中的标注工具 / 图层栏 / 右栏滚动位置。
    if (!activeToolId.empty()) {
        for (int i = 0; i < (int)toolIds_.size(); ++i) {
            if (toolIds_[i] == activeToolId) { setActiveTool(i); break; }
        }
    }
    if (layerWasOpen && collage_) setLayerPanelOpen(true);
    if (rightTrack_) setRightScroll(savedRightScroll);
    refresh();
}

// ---------------------------------------------------------------- 创建

void WinImageEdit::onCreated()
{
    enableShadow();

    // 窗口配色跟随「设置 → 外观 → 软件主题」，必须在构建界面之前取一次
    SettingTheme::apply(Setting::get() ? Setting::get()->getAppTheme() : 0);
    ImageEditTheme::apply();

    // 原生标题栏明暗跟随主题（Win10 1809+，属性 20 = DWMWA_USE_IMMERSIVE_DARK_MODE）
    if (hwnd) {
        BOOL dark = ImageEditTheme::dark ? TRUE : FALSE;
        DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
    }

    body->setBg(ImageEditTheme::windowBg);
    body->setFlexDirection(Ling::FlexDirection::Row);
    body->setPadding(19.f, 19.f, 16.f, 19.f);   // left, top, right, bottom

    // 标注宿主：不可见窗口，承载工具属性栏与画布标注（输入由拼图画布转发）。
    // 必须在 buildUi 之前创建 —— 拼图画布在 rebuildForMode 里要拿它做标注宿主。
    annot_ = std::make_unique<ImageEditAnnotHost>(this);
    // 标注文字走自绘插入符，字符与输入法都要由本窗口转给标注宿主
    // （输入框聚焦时字符归输入框，不再同时插进画布上的文字）
    onChar.add([this](UINT ch) { if (annot_ && !textInputFocused()) annot_->forwardChar(ch); });
    // Delete / Backspace 都算删除：删除合并文档里框选/单击选中的图片卡片（标注模式下交给标注）
    onKeyDown.add([this](UINT key) {
        // 焦点在输入框里：这批快捷键（Ctrl+C/V、删除）都归输入框
        if (textInputFocused()) return;
        // 系统按键：撤销 / 重做 / 清除 / 工具循环 / 工具直选（与截图同一张命令表）
        if (commandKey(key)) return;
        // Ctrl+C / Ctrl+V：选中标注时复制、粘贴标注本身（应用内缓冲，不写系统剪贴板，
        // 因此不进剪贴板历史）。合并文档模式下 Ctrl+V 先贴系统剪贴板里的图片，
        // 剪贴板里没有图片时才贴标注 —— 之前这里贴图失败就直接 return，标注粘贴永远走不到。
        if ((key == 'C' || key == 'V') && (GetKeyState(VK_CONTROL) & 0x8000)) {
            if (key == 'V' && mode_ == Mode::DocMerge) {
                if (pasteFromClipboard()) return;
                if (annot_) annot_->pasteShapes();
                return;
            }
            if (annot_) {
                if (key == 'C') annot_->copySelectedShapes();
                else annot_->pasteShapes();
            }
            return;
        }
        if (key != VK_DELETE && key != VK_BACK) return;
        if (annot_ && annot_->annotating()) return;
        if (mode_ != Mode::DocMerge || !merge_) return;
        if (merge_->deleteSelectedCards()) {
            updateEmptyState();
            updateSizeRow();
            refresh();
        }
        });
    onIME.add([this] { if (annot_ && !textInputFocused()) annot_->forwardIme(); });
    // 轻按 Ctrl 切换锚点模式（与左上角那颗按钮同一入口）：
    // 按下 Ctrl 后期间没有按别的键、再松开才算"轻按"，Ctrl+C / Ctrl+Z 等组合键不会触发。
    onKeyDown.add([this](UINT key) {
        if (key == VK_CONTROL) { ctrlTapPending_ = true; return; }
        ctrlTapPending_ = false;
        });
    onKeyUp.add([this](UINT key) {
        if (key != VK_CONTROL || !ctrlTapPending_) return;
        ctrlTapPending_ = false;
        if (textInputFocused()) return;
        toggleAnchorMode();
        });
    // 窗口尺寸/位置变了：属性栏跟着底部工具栏走，图层面板高度跟着工作区重算
    onSizeChanged.add([this] {
        if (annot_) annot_->layoutTools();
        updateLayerPanelBounds();
        updateRightViewBounds();
        });
    onMoved.add([this] { if (annot_) annot_->layoutTools(); });
    // 滚轮微调：鼠标停在尺寸/行列输入框或属性输入框上时，滚轮直接加减数字
    onMouseWheel.add([this](POINT pos, float space) { onWheelAdjust(pos, space); });
    // 属性行：整行拖动改值（图层栏 / 画布不参与）
    onMouseDown.add([this](POINT pos, bool right) { if (!right) onPropDragDown(pos); });
    onMouseMove.add([this](POINT pos) { onPropDragMove(pos); });
    onMouseUp.add([this](POINT, bool) { onPropDragUp(); });
    onCaptureLost.add([this] { dragRow_ = nullptr; });
    // 图层栏：单击选中 / 双击换图 / 按住拖动调整图层顺序（面板内滚轮纵向滚动）
    onMouseDown.add([this](POINT pos, bool right) { onLayerMouseDown(pos, right); });
    onMouseMove.add([this](POINT pos) { onLayerMouseMove(pos); });
    onMouseUp.add([this](POINT pos, bool right) { onLayerMouseUp(pos, right); });
    // 图层栏空格子上的「+」：悬停手型
    onCursor.add([this](bool* handled) {
        if (handled && *handled) return;
        if (!hwnd) return;
        POINT p{};
        GetCursorPos(&p);
        ScreenToClient(hwnd, &p);
        // 属性行：整行可左右拖动改值，悬停给横向调整光标
        if (!dragRow_ && trackRowAt(p, false)) {
            SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
            if (handled) *handled = true;
            return;
        }
        if (!layerPanelOpen_ || !hwnd) return;
        if (layerPlusIndexAt(p) < 0) return;
        SetCursor(LoadCursor(nullptr, IDC_HAND));
        if (handled) *handled = true;
        });

    buildUi();

    // 文件拖放：子类化窗口过程，转发到 onFilesDropped
    DragAcceptFiles(hwnd, TRUE);
    // 提权（或带 uiAccess）运行时，资源管理器是低完整性进程，它发来的拖放消息会被
    // UIPI 直接拦掉 —— 表现就是"Ctrl+V 能贴进来、从资源管理器拖进来毫无反应"。
    // 这里显式放行拖放相关的消息（非提权运行时调用也无副作用）。
#ifndef WM_COPYGLOBALDATA
#define WM_COPYGLOBALDATA 0x0049
#endif
    ChangeWindowMessageFilterEx(hwnd, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(hwnd, WM_COPYGLOBALDATA, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(hwnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    s_oldProc = (WNDPROC)SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
        (LONG_PTR)&WinImageEdit::dropWndProc);

}

void WinImageEdit::buildUi()
{
    hoverTip_ = std::make_unique<SettingUi::HoverTip>(this);
    buildLeftColumn();
    buildRightColumn();
    rebuildForMode();
    applyModeUi();
    updateSizeRow();
    updateEmptyState();

    // 取色板浮层容器：必须最后建，保证压在左右两栏与底部工具栏之上。
    // 取色板本身是窗口内节点（不是独立弹窗），随窗口一起裁剪/移动。
    colorLayer_ = body->makeChild<Ling::Node>();
    colorLayer_->setPositionType(Ling::Position::Absolute);
    colorLayer_->setPosition(Ling::Edge::Left, 0.f);
    colorLayer_->setPosition(Ling::Edge::Top, 0.f);
    colorLayer_->setSizePercent(100.f, 100.f);
    colorLayer_->setBg(0);
}

void WinImageEdit::buildLeftColumn()
{
    leftCol_ = body->makeChild<Ling::Node>();
    leftCol_->setFlexGrow(1.f);
    leftCol_->setHeightPercent(100.f);
    leftCol_->setMarginTop(0.f);   // 客户区已不含标题栏（30px），画布顶端落在窗口 y=49
    leftCol_->setMarginRight(18.f);
    leftCol_->setFlexDirection(Ling::FlexDirection::Column);

    // 画布宿主：也是拼图/合并页面的绝对定位父级；宽度自适应，最小工作区宽由窗口最小尺寸保证
    canvasHost_ = leftCol_->makeChild<Ling::Node>();
    canvasHost_->setBg(ImageEditTheme::canvasBg);
    canvasHost_->setBorderRadius(15.f);
    canvasHost_->setFlexGrow(1.f);
    canvasHost_->setWidthPercent(100.f);
    canvasHost_->setFlexDirection(Ling::FlexDirection::Column);
    canvasHost_->setAlignItems(Ling::Align::Center);
    canvasHost_->setJustifyContent(Ling::Justify::Center);

    // 空态一行：提示文字 + 合并模式的「添加图片」按钮（文案不再重复按钮名）
    emptyRow_ = canvasHost_->makeChild<Ling::Node>();
    emptyRow_->setFlexDirection(Ling::FlexDirection::Row);
    emptyRow_->setAlignItems(Ling::Align::Center);
    emptyRow_->setJustifyContent(Ling::Justify::Center);

    emptyLabel_ = emptyRow_->makeChild<Ling::Label>();
    emptyLabel_->setText(Lang::get(L"imageEdit.emptyCollage"));
    emptyLabel_->setFontSize(13.f);
    emptyLabel_->setColor(ImageEditTheme::fgMuted);

    // 合并模式空态的「添加图片」：跟随提示文字同一行显示（M3 使用）
    emptyAddBtn_ = emptyRow_->makeChild<Ling::Button>();
    emptyAddBtn_->setText(Lang::get(L"imageEdit.addImages"));
    emptyAddBtn_->setSize(72.f, 28.f);
    emptyAddBtn_->setMarginLeft(8.f);
    emptyAddBtn_->setFontSize(13.f);
    emptyAddBtn_->setBg(ImageEditTheme::trackBg);
    emptyAddBtn_->setBorderRadius(8.f);
    emptyAddBtn_->setColor(ImageEditTheme::fg);
    emptyAddBtn_->setHoverColor(ImageEditTheme::fg);
    emptyAddBtn_->setHoverBg(ImageEditTheme::hoverSubtle);
    emptyAddBtn_->onClick.add([this](Ling::Button*) {
        if (merge_) merge_->addImagesDialog();
        });
    emptyAddBtn_->hide();

    // 底部工具栏与顶部胶囊：结构与样式复用截图工具栏（ToolCap.cpp 的槽位数组 + Ling::Button）
    buildToolbar();
    buildTopCapsule();

    // 画布左上角小工具栏（图层 / 画板）与左侧浮层图层栏
    buildCanvasBar();
    buildLayerPanel();
}

void WinImageEdit::buildCanvasBar()
{
    // 与容器气泡同规格：深色底、圆角 10、内边距 4、按钮 28×28、间距 2
    canvasBar_ = canvasHost_->makeChild<Ling::Node>();
    canvasBar_->setPositionType(Ling::Position::Absolute);
    canvasBar_->setPosition(Ling::Edge::Left, 9.f);
    canvasBar_->setPosition(Ling::Edge::Top, 9.f);
    canvasBar_->setSize(96.f, 36.f);
    canvasBar_->setBg(ImageEditTheme::floatBg);
    canvasBar_->setBorderRadius(10.f);
    canvasBar_->setFlexDirection(Ling::FlexDirection::Row);
    canvasBar_->setAlignItems(Ling::Align::Center);
    canvasBar_->setPadding(4.f, 4.f, 4.f, 4.f);

    auto makeBtn = [this](const wchar_t* glyph) {
        auto* btn = canvasBar_->makeChild<Ling::Button>();
        btn->setSize(28.f, 28.f);
        btn->setBg(0);
        btn->setHoverBg(ImageEditTheme::floatHover);
        btn->setBorderRadius(6.f);
        btn->setText(glyph);
        btn->setFontFamily(Icon::Family);
        btn->setFontSize(16.f);
        btn->setColor(ImageEditTheme::floatFg);
        btn->setHoverColor(ImageEditTheme::floatFg);
        return btn;
    };
    btnLayer_ = makeBtn(Icon::Layer);
    btnLayer_->setMarginRight(2.f);
    btnLayer_->onClick.add([this](Ling::Button*) { setLayerPanelOpen(!layerPanelOpen_); });
    if (hoverTip_) hoverTip_->bind(btnLayer_, Lang::get(L"imageEdit.layers"));
    btnBoard_ = makeBtn(Icon::Artboard);
    btnBoard_->onClick.add([this](Ling::Button*) {
        if (!collage_) return;
        collage_->toggleLayoutLock();
        updateBoardButton();
        });
    // 画板锁的提示跟着当前状态走（锁定 / 解锁），不能一次绑死一句话
    btnBoard_->onEnter.add([this](Ling::Button*) {
        if (!hoverTip_) return;
        const bool locked = collage_ && collage_->layoutLocked();
        hoverTip_->showFor(btnBoard_, Lang::get(locked ? L"imageEdit.unlockBoard" : L"imageEdit.lockBoard"));
        });
    btnBoard_->onLeave.add([this](Ling::Button*) {
        if (hoverTip_) hoverTip_->hideFor(btnBoard_);
        });
    // 锚点模式：开启后自定义形状的锚点可直接拖拽、可框选多个一起移动
    btnAnchor_ = makeBtn(Icon::Cursor);
    btnAnchor_->setMarginLeft(2.f);
    btnAnchor_->onClick.add([this](Ling::Button*) { toggleAnchorMode(); });
    if (hoverTip_) hoverTip_->bind(btnAnchor_, Lang::get(L"imageEdit.anchorMode"));
    updateAnchorButton();
}

// 锚点模式开关：按钮点击与"轻按 Ctrl"共用（两种入口行为必须一致）
void WinImageEdit::toggleAnchorMode()
{
    anchorMode_ = !anchorMode_;
    updateAnchorButton();
    // 两种模式的控件完全不同（锚点 ↔ 选框/缩放柄）：清掉旧悬停，按当前指针位置重算，
    // 否则会沿用切换前的控件索引，刚切完这一下点上去没反应/选错控件
    if (annot_ && annot_->shapeHover) {
        POINT p{};
        if (GetCursorPos(&p)) {
            ScreenToClient(hwnd, &p);
            const POINT ip = annotClientToImage(p);
            annot_->shapeHover->mouseMove((float)ip.x, (float)ip.y);
        }
        else {
            annot_->shapeHover->hoverDraggerIndex = -1;
        }
        annot_->applyAnnotCursor();
    }
    refresh();
}

void WinImageEdit::updateAnchorButton()
{
    if (!btnAnchor_) return;
    // 与画板锁同一套：只让图标点亮表示开启，按钮底色不变
    const uint32_t iconColor = anchorMode_ ? ImageEditTheme::accent : ImageEditTheme::floatFg;
    btnAnchor_->setBg(0);
    btnAnchor_->setHoverBg(ImageEditTheme::floatHover);
    btnAnchor_->setColor(iconColor);
    btnAnchor_->setHoverColor(iconColor);
}

void WinImageEdit::buildLayerPanel()
{
    // 浮层：宽 102，从工具栏下方（9 + 36 + 9 = 54）一直铺到工作区底部（留 19）
    layerPanel_ = canvasHost_->makeChild<Ling::Node>();
    layerPanel_->setPositionType(Ling::Position::Absolute);
    layerPanel_->setPosition(Ling::Edge::Left, 9.f);
    layerPanel_->setPosition(Ling::Edge::Top, 54.f);
    layerPanel_->setSize(102.f, 400.f);
    layerPanel_->setBg(ImageEditTheme::floatBg);
    layerPanel_->setBorderRadius(10.f);
    layerPanel_->hide();

    // 视口：只在圆角 > 0 时裁剪，用极小圆角做直角裁剪（内容自己留 9 边距）
    layerView_ = layerPanel_->makeChild<Ling::Node>();
    layerView_->setPositionType(Ling::Position::Absolute);
    layerView_->setPosition(Ling::Edge::Left, 0.f);
    layerView_->setPosition(Ling::Edge::Top, 0.f);
    layerView_->setSize(102.f, 400.f);
    layerView_->setBorderRadius(0.01f);

    // 纵向内容轨道：靠上偏移表达滚动
    layerTrack_ = layerView_->makeChild<Ling::Node>();
    layerTrack_->setPositionType(Ling::Position::Absolute);
    layerTrack_->setPosition(Ling::Edge::Left, 0.f);
    layerTrack_->setPosition(Ling::Edge::Top, 0.f);
    layerTrack_->setWidth(102.f);
    layerTrack_->setHeight(1.f);

    // 拖动排序的插入光标（贴在落点边界上的细线）
    layerCaret_ = layerPanel_->makeChild<Ling::Node>();
    layerCaret_->setPositionType(Ling::Position::Absolute);
    layerCaret_->setPosition(Ling::Edge::Left, 9.f);
    layerCaret_->setSize(84.f, 2.f);
    layerCaret_->setBg(ImageEditTheme::accent);
    layerCaret_->hide();

    // 拖动排序的跟手预览：挂在工作区上（不受图层栏裁剪，可以拖到整个工作区任意位置）
    layerGhost_ = canvasHost_->makeChild<Ling::Node>();
    layerGhost_->setPositionType(Ling::Position::Absolute);
    layerGhost_->setSize(84.f, 55.f);
    layerGhost_->setBg(ImageEditTheme::floatGhost);
    layerGhost_->setBorderRadius(5.f);
    layerGhost_->setBorder(1.f, ImageEditTheme::accent);
    layerGhost_->hide();
    layerGhostImg_ = layerGhost_->makeChild<Ling::ImageBox>();
    layerGhostImg_->setSize(80.f, 51.f);
    layerGhostImg_->setBorderRadius(5.f);
    layerGhostImg_->hide();

    updateLayerPanelBounds();
}

void WinImageEdit::buildToolbar()
{
    // 底栏不固定宽度：外层是一条贴底、左右拉满的透明轨道，用来把工具栏在画布内水平居中
    toolbarRail_ = canvasHost_->makeChild<Ling::Node>();
    toolbarRail_->setPositionType(Ling::Position::Absolute);
    toolbarRail_->setPosition(Ling::Edge::Left, 0.f);
    toolbarRail_->setPosition(Ling::Edge::Right, 0.f);
    toolbarRail_->setPosition(Ling::Edge::Bottom, 19.f);
    toolbarRail_->setHeight(42.f);
    toolbarRail_->setFlexDirection(Ling::FlexDirection::Row);
    toolbarRail_->setJustifyContent(Ling::Justify::Center);
    toolbarRail_->setAlignItems(Ling::Align::Center);

    toolbar_ = toolbarRail_->makeChild<Ling::Node>();
    toolbar_->setHeight(42.f);
    toolbar_->setBg(ImageEditTheme::windowBg);
    toolbar_->setBorderRadius(10.f);
    toolbar_->setFlexDirection(Ling::FlexDirection::Row);
    toolbar_->setJustifyContent(Ling::Justify::Start);
    toolbar_->setAlignItems(Ling::Align::Center);
    // 图标到栏边 24：按钮本体自带 4 内缩，故内边距取 20
    toolbar_->setPadding(20.f, 0.f, 20.f, 0.f);

    // 槽位顺序照截图：分割、布局 ｜ 矩形、箭头、尺寸、画笔、文字、序号、马赛克、
    // 包浆、水印、高亮、橡皮擦 ｜ 撤销 ｜ 重置（全部编辑工具都在一级栏，不再收进气泡）
    struct SlotDef { const wchar_t* id; const wchar_t* glyph; };
    static const SlotDef kSlots[]{
        { L"split",     Icon::Split },
        { L"layout",    Icon::Layout },
        { L"|",         nullptr },
        { L"rect",      Icon::Rect },
        { L"arrow",     Icon::Arrow },
        { L"dimension", Icon::Dimension01 },
        { L"pen",       Icon::Pen },
        { L"text",      Icon::Text },
        { L"number",    Icon::Number },
        { L"mosaic",    Icon::Mosaic },
        { L"patina",    Icon::Patina },
        { L"watermark", Icon::Watermark },
        { L"highlight", Icon::Highlight },
        { L"eraser",    Icon::Eraser },
        { L"|",         nullptr },
        { L"undo",      Icon::Undo },
        { L"|",         nullptr },
        { L"reset",     Icon::Redo },
    };

    for (const auto& slot : kSlots) {
        if (!slot.glyph) {
            // 分隔线：与截图工具栏同规格（统一取 ToolbarTheme 的 1×18，左右各 8，竖向居中）
            auto* line = toolbar_->makeChild<Ling::Node>();
            line->setSize(ToolbarTheme::splitterWidth, ToolbarTheme::splitterHeight);
            line->setMargin(8.f, 12.f, 8.f, 12.f);
            line->setBg(ImageEditTheme::hoverBg);
            continue;
        }

        // 与截图工具栏同一个规格：42 槽位内 34×34 停悬块（4 内缩）、圆角 8、图标 22
        auto* btn = toolbar_->makeChild<Ling::Button>();
        btn->setSize(34.f, 34.f);
        btn->setMargin(4.f);
        btn->setBg(0);
        btn->setHoverBg(ImageEditTheme::hoverBg);
        btn->setBorderRadius(8.f);
        btn->setText(slot.glyph);
        btn->setFontFamily(Icon::Family);
        btn->setFontSize(Icon::Size);
        btn->setColor(ImageEditTheme::fg);
        btn->setHoverColor(ImageEditTheme::fg);

        const int index = (int)toolBtns_.size();
        toolBtns_.push_back(btn);
        toolIds_.push_back(slot.id);
        if (std::wstring(slot.id) == L"split") splitToolIndex_ = index;

        if (std::wstring(slot.id) == L"undo") {
            btnUndo_ = btn;
        }
        else if (std::wstring(slot.id) == L"reset") {
            btnReset_ = btn;
        }

        btn->onClick.add([this, index](Ling::Button*) { setActiveTool(index); });

        if (hoverTip_ && std::wstring(slot.id) == L"reset") {
            // 「清空」：只清标注画板，不动拼图/图片；措辞与"重置"区分开
            hoverTip_->bind(btn, Lang::get(L"tool.resetCanvas"));
        }
        else if (hoverTip_ && std::wstring(slot.id) != L"undo") {
            // 一级工具停悬显示工具种类，不显示形态名：
            // 尺寸 → 标注，数字序号 → 序号
            const std::wstring id = slot.id;
            const wchar_t* kindKey = (id == L"dimension") ? L"tool.line"
                : (id == L"number") ? L"tool.number"
                : nullptr;
            const std::wstring key = kindKey ? std::wstring(kindKey)
                : L"imageEdit.tool." + id;
            hoverTip_->bind(btn, Lang::get(key.c_str()));
        }
    }

    // 宽度随内容自适应：工具槽 42（34 按钮 + 4×2 边距），分隔线槽 17（1 + 8×2），
    // 左右各 20 内边距（再加按钮 4 内缩 = 图标到栏边 24）
    float contentW{ 0.f };
    for (const auto& slot : kSlots)
        contentW += slot.glyph ? 42.f : 17.f;
    toolbar_->setSize(contentW + 40.f, 42.f);
}

void WinImageEdit::applyToolColors()
{
    const int si = splitToolIndex_;
    // 水印图标 = 「水印这个功能是不是开着」：
    //   · 点水印 = 打开属性栏 = 在用 → 亮；
    //   · 再点一次 = 收栏：没输入过自定义文字 → 关闭 → 灭；
    //   · 输入过自定义文字 → 再点只收栏，图标保持亮（只看有没有自定义文字，
    //     不看画面上还有没有水印层）。
    int wmIndex = -1;
    for (int i = 0; i < (int)toolIds_.size(); ++i) {
        if (toolIds_[i] == L"watermark") { wmIndex = i; break; }
    }
    // 水印图标 = 「水印这个功能是不是开着」：当前工具是水印，或已经输入过自定义文字
    // （图片编辑器不再有浮动属性栏，所以不能用"属性栏显示着"来判断）
    const bool wmLit = (wmIndex >= 0) && annot_
        && (annot_->watermarkHasText() || annot_->getCurToolId() == L"watermark");
    // 撤销 / 重置的可用性只看"真实历史"，跟选中/悬停上色是两回事：
    // 它们以前和普通工具按钮一起被刷成正常色，于是点一下任意工具就"取消置灰"了。
    // 这里统一算一次，所有会刷工具栏的地方（切工具、画完标注、撤销、清空）都一致。
    const bool canUndoAny = (mode_ == Mode::Collage)
        && ((collage_ && collage_->canUndo()) || (annot_ && annot_->canUndoAnnot()));
    // 「清空」只作用在标注画板上（不动拼图/图片），可用性只看画布上有没有标注
    const bool hasAnyAnnot = (mode_ == Mode::Collage) && annot_ && annot_->hasAnyShapes();
    for (int i = 0; i < (int)toolBtns_.size(); ++i) {
        auto* b = toolBtns_[i];
        if (!b) continue;
        bool gray = (!splitAvailable_ && i == si);
        if (toolIds_[i] == L"undo") gray = !canUndoAny;
        else if (toolIds_[i] == L"reset") gray = !hasAnyAnnot;
        const bool lit = (i == wmIndex) ? wmLit : (i == activeTool_);
        // 已选中的工具悬停也保持主题绿（和截图工具栏一致），不因悬停变白
        b->setHoverColor(gray ? ImageEditTheme::fgDisabled : (lit ? ImageEditTheme::accent : ImageEditTheme::fg));
        b->setColor(gray ? ImageEditTheme::fgDisabled : (lit ? ImageEditTheme::accent : ImageEditTheme::fg));
    }
}

// 供标注宿主在"水印层出现/消失"（输入第一个字、撤销、删除、清空）之后刷新图标
void WinImageEdit::refreshToolbarIconState()
{
    applyToolColors();
}

void WinImageEdit::updateToolAvailability()
{
    const bool avail = (mode_ == Mode::Collage && collage_) ? collage_->canSplitSelection() : true;
    if (avail == splitAvailable_) return;
    splitAvailable_ = avail;
    if (!avail && activeTool_ == splitToolIndex_) {
        // 选中变成多选/布局组：正在用的分割工具直接收起
        activeTool_ = -1;
        if (annot_ && annot_->annotating()) annot_->deactivateTool();
        if (collage_) collage_->setToolById(L"");
    }
    applyToolColors();
    refresh();
}

void WinImageEdit::bumpSizeBox(Ling::TextBox* box, int dir)
{
    if (!box) return;
    const std::wstring t = box->getText();
    if (t.empty()) return;   // 空 = 自适应，滚轮不强制改成 1px
    const int v = std::max(1, _wtoi(t.c_str()) + dir);
    const std::wstring nv = std::to_wstring(v);
    if (t != nv) box->setText(nv);   // 触发既有 onChange：按 px 或 % 重新生效
}

void WinImageEdit::bumpCountBox(Ling::TextBox* box, int dir)
{
    if (!box) return;
    const std::wstring t = box->getText();
    const int cur = _wtoi(t.c_str());
    if (t.empty() && dir < 0) return;   // 空在 0，向下滚不再减成负数
    const int v = std::clamp(cur + dir, 0, 6);
    const std::wstring nv = std::to_wstring(v);
    if (t != nv) box->setText(nv);      // 触发行/列重建（含单容器转多格组）
}

void WinImageEdit::onWheelAdjust(POINT pos, float space)
{
    if (space == 0.f) return;
    // 字体下拉展开时：滚轮归它自己（列表滚动），不再去微调被盖住的属性值
    if (annot_ && annot_->toolSub && annot_->toolSub->embedFontPopupOpen()) return;
    // 序号 Emoji 的内嵌表情框（没有滚动条但能滚）：滚轮归它，右栏不跟着滚
    if (annot_ && annot_->toolSub && annot_->toolSub->embedEmojiWheelHit(pos)) return;
    // 鼠标悬停在图层栏上：滚轮纵向滚动，不进入数值微调
    if (layerPanelOpen_ && layerPanel_ && layerPanel_->visual.IsVisible() && layerPanel_->isPosIn(pos)
        && layerMaxScroll() > 0.01f) {
        const float d = (dpi > 0.f) ? dpi : 1.f;
        setLayerScroll(layerScrollY_ - space / d);
        return;
    }
    const int dir = space > 0.f ? 1 : -1;
    // 鼠标停在属性栏的序号输入框上（未在编辑）：滚轮直接加减序号
    if (annot_ && annot_->toolSub && annot_->toolSub->wheelNumberAt(dir)) return;
    // 标注属性栏颜色条右侧的百分比：悬停滚轮 ±1%（与下面固定属性行的颜色行一致）
    if (annot_ && annot_->toolSub && annot_->toolSub->wheelEmbedColorAlpha(pos, dir)) return;
    // 尺寸：高 / 宽
    if (editH_ && editH_->isPosIn(pos)) { bumpSizeBox(editH_, dir); return; }
    if (editW_ && editW_->isPosIn(pos)) { bumpSizeBox(editW_, dir); return; }
    // 行 / 列（布局数量）：已分割的容器不允许再套布局，滚轮也不响应
    const bool countLocked = collage_ && collage_->selectionIsSplitGroup();
    const bool layoutShown = !collageLayoutGroup_ || collageLayoutGroup_->visual.IsVisible();
    if (rowsBox_ && layoutShown && rowsBox_->isPosIn(pos)) { if (!countLocked) bumpCountBox(rowsBox_, dir); return; }
    if (colsBox_ && layoutShown && colsBox_->isPosIn(pos)) { if (!countLocked) bumpCountBox(colsBox_, dir); return; }
    // 边框 / 间距 / 圆角 等属性行：悬停整行（含标签药丸）滚轮 ±1
    if (TrackRow* row = trackRowAt(pos, true)) {
        applyTrackRow(*row, row->value + (float)dir, true);
        return;
    }
    // 颜色行右侧的透明度：悬停滚轮 ±1%（当前可见的颜色行，含各工具面板）
    for (auto* c : colorRows_) {
        if (!c || !c->track || !c->track->visual.IsVisible()) continue;
        if (!c->alpha || !c->alpha->isPosIn(pos)) continue;
        const int p = std::clamp(c->percent + dir, 0, 100);
        c->percent = p;
        syncingProps_ = true;
        c->alpha->setText(std::to_wstring(p));
        syncingProps_ = false;
        if (c->apply) c->apply(c->color, p);
        return;
    }
    // 右栏空白处：内容比视口高时纵向滚动
    if (rightView_ && rightView_->visual.IsVisible() && rightView_->isPosIn(pos) && rightMaxScroll() > 0.01f) {
        const float d = (dpi > 0.f) ? dpi : 1.f;
        setRightScroll(rightScrollY_ - space / d);
        return;
    }
}

// ---------------------------------------------------------------- 系统按键

// 按键 → 命令表 → 图片编辑器里对应的动作。与截图共用同一张表（CommandKeys），
// 不再各写一套硬编码分支；这里只接图片编辑器确实有的能力，其余返回 false。
bool WinImageEdit::commandKey(UINT key)
{
    if (textInputFocused()) return false;
    // 正在编辑画布上的文字：键盘归文字编辑器（与截图的 commandKey 同一约定）
    if (annot_ && annot_->textEditingActive()) return false;
    // 图片编辑器沿用截图工具栏的界面掩码：绘图工具（1…0）、撤销/重做/清除/工具循环都在这一档
    const std::wstring id = CommandKeys::actionForKey(key, CommandKeys::SurfaceCapture);
    return id.empty() ? false : runCommand(id);
}

bool WinImageEdit::runCommand(const std::wstring& id)
{
    if (id == L"cmd_undo") {
        // 绘制中（钢笔未收笔）：只按操作步骤回退落点，不撤整条还没画完的形状
        if (annot_ && annot_->penPendingActive()) {
            annot_->penPendingUndoAnchor();
            return true;
        }
        undoStep();
        return true;
    }
    if (id == L"cmd_redo") {
        if (annot_ && annot_->penPendingActive()) return true;   // 绘制中没有可重做的
        redoStep();
        return true;
    }
    // 清除：截图侧 Ctrl+X 是"清空全部标注"（那边没有拼图），
    // 图片编辑器里画布上还有图片/布局，所以这里等同「清空画板」——只清标注，可撤销
    if (id == L"cmd_clear") { resetCanvas(); return true; }
    // 工具循环（Tab）
    if (id == L"cmd_quick_switch") { cycleAnnotTool(); return true; }
    // 工具直选（矩形 / 标注 / 画笔 / 文字 / 序号 / 马赛克 / 包浆 / 水印 / 高亮 / 橡皮）
    const std::wstring act = CommandKeys::toolbarActionForId(id);
    if (!act.empty()) {
        const std::wstring sub = CommandKeys::subToolForId(id);
        pickAnnotTool(sub.empty() ? act : sub);
        return true;
    }
    // 复制 / 粘贴 / 删除 / 关闭 / 完成：交给窗口原有的分支
    return false;
}

// 撤销：标注优先（正在用标注工具、或选中了标注、或拼图没有可撤销的），否则撤拼图。
// 工具栏的撤销键与 Ctrl+Z 都走这里 —— 只有一套规则。
// 连点合并：撤销本身只是翻标记，重的是随后的一整套刷新（整画布导出、图层重建、
// 滤镜重算）。连点时如果每一下都完整刷一遍，几次点击的重活叠在同一帧里就会卡死，
// 所以这里只累计次数，等一次调度里把 N 步走完再统一刷新一次。
void WinImageEdit::undoStep()
{
    queueHistoryStep(true);
}

void WinImageEdit::redoStep()
{
    queueHistoryStep(false);
}

void WinImageEdit::queueHistoryStep(bool undo)
{
    if (undo) ++pendingUndoSteps_;
    else ++pendingRedoSteps_;
    if (historyStepQueued_) return;
    historyStepQueued_ = true;
    auto* app = Ling::App::get();
    if (!app) {
        historyStepQueued_ = false;
        flushHistorySteps();
        return;
    }
    app->dq.TryEnqueue([this]() {
        historyStepQueued_ = false;
        if (s_instance != this) return;
        flushHistorySteps();
        });
}

void WinImageEdit::flushHistorySteps()
{
    const int undos = pendingUndoSteps_;
    const int redos = pendingRedoSteps_;
    pendingUndoSteps_ = 0;
    pendingRedoSteps_ = 0;
    // 连点合并：多步撤销期间先不跑拼图内容的整套刷新，走完再统一跑一次
    historyBatching_ = true;
    for (int i = 0; i < undos; ++i) undoOnce();
    for (int i = 0; i < redos; ++i) redoOnce();
    historyBatching_ = false;
    if (collageContentDirty_) {
        collageContentDirty_ = false;
        onCollageContentChanged();
    }
    if (undos > 0 || redos > 0) {
        updateHistoryButtons();
        refresh();
    }
}

void WinImageEdit::undoOnce()
{
    if (mode_ == Mode::Collage && collage_) {
        const bool annotFirst = annot_ && annot_->canUndoAnnot()
            && (annot_->annotating() || annot_->hasAnyAnnotSelection() || !collage_->canUndo());
        if (annotFirst) annot_->undoAnnot();
        else collage_->undo();
        return;
    }
    // 合并文档模式：只有标注栈
    if (annot_ && annot_->canUndoAnnot()) annot_->undoAnnot();
}

void WinImageEdit::redoOnce()
{
    if (annot_ && annot_->canRedoAnnot()) {
        annot_->redoAnnot();
        return;
    }
    if (mode_ == Mode::Collage && collage_) collage_->redo();
}

// 清空画板（工具栏「清空」与系统按键 Ctrl+X 共用）：
// 只清标注，不动拼图/文档内容；因为可以撤销回退，所以不再弹确认。
void WinImageEdit::resetCanvas()
{
    if (!annot_ || !annot_->hasAnyShapes()) return;
    annot_->clearCanvasUndoable();
    updateHistoryButtons();
    refresh();
}

// Tab：在工具栏的标注工具之间循环（跳过撤销 / 重置 / 不可用的分割）
void WinImageEdit::cycleAnnotTool()
{
    const int n = (int)toolIds_.size();
    if (n <= 0) return;
    for (int k = 1; k <= n; ++k) {
        const int idx = ((activeTool_ + k) % n + n) % n;
        const std::wstring& id = toolIds_[idx];
        if (id == L"undo" || id == L"reset") continue;
        if (id == L"split" && !splitAvailable_) continue;
        setActiveTool(idx);
        return;
    }
}

bool WinImageEdit::pickAnnotTool(const std::wstring& id)
{
    // 图片编辑器里「标注」的工具栏 id 是 dimension
    const std::wstring want = (id == L"line") ? L"dimension" : id;
    for (int i = 0; i < (int)toolIds_.size(); ++i) {
        if (toolIds_[i] == want) { setActiveTool(i); return true; }
    }
    return false;
}

void WinImageEdit::setActiveTool(int index)
{
    if (index < 0 || index >= (int)toolIds_.size()) return;
    // 切工具会重建属性栏内容，取色板锚定的行会被销毁：先收起
    closeColorPicker();
    const std::wstring& id = toolIds_[index];
    // 多选/布局组（多格）时分割工具置灰且不可激活
    if (id == L"split" && !splitAvailable_) return;

    if (id == L"undo") {
        // 与系统按键 Ctrl+Z 走同一个入口，只有一套撤销规则
        undoStep();
        return;
    }
    if (id == L"reset") {
        resetCanvas();
        return;
    }

    // 标注工具：单击弹出与截图一致的属性栏，并在拼图画布上标注
    const bool annotTool = (id == L"rect" || id == L"arrow" || id == L"dimension"
        || id == L"pen" || id == L"text" || id == L"number" || id == L"mosaic"
        || id == L"patina" || id == L"watermark" || id == L"highlight" || id == L"eraser");

    // 再点同一个工具 = 取消选中、收起属性栏（分割/布局同样可再次单击取消）
    if (activeTool_ == index) {
        // 水印输入过自定义文字时它已经是"留在画面上的效果"（ShapeWatermark::sticky），
        // 再点一下只退出工具，水印不会被 syncViewportFilters 收掉。
        deactivateActiveToolNow();
        return;
    }

    activeTool_ = index;
    applyToolColors();

    if (mode_ == Mode::Collage && collage_) collage_->setToolById(id);
    if (annotTool) {
        // 滤镜（马赛克/包浆/水印）取样需要最新画板底图
        syncAnnotContent();
        if (annot_) annot_->activateTool(id);
    }
    else if (annot_) {
        annot_->deactivateTool();
    }
    // 属性栏是上面 activateTool 里才建/显示的：图标亮灭要看"栏开没开"，
    // 所以打开之后再刷一次色（上面那次只是提前复位其它按钮）。
    applyToolColors();
    syncToolProps();   // 右栏切到该工具的属性面板
    refresh();
}

void WinImageEdit::deactivateActiveToolNow()
{
    closeColorPicker();
    activeTool_ = -1;
    if (annot_) annot_->deactivateTool();
    if (mode_ == Mode::Collage && collage_) collage_->setToolById(L"");
    applyToolColors();
    syncToolProps();   // 收起工具面板，恢复「布局」区
    refresh();
}

void WinImageEdit::exitAnnotTool()
{
    if (activeTool_ < 0 || activeTool_ >= (int)toolIds_.size()) return;
    // 右键逐层退出的最后一层：无条件收起工具与属性栏，不受"水印输入过文字就保持选中"影响
    deactivateActiveToolNow();
}

POINT WinImageEdit::annotClientToImage(POINT p) const
{
    if (mode_ == Mode::Collage && collage_) return collage_->clientToArtPixel(p);
    return p;
}

D2D1_POINT_2F WinImageEdit::annotImageToClient(float ax, float ay) const
{
    if (mode_ == Mode::Collage && collage_) return collage_->artPixelToClient(ax, ay);
    return D2D1::Point2F(ax, ay);
}

D2D1_RECT_F WinImageEdit::annotArtRect() const
{
    if (mode_ == Mode::Collage && collage_) return collage_->artPixelRect();
    return D2D1::RectF(0.f, 0.f, -1.f, -1.f);
}

RECT WinImageEdit::toolbarScreenRect(float* btnCenterX) const
{
    RECT rc{ 0, 0, 0, 0 };
    if (!toolbar_ || !hwnd) return rc;
    POINT tl{ (LONG)toolbar_->x, (LONG)toolbar_->y };
    POINT br{ (LONG)(toolbar_->x + toolbar_->w), (LONG)(toolbar_->y + toolbar_->h) };
    ClientToScreen(hwnd, &tl);
    ClientToScreen(hwnd, &br);
    rc = RECT{ tl.x, tl.y, br.x, br.y };
    if (btnCenterX) {
        float cx = toolbar_->w * 0.5f;
        if (activeTool_ >= 0 && activeTool_ < (int)toolBtns_.size() && toolBtns_[activeTool_]) {
            auto* b = toolBtns_[activeTool_];
            cx = b->x - toolbar_->x + b->w * 0.5f;
        }
        *btnCenterX = cx;
    }
    return rc;
}

// 画板内容 → 标注宿主底图：马赛克/包浆等滤镜按画板像素取样
void WinImageEdit::syncAnnotContent()
{
    if (!annot_) return;
    if (mode_ != Mode::Collage || !collage_) {
        annot_->clearContentBitmap();
        return;
    }
    // 拖拽/缩放等高频交互期间不做整画布导出：每帧导出既卡顿，又会反复重建图片位图导致闪烁。
    // 松手后的那次内容通知会把最新画面补同步过来。
    if (collage_->isInteracting()) return;
    std::vector<BYTE> pixels;
    int w = 0, h = 0;
    if (collage_->exportPixels(pixels, w, h) && w > 0 && h > 0)
        annot_->setContentBitmap(pixels, w, h);
    else
        annot_->clearContentBitmap();
}

void WinImageEdit::buildTopCapsule()
{
    topCapsule_ = canvasHost_->makeChild<Ling::Node>();
    topCapsule_->setPositionType(Ling::Position::Absolute);
    topCapsule_->setPosition(Ling::Edge::Left, 388.f);
    topCapsule_->setPosition(Ling::Edge::Top, 22.f);
    topCapsule_->setSize(124.f, 36.f);
    topCapsule_->setBg(ImageEditTheme::navBg);
    topCapsule_->setBorderRadius(10.f);
    topCapsule_->setFlexDirection(Ling::FlexDirection::Row);
    topCapsule_->hide();

    auto makeBtn = [this](const wchar_t* glyph) {
        auto* btn = topCapsule_->makeChild<Ling::Button>();
        btn->setSize(31.f, 36.f);
        btn->setBg(0);
        btn->setHoverBg(ImageEditTheme::hoverSubtle);
        btn->setBorderRadius(8.f);
        btn->setText(glyph);
        btn->setFontFamily(Icon::Family);
        btn->setFontSize(Icon::Size);
        btn->setColor(ImageEditTheme::fg);
        btn->setHoverColor(ImageEditTheme::fg);
        capsuleBtns_.push_back(btn);
        return btn;
    };

    // 截图胶囊：锁定 / 解锁 / 分割（剪刀） / 适应画布（四向展开）
    makeBtn(Icon::Lock)->onClick.add([this](Ling::Button*) {
        capsuleLocked_ = true;
        for (int i = 0; i < (int)capsuleBtns_.size(); ++i)
            capsuleBtns_[i]->setColor(i == 0 ? ImageEditTheme::accent : ImageEditTheme::fg);
        });
    makeBtn(Icon::Unlock)->onClick.add([this](Ling::Button*) {
        capsuleLocked_ = false;
        for (auto* b : capsuleBtns_) b->setColor(ImageEditTheme::fg);
        });
    makeBtn(Icon::Crop)->onClick.add([this](Ling::Button*) {
        if (mode_ == Mode::Collage && collage_) setActiveTool(0);   // 分割槽位
        });
    makeBtn(Icon::Expand)->onClick.add([this](Ling::Button*) {
        if (mode_ == Mode::Collage && collage_) collage_->fitToView();
        });
}

void WinImageEdit::buildRightColumn()
{
    rightCol_ = body->makeChild<Ling::Node>();
    rightCol_->setWidth(206.f);
    // 高度跟随窗口：取消/保存靠右下角锚定，窗口拉高拉矮都贴着右下角。
    // 不能用 height:100%（那是 body 内容高，再叠加 marginTop 会把底边顶出 5px，
    // 按钮底部间距就比左右少了 5）；交给 flex 交叉轴拉伸，高度 = 内容高 − marginTop，
    // 底边正好落在 body 的下内边距（19）上。
    rightCol_->setMarginTop(5.f);       // 窗口 y=54（客户区不含 30px 标题栏）
    rightCol_->setFlexShrink(0.f);

    // 属性区视口：窗口矮（内容比视口高）时纵向滚动；底部按钮是它的兄弟节点，画在视口之上
    rightView_ = rightCol_->makeChild<Ling::Node>();
    rightView_->setPositionType(Ling::Position::Absolute);
    rightView_->setPosition(Ling::Edge::Left, 0.f);
    rightView_->setPosition(Ling::Edge::Top, 0.f);
    rightView_->setWidthPercent(100.f);
    rightView_->setHeightPercent(100.f);
    rightView_->setBorderRadius(0.01f);   // 极小圆角 = 直角裁剪（与图层栏同一手法）

    rightTrack_ = rightView_->makeChild<Ling::Node>();
    rightTrack_->setPositionType(Ling::Position::Absolute);
    rightTrack_->setPosition(Ling::Edge::Left, 0.f);
    rightTrack_->setPosition(Ling::Edge::Top, 0.f);
    rightTrack_->setSize(206.f, 1.f);

    // 工具属性栏宿主：属性栏的控件由 ToolSub 直接建在这个节点里（真内嵌，非独立窗口）；
    // 高度由内容自动撑开，宽度与属性行一致（202）
    toolHost_ = rightTrack_->makeChild<Ling::Node>();
    toolHost_->setPositionType(Ling::Position::Absolute);
    toolHost_->setPosition(Ling::Edge::Left, 0.f);
    // 顶部对齐分割线（328）：宿主内部再走「padding 5 + 标题上 margin 9」，
    // 标题落在 342，与固定区「添加布局」标题同一 y —— 两边标题上方间距才会一致
    toolHost_->setPosition(Ling::Edge::Top, 328.f);
    toolHost_->setWidth(202.f);
    toolHost_->setFlexDirection(Ling::FlexDirection::Row);
    toolHost_->hide();

    // 模式胶囊：轨道 206×32
    auto capsule = rightTrack_->makeChild<Ling::Node>();
    capsule->setPositionType(Ling::Position::Absolute);
    capsule->setPosition(Ling::Edge::Left, 0.f);
    capsule->setPosition(Ling::Edge::Top, 0.f);
    capsule->setSize(206.f, 32.f);
    capsule->setBg(ImageEditTheme::navBg);
    capsule->setBorderRadius(10.f);
    capsule->setFlexDirection(Ling::FlexDirection::Row);

    auto makeModeBtn = [capsule](const std::wstring& text) {
        // 分段按钮：常态完全透明，由 updateModeCapsule 决定选中段实心底
        auto* btn = capsule->makeChild<Ling::Button>();
        btn->setFlexGrow(1.f);
        btn->setHeight(32.f);
        btn->setText(text);
        btn->setFontSize(13.f);
        btn->setBorderRadius(10.f);
        btn->setBg(0);
        btn->setHoverBg(0);
        btn->setHoverColor(ImageEditTheme::fgMuted);
        return btn;
    };

    btnModeCollage_ = makeModeBtn(Lang::get(L"imageEdit.modeCollage"));
    btnModeCollage_->onClick.add([this](Ling::Button*) { setMode(Mode::Collage); });

    btnModeDoc_ = makeModeBtn(Lang::get(L"imageEdit.modeDoc"));
    btnModeDoc_->onClick.add([this](Ling::Button*) { setMode(Mode::DocMerge); });

    auto* sizeTitle = rightTrack_->makeChild<Ling::Label>();
    sizeTitle->setPositionType(Ling::Position::Absolute);
    sizeTitle->setPosition(Ling::Edge::Left, 1.f);
    sizeTitle->setPosition(Ling::Edge::Top, 46.f);
    sizeTitle->setSize(180.f, 16.f);
    sizeTitle->setText(Lang::get(L"imageEdit.size"));
    sizeTitle->setFontSize(12.f);
    sizeTitle->setColor(ImageEditTheme::sideLabel);

    btnSizeLock_ = rightTrack_->makeChild<Ling::Button>();
    btnSizeLock_->setPositionType(Ling::Position::Absolute);
    btnSizeLock_->setPosition(Ling::Edge::Left, 186.f);
    btnSizeLock_->setPosition(Ling::Edge::Top, 46.f);
    btnSizeLock_->setSize(16.f, 16.f);
    btnSizeLock_->setBg(0);
    btnSizeLock_->setHoverBg(0);
    btnSizeLock_->setBorderRadius(4.f);
    btnSizeLock_->setFontFamily(Icon::Family);
    btnSizeLock_->setFontSize(16.f);
    btnSizeLock_->onClick.add([this](Ling::Button*) {
        aspectLocked_ = !aspectLocked_;
        if (collage_) collage_->setAspectLocked(aspectLocked_);
        updateSizeLockButton();
        });
    updateSizeLockButton();

    // 尺寸行：高 / 互换 / 宽（组合输入框）；占位符「-」表示自动尺寸
    buildFieldRow(rightTrack_, Lang::get(L"imageEdit.height"), 1.f, 72.f, 86.f, editH_,
        nullptr, &unitH_, &unitHitH_);
    buildFieldRow(rightTrack_, Lang::get(L"imageEdit.width"), 117.f, 72.f, 86.f, editW_,
        nullptr, &unitW_, &unitHitW_);
    editH_->setPlaceholder(L"-");
    editW_->setPlaceholder(L"-");

    // 单击「PX」切到 %：只对容器/布局尺寸有效，画板尺寸恒为 PX
    auto toggleUnit = [this](Ling::Button*) {
        if (!collage_ || liveSizeValid_ || !collage_->hasSelection()) return;
        sizePercent_ = !sizePercent_;
        if (editH_) editH_->blur();
        if (editW_) editW_->blur();
        updateSizeRow();
        };
    if (unitHitH_) unitHitH_->onClick.add(toggleUnit);
    if (unitHitW_) unitHitW_->onClick.add(toggleUnit);

    btnSwap_ = rightTrack_->makeChild<Ling::Button>();
    btnSwap_->setPositionType(Ling::Position::Absolute);
    btnSwap_->setPosition(Ling::Edge::Left, 87.f);
    btnSwap_->setPosition(Ling::Edge::Top, 72.f);
    btnSwap_->setSize(30.f, 28.f);
    btnSwap_->setBg(0);
    btnSwap_->setHoverBg(ImageEditTheme::hoverSubtle);
    btnSwap_->setBorderRadius(6.f);
    btnSwap_->setText(Icon::Swap);
    btnSwap_->setFontFamily(Icon::Family);
    btnSwap_->setFontSize(16.f);
    btnSwap_->setColor(ImageEditTheme::fgMuted);
    btnSwap_->setHoverColor(ImageEditTheme::fg);

    auto onSizeEdited = [this](Ling::TextBox* box, const std::wstring&) {
        if (syncingSize_) return;   // updateSizeRow / 互换回填期间不解析
        syncCanvasSizeFromEditors(box);   // 只应用被编辑的那一轴
        };
    editH_->onTextChanged.add(onSizeEdited);
    editW_->onTextChanged.add(onSizeEdited);

    btnSwap_->onClick.add([this](Ling::Button*) {
        if (!editH_ || !editW_) return;
        const std::wstring h = editH_->getText();
        const std::wstring w = editW_->getText();
        syncingSize_ = true;
        editH_->setText(w);
        editW_->setText(h);
        syncingSize_ = false;
        syncCanvasSizeFromEditors();
        });

    // 模式属性区
    buildCollageProps();
    buildDocProps();
    // 标注工具的属性不在这里自绘：复用截图属性栏（ToolSub）嵌在右栏栏位里，
    // 见 ImageEditAnnotHost::layoutTools / ToolSub::setEmbedWidth。

    // 底部按钮：始终贴右下角（取消 70×32 / 保存 70×32）
    auto* btnCancel = rightCol_->makeChild<Ling::Button>();
    btnCancel->setPositionType(Ling::Position::Absolute);
    btnCancel->setPosition(Ling::Edge::Right, 88.f);
    btnCancel->setPosition(Ling::Edge::Bottom, 0.f);
    btnCancel->setSize(70.f, 32.f);
    btnCancel->setBg(ImageEditTheme::trackBg);
    btnCancel->setHoverBg(ImageEditTheme::hoverSubtle);
    btnCancel->setBorderRadius(10.f);
    btnCancel->setText(Lang::get(L"imageEdit.cancel"));
    btnCancel->setFontSize(13.f);
    btnCancel->setColor(ImageEditTheme::fgMuted);
    btnCancel->setHoverColor(ImageEditTheme::sideLabel);
    btnCancel->onClick.add([this](Ling::Button*) { onCancelClicked(); });

    auto* btnSave = rightCol_->makeChild<Ling::Button>();
    btnSave->setPositionType(Ling::Position::Absolute);
    btnSave->setPosition(Ling::Edge::Right, 2.f);
    btnSave->setPosition(Ling::Edge::Bottom, 0.f);
    btnSave->setSize(70.f, 32.f);
    btnSave->setBg(ImageEditTheme::fg);
    btnSave->setHoverBg(ImageEditTheme::saveHover);
    btnSave->setBorderRadius(10.f);
    btnSave->setText(Lang::get(L"imageEdit.save"));
    btnSave->setFontSize(13.f);
    btnSave->setColor(ImageEditTheme::primaryText);
    btnSave->setHoverColor(ImageEditTheme::primaryText);
    btnSave->onClick.add([this](Ling::Button*) { onSaveClicked(); });

    updateRightViewBounds();
}

void WinImageEdit::updateSizeLockButton()
{
    if (!btnSizeLock_) return;
    btnSizeLock_->setText(aspectLocked_ ? Icon::Lock : Icon::Unlock);
    btnSizeLock_->setColor(aspectLocked_ ? ImageEditTheme::accent : ImageEditTheme::unitDim);
    btnSizeLock_->setHoverColor(aspectLocked_ ? ImageEditTheme::accent : ImageEditTheme::fgMuted);
    if (collage_) collage_->setAspectLocked(aspectLocked_);
}

// 右栏视口高度由 rightCol 的上下锚定决定（Bottom 45 = 让出底部按钮区）；
// 这里只负责把内容高度交给滚动轨道。
void WinImageEdit::updateRightViewBounds()
{
    if (!rightView_ || !rightTrack_) return;
    rightTrack_->setHeight(std::max(1.f, rightContentH_));
    setRightScroll(rightScrollY_);
}

float WinImageEdit::rightMaxScroll() const
{
    if (!rightView_ || !rightCol_) return 0.f;
    const float d = (dpi > 0.f) ? dpi : 1.f;
    return std::max(0.f, rightContentH_ - rightView_->h / d);
}

void WinImageEdit::setRightScroll(float y)
{
    if (!rightTrack_) return;
    rightScrollY_ = std::clamp(y, 0.f, rightMaxScroll());
    rightTrack_->setPosition(Ling::Edge::Top, -rightScrollY_);
    if (colorPicker_) colorPicker_->place();   // 锚定行跟着滚动
}


Ling::Node* WinImageEdit::buildFieldRow(Ling::Node* parent, const std::wstring& caption,
    float left, float top, float width, Ling::TextBox*& outBox, Ling::Label** outLabel,
    Ling::Label** outUnit, Ling::Button** outUnitHit)
{
    // 截图：无描边、底色 #232323、圆角 5；左「高/宽/行/列」白色，中数值，右 PX 暗白
    auto* box = parent->makeChild<Ling::Node>();
    box->setPositionType(Ling::Position::Absolute);
    box->setPosition(Ling::Edge::Left, left);
    box->setPosition(Ling::Edge::Top, top);
    box->setSize(width, 28.f);
    box->setBg(ImageEditTheme::inputBg);
    box->setBorder(0.f, ImageEditTheme::inputBg);
    box->setBorderRadius(5.f);

    auto* cap = box->makeChild<Ling::Label>();
    cap->setPositionType(Ling::Position::Absolute);
    cap->setPosition(Ling::Edge::Left, 6.f);
    cap->setPosition(Ling::Edge::Top, 6.f);
    cap->setSize(14.f, 16.f);
    cap->setText(caption);
    cap->setFontSize(12.f);
    cap->setColor(ImageEditTheme::fg);
    if (outLabel) *outLabel = cap;

    auto* unit = box->makeChild<Ling::Label>();
    unit->setPositionType(Ling::Position::Absolute);
    unit->setPosition(Ling::Edge::Right, 4.f);
    unit->setPosition(Ling::Edge::Top, 7.f);
    unit->setSize(14.f, 14.f);
    unit->setText(L"Px");
    unit->setFontSize(10.f);
    unit->setColor(ImageEditTheme::unitDim);
    if (outUnit) *outUnit = unit;

    // 单位区的点击热区（只有尺寸行需要：PX ↔ %），透明按钮叠在单位文字上。
    // 不设悬停底色：只靠手型光标提示可点，避免输入框里突然出现一块底色
    if (outUnitHit) {
        auto* hit = box->makeChild<Ling::Button>();
        hit->setPositionType(Ling::Position::Absolute);
        hit->setPosition(Ling::Edge::Right, 0.f);
        hit->setPosition(Ling::Edge::Top, 0.f);
        hit->setSize(30.f, 28.f);
        hit->setBg(0);
        hit->setHoverBg(0);
        hit->setBorderRadius(5.f);
        *outUnitHit = hit;
    }

    auto* edit = box->makeChild<Ling::TextBox>();
    edit->setPositionType(Ling::Position::Absolute);
    edit->setPosition(Ling::Edge::Left, 22.f);
    edit->setPosition(Ling::Edge::Top, 0.f);
    edit->setSize(width - 44.f, 28.f);
    edit->setBg(0);
    edit->setPadding(0.f);      // 去掉 TextBox 默认 6px 内边距，四位尺寸才放得下
    edit->setSingleLine(true);  // 回车 = 确定，不换行、不出现滚动条
    edit->setColor(ImageEditTheme::fg);
    edit->setFontSize(12.f);
    edit->setVerticalCenter(true);
    edit->setPlaceholder(L"-");
    edit->setPlaceholderColor(ImageEditTheme::placeholder);
    outBox = edit;
    return box;
}

void WinImageEdit::buildCollageProps()
{
    collageProps_ = rightTrack_->makeChild<Ling::Node>();
    collageProps_->setPositionType(Ling::Position::Absolute);
    collageProps_->setPosition(Ling::Edge::Left, 0.f);
    collageProps_->setPosition(Ling::Edge::Top, 0.f);
    collageProps_->setSize(206.f, 734.f);

    // 外边框 / 间距 / 圆角：整行即滑轨（左标签药丸 + 右数值），拖动/滚轮/输入都能改。
    // 项与项 10；分割线与上下元素之间 14
    addDivider(collageProps_, 114.f);
    buildTrackRow(collageProps_, Lang::get(L"imageEdit.border"), 128.f, 0.f, 100.f, collageBorder_,
        [this](float v) { if (collage_) collage_->setBorder(v); });
    buildTrackRow(collageProps_, Lang::get(L"imageEdit.gap"), 166.f, 0.f, 100.f, collageGap_,
        [this](float v) { if (collage_) collage_->setGap(v); });
    buildTrackRow(collageProps_, Lang::get(L"imageEdit.radius"), 204.f, 0.f, 100.f, collageRadius_,
        [this](float v) { if (collage_) collage_->setRadius(v); });
    addDivider(collageProps_, 246.f);

    // 「背景色」标题 + 颜色行（色块 + #RRGGBB + 右侧透明度百分比）
    auto* bgTitle = collageProps_->makeChild<Ling::Label>();
    bgTitle->setPositionType(Ling::Position::Absolute);
    bgTitle->setPosition(Ling::Edge::Left, 1.f);
    bgTitle->setPosition(Ling::Edge::Top, 260.f);
    bgTitle->setSize(202.f, 16.f);
    bgTitle->setText(Lang::get(L"imageEdit.background"));
    bgTitle->setFontSize(12.f);
    bgTitle->setColor(ImageEditTheme::sideLabel);

    auto bgApply = [this](uint32_t rgba, int percent) {
        if (!collage_) return;
        collage_->setBackgroundColor(withAlpha(rgba, percent));
        refresh();
        };
    buildColorRow(collageProps_, 286.f, bgRowCollage_, bgApply);
    addDivider(collageProps_, 328.f);

    // 「布局」块单独一组：用标注工具时要整块收起来，让位给工具属性面板；
    // 上面的尺寸 / 外边框 / 间距 / 圆角 / 背景色属于固定区，始终留在右栏。
    collageLayoutGroup_ = collageProps_->makeChild<Ling::Node>();
    collageLayoutGroup_->setPositionType(Ling::Position::Absolute);
    collageLayoutGroup_->setPosition(Ling::Edge::Left, 0.f);
    collageLayoutGroup_->setPosition(Ling::Edge::Top, 0.f);
    collageLayoutGroup_->setSize(206.f, 460.f);

    // 「添加布局」标题 + 3 张 60×60 卡片
    auto* layoutTitle = collageLayoutGroup_->makeChild<Ling::Label>();
    layoutTitle->setPositionType(Ling::Position::Absolute);
    layoutTitle->setPosition(Ling::Edge::Left, 1.f);
    layoutTitle->setPosition(Ling::Edge::Top, 342.f);
    layoutTitle->setSize(202.f, 16.f);
    layoutTitle->setText(Lang::get(L"imageEdit.addLayout"));
    layoutTitle->setFontSize(12.f);
    layoutTitle->setColor(ImageEditTheme::sideLabel);

    auto* layoutRow = collageLayoutGroup_->makeChild<Ling::Node>();
    layoutRow->setPositionType(Ling::Position::Absolute);
    layoutRow->setPosition(Ling::Edge::Left, 0.f);
    layoutRow->setPosition(Ling::Edge::Top, 368.f);
    layoutRow->setSize(202.f, 60.f);
    layoutRow->setFlexDirection(Ling::FlexDirection::Row);
    // 三张 60 宽卡片 + 两条间距把 202 铺满：首卡贴左、末卡贴右，间距平均分
    layoutRow->setJustifyContent(Ling::Justify::SpaceBetween);
    for (int i = 0; i < 3; ++i) layoutCards_.push_back(buildLayoutCard(layoutRow, i));

    // 行 / 列（随布局类型改成 上/下 或 左/右）
    buildFieldRow(collageLayoutGroup_, Lang::get(L"imageEdit.rows"), 1.f, 438.f, 96.f, rowsBox_, &rowsLabel_);
    buildFieldRow(collageLayoutGroup_, Lang::get(L"imageEdit.cols"), 107.f, 438.f, 96.f, colsBox_, &colsLabel_);

    auto onCountEdited = [this](Ling::TextBox*, const std::wstring&) {
        if (syncingProps_ || !collage_ || !rowsBox_ || !colsBox_) return;
        // 已分割的容器：布局数量输入框置灰禁用，不接受改数字
        if (collage_->selectionIsSplitGroup()) return;
        const int a = std::clamp(_wtoi(rowsBox_->getText().c_str()), 0, 6);
        const int b = std::clamp(_wtoi(colsBox_->getText().c_str()), 0, 6);
        collage_->setRowsCols(a, b);
        collage_->applyLayoutToSelection();   // 有选中容器：立即按新数量重排
        refresh();
        };
    rowsBox_->onTextChanged.add(onCountEdited);
    colsBox_->onTextChanged.add(onCountEdited);

    rightContentH_ = 490.f;   // 与 updateRightViewBounds 一起用：底部按钮区由它让出 45
    syncCollageProps();
}

WinImageEdit::TrackRow& WinImageEdit::buildTrackRow(Ling::Node* parent, const std::wstring& label,
    float top, float minV, float maxV, TrackRow& out, std::function<void(float)> apply,
    const wchar_t* unitText)
{
    auto* track = parent->makeChild<Ling::Node>();
    track->setPositionType(Ling::Position::Absolute);
    track->setPosition(Ling::Edge::Left, 0.f);
    track->setPosition(Ling::Edge::Top, top);
    track->setSize(202.f, 28.f);

    // 滑轨：深色底，只有这一块是可滑行程
    auto* rail = track->makeChild<Ling::Node>();
    rail->setPositionType(Ling::Position::Absolute);
    rail->setPosition(Ling::Edge::Left, 0.f);
    rail->setPosition(Ling::Edge::Top, 0.f);
    rail->setSize(kTrackRailW, 28.f);
    rail->setBg(ImageEditTheme::inputBg);
    rail->setBorderRadius(6.f);

    // 滑条本体（亮一档）：不是标签，宽度按值走，视觉上就是"已滑过的那一段"
    auto* pill = rail->makeChild<Ling::Node>();
    pill->setPositionType(Ling::Position::Absolute);
    pill->setPosition(Ling::Edge::Left, 0.f);
    pill->setPosition(Ling::Edge::Top, 0.f);
    pill->setSize(0.f, 28.f);
    pill->setBg(ImageEditTheme::pillBg);
    // 直角：左右两端由滑轨的圆角裁剪出来，视觉上就是"同一块底被分成亮/暗两段"
    pill->setBorderRadius(0.f);

    // 标签叠在滑轨左端（不随本体移动），保证任何值下都读得到
    auto* pillText = track->makeChild<Ling::Label>();
    pillText->setPositionType(Ling::Position::Absolute);
    pillText->setPosition(Ling::Edge::Left, 10.f);
    pillText->setPosition(Ling::Edge::Top, 6.f);
    pillText->setSize(kTrackRailW - 16.f, 16.f);
    pillText->setText(label);
    pillText->setFontSize(12.f);
    pillText->setColor(ImageEditTheme::sideLabel);

    // 数值栏：独立一块 52 宽的输入区（样式与以前一致，宽度收到 52）
    auto* numBox = track->makeChild<Ling::Node>();
    numBox->setPositionType(Ling::Position::Absolute);
    numBox->setPosition(Ling::Edge::Left, kTrackRailW + kTrackNumGap);
    numBox->setPosition(Ling::Edge::Top, 0.f);
    numBox->setSize(kTrackNumW, 28.f);
    numBox->setBg(ImageEditTheme::inputBg);
    numBox->setBorderRadius(6.f);

    // 标准数值输入框（与尺寸行同一套几何）：数值靠左、单位靠右，左右内边距都是 5
    auto* box = numBox->makeChild<Ling::TextBox>();
    box->setPositionType(Ling::Position::Absolute);
    box->setPosition(Ling::Edge::Left, 5.f);
    box->setPosition(Ling::Edge::Top, 0.f);
    box->setSize(22.f, 28.f);
    box->setBg(0);
    box->setPadding(0.f);
    box->setSingleLine(true);
    box->setVerticalCenter(true);
    box->setColor(ImageEditTheme::fg);
    box->setFontSize(12.f);
    box->setPlaceholder(L"0");
    box->setPlaceholderColor(ImageEditTheme::placeholder);

    auto* unit = numBox->makeChild<Ling::Label>();
    unit->setPositionType(Ling::Position::Absolute);
    // 「%」字形本身两侧留白多，右边距收到 2px 才和其它单位视觉对齐
    unit->setPosition(Ling::Edge::Right, wcscmp(unitText, L"%") == 0 ? 2.f : 5.f);
    unit->setPosition(Ling::Edge::Top, 7.f);
    unit->setSize(12.f, 14.f);
    unit->setText(unitText);
    unit->setFontSize(10.f);
    unit->setJustifyContent(Ling::Justify::End);
    unit->setColor(ImageEditTheme::unitDim);

    out.owner = parent;
    out.track = track;
    out.pill = pill;
    out.pillText = pillText;
    out.box = box;
    out.unit = unit;
    out.minV = minV;
    out.maxV = maxV;
    out.value = 0.f;
    out.apply = std::move(apply);
    trackRows_.push_back(&out);

    box->onTextChanged.add([this, &out](Ling::TextBox*, const std::wstring& text) {
        if (syncingProps_) return;
        applyTrackRow(out, (float)_wtoi(text.c_str()), false);
        });

    return out;
}

void WinImageEdit::syncTrackRow(TrackRow& r)
{
    updateTrackFill(r);
    if (!r.box) return;
    if (r.box->isFocused()) return;   // 用户正在这个框里输入，别回填打断光标
    // 保存并恢复外层标志：refreshToolProps 会连续回填多行，
    // 这里若直接清成 false，后面的 setText 就会触发 onTextChanged → 下发样式 → 递归回填
    const bool prev = syncingProps_;
    syncingProps_ = true;
    r.box->setText(std::to_wstring((int)std::lround(r.value)));
    syncingProps_ = prev;
}

void WinImageEdit::updateTrackFill(TrackRow& r)
{
    if (!r.pill || !r.track) return;
    const float span = std::max(0.01f, r.maxV - r.minV);
    const float t = std::clamp((r.value - r.minV) / span, 0.f, 1.f);
    // 本体只覆盖滑轨那一段（150），不侵入右侧数值栏
    r.pill->setWidth(t * kTrackRailW);
}

void WinImageEdit::applyTrackRow(TrackRow& r, float v, bool writeBox)
{
    v = std::clamp((float)std::lround(v), r.minV, r.maxV);
    const bool changed = (v != r.value);
    r.value = v;
    updateTrackFill(r);
    if (writeBox) syncTrackRow(r);
    if (!changed) return;
    if (r.apply) r.apply(v);
}

WinImageEdit::TrackRow* WinImageEdit::trackRowAt(POINT pos, bool includeBox)
{
    for (auto* r : trackRows_) {
        if (!r || !r->track) continue;
        // 只认当前可见属性区（串图 / 合并 / 某个工具面板）里的行
        if (!r->owner || !r->owner->visual.IsVisible()) continue;
        if (!r->track->visual.IsVisible()) continue;
        if (!includeBox && r->box && r->box->isPosIn(pos)) continue;
        if (r->track->isPosIn(pos)) return r;
    }
    return nullptr;
}

// 整行拖动：相对位移换算成数值（行宽 202，扣掉药丸与数值后约 140 的行程）
void WinImageEdit::onPropDragDown(POINT pos)
{
    // 字体下拉（窗口内浮层）展开时，它盖住的属性行不能再被"整行拖动"接管
    if (annot_ && annot_->toolSub && annot_->toolSub->embedFontPopupOpen()) { dragRow_ = nullptr; return; }
    dragRow_ = trackRowAt(pos, false);
    propDragged_ = false;
    if (!dragRow_) return;
    dragStartX_ = (float)pos.x;
    dragStartV_ = dragRow_->value;
    SetCapture(hwnd);
}

void WinImageEdit::onPropDragMove(POINT pos)
{
    if (!dragRow_) return;
    const float dx = (float)pos.x - dragStartX_;
    const float travel = 140.f;
    const float span = dragRow_->maxV - dragRow_->minV;
    const float v = dragStartV_ + dx * span / travel;
    const float nv = std::clamp((float)std::lround(v), dragRow_->minV, dragRow_->maxV);
    if (nv == dragRow_->value) return;
    propDragged_ = true;
    applyTrackRow(*dragRow_, nv, true);
}

void WinImageEdit::onPropDragUp()
{
    if (!dragRow_) return;
    dragRow_ = nullptr;
    if (GetCapture() == hwnd) ReleaseCapture();
}

WinImageEdit::ColorRow& WinImageEdit::buildColorRow(Ling::Node* parent, float top, ColorRow& out,
    std::function<void(uint32_t, int)> apply)
{
    // 颜色行与滑动条同一套：左块 150（色块 + #RRGGBB）+ 间距 10 + 右数值栏 42（透明度 + %）
    auto* track = parent->makeChild<Ling::Node>();
    track->setPositionType(Ling::Position::Absolute);
    track->setPosition(Ling::Edge::Left, 0.f);
    track->setPosition(Ling::Edge::Top, top);
    track->setSize(202.f, 28.f);

    auto* leftBox = track->makeChild<Ling::Node>();
    leftBox->setPositionType(Ling::Position::Absolute);
    leftBox->setPosition(Ling::Edge::Left, 0.f);
    leftBox->setPosition(Ling::Edge::Top, 0.f);
    leftBox->setSize(kTrackRailW, 28.f);
    leftBox->setBg(ImageEditTheme::inputBg);
    leftBox->setBorderRadius(6.f);

    // 只有色块可点：打开取色窗；色号改成可直接编辑（与标注颜色行同一套逻辑）
    auto* swatch = leftBox->makeChild<ColorSwatchCanvas>();
    swatch->setPositionType(Ling::Position::Absolute);
    swatch->setPosition(Ling::Edge::Left, 5.f);
    swatch->setPosition(Ling::Edge::Top, 5.f);
    swatch->setSize(18.f, 18.f);
    swatch->setBg(0xFFFFFFFF);
    swatch->setBorderRadius(4.f);
    swatch->setBorder(0.f, 0);   // 无描边（描边在圆角处会显得像噪点）

    auto* swatchBtn = leftBox->makeChild<Ling::Button>();
    swatchBtn->setPositionType(Ling::Position::Absolute);
    swatchBtn->setPosition(Ling::Edge::Left, 5.f);
    swatchBtn->setPosition(Ling::Edge::Top, 5.f);
    swatchBtn->setSize(18.f, 18.f);
    swatchBtn->setBg(0);
    swatchBtn->setHoverBg(0);   // 不要悬停样式
    swatchBtn->setBorderRadius(4.f);
    swatchBtn->setBorder(0.f, 0);

    auto* hex = leftBox->makeChild<Ling::TextBox>();
    hex->setPositionType(Ling::Position::Absolute);
    hex->setPosition(Ling::Edge::Left, 29.f);
    hex->setPosition(Ling::Edge::Top, 0.f);
    hex->setSize(kTrackRailW - 34.f, 28.f);
    hex->setBg(0);
    hex->setPadding(0.f);
    hex->setSingleLine(true);
    hex->setVerticalCenter(true);
    hex->setText(L"#FFFFFF");
    hex->setFontSize(12.f);
    hex->setColor(ImageEditTheme::fg);

    auto* numBox = track->makeChild<Ling::Node>();
    numBox->setPositionType(Ling::Position::Absolute);
    numBox->setPosition(Ling::Edge::Left, kTrackRailW + kTrackNumGap);
    numBox->setPosition(Ling::Edge::Top, 0.f);
    numBox->setSize(kTrackNumW, 28.f);
    numBox->setBg(ImageEditTheme::inputBg);
    numBox->setBorderRadius(6.f);

    // 透明度：数值靠左、单位 % 靠右，左右内边距都是 5（与滑动条行一致）
    auto* alpha = numBox->makeChild<Ling::TextBox>();
    alpha->setPositionType(Ling::Position::Absolute);
    alpha->setPosition(Ling::Edge::Left, 5.f);
    alpha->setPosition(Ling::Edge::Top, 0.f);
    alpha->setSize(22.f, 28.f);
    alpha->setBg(0);
    alpha->setPadding(0.f);
    alpha->setSingleLine(true);
    alpha->setVerticalCenter(true);
    alpha->setColor(ImageEditTheme::fg);
    alpha->setFontSize(12.f);
    alpha->setPlaceholder(L"100");
    alpha->setPlaceholderColor(ImageEditTheme::placeholder);

    auto* unit = numBox->makeChild<Ling::Label>();
    unit->setPositionType(Ling::Position::Absolute);
    // 「%」两侧自带留白，右边距收到 2 才和其它单位视觉一致
    unit->setPosition(Ling::Edge::Right, 2.f);
    unit->setPosition(Ling::Edge::Top, 7.f);
    unit->setSize(12.f, 14.f);
    unit->setText(L"%");
    unit->setFontSize(10.f);
    unit->setJustifyContent(Ling::Justify::End);
    unit->setColor(ImageEditTheme::unitDim);

    out.track = track;
    out.swatchBtn = swatchBtn;
    out.swatch = swatch;
    out.hex = hex;
    out.alpha = alpha;
    out.unit = unit;
    out.apply = apply;
    colorRows_.push_back(&out);

    swatchBtn->onClick.add([this, &out, apply](Ling::Button*) { openColorPicker(out, apply); });
    // 色号直接编辑：满 6 位十六进制生效，透明度沿用当前值
    hex->onTextChanged.add([this, &out, apply](Ling::TextBox*, const std::wstring& text) {
        if (syncingProps_) return;
        uint32_t v = 0;
        if (!parseHex6(text, v)) return;
        const uint32_t rgba = (v << 8) | (out.color & 0xFFu);
        if (rgba == out.color) return;
        out.color = rgba;
        updateColorRow(out);
        if (apply) apply(out.color, out.percent);
        refresh();
        });
    hex->onFocusChanged.add([this, &out](Ling::TextBox*, bool focused) {
        if (!focused) updateColorRow(out);   // 输入不完整：失焦收回当前色号
        });
    alpha->onTextChanged.add([this, &out, apply](Ling::TextBox*, const std::wstring& text) {
        if (syncingProps_) return;
        const int p = std::clamp(_wtoi(text.c_str()), 0, 100);
        out.percent = p;
        out.color = (out.color & 0xFFFFFF00u) | (uint32_t)std::lround(p * 2.55);
        if (out.swatch) out.swatch->setBg(out.color);
        if (apply) apply(out.color, p);
        });
    return out;
}

void WinImageEdit::updateColorRow(ColorRow& r)
{
    if (!r.swatch || !r.hex) return;
    // 同 syncTrackRow：保留外层标志，避免 refreshToolProps 回填中途"解锁"引发递归
    const bool prev = syncingProps_;
    syncingProps_ = true;
    r.swatch->setBg(r.color);           // 色块带透明度，底下棋盘格能透出来
    r.swatch->setBorder(0.f, 0);        // 不要描边：1px 描边在圆角上会糊成一圈噪点
    if (r.hex && !r.hex->isFocused()) {   // 正在输入的框不改写，避免打断输入
        wchar_t buf[16]{};
        swprintf_s(buf, L"#%06X", (unsigned)((r.color >> 8) & 0xFFFFFF));
        r.hex->setText(buf);
    }
    if (r.alpha) r.alpha->setText(std::to_wstring(r.percent));
    syncingProps_ = prev;
}

// 取色板：窗口内嵌节点（不是独立弹窗）
void WinImageEdit::openColorPicker(ColorRow& r, std::function<void(uint32_t, int)> apply)
{
    if (!hwnd || !colorLayer_) return;
    // 再点同一行 = 收起；换一行 = 直接换成新的取色板
    if (colorPicker_ && colorPickerAnchor_ == r.swatchBtn) {
        closeColorPicker();
        return;
    }
    closeColorPicker();

    ColorRow* row = &r;
    ImageEditColorPicker* raw = colorLayer_->makeChild<ImageEditColorPicker>();
    colorPicker_ = raw;
    colorPickerAnchor_ = r.swatchBtn;

    raw->start(row->swatchBtn, canvasHost_, row->color, row->percent, 0, 100,
        [this, row, apply](uint32_t rgba, int percent) {
            row->color = rgba;
            row->percent = percent;
            updateColorRow(*row);
            if (apply) apply(rgba, percent);
            refresh();
        },
        [this, raw]() {
            // 只关自己：旧面板延迟销毁期间的"点外面"不能误关新打开的面板
            if (colorPicker_ == raw) closeColorPicker();
        });
    scheduleColorPickerInput(raw);
}

// 内嵌属性栏的颜色行（填充色 / 文字描边色）→ 同一个内嵌取色板
void WinImageEdit::openToolColorPicker(bool stroke, Ling::Button* anchor)
{
    if (!hwnd || !anchor || !colorLayer_ || !annot_ || !annot_->toolSub) return;
    if (colorPicker_ && colorPickerAnchor_ == anchor) {
        closeColorPicker();
        return;
    }
    closeColorPicker();

    ToolSub* ts = annot_->toolSub.get();
    const uint32_t rgba = stroke ? ts->getTextStrokeColorValue() : ts->getSelectedColorValue();
    const int percent = stroke ? std::clamp(ts->textStrokeOpacity, 10, 100) : ts->embedColorOpacity();
    int minPct = 10, maxPct = 100;
    if (!stroke) ts->embedColorOpacityRange(minPct, maxPct);

    ImageEditColorPicker* raw = colorLayer_->makeChild<ImageEditColorPicker>();
    colorPicker_ = raw;
    colorPickerAnchor_ = anchor;

    raw->start(anchor, canvasHost_, rgba, percent, minPct, maxPct,
        [this, stroke](uint32_t color, int p) {
            if (annot_ && annot_->toolSub) annot_->toolSub->applyEmbedColor(stroke, color, p);
        },
        [this, raw]() {
            if (colorPicker_ == raw) closeColorPicker();
        });
    scheduleColorPickerInput(raw);
}

void WinImageEdit::scheduleColorPickerInput(ImageEditColorPicker* picker)
{
    auto fn = [this, picker]() {
        if (s_instance != this || colorPicker_ != picker) return;
        picker->attachInput();
    };
    if (auto* app = Ling::App::get()) app->dq.TryEnqueue(fn);
    else picker->attachInput();
}

void WinImageEdit::closeColorPicker()
{
    if (!colorPicker_) return;
    ImageEditColorPicker* picker = colorPicker_;
    colorPicker_ = nullptr;
    colorPickerAnchor_ = nullptr;
    if (!colorLayer_) return;
    // 取色板的鼠标回调可能正在派发链里：延后一帧再从节点树里摘掉
    Ling::Node* layer = colorLayer_;
    std::weak_ptr<bool> alive = layer->getWeakThis();
    if (auto* app = Ling::App::get()) {
        app->dq.TryEnqueue([layer, alive, picker]() {
            if (alive.lock()) layer->removeChild(picker);
        });
    }
    else {
        layer->removeChild(picker);
    }
}

bool WinImageEdit::colorPickerHit(POINT pos) const
{
    // 面板本身、以及吸色模式下的任意点击（单击取色）都归取色板处理
    return colorPicker_ && (colorPicker_->hitTest(pos) || colorPicker_->isPicking());
}



// 拼图内容变了（增删图 / 布局 / 撤销重做）：右栏与画布相关的整套刷新
void WinImageEdit::onCollageContentChanged()
{
    updateEmptyState();
    updateSizeRow();
    updateCapsule();
    rebuildLayers();
    syncCollageProps();
    syncDocProps();
    updateHistoryButtons();
    updateToolAvailability();   // 布局组生成/删除后刷新分割工具可用性
    syncAnnotContent();
    refresh();
}

void WinImageEdit::syncToolProps()
{
    if (!rightTrack_) return;
    // 工具属性不在这里自绘：直接用截图属性栏那一套（ToolSub）嵌在右栏栏位里，
    // 本函数只负责「布局」块的显隐与右栏内容的预留高度。
    // 只有拼图模式有工具栏位（合并模式的右栏被文档属性占满）。
    const bool toolOpen = mode_ == Mode::Collage && annot_ && !annot_->getCurToolId().empty();
    // 「尺寸 / 外边框 / 间距 / 圆角 / 背景色」是固定区，始终显示；
    // 只有下方「布局」块与工具属性互斥。
    if (collageProps_) {
        if (mode_ == Mode::Collage) collageProps_->show();
        else collageProps_->hide();
    }
    if (collageLayoutGroup_) {
        if (mode_ == Mode::Collage && !toolOpen) collageLayoutGroup_->show();
        else collageLayoutGroup_->hide();
    }
    float h{ 490.f };
    if (toolOpen) {
        // 属性栏宿主从分割线 y=328 起往下排，预留它的实际高度（内嵌容器由内容撑开）
        float toolH{ 0.f };
        if (toolHost_) toolH = toolHost_->h / (dpi > 0.f ? dpi : 1.f);
        h = 328.f + std::max(180.f, toolH) + 24.f;
    }
    rightContentH_ = h;
    // 有工具面板时，宿主高度要等这次布局跑完才准；这里先按旧高度滚一次、
    // 布局后再按新高度回滚一次，画面就会「闪一下」。所以只更新固定高度的那种情况，
    // 工具面板交给 layout() 里的第二遍计算统一处理。
    if (!toolOpen) updateRightViewBounds();
}

void WinImageEdit::layout()
{
    Ling::WinBase::layout();
    // 内嵌取色板：窗口尺寸变化后重新贴到内容区右缘
    if (colorPicker_) colorPicker_->place();
    // 内嵌工具属性栏的控件由 ToolSub 直接建在 toolHost_ 里，高度由内容自动撑开：
    // 只有排完版才知道它多高。这里按实际高度补齐右栏滚动轨道，否则内容会被裁在视口里。
    if (!toolHost_ || !toolHost_->visual.IsVisible()) return;
    const float d = (dpi > 0.f) ? dpi : 1.f;
    const float h = 328.f + std::max(180.f, toolHost_->h / d) + 24.f;
    const float diff = h - rightContentH_;
    if (diff < 0.5f && diff > -0.5f) return;
    rightContentH_ = h;
    updateRightViewBounds();
    Ling::WinBase::layout();
}

Ling::Node* WinImageEdit::addDivider(Ling::Node* parent, float top)
{
    auto* line = parent->makeChild<Ling::Node>();
    line->setPositionType(Ling::Position::Absolute);
    line->setPosition(Ling::Edge::Left, 1.f);
    line->setPosition(Ling::Edge::Top, top);
    line->setSize(202.f, 1.f);
    line->setBg(ImageEditTheme::divider);
    return line;
}

Ling::Button* WinImageEdit::buildLayoutCard(Ling::Node* parent, int preset)
{
    // 三张布局卡：图标本身就是整块布局图（字库里自带外框，墨迹 48×48，居中在 60 槽位里）。
    // 常态透明；悬停时才在图形当前位置露出 48×48 的圆角背景，背景与图形同大、不铺满槽位。
    static const wchar_t* const kGlyphs[3]{ Icon::LayoutFree, Icon::LayoutTB, Icon::LayoutLR };
    static const wchar_t* const kTipKeys[3]{
        L"imageEdit.layoutFree", L"imageEdit.layoutTopBottom", L"imageEdit.layoutLeftRight"
    };
    const bool selected = (preset == 0);

    auto* card = parent->makeChild<Ling::Button>();
    card->setSize(60.f, 60.f);
    card->setFlexGrow(0.f);
    card->setFlexShrink(0.f);
    card->setBg(0);
    card->setHoverBg(0);
    card->setText(kGlyphs[preset]);
    card->setFontFamily(Icon::Family);
    card->setFontSize(48.f);   // 字形墨迹等于字身，48 在 60 卡内既够大也不会被裁切
    // 未选中的布局图（上下 / 左右）用 layoutIdle：浅色更淡、深色更灰，和正文色的
    // 选中态拉开差距；悬停提到正文色。cardLine 现在只用于真正的细描边。
    card->setColor(selected ? ImageEditTheme::fg : ImageEditTheme::layoutIdle);
    card->setHoverColor(ImageEditTheme::fg);

    // 悬停背景：与 48×48 墨迹同大、居中（槽位 60 → 左右各留 6）。平常隐藏。
    auto* hoverBg = card->makeChild<Ling::Node>();
    hoverBg->setPositionType(Ling::Position::Absolute);
    hoverBg->setPosition(Ling::Edge::Left, 6.f);
    hoverBg->setPosition(Ling::Edge::Top, 6.f);
    hoverBg->setSize(48.f, 48.f);
    hoverBg->setBorderRadius(10.f);
    hoverBg->setBg(ImageEditTheme::layoutBg);
    hoverBg->hide();
    // Button 的文字是第一个子节点；背景是后追加的，移到文字下面免得盖住字形。
    if (!card->children.empty()) card->bringToFront(card->children.front().get());
    card->onEnter.add([hoverBg](Ling::Button*) { hoverBg->show(); });
    // 深色模式选中的布局常驻背景：鼠标离开时不能收掉；浅色模式选中不留背景。
    card->onLeave.add([this, hoverBg, preset](Ling::Button*) {
        if (!(ImageEditTheme::dark && layoutIndex_ == preset)) hoverBg->hide();
    });
    layoutCardBgs_.push_back(hoverBg);
    if (hoverTip_) hoverTip_->bind(card, Lang::get(kTipKeys[preset]));

    card->onClick.add([this, preset](Ling::Button*) {
        if (!collage_) return;
        collage_->applyLayoutPreset(preset);
        layoutIndex_ = preset;
        syncCollageProps();   // 字段文案 / 默认数量跟着布局类型切
        refresh();
        });

    return card;
}

void WinImageEdit::syncCollageProps()
{
    if (!collage_ || !collageBorder_.box) return;

    syncingProps_ = true;
    collageBorder_.value = collage_->border();
    collageGap_.value = collage_->gap();
    collageRadius_.value = collage_->radius();
    syncTrackRow(collageBorder_);
    syncTrackRow(collageGap_);
    syncTrackRow(collageRadius_);

    // 选中布局组：属性区回填该组的类型与行列（改数量/类型直接作用于该组）
    int groupType = -1, groupRows = 0, groupCols = 0;
    const bool hasGroup = collage_->selectedLayoutGroupInfo(groupType, groupRows, groupCols);
    if (hasGroup) {
        layoutIndex_ = groupType;
        collage_->setLayoutType(groupType);
        collage_->setRowsCols(groupRows, groupCols);
    }
    // 自由布局且没有选中布局组：行列保持用户当前输入（不在此处强行清空）
    auto setBoxText = [](Ling::TextBox* box, const std::wstring& txt) {
        if (box && box->getText() != txt) box->setText(txt);
        };
    setBoxText(rowsBox_, collage_->rows() > 0 ? std::to_wstring(collage_->rows()) : L"");
    setBoxText(colsBox_, collage_->cols() > 0 ? std::to_wstring(collage_->cols()) : L"");
    // 字段文案随布局类型：自由=行/列，上和下=上/下，左和右=左/右
    if (rowsLabel_ && colsLabel_) {
        const wchar_t* kA = L"imageEdit.rows";
        const wchar_t* kB = L"imageEdit.cols";
        if (layoutIndex_ == 1) { kA = L"imageEdit.up"; kB = L"imageEdit.down"; }
        else if (layoutIndex_ == 2) { kA = L"imageEdit.left"; kB = L"imageEdit.right"; }
        rowsLabel_->setText(Lang::get(kA));
        colsLabel_->setText(Lang::get(kB));
    }

    // 选中已分割的容器：布局数量不可用 —— 只读，用占位符「-」表示，不置灰
    const bool splitSel = collage_->selectionIsSplitGroup();
    lastSplitSel_ = splitSel;
    auto setCountState = [splitSel](Ling::TextBox* box) {
        if (!box) return;
        box->setReadOnly(splitSel);
        box->setColor(ImageEditTheme::fg);
        if (!splitSel) return;
        box->blur();
        if (!box->getText().empty()) box->setText(L"");   // 空文本 → 显示占位符「-」
    };
    setCountState(rowsBox_);
    setCountState(colsBox_);

    syncingProps_ = false;

    for (int i = 0; i < (int)layoutCards_.size(); ++i) {
        const bool selected = (i == layoutIndex_);
        layoutCards_[i]->setColor(selected ? ImageEditTheme::fg : ImageEditTheme::layoutIdle);
        // 深色：当前选中的布局常驻图形同大的背景；浅色：选中不加深背景，只变图标色。
        // 未选中的只在悬停时由 onEnter 显示。
        if (i < (int)layoutCardBgs_.size() && layoutCardBgs_[i]) {
            if (selected && ImageEditTheme::dark) layoutCardBgs_[i]->show();
            else layoutCardBgs_[i]->hide();
        }
    }
    syncBgRows();
}

// 背景颜色行回填：底色 + 透明度都从当前文档取（无色 = 透明度 0）
void WinImageEdit::syncBgRows()
{
    if (mode_ == Mode::Collage) {
        if (!collage_) return;
        const uint32_t cur = collage_->backgroundColor();
        bgRowCollage_.color = (cur & 0xFFu) == 0 ? 0xFFFFFFFF : cur;
        bgRowCollage_.percent = alphaPercent(cur);
        updateColorRow(bgRowCollage_);
    }
    else {
        if (!merge_) return;
        const uint32_t cur = merge_->backgroundColor();
        bgRowDoc_.color = (cur & 0xFFu) == 0 ? 0xFFFFFFFF : cur;
        bgRowDoc_.percent = alphaPercent(cur);
        updateColorRow(bgRowDoc_);
    }
}

void WinImageEdit::updateLayerPanelBounds()
{
    if (!layerPanel_ || !layerView_) return;
    const float d = (dpi > 0.f) ? dpi : 1.f;
    const float hostH = canvasHost_ ? canvasHost_->h / d : 0.f;
    // 面板从工具栏下方（9+36+9=54）铺到工作区底部（留 19）
    const float panelH = std::max(60.f, hostH - 54.f - 19.f);
    layerPanel_->setSize(102.f, panelH);
    layerView_->setSize(102.f, panelH);
    setLayerScroll(layerScrollY_);
}

void WinImageEdit::setLayerPanelOpen(bool open)
{
    layerPanelOpen_ = open && collage_ != nullptr;
    layerLastScrollCell_ = -1;
    if (!layerPanel_) return;
    // 只有图标颜色表示状态；悬停背景始终一致
    if (btnLayer_) {
        const uint32_t iconColor = layerPanelOpen_ ? ImageEditTheme::accent : ImageEditTheme::floatFg;
        btnLayer_->setBg(0);
        btnLayer_->setColor(iconColor);
        btnLayer_->setHoverColor(iconColor);   // 悬停也不冲掉选中态的绿色
        btnLayer_->setHoverBg(ImageEditTheme::floatHover);
    }
    if (layerPanelOpen_) {
        updateLayerPanelBounds();   // 打开时按当前工作区高度重算面板高度
        rebuildLayers();
        layerPanel_->show();
        if (canvasHost_) canvasHost_->bringToFront(layerPanel_);   // 浮层压在画布上
    }
    else {
        layerPanel_->hide();
        // 收起时顺带清掉拖动预览
        layerPressed_ = false;
        layerDragMoved_ = false;
        layerDropSlot_ = -1;
        if (layerGhost_) layerGhost_->hide();
        if (layerCaret_) layerCaret_->hide();
    }
    refresh();
}

void WinImageEdit::updateBoardButton()
{
    if (!btnBoard_) return;
    // 只让图标变绿表示锁定，按钮底色与悬停底色都不随状态变化
    const bool locked = collage_ && collage_->layoutLocked();
    const uint32_t iconColor = locked ? ImageEditTheme::accent : ImageEditTheme::floatFg;
    btnBoard_->setBg(0);
    btnBoard_->setHoverBg(ImageEditTheme::floatHover);
    btnBoard_->setColor(iconColor);
    btnBoard_->setHoverColor(iconColor);
}

void WinImageEdit::rebuildLayers()
{
    if (!layerTrack_ || !collage_) return;
    auto units = collage_->layerUnits();
    // 双击进入某张图片的调整模式时，只高亮这一张（否则组内整格都会被当成选中）
    const int focus = collage_->imageAdjustCell();
    if (focus >= 0) {
        for (auto& u : units) {
            bool any = false;
            for (size_t k = 0; k < u.cells.size() && k < u.sel.size(); ++k) {
                u.sel[k] = (u.cells[k] == focus);
                any = any || u.sel[k];
            }
            u.anySelected = any;
        }
    }

    // 先按「单位 + 展开状态」算出要显示的行
    std::vector<LayerRow> rows;
    // 每个单位对应的行范围（整组选中时画一个外框用）
    std::vector<std::pair<int, int>> unitRange(units.size(), { -1, -1 });
    std::vector<bool> unitAll(units.size(), false);
    float y = 0.f;
    for (size_t ui = 0; ui < units.size(); ++ui) {
        const auto& u = units[ui];
        // 组内全部格都被选中 → 整块描一个外框，而不是逐格描边
        bool allSel = !u.cells.empty();
        for (bool s : u.sel) if (!s) { allSel = false; break; }
        unitAll[ui] = allSel;
        // 多格布局组 / 分割组聚成一组；单格（含 1×1 布局）仍按普通容器显示
        const bool grouped = (u.cells.size() > 1 && (u.kind == 1 || u.kind == 2));
        if (!grouped) {
            // 单个容器：84×55，上下间距 9
            y += 9.f;
            LayerRow r;
            r.cell = u.cells.empty() ? -1 : u.cells.front();
            r.unit = (int)ui;
            r.empty = !u.hasImage;
            r.selected = u.anySelected;
            if (!u.paths.empty()) r.path = u.paths.front();
            r.y = y;
            r.h = 55.f;
            unitRange[ui] = { (int)rows.size(), (int)rows.size() };
            rows.push_back(std::move(r));
            y += 55.f;
            continue;
        }
        // 布局组 / 分割组：标题行 84×24（卡片比标题行上移 2）
        // 只要是多格（被布局/分割切割过）就可以展开，和有没有图片无关
        const bool expanded =
            std::find(layerExpanded_.begin(), layerExpanded_.end(), u.group) != layerExpanded_.end();
        // 卡片顶 = 标题行 − 2，这里补到 11 让卡片之间（含列表顶部）都是 9
        y += 11.f;
        LayerRow h;
        h.cell = u.cells.front();
        h.group = u.group;
        h.unit = (int)ui;
        h.kind = u.kind;
        h.layoutType = u.layoutType;
        h.header = true;
        h.empty = !u.hasImage;
        h.selected = u.anySelected;
        h.unitAll = allSel;
        h.chevron = true;
        h.expanded = expanded;
        h.y = y;
        h.h = 24.f;
        unitRange[ui].first = (int)rows.size();
        unitRange[ui].second = (int)rows.size();
        rows.push_back(std::move(h));
        y += 24.f;
        if (expanded) {
            for (size_t k = 0; k < u.cells.size(); ++k) {
                // 标题行盒比文字高 4：首张子图前只留 4，让「文字 → 子图」视觉上也是 8
                y += (k == 0) ? 4.f : 8.f;
                LayerRow r;
                r.cell = u.cells[k];
                r.group = u.group;
                r.unit = (int)ui;
                r.selected = k < u.sel.size() ? u.sel[k] : false;
                r.unitAll = allSel;
                r.path = k < u.paths.size() ? u.paths[k] : std::wstring{};
                r.empty = r.path.empty();
                r.y = y;
                r.h = 50.f;
                unitRange[ui].second = (int)rows.size();
                rows.push_back(std::move(r));
                y += 50.f;
            }
        }
        // 组内底部留 8，和标题/子图之间的间距保持一致
        y += 8.f;
    }
    // 结构签名：行数/位置/图片/展开状态一样时只更新选中描边，不重建节点
    // （拖动/缩放容器时面板会每帧刷新，重建节点会表现为一直闪烁）
    std::vector<std::wstring> sig;
    sig.reserve(rows.size());
    for (const auto& r : rows) {
        sig.push_back(std::to_wstring(r.cell) + L"|" + std::to_wstring(r.group) + L"|"
            + std::to_wstring((int)r.header) + L"|" + std::to_wstring((int)r.expanded) + L"|"
            + std::to_wstring((int)std::lround(r.y * 10.f)) + L"|" + r.path);
    }
    const bool sameStruct = (sig == layerSig_) && (layerRowNodes_.size() == rows.size());
    layerRows_ = std::move(rows);
    layerUnitAll_ = unitAll;
    layerContentH_ = layerRows_.empty() ? 0.f : (y + 9.f);
    layerTrack_->setHeight(std::max(1.f, layerContentH_));
    if (sameStruct) {
        applyLayerStyles();
        return;
    }
    layerSig_ = std::move(sig);

    // 重建节点
    layerTrack_->removeAllChildren();
    layerRowNodes_.clear();
    layerPlusNodes_.clear();
    layerHoverPlus_ = -1;
    layerUnitBoxes_.assign(units.size(), nullptr);
    layerPressed_ = false;
    layerDragMoved_ = false;
    layerDropSlot_ = -1;
    // 分组（自由布局/分割）：一个小卡片（标题 + 子图）包在一个大卡片里，子图不单独成卡
    Ling::Node* groupBox = nullptr;
    int curUnit = -1;
    float groupTop = 0.f;
    for (const auto& r : layerRows_) {
        layerPlusNodes_.push_back(nullptr);   // 与行一一对应（空的「+」热区稍后填）
        Ling::Node* parent = layerTrack_;
        float topOff = 0.f;
        if (r.group >= 0 && r.unit >= 0 && r.unit < (int)unitRange.size()) {
            if (r.unit != curUnit || !groupBox) {
                curUnit = r.unit;
                const auto rng = unitRange[r.unit];
                const auto& first = layerRows_[rng.first];
                const auto& last = layerRows_[rng.second];
                // 标题统一上移 2：文字距卡片顶约 6（2 + 行内居中留白 4）
                const bool collapsed = (rng.first == rng.second);
                groupTop = first.y - 2.f;
                const float hgt = collapsed ? 30.f
                    : std::max(30.f, (last.y + last.h + 8.f) - groupTop);
                groupBox = layerTrack_->makeChild<Ling::Node>();
                groupBox->setPositionType(Ling::Position::Absolute);
                groupBox->setPosition(Ling::Edge::Left, 9.f);
                groupBox->setPosition(Ling::Edge::Top, groupTop);
                groupBox->setSize(84.f, hgt);
                groupBox->setBg(ImageEditTheme::floatCard);
                groupBox->setBorderRadius(5.f);
                // 整组全部选中：大卡片描边变绿；只选中其中一张图时保持常态
                const bool allSel = unitAll[r.unit];
                groupBox->setBorder(allSel ? 2.f : 1.f,
                    allSel ? ImageEditTheme::accent : ImageEditTheme::cardLine);
                if (r.unit < (int)layerUnitBoxes_.size()) layerUnitBoxes_[r.unit] = groupBox;
            }
            parent = groupBox;
            topOff = groupTop;
        }
        auto* node = parent->makeChild<Ling::Node>();
        node->setPositionType(Ling::Position::Absolute);
        node->setPosition(Ling::Edge::Top, r.y - topOff);
        node->setPosition(Ling::Edge::Left, r.header ? 0.f : (r.group >= 0 ? 8.f : 9.f));
        node->setSize(r.header ? 84.f : (r.group >= 0 ? 68.f : 84.f), r.h);
        node->setFlexDirection(Ling::FlexDirection::Row);
        node->setAlignItems(Ling::Align::Center);

        if (r.header) {
            // 标题：文字 + 下拉，不单独铺底色（底色在外层大卡片上）
            node->setBg(0);
            node->setJustifyContent(Ling::Justify::SpaceBetween);
            node->setPadding(8.f, 0.f, 8.f, 0.f);
            auto* title = node->makeChild<Ling::Label>();
            const wchar_t* key = (r.kind == 1 && r.layoutType == 1) ? L"imageEdit.layoutTopBottom"
                : (r.kind == 1 && r.layoutType == 2) ? L"imageEdit.layoutLeftRight"
                : L"imageEdit.layoutFree";
            title->setText(Lang::get(key));
            title->setFontSize(12.f);
            title->setColor(ImageEditTheme::fgMuted);
            if (r.chevron) {
                auto* arrow = node->makeChild<LayerArrowLabel>();
                arrow->flipped = r.expanded;   // 与设置页一致：同一个下拉字形，展开时垂直镜像
                arrow->setText(Icon::Dropdown);
                arrow->setFontFamily(Icon::Family);
                arrow->setFontSize(12.f);
                arrow->setColor(ImageEditTheme::fgMuted);
            }
        }
        else {
            // 卡片：与改版前一致，用画布同色的暗底 + 一圈描边；圆角与图层栏同心
            node->setBg(r.group >= 0 ? ImageEditTheme::floatCardInner : ImageEditTheme::floatCard);
            node->setBorderRadius(5.f);
            // 单张图片被选中时只描这一张；组内卡片常态不描边（描边只在外层大卡片上）
            const bool mark = r.selected && !r.unitAll;
            const bool inner = (r.group >= 0);
            node->setBorder(mark ? 2.f : (inner ? 0.f : 1.f),
                mark ? ImageEditTheme::accent : ImageEditTheme::cardLine);
            node->setJustifyContent(Ling::Justify::Center);
            if (!r.empty) {
                auto* img = node->makeChild<Ling::ImageBox>();
                img->setSize(r.group >= 0 ? 64.f : 80.f, r.group >= 0 ? 46.f : 51.f);
                img->setBorderRadius(5.f);
                img->loadImg(r.path, img->w, img->h);
            }
            else {
                // 空容器：图标字库的「加号」，28×28 圆形热区（悬停出现圆形底色）
                const float cardW = r.group >= 0 ? 68.f : 84.f;
                auto* box = node->makeChild<Ling::Node>();
                box->setPositionType(Ling::Position::Absolute);
                box->setPosition(Ling::Edge::Left, (cardW - 28.f) * 0.5f);
                box->setPosition(Ling::Edge::Top, (r.h - 28.f) * 0.5f);
                box->setSize(28.f, 28.f);
                box->setBg(0);
                box->setBorderRadius(14.f);   // 圆形
                box->setFlexDirection(Ling::FlexDirection::Row);
                box->setJustifyContent(Ling::Justify::Center);
                box->setAlignItems(Ling::Align::Center);
                auto* plus = box->makeChild<Ling::Label>();
                plus->setText(Icon::Add);
                plus->setFontFamily(Icon::Family);
                plus->setFontSize(16.f);
                plus->setColor(ImageEditTheme::fgMuted);
                layerPlusNodes_.back() = box;
            }
        }
        layerRowNodes_.push_back(node);
    }
    setLayerScroll(layerScrollY_);
}

void WinImageEdit::applyLayerStyles()
{
    // 只改描边：卡片选中 / 整组选中（大卡片描边）
    for (size_t i = 0; i < layerRows_.size() && i < layerRowNodes_.size(); ++i) {
        if (layerRows_[i].header) continue;
        auto* node = layerRowNodes_[i];
        if (!node) continue;
        const bool mark = layerRows_[i].selected && !layerRows_[i].unitAll;
        const bool inner = (layerRows_[i].group >= 0);
        node->setBorder(mark ? 2.f : (inner ? 0.f : 1.f),
            mark ? ImageEditTheme::accent : ImageEditTheme::cardLine);
    }
    for (size_t ui = 0; ui < layerUnitBoxes_.size() && ui < layerUnitAll_.size(); ++ui) {
        auto* box = layerUnitBoxes_[ui];
        if (!box) continue;
        const bool all = layerUnitAll_[ui];
        box->setBorder(all ? 2.f : 1.f,
            all ? ImageEditTheme::accent : ImageEditTheme::cardLine);
    }
}

void WinImageEdit::updateLayerSelection()
{
    if (!collage_ || !layerPanelOpen_) return;
    // 选中工作区里的容器/图片时：展开所属组并滚动定位到对应行
    // 图片调整模式下定位到当前那张图，而不是组内第一格
    const auto sel = collage_->selectedCellIndices();
    const int focus = collage_->imageAdjustCell();
    const int target = (focus >= 0) ? focus : (sel.empty() ? -1 : sel.front());
    if (target >= 0) {
        // 图片调整模式（双击某张图）才展开所属组并定位；
        // 单击选中容器/分割组时不默认展开
        if (focus >= 0) {
            const auto units = collage_->layerUnits();
            for (const auto& u : units) {
                if (u.group < 0) continue;
                if (std::find(u.cells.begin(), u.cells.end(), target) == u.cells.end()) continue;
                if (std::find(layerExpanded_.begin(), layerExpanded_.end(), u.group)
                    == layerExpanded_.end()) {
                    layerExpanded_.push_back(u.group);
                }
                break;
            }
        }
    }
    rebuildLayers();
    // 同一个格子只在首次选中时滚动定位，避免拖动时每帧滚动造成抖动
    if (target >= 0 && target != layerLastScrollCell_) {
        layerLastScrollCell_ = target;
        ensureLayerVisible(target);
    }
}

void WinImageEdit::toggleLayerGroup(int group)
{
    auto it = std::find(layerExpanded_.begin(), layerExpanded_.end(), group);
    if (it != layerExpanded_.end()) layerExpanded_.erase(it);
    else layerExpanded_.push_back(group);
    rebuildLayers();
    refresh();
}

void WinImageEdit::ensureLayerVisible(int cell)
{
    if (!layerView_) return;
    const float d = (dpi > 0.f) ? dpi : 1.f;
    const float viewH = layerView_->h / d;
    for (const auto& r : layerRows_) {
        if (r.cell != cell) continue;
        if (r.y < layerScrollY_ + 9.f) setLayerScroll(r.y - 9.f);
        else if (r.y + r.h > layerScrollY_ + viewH - 9.f) setLayerScroll(r.y + r.h - viewH + 9.f);
        break;
    }
}

float WinImageEdit::layerMaxScroll() const
{
    if (!layerView_) return 0.f;
    const float d = (dpi > 0.f) ? dpi : 1.f;
    return std::max(0.f, layerContentH_ - layerView_->h / d);
}

void WinImageEdit::setLayerScroll(float y)
{
    if (!layerTrack_) return;
    const float clamped = std::clamp(y, 0.f, layerMaxScroll());
    if (std::fabs(clamped - layerScrollY_) < 0.01f) return;
    layerScrollY_ = clamped;
    layerTrack_->setPosition(Ling::Edge::Top, -layerScrollY_);
    refresh();
}

int WinImageEdit::layerIndexAt(POINT pos) const
{
    if (!layerPanelOpen_ || !layerView_ || !layerView_->visual.IsVisible()) return -1;
    if (!layerView_->isPosIn(pos)) return -1;
    const float d = (dpi > 0.f) ? dpi : 1.f;
    const float ly = ((float)pos.y - layerView_->y) / d + layerScrollY_;
    for (int i = 0; i < (int)layerRows_.size(); ++i) {
        const auto& r = layerRows_[i];
        if (ly >= r.y && ly <= r.y + r.h) return i;
    }
    return -1;
}

int WinImageEdit::layerPlusIndexAt(POINT pos) const
{
    const int idx = layerIndexAt(pos);
    if (idx < 0 || idx >= (int)layerPlusNodes_.size()) return -1;
    if (!layerRows_[idx].empty || layerRows_[idx].header) return -1;
    auto* node = layerPlusNodes_[idx];
    if (!node || !node->visual.IsVisible()) return -1;
    return node->isPosIn(pos) ? idx : -1;
}

void WinImageEdit::setLayerPlusHover(int index)
{
    if (index == layerHoverPlus_) return;
    auto setHover = [this](int idx, bool on) {
        if (idx < 0 || idx >= (int)layerPlusNodes_.size()) return;
        auto* box = layerPlusNodes_[idx];
        if (!box) return;
        box->setBg(on ? ImageEditTheme::floatHover : 0u);   // 圆形悬停底色
        };
    setHover(layerHoverPlus_, false);
    layerHoverPlus_ = index;
    setHover(layerHoverPlus_, true);
    refresh();
}

void WinImageEdit::onLayerMouseDown(POINT pos, bool right)
{
    layerPressed_ = false;
    layerDragMoved_ = false;
    layerDropSlot_ = -1;
    setLayerPlusHover(-1);
    if (layerGhost_) layerGhost_->hide();
    if (layerCaret_) layerCaret_->hide();
    if (right || !layerPanelOpen_ || !collage_) return;
    // 字体下拉展开时，被它盖住的图层栏不响应按下（否则会顺手选中一张图）
    if (annot_ && annot_->toolSub && annot_->toolSub->embedFontPopupOpen()) return;
    const int idx = layerIndexAt(pos);
    if (idx < 0) return;
    layerPressed_ = true;
    layerPressIndex_ = idx;
    layerPressPos_ = pos;
}

void WinImageEdit::onLayerMouseMove(POINT pos)
{
    if (!layerPressed_) {
        // 没在拖动：只处理「+」的悬停背景
        setLayerPlusHover(layerPlusIndexAt(pos));
        return;
    }
    setLayerPlusHover(-1);
    const float d = (dpi > 0.f) ? dpi : 1.f;
    const int dx = std::abs(pos.x - layerPressPos_.x);
    const int dy = std::abs(pos.y - layerPressPos_.y);
    if (!layerDragMoved_ && std::max(dx, dy) < (int)(4.f * d)) return;   // 未超过阈值按点击处理
    const bool firstMove = !layerDragMoved_;
    layerDragMoved_ = true;
    if (!layerPanel_ || !layerView_ || !layerGhost_ || !layerCaret_) return;
    if (layerPressIndex_ < 0 || layerPressIndex_ >= (int)layerRows_.size()) return;

    // 跟手预览：半透明卡片贴在鼠标上（与合并文档的拖拽手感一致）
    if (firstMove) {
        const auto& pressedRow = layerRows_[layerPressIndex_];
        layerGhost_->setSize(pressedRow.header ? 84.f : (pressedRow.group >= 0 ? 68.f : 84.f), pressedRow.h);
        if (layerGhostImg_) {
            if (!pressedRow.empty && !pressedRow.header) {
                layerGhostImg_->setSize(pressedRow.group >= 0 ? 64.f : 80.f,
                    pressedRow.group >= 0 ? 46.f : 51.f);
                layerGhostImg_->loadImg(pressedRow.path, layerGhostImg_->w, layerGhostImg_->h);
                layerGhostImg_->show();
            }
            else {
                layerGhostImg_->hide();
            }
        }
        layerGhost_->show();
        if (canvasHost_) canvasHost_->bringToFront(layerPanel_);
        if (canvasHost_) canvasHost_->bringToFront(layerGhost_);
        layerPanel_->bringToFront(layerCaret_);
    }
    // 预览跟着鼠标走：坐标都在画布父节点里算，物理像素统一除 dpi 转逻辑像素
    if (canvasHost_) {
        const float gx = ((float)pos.x - canvasHost_->x) / d - layerGhost_->w / d * 0.5f;
        const float gy = ((float)pos.y - canvasHost_->y) / d - layerGhost_->h / d * 0.5f;
        layerGhost_->setPosition(Ling::Edge::Left, gx);
        layerGhost_->setPosition(Ling::Edge::Top, gy);
    }

    // 插入位置：按指针落在哪一行的一半来算（行数 = 放到最后）
    const float contentY = ((float)pos.y - layerView_->y) / d + layerScrollY_;
    int slot = (int)layerRows_.size();
    for (int i = 0; i < (int)layerRows_.size(); ++i) {
        const auto& r = layerRows_[i];
        if (contentY < r.y + r.h * 0.5f) { slot = i; break; }
    }
    if (slot != layerDropSlot_ || firstMove) {
        layerDropSlot_ = slot;
        float caretY = 4.f;
        if (slot < (int)layerRows_.size()) caretY = layerRows_[slot].y - 4.f;
        else if (!layerRows_.empty())
            caretY = layerRows_.back().y + layerRows_.back().h + 4.f;
        layerCaret_->setPosition(Ling::Edge::Top, std::max(0.f, caretY - layerScrollY_));
        layerCaret_->show();
    }
    refresh();   // 每帧刷新，保证预览跟手不卡顿
}

void WinImageEdit::onLayerMouseUp(POINT pos, bool right)
{
    if (!layerPressed_) {
        layerDragMoved_ = false;
        layerDropSlot_ = -1;
        if (layerGhost_) layerGhost_->hide();
        if (layerCaret_) layerCaret_->hide();
        return;
    }
    layerPressed_ = false;
    const int pressIdx = layerPressIndex_;
    const bool dragged = layerDragMoved_;
    const int slot = layerDropSlot_;
    layerDragMoved_ = false;
    layerDropSlot_ = -1;
    if (layerGhost_) layerGhost_->hide();
    if (layerCaret_) layerCaret_->hide();
    if (right || !collage_) return;
    if (pressIdx < 0 || pressIdx >= (int)layerRows_.size()) return;
    const LayerRow pressed = layerRows_[pressIdx];
    const int dropIdx = layerIndexAt(pos);

    if (dragged) {
        // 拖动：按插入光标位置把整组/单格插到对应行的上方（slot 到最后 = 放最底层）
        auto sameUnit = [&](const LayerRow& r) {
            if (pressed.group < 0) return r.cell == pressed.cell;
            return r.group == pressed.group;
        };
        int beforeCell = -1;
        for (int i = (slot < 0 ? 0 : slot); i < (int)layerRows_.size(); ++i) {
            if (!sameUnit(layerRows_[i])) { beforeCell = layerRows_[i].cell; break; }
        }
        collage_->moveLayerBefore(pressed.cell, beforeCell);
        rebuildLayers();
        refresh();
        return;
    }
    // 未拖动 = 单击：必须仍落在同一行上
    if (dropIdx != pressIdx) return;
    // 组标题：展开/收起（没有图片时没有下拉，点击只选中该组）
    if (pressed.header) {
        if (pressed.chevron) {
            toggleLayerGroup(pressed.group);
            return;
        }
        collage_->selectCell(pressed.cell);
        return;
    }
    const int cell = pressed.cell;
    // 空容器：点在中间的「+」上才选图片，点其它地方是选中
    if (pressed.empty) {
        if (layerPlusIndexAt(pos) == pressIdx) {
            collage_->replaceCellImage(cell);
            return;
        }
        collage_->selectCell(cell);
        return;
    }
    // 双击 = 替换图片；单击 = 选中
    const DWORD now = GetTickCount();
    const bool dbl = lastLayerClickCell_ == cell
        && (now - lastLayerClickTick_) < GetDoubleClickTime();
    lastLayerClickCell_ = cell;
    lastLayerClickTick_ = now;
    if (dbl) {
        lastLayerClickCell_ = -1;
        collage_->replaceCellImage(cell);
        return;
    }
    collage_->selectCell(cell);
}

void WinImageEdit::updateCapsule()
{
    // 顶部胶囊只是早期示意，不再显示
    if (topCapsule_) topCapsule_->hide();
}

void WinImageEdit::updateHistoryButtons()
{
    // 撤销 / 重置的置灰统一在 applyToolColors 里算（见那里注释）：
    // 这里只触发一次重刷，避免两处各写一套判断、切工具时又把置灰刷掉。
    if (mode_ != Mode::Collage || !collage_) return;
    applyToolColors();
}

void WinImageEdit::buildDocProps()
{
    docProps_ = rightTrack_->makeChild<Ling::Node>();
    docProps_->setPositionType(Ling::Position::Absolute);
    docProps_->setPosition(Ling::Edge::Left, 0.f);
    docProps_->setPosition(Ling::Edge::Top, 0.f);
    docProps_->setSize(206.f, 734.f);
    docProps_->hide();

    // 外边框（整行滑轨）；分割线与上下元素之间 14
    addDivider(docProps_, 114.f);
    buildTrackRow(docProps_, Lang::get(L"imageEdit.border"), 128.f, 0.f, 400.f, docBorder_,
        [this](float v) {
            if (merge_) merge_->setBorder(v);
            refresh();
            });
    addDivider(docProps_, 170.f);

    // 「背景色」标题 + 颜色行
    auto* bgTitle = docProps_->makeChild<Ling::Label>();
    bgTitle->setPositionType(Ling::Position::Absolute);
    bgTitle->setPosition(Ling::Edge::Left, 1.f);
    bgTitle->setPosition(Ling::Edge::Top, 184.f);
    bgTitle->setSize(202.f, 16.f);
    bgTitle->setText(Lang::get(L"imageEdit.background"));
    bgTitle->setFontSize(12.f);
    bgTitle->setColor(ImageEditTheme::sideLabel);

    auto bgApply = [this](uint32_t rgba, int percent) {
        if (!merge_) return;
        merge_->setBackgroundColor(withAlpha(rgba, percent));
        refresh();
        };
    buildColorRow(docProps_, 210.f, bgRowDoc_, bgApply);
    addDivider(docProps_, 252.f);

    // 输出质量（1..100，默认 100）：导出页面图片的编码质量，放在文件格式上方
    buildTrackRow(docProps_, Lang::get(L"imageEdit.outputQuality"), 266.f, 1.f, 100.f, docQuality_,
        [this](float v) { outputQuality_ = (int)std::lround(v); }, L"%");
    addDivider(docProps_, 308.f);

    // 「文件格式」标题 + 卡片：上排 PDF / PPTX，下排 PNG / WEBP / JPG / ICON
    auto* formatLabel = docProps_->makeChild<Ling::Label>();
    formatLabel->setPositionType(Ling::Position::Absolute);
    formatLabel->setPosition(Ling::Edge::Left, 1.f);
    formatLabel->setPosition(Ling::Edge::Top, 322.f);
    formatLabel->setSize(202.f, 16.f);
    formatLabel->setText(Lang::get(L"imageEdit.fileFormat"));
    formatLabel->setFontSize(12.f);
    formatLabel->setColor(ImageEditTheme::sideLabel);

    auto* formatGrid = docProps_->makeChild<Ling::Node>();
    formatGrid->setPositionType(Ling::Position::Absolute);
    formatGrid->setPosition(Ling::Edge::Left, 1.f);
    formatGrid->setPosition(Ling::Edge::Top, 348.f);
    formatGrid->setSize(202.f, 95.f);

    auto addFormatCard = [this, formatGrid](DocOut out, int col, int row) {
        auto* card = formatGrid->makeChild<Ling::Button>();
        card->setPositionType(Ling::Position::Absolute);
        card->setPosition(Ling::Edge::Left, (float)col * 53.f);   // 卡宽 43 + 间距 10
        card->setPosition(Ling::Edge::Top, (float)row * 52.f);   // 卡高 43 + 行距 9
        card->setSize(43.f, 43.f);
        card->setBorderRadius(9.f);
        card->setText(docOutText(static_cast<int>(out)));
        card->setFontSize(11.f);
        card->setAlignItems(Ling::Align::Center);
        card->setJustifyContent(Ling::Justify::Center);
        card->onClick.add([this, out](Ling::Button*) { setDocOut(out); });
        formatCards_.push_back({ out, card });
    };
    addFormatCard(DocOut::Pdf, 0, 0);
    addFormatCard(DocOut::Pptx, 1, 0);
    addFormatCard(DocOut::Png, 0, 1);
    addFormatCard(DocOut::Webp, 1, 1);
    addFormatCard(DocOut::Jpg, 2, 1);
    addFormatCard(DocOut::Icon, 3, 1);

    if (merge_) merge_->setFormat(0);
    updateDocFormatText();
    syncDocProps();
}

void WinImageEdit::setDocOut(DocOut out)
{
    docOut_ = out;
    // 只有 PDF / PPTX 需要把"文档导出形态"下发给合并内容；图片格式按页渲染即可
    if (merge_ && (out == DocOut::Pdf || out == DocOut::Pptx))
        merge_->setFormat(out == DocOut::Pptx ? 1 : 0);
    updateDocFormatText();
    refresh();
}

void WinImageEdit::updateDocFormatText()
{
    // 选中卡：常驻亮底 + 品牌绿文字（与右栏其它开关同一套逻辑）；未选中为常规卡片底
    for (auto& c : formatCards_) {
        if (!c.btn) continue;
        const bool on = (c.out == docOut_);
        c.btn->setBg(on ? ImageEditTheme::pillBg : ImageEditTheme::trackBg);
        c.btn->setHoverBg(on ? ImageEditTheme::pillBg : ImageEditTheme::hoverSubtle);
        c.btn->setColor(on ? ImageEditTheme::accent : ImageEditTheme::fg);
        c.btn->setHoverColor(on ? ImageEditTheme::accent : ImageEditTheme::fg);
    }
}

void WinImageEdit::syncDocProps()
{
    if (!merge_) return;
    syncingProps_ = true;
    docBorder_.value = (float)std::lround(merge_->border());
    syncTrackRow(docBorder_);
    docQuality_.value = (float)outputQuality_;
    syncTrackRow(docQuality_);
    syncingProps_ = false;
    updateDocFormatText();
    syncBgRows();
}

// ---------------------------------------------------------------- 模式

void WinImageEdit::setMode(Mode m)
{
    if (m == mode_) return;
    if (hasContent()) {
        SettingUi::ConfirmDialog::ask(this, Lang::get(L"imageEdit.switchMode"),
            [this, m](bool ok) {
                if (ok) switchModeDeferred(m);
            });
        return;
    }
    switchModeDeferred(m);
}

void WinImageEdit::switchModeDeferred(Mode m)
{
    closeColorPicker();
    if (auto* app = Ling::App::get()) {
        app->dq.TryEnqueue([this, m]() {
            // 排队期间窗口可能已关闭（对象被延迟 reset）
            if (s_instance != this) return;
            if (m == mode_) return;
            mode_ = m;
            rebuildForMode();
            });
        return;
    }
    // 无调度队列时兜底
    if (m == mode_) return;
    mode_ = m;
    rebuildForMode();
}

void WinImageEdit::applyPinAwareTopmost(bool active)
{
    if (!hwnd) return;
    // 贴图是 WS_EX_TOPMOST；普通窗口永远压在它下面。贴图导入的编辑会话在激活时
    // 临时升到置顶组最前，切到别的窗口/应用就退回普通层，避免一直压着别的软件。
    const bool onTop = keepAbovePins_ && active;
    SetWindowPos(hwnd, onTop ? HWND_TOPMOST : HWND_NOTOPMOST,
        0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    // 标注属性栏是编辑器的 owned 浮动窗，必须跟着进/出置顶组，否则会被编辑器盖住
    if (annot_ && annot_->toolSub) annot_->toolSub->setTopmost(onTop);
}

bool WinImageEdit::pinAwareTopmostActive() const
{
    return keepAbovePins_ && hwnd && GetActiveWindow() == hwnd;
}

void WinImageEdit::openImage(const std::wstring& path)
{
    if (path.empty()) return;
    // 普通导入（插件/设置页）不需要压住贴图；上一次贴图导入的置顶状态在这里复位
    if (keepAbovePins_) {
        keepAbovePins_ = false;
        applyPinAwareTopmost(false);
    }
    if (mode_ != Mode::Collage) {
        mode_ = Mode::Collage;
        rebuildForMode();
    }
    if (!collage_) return;
    // 新导入一张图 = 新文档：上一份标注不能留在画板上
    if (annot_) {
        annot_->clearAllShapesNow();
        annot_->clearImportedContent();
    }
    collage_->clear();
    RECT rc{};
    GetClientRect(hwnd, &rc);
    onFilesDropped({ path }, POINT{ (rc.right - rc.left) / 2, (rc.bottom - rc.top) / 2 });
}

void WinImageEdit::importImageWithShapes(const std::wstring& path,
    std::vector<std::unique_ptr<ShapeBase>> shapes, int width, int height,
    const D2D1_RECT_F* contentRect, float contentCornerRadius)
{
    openImage(path);
    // 从贴图进来的编辑：让编辑器盖住置顶贴图，否则贴图会一直挡在编辑区域上面。
    // 只有确实拿到前台才升置顶；没抢到前台就等下一次 WM_ACTIVATE，
    // 否则窗口被系统拒绝激活时会一直压着别的软件。
    keepAbovePins_ = true;
    applyPinAwareTopmost(pinAwareTopmostActive());
    if (!collage_ || !annot_) return;
    const D2D1_RECT_F imgRect = collage_->lastImageArtRect();
    if (imgRect.right <= imgRect.left || imgRect.bottom <= imgRect.top) return;
    const float sx = width > 0 ? (imgRect.right - imgRect.left) / (float)width : 1.f;
    const float sy = height > 0 ? (imgRect.bottom - imgRect.top) / (float)height : 1.f;
    // 图片按原比例放进容器：两轴倍率应当一致，取较小值兜底
    const float scale = (std::min)(sx, sy);
    // 导入底图保留贴图已烘焙的圆角/阴影；标注坐标按整图缩放平移，
    // 另把真实内容矩形映射到画板坐标，水印仍只在其中铺排与裁剪。
    if (contentRect && contentRect->right > contentRect->left && contentRect->bottom > contentRect->top) {
        annot_->setImportedContent(D2D1::RectF(
            imgRect.left + contentRect->left * scale,
            imgRect.top + contentRect->top * scale,
            imgRect.left + contentRect->right * scale,
            imgRect.top + contentRect->bottom * scale), contentCornerRadius * scale);
    }
    annot_->adoptShapes(std::move(shapes), imgRect, scale);
    updateEmptyState();
    refresh();
}

void WinImageEdit::rebuildForMode()
{
    if (!canvasHost_) return;
    closeColorPicker();   // 换页面前收起取色板（属性栏内容会重建）

    // 换页面前先收起标注工具与属性栏（拼图节点即将被销毁）
    if (annot_) {
        annot_->deactivateTool();
        // 页面重建等于换文档：旧画布上的标注一并清掉（拼图内容本来就随页面销毁）
        annot_->clearAllShapesNow();
    }

    // 先摘掉旧页面（removeChild 会立即销毁节点，析构里会移除事件令牌）
    if (collage_) { auto* old = collage_; collage_ = nullptr; canvasHost_->removeChild(old); }
    if (merge_) { auto* old = merge_; merge_ = nullptr; canvasHost_->removeChild(old); }

    auto onSelection = [this]() {
        updateEmptyState();
        updateSizeRow();
        updateCapsule();
        updateLayerSelection();
        updateHistoryButtons();
        updateToolAvailability();   // 多选/布局组时分割工具置灰
        // 选中布局组时属性区回填该组的类型/行列（只在组信息变化时同步，避免拖动时每帧重排）
        int gt = -1, gr = 0, gc = 0;
        const int key = (collage_ && collage_->selectedLayoutGroupInfo(gt, gr, gc))
            ? (gt * 100 + gr * 10 + gc) : -1;
        if (key != lastGroupKey_) {
            // 从「选中布局组」切换到没有组：行列回到自由布局默认 1×1
            if (lastGroupKey_ >= 0 && key < 0 && collage_ && collage_->layoutType() == 0)
                collage_->setRowsCols(1, 1);
            lastGroupKey_ = key;
            syncCollageProps();
        }
        // 选中/取消分割组时也要刷新属性区：行列输入框要在「-」与正常数值间切换
        const bool splitSel = collage_ && collage_->selectionIsSplitGroup();
        if (splitSel != lastSplitSel_) {
            lastSplitSel_ = splitSel;
            syncCollageProps();
        }
        refresh();
        };
    auto onContent = [this]() {
        // 连续撤销/重做期间先记脏，等整批走完统一刷新一次（见 flushHistorySteps）
        if (historyBatching_) {
            collageContentDirty_ = true;
            return;
        }
        onCollageContentChanged();
        };

    if (mode_ == Mode::Collage) {
        collage_ = canvasHost_->makeChild<ImageEditCollage>();
        collage_->setPositionType(Ling::Position::Absolute);
        collage_->setPosition(Ling::Edge::Left, 0.f);
        collage_->setPosition(Ling::Edge::Top, 0.f);
        collage_->setWidthPercent(100.f);
        collage_->setHeightPercent(100.f);
        collage_->onSelectionChanged = onSelection;
        collage_->setAspectLocked(aspectLocked_);   // 重建画布后沿用右栏「尺寸」锁
        collage_->onContentChanged = onContent;
        collage_->onZoomChanged = [this]() { refresh(); };
        collage_->onLiveSize = [this](int lw, int lh, bool live) {
            liveSizeValid_ = live;
            if (live) { liveSizeW_ = lw; liveSizeH_ = lh; }
            updateSizeRow();
            };
        collage_->onRequestExitTool = [this]() {
            if (activeTool_ >= 0) setActiveTool(activeTool_);   // 右键最后一层：收起工具/属性栏
            };
        // 标注宿主：输入转发 + 标注坐标系（空画布时画板为 0）
        collage_->setAnnotHost(annot_.get());
        // 恢复当前选中的布局类型与默认数量（无选中时只作为拖拽初始属性）
        collage_->applyLayoutPreset(layoutIndex_);
        // 点击落在浮动工具栏 / 图层面板 / 胶囊上时，画布应忽略同一次广播
        collage_->uiHitTest = [this](POINT p) {
            const bool onToolbar = toolbar_ && toolbar_->visual.IsVisible() && toolbar_->isPosIn(p);
            const bool onCapsule = topCapsule_ && topCapsule_->visual.IsVisible() && topCapsule_->isPosIn(p);
            const bool onBar = canvasBar_ && canvasBar_->visual.IsVisible() && canvasBar_->isPosIn(p);
            const bool onLayers = layerPanelOpen_ && layerPanel_ && layerPanel_->visual.IsVisible()
                && layerPanel_->isPosIn(p);
            return onToolbar || onCapsule || onBar || onLayers || colorPickerHit(p);
            };
    }
    else {
        merge_ = canvasHost_->makeChild<ImageEditMerge>();
        merge_->setPositionType(Ling::Position::Absolute);
        merge_->setPosition(Ling::Edge::Left, 0.f);
        merge_->setPosition(Ling::Edge::Top, 0.f);
        merge_->setWidthPercent(100.f);
        merge_->setHeightPercent(100.f);
        merge_->onChanged = onContent;
        // 内嵌取色板压在卡片区上时，卡片不再响应鼠标
        merge_->inputBlocked = [this](POINT p) { return colorPickerHit(p); };
    }

    // 画布页面是后挂上去的（在视觉树最上层），把工具栏/胶囊/空态提示重新盖回它上面
    if (emptyRow_) canvasHost_->bringToFront(emptyRow_);
    if (toolbarRail_) canvasHost_->bringToFront(toolbarRail_);
    if (topCapsule_) canvasHost_->bringToFront(topCapsule_);
    if (canvasBar_) canvasHost_->bringToFront(canvasBar_);
    if (layerPanelOpen_ && layerPanel_) canvasHost_->bringToFront(layerPanel_);

    // 新页面没有选中工具：图标恢复常态色（分割可用性按当前选中重新判断）
    activeTool_ = -1;
    splitAvailable_ = (mode_ == Mode::Collage && collage_) ? collage_->canSplitSelection() : true;
    applyToolColors();

    // 新页面的状态回填到图层栏 / 属性区 / 历史按钮
    rebuildLayers();
    updateBoardButton();
    syncCollageProps();
    syncDocProps();
    updateHistoryButtons();
    syncAnnotContent();

    applyModeUi();
    updateEmptyState();
    updateCapsule();
    refresh();
}

void WinImageEdit::applyModeUi()
{
    const bool collageMode = (mode_ == Mode::Collage);

    if (canvasBar_) {
        if (collageMode) canvasBar_->show();
        else canvasBar_->hide();
    }
    // 图层面板只在拼图模式可用；切到合并模式时收起
    if (layerPanel_) {
        if (collageMode && layerPanelOpen_) layerPanel_->show();
        else layerPanel_->hide();
    }
    if (toolbar_) {
        if (collageMode) toolbar_->show();
        else toolbar_->hide();
    }
    if (collageProps_) {
        if (collageMode) collageProps_->show();
        else collageProps_->hide();
    }
    if (docProps_) {
        if (collageMode) docProps_->hide();
        else docProps_->show();
    }

    // 合并属性回填
    if (!collageMode) syncDocProps();

    updateModeCapsule();
    updateSizeRow();
    updateEmptyState();
    syncBgRows();        // 两种模式的背景行各记自己的颜色/透明度
    syncToolProps();     // 工具面板与「布局」区互斥，切模式后重新判一次
    // 工具属性栏是嵌在右栏的独立窗口：切模式后要重新摆一次（合并模式没有栏位 → 收起）
    if (annot_) annot_->layoutTools();
    updateRightViewBounds();
}

void WinImageEdit::updateModeCapsule()
{
    // 与设置栏的「内容导航」同一结构：一条轨道 + 若干分段，只有选中段是一块实心底，
    // 未选中段只显示文字、不给独立按钮的悬停底色。
    auto apply = [](Ling::Button* btn, bool selected) {
        if (!btn) return;
        if (selected) {
            btn->setBg(ImageEditTheme::fg);
            btn->setColor(ImageEditTheme::primaryText);
            btn->setHoverBg(ImageEditTheme::fg);
            btn->setHoverColor(ImageEditTheme::primaryText);
        }
        else {
            btn->setBg(0);   // 透明 → 露出轨道色
            btn->setColor(ImageEditTheme::fgMuted);
            btn->setHoverBg(0);
            btn->setHoverColor(ImageEditTheme::fgMuted);
        }
    };
    apply(btnModeCollage_, mode_ == Mode::Collage);
    apply(btnModeDoc_, mode_ == Mode::DocMerge);

    // 文本随语言；M1 不做运行时热切换语言，这里只保证建窗时文案正确
    if (btnModeCollage_) btnModeCollage_->setText(Lang::get(L"imageEdit.modeCollage"));
    if (btnModeDoc_) btnModeDoc_->setText(Lang::get(L"imageEdit.modeDoc"));
}

void WinImageEdit::updateSizeUnit(bool percent)
{
    if (unitShownPercent_ == percent) return;
    unitShownPercent_ = percent;
    const std::wstring text = percent ? L"%" : L"Px";
    const uint32_t color = percent ? ImageEditTheme::accent : ImageEditTheme::unitDim;
    if (unitH_) { unitH_->setText(text); unitH_->setColor(color); }
    if (unitW_) { unitW_->setText(text); unitW_->setColor(color); }
}

void WinImageEdit::updateSizeRow()
{
    if (!editH_ || !editW_) return;
    // PX 切成 % 只对「选中的容器」有效：其余状态隐藏点击热区，
    // 鼠标保持普通箭头（只有选中布局时才出现手型并可点）
    const bool unitClickable = mode_ == Mode::Collage && collage_
        && !liveSizeValid_ && collage_->hasSelection();
    for (auto* hit : { unitHitH_, unitHitW_ }) {
        if (!hit) continue;
        if (unitClickable) hit->show();
        else hit->hide();
    }
    const bool focused = editH_->isFocused() || editW_->isFocused();

    if (mode_ == Mode::Collage) {
        if (!collage_) return;   // 页面尚未建好：保持原样
        // 1) 正在拖拽布局：显示拖出的区域尺寸（画板还没生成，固定 PX）
        if (liveSizeValid_) {
            updateSizeUnit(false);
            editH_->setColor(ImageEditTheme::fg);
            editW_->setColor(ImageEditTheme::fg);
            if (focused) return;
            syncingSize_ = true;
            editH_->setText(std::to_wstring(liveSizeH_));
            editW_->setText(std::to_wstring(liveSizeW_));
            syncingSize_ = false;
            return;
        }
        // 2) 选中容器：显示容器尺寸（可单击 PX 切成 %，相对画板）
        // 3) 没选中时显示画板尺寸（固定则绿色，自适应显示「-」；画板恒为 PX）
        int sw = 0, sh = 0;
        const bool hasCell = collage_->selectedCellSize(sw, sh);
        const bool percent = hasCell && sizePercent_;
        updateSizeUnit(percent);
        if (hasCell) {
            editH_->setColor(ImageEditTheme::fg);
            editW_->setColor(ImageEditTheme::fg);
            if (focused) return;
            syncingSize_ = true;
            if (percent) {
                const int bw = collage_->canvasWidth();
                const int bh = collage_->canvasHeight();
                editH_->setText(percentText(sh, bh));
                editW_->setText(percentText(sw, bw));
            }
            else {
                editH_->setText(std::to_wstring(sh));
                editW_->setText(std::to_wstring(sw));
            }
            syncingSize_ = false;
            return;
        }
        // 只有手输锁定过的轴才用固定值；未锁定的轴（哪怕还残留着旧数值）一律显示自适应尺寸
        const bool lockW = collage_->sizeLockedW();
        const bool lockH = collage_->sizeLockedH();
        const int mw = lockW ? collage_->manualWidth() : 0;
        const int mh = lockH ? collage_->manualHeight() : 0;
        // 绿色只表示「用户主动输入固定尺寸」；未锁定的轴显示实际自适应尺寸，但保持普通颜色
        editH_->setColor(lockH ? ImageEditTheme::accent : ImageEditTheme::fg);
        editW_->setColor(lockW ? ImageEditTheme::accent : ImageEditTheme::fg);
        // 用户正在输入尺寸：不要用画板状态把输入框的文本改回去
        if (focused) return;
        // 没锁定的轴显示画板当前实际尺寸（没内容时才留空），不能显示成「-」
        const int aw = (mw > 0) ? mw : collage_->canvasWidth();
        const int ah = (mh > 0) ? mh : collage_->canvasHeight();
        syncingSize_ = true;
        editH_->setText(ah > 0 ? std::to_wstring(ah) : L"");
        editW_->setText(aw > 0 ? std::to_wstring(aw) : L"");
        syncingSize_ = false;
        return;
    }

    if (!merge_) return;
    updateSizeUnit(false);
    const int w = merge_->pageWidth();
    const int h = merge_->pageHeight();
    if (focused) return;
    syncingSize_ = true;
    editH_->setText(h > 0 ? std::to_wstring(h) : L"");
    editW_->setText(w > 0 ? std::to_wstring(w) : L"");
    syncingSize_ = false;
}

void WinImageEdit::updateEmptyState()
{
    if (!emptyLabel_) return;

    const std::wstring text = Lang::get(mode_ == Mode::Collage
        ? L"imageEdit.emptyCollage" : L"imageEdit.emptyDoc");
    if (emptyLabel_->getText() != text) emptyLabel_->setText(text);

    const bool empty = !hasContent();
    if (empty) emptyLabel_->show();
    else emptyLabel_->hide();

    if (emptyAddBtn_) {
        if (empty && mode_ == Mode::DocMerge) emptyAddBtn_->show();
        else emptyAddBtn_->hide();
    }
}

bool WinImageEdit::hasContent() const
{
    if (mode_ == Mode::Collage) return collage_ ? collage_->hasContent() : false;
    return merge_ ? merge_->hasContent() : false;
}

// ---------------------------------------------------------------- 尺寸

void WinImageEdit::syncCanvasSizeFromEditors(Ling::TextBox* source)
{
    if (!editH_ || !editW_) return;
    // 选中容器且单位为 % 时，输入值按画板宽高的百分比解释
    const bool percent = (mode_ == Mode::Collage) && sizePercent_
        && collage_ && collage_->hasSelection();
    const double hRawIn = percent
        ? _wtof(editH_->getText().c_str()) : (double)_wtoi(editH_->getText().c_str());
    const double wRawIn = percent
        ? _wtof(editW_->getText().c_str()) : (double)_wtoi(editW_->getText().c_str());
    double hRaw = hRawIn, wRaw = wRawIn;

    // 长宽比锁：只改被编辑的那一轴，另一轴按当前比例推算（互换按钮 source 为空，无需推）
    if (aspectLocked_ && source) {
        int curW = 0, curH = 0;
        if (mode_ == Mode::Collage && collage_ && collage_->hasSelection()) {
            collage_->selectedCellSize(curW, curH);
        }
        else if (mode_ == Mode::Collage && collage_) {
            curW = collage_->canvasWidth();
            curH = collage_->canvasHeight();
        }
        else if (merge_) {
            curW = merge_->pageWidth();
            curH = merge_->pageHeight();
        }
        if (curW > 0 && curH > 0) {
            const double ratio = (double)curW / (double)curH;
            if (source == editH_) wRaw = hRaw * ratio;
            else hRaw = wRaw / ratio;
        }
    }

    if (mode_ == Mode::Collage) {
        if (!collage_) return;
        // 选中容器时输入尺寸 = 改容器尺寸；没选中时才改画板（空/0 = 该轴自适应）
        if (collage_->hasSelection()) {
            int cw = (int)std::lround(wRaw);
            int ch = (int)std::lround(hRaw);
            if (percent) {
                const int bw = collage_->canvasWidth();
                const int bh = collage_->canvasHeight();
                cw = (bw > 0 && wRaw > 0) ? std::max(1, (int)std::lround(wRaw * bw / 100.0)) : cw;
                ch = (bh > 0 && hRaw > 0) ? std::max(1, (int)std::lround(hRaw * bh / 100.0)) : ch;
            }
            collage_->setSelectedCellSize(cw, ch);
            refresh();
            return;
        }
        // 画板尺寸：只应用用户刚编辑的那一轴。另一轴的输入框里显示的是「自适应实际尺寸」，
        // 若一起提交就会被当成手输固定（只锁了宽却把高也锁上、一起变绿）。
        // source 为空 = 互换按钮：两轴一起应用。锁了比例时另一轴按推算值一起应用。
        const bool applyW = aspectLocked_ || (source != editH_);
        const bool applyH = aspectLocked_ || (source != editW_);
        if (applyW) collage_->setCanvasAxis(true, (int)std::lround(wRaw));
        if (applyH) collage_->setCanvasAxis(false, (int)std::lround(hRaw));
        refresh();
    }
    else {
        if (!merge_) return;
        // 合并：0 合法（按原图尺寸）
        merge_->setPageSize(std::clamp((int)std::lround(wRaw), 0, 8192),
            std::clamp((int)std::lround(hRaw), 0, 8192));
        refresh();
    }
}

// ---------------------------------------------------------------- 按钮

void WinImageEdit::onSaveClicked()
{
    if (!hasContent()) {
        SettingUi::ConfirmDialog::ask(this, Lang::get(L"imageEdit.saveEmpty"), nullptr, L"", L"", true);
        return;
    }

    if (mode_ == Mode::Collage) {
        if (!collage_) return;
        std::vector<BYTE> pixels;
        int w = 0, h = 0;
        if (!collage_->exportPixels(pixels, w, h) || w <= 0 || h <= 0) {
            SettingUi::ConfirmDialog::ask(this, Lang::get(L"imageEdit.saveFail"), nullptr, L"", L"", true);
            return;
        }
        // 画布上的标注合成到画板像素上再保存
        if (annot_ && annot_->hasAnyShapes()) {
            std::vector<BYTE> merged;
            if (annot_->composeAnnotOnImage(pixels.data(), w, h, merged)) pixels.swap(merged);
        }
        // 「保存类型」下拉和截图 / 贴图一致：PNG / JPEG / WebP / BMP，默认选中设置里的截图保存格式
        auto* st = Setting::get();
        const std::wstring defExt = st ? Util::extensionFromSaveFormat(st->getSaveFormat()) : L"png";
        const std::wstring path = Util::getImageSaveFilePath(hwnd, defExt, saveDefaultName(), Util::desktopDir().wstring());
        if (path.empty()) return;   // 用户取消
        // 拼图画板允许透明，而 JPEG / BMP 没有可靠的 alpha：不铺底的话透明像素会编码成黑块。
        // 导出像素是预乘 BGRA，按白底合成就是 c + (255 - a)。
        std::wstring saveExt = std::filesystem::path(path).extension().wstring();
        for (auto& c : saveExt) c = (wchar_t)towlower(c);
        if (saveExt == L".jpg" || saveExt == L".jpeg" || saveExt == L".bmp") {
            for (size_t i = 0; i + 3 < pixels.size(); i += 4) {
                const int add = 255 - (int)pixels[i + 3];
                for (int ch = 0; ch < 3; ++ch)
                    pixels[i + ch] = (BYTE)std::min(255, (int)pixels[i + ch] + add);
                pixels[i + 3] = 255;
            }
        }
        if (!Util::saveToFile(path, w, h, pixels.data()))
            SettingUi::ConfirmDialog::ask(this, Lang::get(L"imageEdit.saveFail"), nullptr, L"", L"", true);
        return;
    }

    // 合并文档
    if (!merge_) return;
    const int count = merge_->itemCount();
    if (count <= 0) {
        SettingUi::ConfirmDialog::ask(this, Lang::get(L"imageEdit.saveEmpty"), nullptr, L"", L"", true);
        return;
    }
    // 图片格式：单个文件直接存一张；多个文件选文件夹，按页批量导出
    if (docOut_ == DocOut::Png || docOut_ == DocOut::Webp || docOut_ == DocOut::Jpg
        || docOut_ == DocOut::Icon) {
        const DocOut fmt = docOut_;
        const wchar_t* ext = (fmt == DocOut::Png) ? L"png"
            : (fmt == DocOut::Webp ? L"webp" : (fmt == DocOut::Jpg ? L"jpg" : L"ico"));
        // JPG 不支持透明：先压到白底，用户选什么格式就存什么格式（不再偷偷换成 PNG）
        auto writeImage = [fmt, this](const std::wstring& path, std::vector<BYTE>& px, int w, int h) {
            if (fmt == DocOut::Jpg) {
                for (size_t i = 0; i + 3 < px.size(); i += 4) {
                    const int add = 255 - (int)px[i + 3];
                    for (int ch = 0; ch < 3; ++ch)
                        px[i + ch] = (BYTE)std::min(255, (int)px[i + ch] + add);
                    px[i + 3] = 255;
                }
            }
            if (fmt == DocOut::Icon) return Util::saveIcoFile(path, w, h, px.data());
            return Util::saveToFile(path, w, h, px.data(), outputQuality_);
        };
        if (count == 1) {
            // 单文件：默认文件名沿用原图名
            const std::wstring path = Util::getSaveFilePath(hwnd, ext,
                fileStem(merge_->item(0).path), Util::desktopDir().wstring());
            if (path.empty()) return;
            std::vector<BYTE> pixels;
            int w = 0, h = 0;
            if (!merge_->renderPage(0, pixels, w, h) || w <= 0 || h <= 0
                || !writeImage(path, pixels, w, h)) {
                SettingUi::ConfirmDialog::ask(this, Lang::get(L"imageEdit.saveFail"), nullptr, L"", L"", true);
            }
            return;
        }
        const std::wstring dir = pickOutputFolder(hwnd);
        if (dir.empty()) return;   // 用户取消
        int saved = 0;
        std::vector<std::wstring> used;   // 原图重名时自动加 -2 / -3
        for (int i = 0; i < count; ++i) {
            std::vector<BYTE> pixels;
            int w = 0, h = 0;
            if (!merge_->renderPage(i, pixels, w, h) || w <= 0 || h <= 0) continue;
            const std::wstring stem = fileStem(merge_->item(i).path);
            std::wstring name = stem;
            for (int n = 2; std::find(used.begin(), used.end(), name) != used.end(); ++n)
                name = stem + L"-" + std::to_wstring(n);
            used.push_back(name);
            const std::wstring path = dir + L"\\" + name + L"." + ext;
            if (writeImage(path, pixels, w, h)) ++saved;
        }
        if (saved != count)
            SettingUi::ConfirmDialog::ask(this, Lang::get(L"imageEdit.saveFail"), nullptr, L"", L"", true);
        return;
    }
    const int fmt = (docOut_ == DocOut::Pptx) ? 1 : 0;   // 0 = PDF，1 = PPTX
    const std::wstring ext = (fmt == 0) ? L"pdf" : L"pptx";
    const std::wstring path = Util::getSaveFilePath(hwnd, ext, saveDefaultName(), Util::desktopDir().wstring());
    if (path.empty()) return;

    PdfWriter pdf;
    PptxWriter pptx;
    for (int i = 0; i < count; ++i) {
        std::vector<BYTE> pixels;
        int w = 0, h = 0;
        if (!merge_->renderPage(i, pixels, w, h) || w <= 0 || h <= 0) {
            SettingUi::ConfirmDialog::ask(this, Lang::get(L"imageEdit.saveFail"), nullptr, L"", L"", true);
            return;
        }
        std::vector<BYTE> jpeg;
        if (!ImageExport::encodeJpeg(pixels, w, h, outputQuality_, jpeg)) {
            SettingUi::ConfirmDialog::ask(this, Lang::get(L"imageEdit.saveFail"), nullptr, L"", L"", true);
            return;
        }
        if (fmt == 0) pdf.addPage(std::move(jpeg), w, h);
        else pptx.addPage(std::move(jpeg), w, h);
    }
    const bool ok = (fmt == 0) ? pdf.save(path) : pptx.save(path);
    if (!ok)
        SettingUi::ConfirmDialog::ask(this, Lang::get(L"imageEdit.saveFail"), nullptr, L"", L"", true);
}

void WinImageEdit::onCancelClicked()
{
    close();
}

// ---------------------------------------------------------------- 拖放

void WinImageEdit::onFilesDropped(const std::vector<std::wstring>& paths, POINT clientPos)
{
    if (paths.empty()) return;
    if (mode_ == Mode::Collage) {
        if (collage_) collage_->handleDrop(paths, clientPos);
    }
    else {
        if (merge_) merge_->handleDrop(paths, clientPos);
    }
    updateEmptyState();
    updateSizeRow();
    refresh();
}

bool WinImageEdit::textInputFocused() const
{
    return body && anyTextBoxFocused(body.get());
}

bool WinImageEdit::pasteFromClipboard()
{
    if (!hwnd) return false;
    // 焦点在输入框里：这次 Ctrl+V 是往框里粘文字
    if (anyTextBoxFocused(body.get())) return false;

    std::vector<std::wstring> paths;
    if (!Util::clipboardImagePaths(paths) || paths.empty()) return false;

    // 贴在哪：优先鼠标位置（和拖放一致）；鼠标不在画布里（侧栏 / 窗口外）就贴到画布中心，
    // 免得落点算到画板外面去
    Ling::Node* canvas = (mode_ == Mode::Collage)
        ? static_cast<Ling::Node*>(collage_) : static_cast<Ling::Node*>(merge_);
    POINT pt{};
    GetCursorPos(&pt);
    ScreenToClient(hwnd, &pt);
    const bool inside = canvas
        && pt.x >= canvas->x && pt.x < canvas->x + canvas->w
        && pt.y >= canvas->y && pt.y < canvas->y + canvas->h;
    if (!inside) {
        if (canvas) {
            pt = POINT{ (LONG)std::lround(canvas->x + canvas->w * 0.5f),
                        (LONG)std::lround(canvas->y + canvas->h * 0.5f) };
        }
        else {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            pt = POINT{ (rc.right - rc.left) / 2, (rc.bottom - rc.top) / 2 };
        }
    }
    // 拼图已有内容时，多张图各自错开 24px：拖放的「落点」对多选没有意义，
    // 全部贴着同一个点会叠成一摞，只看得见最后一张。空画板仍交给拖放那套排版规则。
    if (mode_ == Mode::Collage && canvas && collage_ && collage_->hasContent() && paths.size() > 1) {
        const LONG maxX = (LONG)(canvas->x + canvas->w) - 2;
        const LONG maxY = (LONG)(canvas->y + canvas->h) - 2;
        for (size_t i = 0; i < paths.size(); ++i) {
            POINT at{ pt.x + (LONG)(24 * i), pt.y + (LONG)(24 * i) };
            at.x = (std::min)(at.x, maxX);   // 夹回画布里：落在画布外的点会被丢掉
            at.y = (std::min)(at.y, maxY);
            // 粘贴只新增、不替换：多张图错开落点会压到已有格子上，
            // 按拖放的「落点替换」处理会把前面几张吃掉。
            collage_->handleDrop({ paths[i] }, at, false);
        }
        updateEmptyState();
        updateSizeRow();
        refresh();
        return true;
    }
    onFilesDropped(paths, pt);
    return true;
}
LRESULT CALLBACK WinImageEdit::dropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (s_instance && msg == WM_ACTIVATEAPP) {
        // 右栏属性栏是窗口 UI 的一部分：整个应用失焦时也保持常显，不再像截图气泡那样收起
        // 贴图导入的会话：激活时压住置顶贴图，切到别的应用就退回普通层
        if (s_instance->keepAbovePins_)
            s_instance->applyPinAwareTopmost(wParam != FALSE);
    }
    if (s_instance && msg == WM_ACTIVATE && s_instance->keepAbovePins_)
        s_instance->applyPinAwareTopmost(LOWORD(wParam) != WA_INACTIVE);
    if (s_instance && msg == WM_DROPFILES) {
        HDROP hd = reinterpret_cast<HDROP>(wParam);
        POINT pt{ 0, 0 };
        DragQueryPoint(hd, &pt);
        // DROPFILES 在 fNC=FALSE 时存的就是本窗口客户区坐标，直接用于画布命中

        std::vector<std::wstring> paths;
        std::vector<wchar_t> buf(32768);
        const UINT count = DragQueryFileW(hd, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
            const UINT len = DragQueryFileW(hd, i, buf.data(), (UINT)buf.size());
            if (len == 0) continue;
            paths.emplace_back(buf.data(), len);
        }
        DragFinish(hd);

        s_instance->onFilesDropped(paths, pt);
        return 0;
    }

    if (s_oldProc) return CallWindowProcW(s_oldProc, hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
