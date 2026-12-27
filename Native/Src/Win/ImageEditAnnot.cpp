#include "pch.h"
#include "ImageEditAnnot.h"
#include "WinImageEdit.h"
#include "ImageEditTheme.h"
#include "SettingTheme.h"
#include "../App.h"
#include "../History.h"
#include "../Tool/ToolSub.h"
#include "../Tool/DpiUtil.h"
#include "../Tool/ToolbarChrome.h"
#include "../Tool/ToolbarTheme.h"
#include "../Shape/ShapeBase.h"
#include "../Shape/ShapeWatermark.h"
#include "../Shape/ShapePatina.h"
#include <algorithm>

namespace {
    // 图片编辑器的属性栏/颜色面板跟随软件主题（而不是截图工具栏自己的外观设置）：
    // 与工具栏主题共用同一套 neutral 预设（浅色 / 深色）与官方绿。
    ToolbarStore::Colors editorToolbarPalette()
    {
        return SettingTheme::isDark() ? ToolbarStore::darkPreset() : ToolbarStore::lightPreset();
    }

    void applyEditorToolbarPalette()
    {
        ToolbarTheme::applyColors(editorToolbarPalette());
    }
}

ImageEditAnnotHost::ImageEditAnnotHost(WinImageEdit* editor) : editor_(editor)
{
    // 属性栏可能在「先点画布」时就懒创建，所以这里先把色板刷成软件主题配色
    applyEditorToolbarPalette();
    // 定时器（文字插入符、属性栏延后载入、预览脉冲、渐隐笔迹）都落在这个不可见窗口上
    tokTimer_ = onTimer.add([this](UINT id) { handleTimer(id); });
    // 1×1 的隐藏宿主窗：不显示、不抢焦点，只为 setTimer / 属性栏 owner 提供 HWND
    setSize(1.f / dpi, 1.f / dpi);
    createNativeWindow(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, WS_POPUP);
}

ImageEditAnnotHost::~ImageEditAnnotHost()
{
    onTimer.remove(tokTimer_);
}

void ImageEditAnnotHost::handleTimer(UINT id)
{
    annotTimer(id);
    if (editor_) editor_->refresh();
}

HWND ImageEditAnnotHost::annotInputHwnd() const
{
    return (editor_ && editor_->hwnd) ? editor_->hwnd : hwnd;
}

POINT ImageEditAnnotHost::toImgPos(const POINT& pos) const
{
    return editor_ ? editor_->annotClientToImage(pos) : pos;
}

D2D1_POINT_2F ImageEditAnnotHost::annotToClientPt(float ax, float ay) const
{
    return editor_ ? editor_->annotImageToClient(ax, ay) : D2D1::Point2F(ax, ay);
}

D2D1_POINT_2F ImageEditAnnotHost::clientToAnnotPt(float cx, float cy) const
{
    const POINT p = editor_
        ? editor_->annotClientToImage(POINT{ (LONG)std::lround(cx), (LONG)std::lround(cy) })
        : POINT{ (LONG)std::lround(cx), (LONG)std::lround(cy) };
    return D2D1::Point2F((float)p.x, (float)p.y);
}

D2D1_RECT_F ImageEditAnnotHost::annotContentRect() const
{
    if (importedContentRect_.right > importedContentRect_.left
        && importedContentRect_.bottom > importedContentRect_.top)
        return importedContentRect_;
    return editor_ ? editor_->annotArtRect() : D2D1::RectF(0.f, 0.f, -1.f, -1.f);
}

// ---------------- 工具 ----------------

void ImageEditAnnotHost::activateTool(const std::wstring& id)
{
    if (id.empty()) {
        deactivateTool();
        return;
    }
    // 切到别的工具：先收掉正在文字编辑的插入符（空文字会一并删掉）
    if (id != L"text") finishTextEditOnToolSwitch();
    // 先对齐 DPI：属性栏窗口在 ensureHistory 里才创建，构造时读 win->dpi
    if (editor_) dpi = DpiUtil::normalized(editor_->dpi);
    // 属性栏窗口创建时 initChrome 会调 ToolbarTheme::refresh()，这里先锁成软件主题色板，
    // 否则气泡底色又会被工具栏自己的外观设置（常常是深色）覆盖
    ToolbarTheme::setOverride(editorToolbarPalette());
    ensureHistory();
    ToolbarTheme::clearOverride();
    // 右栏颜色行 / 描边颜色行：图片编辑器里改用宿主的自绘取色窗
    // （截图工具栏不设置这个回调，由 ToolColorPanel 复用同一取色窗）
    if (toolSub && editor_) {
        toolSub->embedColorPickerHandler = [this](bool stroke, Ling::Button* anchor) {
            if (editor_) editor_->openToolColorPicker(stroke, anchor);
        };
    }
    // 按钮/图标是在下面 showXxxTools 里创建的，运行时色板保持软件主题配色
    applyEditorToolbarPalette();
    // 图片编辑器：属性栏的控件直接建进右栏的宿主容器（真内嵌，不再是独立窗口）
    if (toolSub && editor_) toolSub->setEmbedHost(editor_->toolPropHost(), editor_);
    if (toolSub && editor_) toolSub->setEmbedWidth(editor_->toolPropSlotWidth());
    if (toolSub) {
        // 右栏卡片网格的外观规格：42×42 卡片 + 右栏配色（跟随软件主题）
        ToolSub::EmbedStyle es;
        // 卡片：常态 #232323、悬停 #333333（跟随主题取同色档）
        es.cardBg = ImageEditTheme::trackBg;
        // 悬停沿用图片编辑器浮层按钮的统一悬停色（比常态亮一档）
        es.cardHover = ImageEditTheme::hoverBg;
        es.icon = ImageEditTheme::sideLabel;
        es.iconHover = ImageEditTheme::fg;
        es.active = ImageEditTheme::accent;
        es.panelBg = ImageEditTheme::windowBg;
        // 整行滑条：深轨 + 表示当前值的亮色部分
        es.sliderTrack = ImageEditTheme::inputBg;
        es.sliderFill = ImageEditTheme::pillBg;
        es.sliderLabel = ImageEditTheme::sideLabel;
        es.sliderText = ImageEditTheme::fg;
        es.sliderUnit = ImageEditTheme::unitDim;
        // 窗口内下拉（字体）：与合并文档下拉同一套层次 —— 面板用输入框底色（#232323），
        // 选项悬停/当前项、以及展开时常亮的字体行都用亮一档的 #2E2E2E
        es.menuBg = ImageEditTheme::inputBg;
        es.menuHover = ImageEditTheme::hoverSubtle;
        toolSub->setEmbedStyle(es);
    }
    if (toolSub && editor_ && editor_->hwnd) toolSub->bindOwner(editor_->hwnd);
    // 图片编辑器是普通窗口：属性栏不能置顶压到别的应用上；
    // 从贴图导入时编辑器自己会临时置顶，属性栏要跟着进入置顶组才不会被盖住
    if (toolSub) toolSub->setTopmost(editor_ && editor_->pinAwareTopmostActive());
    // 打开工具时属性栏回到初始属性（与截图工具栏一致）
    if (toolSub) toolSub->endShapeStylePreview();
    if (toolSub) toolSub->resetStyleToDefaults();
    // 「尺寸」在图片编辑器里是独立工具 id：落笔由 History 按 id 直接创建尺寸，
    // 不再借 arrow + isLine/lineKind 的样式状态来推断形状类型。
    setForcedToolId(id);

    // 每次重建属性栏内容前再刷一次：图标色在创建按钮时读取
    applyEditorToolbarPalette();
    if (toolSub) {
        if (id == L"rect") toolSub->showRectTools();
        else if (id == L"arrow") toolSub->showArrowTools();
        else if (id == L"dimension") {
            // 「标注」：独立工具组（形态 / 线宽 / 虚线 / 圆头都是它自己的）
            toolSub->showLineTools();
        }
        else if (id == L"pen") toolSub->showPenTools();
        else if (id == L"text") toolSub->showTextTools();
        else if (id == L"number") toolSub->showNumberTools();
        else if (id == L"mosaic") toolSub->showMosaicTools();
        else if (id == L"patina") toolSub->showPatinaTools();
        else if (id == L"watermark") toolSub->showWatermarkTools();
        else if (id == L"highlight") toolSub->showHighlightTools();
        else if (id == L"eraser") toolSub->showEraserTools();
        else toolSub->hideTools();
    }

    // 视口滤镜（包浆/水印/高亮）：切工具时清掉旧的，当前工具立即铺满画板
    if (history) history->syncViewportFilters(id);
    presentSelectedAnnotStyle();
    // 双缓冲：新面板全部建完后一次性替换旧内容（旧内容在此之前一直可见）
    if (toolSub) toolSub->commitEmbedContent();
    layoutTools();
    if (editor_) editor_->refresh();
}

void ImageEditAnnotHost::deactivateTool()
{
    // 退出工具同理：插入符不能留在画布上
    finishTextEditOnToolSwitch();
    clearForcedToolId();
    if (history) history->syncViewportFilters(L"");
    if (toolSub) toolSub->hideTools();
    if (editor_) editor_->refresh();
}

void ImageEditAnnotHost::suspendToolBar()
{
    if (toolSub) toolSub->suspendChrome();
}

void ImageEditAnnotHost::resumeToolBar()
{
    if (!annotating()) return;
    layoutTools();
}

// 右键逐层退出（与截图标注一致）：草稿 → 选中 → 样式开关 → 工具与属性栏
bool ImageEditAnnotHost::annotRightClick()
{
    if (annotMouseDown && newShape && history) {
        discardDraft();
        if (editor_) editor_->refresh();
        return true;
    }
    if (shapeHover) {
        clearAnnotSelection();
        if (editor_) editor_->refresh();
        return true;
    }
    if (toolSub && toolSub->hasActiveStyleOption() && toolSub->resetStyleOptions()) {
        if (editor_) editor_->refresh();
        return true;
    }
    if (!getCurToolId().empty()) {
        // 收起属性栏 + 工具栏选中态（由编辑器统一复位）
        if (editor_) editor_->exitAnnotTool();
        return true;
    }
    return false;
}

bool ImageEditAnnotHost::hasAnyShapes() const
{
    if (!history) return false;
    for (const auto& s : history->shapes) {
        if (s && !s->isUndo) return true;
    }
    return false;
}

bool ImageEditAnnotHost::canUndoAnnot() const
{
    return history && history->canUndo();
}

void ImageEditAnnotHost::undoAnnot()
{
    if (!history) return;
    // History::undo 内部已经发过 onHistoryChanged / onHistoryUndoRedo，这里不再重复
    history->undo();
    if (editor_) editor_->refresh();
}

// 撤销栈里还有"被撤销掉"的标注（isUndo 标记）才能重做
bool ImageEditAnnotHost::canRedoAnnot() const
{
    if (!history) return false;
    return history->canRedo();
}

void ImageEditAnnotHost::redoAnnot()
{
    if (!history) return;
    history->redo();
    if (editor_) editor_->refresh();
}

void ImageEditAnnotHost::clearAllShapesNow()
{
    clearAllShapes(false);
    if (editor_) editor_->refresh();
}

void ImageEditAnnotHost::adoptShapes(std::vector<std::unique_ptr<ShapeBase>> shapes,
    const D2D1_RECT_F& imageRect, float scale)
{
    ensureHistory();
    clearAllShapesNow();
    if (!(scale > 0.f)) scale = 1.f;
    for (auto& s : shapes) {
        if (!s) continue;
        s->win = this;
        s->isUndo = false;
        // 贴图标注坐标 = 底图像素；先按底图在画板里的显示倍率缩放，再平移到图片左上角
        if (std::abs(scale - 1.f) > 0.001f)
            s->scaleBy(0.f, 0.f, 0.f, scale, scale);
        s->translateBy(imageRect.left, imageRect.top);
        history->shapes.push_back(std::move(s));
    }
    // 编辑器是新的会话：导入的水印视图范围跟随画板，并把原样式载入右栏，
    // 否则第一次点水印会用默认文字覆盖导入的可编辑水印。
    const auto content = annotContentRect();
    for (auto& s : history->shapes) {
        if (auto* wm = castAs<ShapeWatermark>(s.get())) {
            wm->setViewport(content);
            wm->syncToolFromShape();
        }
    }
    onHistoryChanged();
    if (editor_) editor_->refresh();
}

// ---------------- 输入转发 ----------------

bool ImageEditAnnotHost::forwardDown(POINT pos, bool right)
{
    return annotDown(pos, right ? TRUE : FALSE);
}

bool ImageEditAnnotHost::hitAnnotAtClient(POINT clientPos)
{
    const POINT ip = toImgPos(clientPos);
    const float x = (float)ip.x, y = (float)ip.y;
    // 多选组：缩放柄 / 角外旋转圈 / 组框也一样属于标注交互。
    // 拼图画布只按"有没有命中标注"决定转不转给标注宿主，这几块判定漏掉的话，
    // 按在旋转圈上会被当成"点了空白"，整组选中当场被取消（截图侧没有这层转发，所以不受影响）。
    if (hasMultiSelection()) {
        if (hitGroupHandle(x, y) >= 0) return true;
        if (hitGroupRotateCorner(x, y) >= 0) return true;
        if (groupBoxContains(x, y)) return true;
    }
    // 锚点模式：形状附近的空白处拖拽也要转给标注宿主 —— 那是"框选锚点"。
    // 但只限形状周围一圈：离得远的按下仍归画布（拖图片、框选单元格），
    // 否则锚点模式开着时画布上到处都拖不动。
    if (anchorModeActive() && !hasMultiSelection() && shapeHover && shapeHover->anchorEditable()) {
        const auto b = shapeHover->bounds();
        if (b.right > b.left && b.bottom > b.top) {
            const float pad = DpiUtil::px(24.f, dpi);
            if (x >= b.left - pad && x <= b.right + pad && y >= b.top - pad && y <= b.bottom + pad)
                return true;
        }
    }
    return hitShapeAt(x, y) != nullptr;
}

bool ImageEditAnnotHost::forwardDeleteKey(UINT key)
{
    dropStaleEditingText();
    if (editingText) {          // 文字编辑中：Backspace 退格、Delete 前删，作用在文字上
        annotKey(key);
        return true;
    }
    // 绘制中（钢笔未收笔）：删除键只删一个锚点，不删整条形状/容器
    if (penPendingActive()) { penPendingDeleteAnchor(); return true; }
    if (!hasAnyAnnotSelection()) return false;
    annotKey(key);
    return true;
}

void ImageEditAnnotHost::forwardMove(POINT pos)
{
    annotMove(pos);
    if (editor_) editor_->refresh();
}

void ImageEditAnnotHost::forwardUp(POINT pos, bool right)
{
    annotUp(pos, right ? TRUE : FALSE);
    if (editor_) editor_->refresh();
}

void ImageEditAnnotHost::forwardWheel(int dir)
{
    if (!toolSub || dir == 0) return;
    toolSub->adjustPrimarySize(dir);
    if (editor_) editor_->refresh();
}

void ImageEditAnnotHost::forwardChar(UINT ch)
{
    annotChar(ch);
    if (editor_) editor_->refresh();
}

void ImageEditAnnotHost::forwardIme()
{
    positionImeWindow();
}

void ImageEditAnnotHost::forwardKey(UINT key)
{
    AnnotHost::forwardKey(key);
    if (editor_) editor_->refresh();
}

// ---------------- 底图 ----------------

void ImageEditAnnotHost::setContentBitmap(std::vector<BYTE>& pixels, int w, int h)
{
    screenImg.Reset();
    if (pixels.empty() || w <= 0 || h <= 0 || !Ling::D2D::get()) {
        this->w = 0.f;
        this->h = 0.f;
        return;
    }
    App::createBitmapFromBGRA(w, h, pixels, screenImg.GetAddressOf());
    // 标注坐标 = 画板像素：窗口尺寸也跟着画板，视口滤镜/选区判定才能对得上
    if (screenImg) {
        this->w = (float)w;
        this->h = (float)h;
        scale = 1.f;
    }
    // 画板尺寸 / 位置变了（拖入布局、加图、改画布）：视口滤镜（水印 / 包浆）必须
    // 按新画板重新铺开。不然"先输入水印文字、再拖布局"时，水印还按旧画板（甚至
    // 空画板根本没建成）画，得再点一次水印工具才生效。
    syncViewportFiltersForCanvas();
}

// 画板变了之后让视口滤镜跟上（见 setContentBitmap 里的注释）：
//   · 已经存在的层：把覆盖矩形挪到新画板重新应用；
//   · 之前画板为空、层压根没建成的：只要这个功能还开着就补建出来
//     （水印 = 当前工具是水印，或输入框里还有自定义文字；包浆 = 当前工具是包浆）。
void ImageEditAnnotHost::syncViewportFiltersForCanvas()
{
    if (!history) return;
    const auto vp = annotContentRect();
    if (vp.right - vp.left < 2.f || vp.bottom - vp.top < 2.f) return;
    const auto cur = getCurToolId();
    const bool wmWanted = (cur == L"watermark") || watermarkHasText();
    bool hasWm = false;
    bool hasPa = false;
    for (auto& s : history->shapes) {
        if (!s || s->isUndo) continue;
        if (auto* wm = castAs<ShapeWatermark>(s.get())) {
            wm->setViewport(vp);
            wm->applyStyle();
            hasWm = true;
        }
        else if (auto* pa = castAs<ShapePatina>(s.get())) {
            pa->setViewport(vp);
            pa->applyStyle();
            hasPa = true;
        }
    }
    if (!hasWm && wmWanted) history->syncViewportFilters(L"watermark");
    if (!hasPa && cur == L"patina") history->syncViewportFilters(L"patina");
    refresh();
}

void ImageEditAnnotHost::clearContentBitmap()
{
    screenImg.Reset();
    this->w = 0.f;
    this->h = 0.f;
}

void ImageEditAnnotHost::shiftCoordinates(float dx, float dy)
{
    if (importedContentRect_.right > importedContentRect_.left
        && importedContentRect_.bottom > importedContentRect_.top) {
        importedContentRect_.left += dx;
        importedContentRect_.right += dx;
        importedContentRect_.top += dy;
        importedContentRect_.bottom += dy;
    }
    if (!history) return;
    for (auto& s : history->shapes) {
        if (!s || s->isUndo || s->isViewportFilter()) continue;
        s->translateBy(dx, dy);
        s->syncLinks();
    }
    // 视口滤镜（包浆/水印）要重新铺满新画板
    if (history && !getCurToolId().empty()) history->syncViewportFilters(getCurToolId());
}

void ImageEditAnnotHost::paintOnScreen(ID2D1DeviceContext* ctx)
{
    if (!ctx || !history) return;
    if (editor_) dpi = DpiUtil::normalized(editor_->dpi);
    paintAnnotPublic(ctx);
}

void ImageEditAnnotHost::onToolChanged()
{
    // 改样式（含从颜色面板选色）后确保属性栏仍然显示：
    // 弹窗开合/激活切换可能把属性栏临时挂起，这里重新摆一次并补 show
    layoutTools();
    // 水印层是"输入第一个字"才真正铺开的：图标要跟着它亮起来
    if (editor_) editor_->refreshToolbarIconState();
    // 选中标注载入样式 / 面板改值下发之后，右栏属性面板要跟着回填
    if (editor_) editor_->onAnnotToolStateChanged();
    if (editor_) editor_->refresh();
}

void ImageEditAnnotHost::onHistoryChanged()
{
    AnnotHost::onHistoryChanged();
    // 撤销 / 删除 / 清空会改变"画面上有没有水印"，图标跟着灭
    if (editor_) editor_->refreshToolbarIconState();
}

// ---------------- 属性栏定位 ----------------

bool ImageEditAnnotHost::anchorModeActive() const
{
    return editor_ && editor_->anchorMode();
}

bool ImageEditAnnotHost::queryMainBarAnchor(MainBarAnchor& out) const
{
    if (!editor_) return false;
    float btnCenterX = 0.f;
    const RECT bar = editor_->toolbarScreenRect(&btnCenterX);
    if (bar.right <= bar.left || bar.bottom <= bar.top) return false;
    // 底部工具栏贴着窗口下沿：固定弹窗放在主栏上方（不盖住素材条）
    out.x = (float)bar.left;
    out.y = (float)bar.top;
    out.w = (float)(bar.right - bar.left);
    out.h = (float)(bar.bottom - bar.top);
    out.btnCenterX = btnCenterX;
    out.dpi = editor_ ? DpiUtil::normalized(editor_->dpi) : 1.f;
    return true;
}

void ImageEditAnnotHost::layoutTools()
{
    // 属性栏不再是浮动气泡：内容直接摆在右栏「工具属性」栏位里（控件/交互与截图同一套）。
    // 没有打开工具、或右栏被合并文档属性占满（文档模式没有工具栏位）时收起内容。
    if (!toolSub) return;
    const bool embed = !getCurToolId().empty() && toolSub->hasContent() && toolSub->embedded()
        && editor_ && editor_->mode() == WinImageEdit::Mode::Collage;
    if (!embed) {
        if (toolSub->chromeVisible()) toolSub->hideTools();
        return;
    }
    toolSub->updatePosition(toolSub->workAreaRect());
    if (editor_) editor_->onAnnotToolStateChanged();
}
