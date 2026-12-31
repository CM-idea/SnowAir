#include "pch.h"
#include "SettingWidgets.h"
#include "SettingTheme.h"
#include "ImageEditColorPopup.h"   // 自绘取色板（设置页的自定义颜色统一复用它）
#include "ImageEditTheme.h"        // 取色板配色：跟随软件主题
#include "WinSetting.h"   // Content 作用域：内容卡片的精确矩形
#include "../Tool/IconCodes.h"
#include "../Tool/ToolbarChrome.h"   // 悬停气泡外壳（圆角 + 小三角）复用工具栏那套
#include "../App.h"
#include "../Lang.h"
#include "../Util.h"
#include "../TextInitials.h"          // 下拉搜索框：汉字按拼音首字母也能命中
#include "../Setting.h"              // 功能提示总开关
#include "../Tip.h"                  // 系统 tooltip（设置项旁的「?」说明）
#include <algorithm>
#include <map>
#include <type_traits>
#include <unordered_map>

namespace SettingUi {

// 与 Ling::Node.h 中 friend struct ::SettingUi::NodeFriendAccess 对应：
// 获得 Ling::Node 的 protected setChild / children 访问权限，
// 用于 SettingUi::adoptChild() 把 new T(win) 节点挂到父节点下。
struct NodeFriendAccess {
    static void Adopt(Ling::Node* parent, Ling::Node* child)
    {
        parent->setChild(child);
        parent->children.push_back(std::unique_ptr<Ling::Node>(child));
    }
};

namespace {

std::unique_ptr<SettingUi::Popup> gPopup;
std::unique_ptr<SettingUi::InlinePopup> gInlinePopup;
std::unordered_map<Ling::Button*, Ling::Label*> gDdlValueLabels;
std::unordered_map<Ling::Button*, std::shared_ptr<int>> gDdlCurrent;

// 搜索去重：bindPopup 与 popupOptionList 共用同一套「小写去空白 / 命中」判据。
// 定义在本文件后段（与 popupOptionList 放在一起），这里先声明。
std::wstring optLowerTrim(std::wstring s);
bool optHit(const std::wstring& label, const std::wstring& extra, const std::wstring& q);

// 搜索行右侧的「×」：bindPopup / popupOptionList / 剪贴板搜索框共用同一套尺寸、配色与位置。
Ling::Button* createSearchClearButton(Ling::Node* parent, float rowH, float rightPad = 34.f)
{
    auto* clear = parent->makeChild<Ling::Button>();
    clear->setText(Icon::Cancel);
    clear->setFontFamily(Icon::Family);
    clear->setFontSize(10.f);
    clear->setSize(18.f, 18.f);
    clear->setBg(0);
    clear->setHoverBg(SettingTheme::border);
    clear->setBorderRadius(9.f);
    clear->setJustifyContent(Ling::Justify::Center);
    clear->setAlignItems(Ling::Align::Center);
    clear->setColor(SettingTheme::textMuted);
    clear->setHoverColor(SettingTheme::popupFg);
    clear->setPositionType(Ling::Position::Absolute);
    clear->setPosition(Ling::Edge::Right, rightPad);
    clear->setPosition(Ling::Edge::Top, (rowH - 18.f) * 0.5f);
    clear->setVisible(false);
    return clear;
}

// 搜索无命中时的一行灰字（不可点）。
Ling::Label* makeNoMatchLabel(Ling::Node* parent, float itemH, const std::wstring& key)
{
    auto* none = parent->makeChild<Ling::Label>();
    none->setText(Lang::get(key));
    none->setFontSize(SettingTheme::fontSm);
    none->setColor(SettingTheme::textTertiary);
    none->setWidthPercent(100.f);
    none->setHeight(itemH);
    none->setJustifyContent(Ling::Justify::Center);
    none->setAlignItems(Ling::Align::Center);
    return none;
}

// 搜索框输入 / × 清空：两个下拉的接线一样，只是重建列表的回调不同。
void wireSearchBox(Ling::TextBox* box, Ling::Button* clear,
    std::shared_ptr<std::wstring> query, std::function<void()> rebuild)
{
    if (!box) return;
    box->onTextChanged.add([query, rebuild, clear](Ling::TextBox*, const std::wstring& val) {
        *query = val;
        if (clear) clear->setVisible(!val.empty());
        rebuild();
    });
    if (clear) {
        clear->onClick.add([box](Ling::Button*) {
            box->setText(L"");
            box->focus();
        });
    }
}

void destroyPopup()
{
    if (!gPopup && !gInlinePopup) return;
    // 先隐藏再恢复触发按钮，避免旧下拉与按钮短暂叠显。
    if (gPopup) gPopup->hide();
    if (gInlinePopup) gInlinePopup->hide();
    // 析构会解绑宿主事件并移除节点；若关闭正发生在宿主事件派发中，必须推迟到队列，
    // 否则移除当前事件订阅会让迭代器失效。两类下拉共用同一条安全关闭路径。
    auto* app = Ling::App::get();
    if (app) {
        auto pendingPopup = std::make_shared<std::unique_ptr<SettingUi::Popup>>(std::move(gPopup));
        auto pendingInline = std::make_shared<std::unique_ptr<SettingUi::InlinePopup>>(std::move(gInlinePopup));
        app->dq.TryEnqueue([pendingPopup, pendingInline]() mutable {
            pendingPopup->reset();
            pendingInline->reset();
        });
    } else {
        gPopup.reset();
        gInlinePopup.reset();
    }
}

// 展开态箭头用的标签：同一个字形垂直镜像（不换图标，免得字重/尺寸对不上）。
// 注意 Composition 的 CenterPoint 是"视觉局部坐标里的点"（不是 0~1 比例），必须等 layout
// 拿到真实 w/h 之后再设；写成 (0.5, 0.5, 0) 会把整块翻到框外，图标看起来就是"移位/消失"。
struct FlipVLabel : Ling::Label
{
    explicit FlipVLabel(Ling::WinBase* win) : Ling::Label(win) {}
protected:
    void layout() override
    {
        Ling::Label::layout();
        visual.CenterPoint({ w * 0.5f, h * 0.5f, 0.f });
        visual.Scale({ 1.f, -1.f, 1.f });
    }
};

// 展开态的收起箭头：用 Button 承载，点击收起 + 悬停手型；字形同样垂直镜像。
struct FlipVButton : Ling::Button
{
    explicit FlipVButton(Ling::WinBase* win) : Ling::Button(win) {}
protected:
    void layout() override
    {
        Ling::Button::layout();
        visual.CenterPoint({ w * 0.5f, h * 0.5f, 0.f });
        visual.Scale({ 1.f, -1.f, 1.f });
    }
};

} // namespace（InlinePopup 是 SettingUi 公开类型，方法不能定义在匿名命名空间内）

InlinePopup::InlinePopup(Ling::WinBase* hostWin, Ling::Node* anchorNode, float width, float height)
    : host(hostWin), anchor(anchorNode), pw(width), totalH(height)
{
    panel = host->body->makeChild<Ling::Node>();
    panel->setPositionType(Ling::Position::Absolute);
    panel->setSize(pw, totalH);
    panel->setFlexDirection(Ling::FlexDirection::Column);
    panel->setVisible(false);
}

void InlinePopup::installHooks()
{
    if (hooksInstalled) return;
    hooksInstalled = true;
    mouseTok = host->onMouseDown.add([this](POINT pos, bool) {
        if (!active) return;
        const bool inside = panel && panel->isPosIn(pos);
        const bool onAnchor = anchor && anchor->isPosIn(pos);
        if (!inside && !onAnchor && onDismiss) onDismiss();
    });
    wheelTok = host->onMouseWheel.add([this](POINT pos, float) {
        if (active && panel && !panel->isPosIn(pos)) place();
    });
    keyTok = host->onKeyDown.add([this](UINT key) {
        if (active && onKeyDown) onKeyDown(key);
    });
    blurTok = host->onBlur.add([this]() {
        if (active && onDismiss) onDismiss();
    });
}

InlinePopup::~InlinePopup()
{
    if (host && hooksInstalled) {
        host->onMouseDown.remove(mouseTok);
        host->onMouseWheel.remove(wheelTok);
        host->onKeyDown.remove(keyTok);
        host->onBlur.remove(blurTok);
    }
    if (host) host->clearOverlayBlocker(panel);
    if (panel && panel->parent) panel->parent->removeChild(panel);
}

void InlinePopup::place()
{
    if (!host || !anchor || !panel) return;
    const float dpi = host->dpi > 0.f ? host->dpi : 1.f;
    float sy = 0.f;
    for (Ling::Node* p = anchor->parent; p; p = p->parent)
        if (auto* sb = castAs<Ling::ScrollerBox>(p)) sy += sb->getScrollY();
    const float anchorTop = anchor->y - sy;
    float left = (anchor->x - attachInset) / dpi;
    // 与被锚控件之间留出的间距（逻辑像素）：一体式展开（attachTop）时由 attachInset 处理，
    // 其余情况用 gap —— 与顶层下拉一样"不贴着触发框"。
    float top = attachTop
        ? (anchorTop - attachInset) / dpi
        : (anchorTop + anchor->h) / dpi + gap;
    const float maxLeft = (std::max)(0.f, host->w / dpi - pw);
    left = std::clamp(left, 0.f, maxLeft);
    // 下方超出宿主客户区时改为向上展开；窗口内层不能越出 HWND，最后再夹一次位置。
    const float hostH = host->h / dpi;
    if (top + totalH > hostH) {
        const float above = anchorTop / dpi - gap - totalH;
        if (above >= 0.f) top = above;
    }
    top = std::clamp(top, 0.f, (std::max)(0.f, hostH - totalH));
    panel->setPosition(Ling::Edge::Left, left);
    panel->setPosition(Ling::Edge::Top, top);
}

void InlinePopup::open()
{
    installHooks();
    active = true;
    place();
    panel->setVisible(true);
    host->setOverlayBlocker(panel);
    refresh();
}

void InlinePopup::hide()
{
    active = false;
    if (host) host->clearOverlayBlocker(panel);
    if (panel) panel->setVisible(false);
    refresh();
}

void InlinePopup::resizeHeight(float newTotalH)
{
    totalH = newTotalH;
    if (panel) panel->setHeight(totalH);
    place();
}

void InlinePopup::refresh()
{
    if (host) host->refresh();
}

Ling::Node* frameDropdownBox(Ling::Node* outer, float dpi)
{
    if (!outer) return nullptr;
    const float d = dpi > 0.f ? dpi : 1.f;
    const float edge = 1.f / d;   // 1 个物理像素外环
    outer->setBg(SettingTheme::border);   // 与卡片描边统一
    outer->setBorder(0.f, 0);
    outer->setBorderRadius(SettingTheme::radiusCtl);
    outer->setPadding(edge, edge, edge, edge);
    auto* inner = outer->makeChild<Ling::Node>();
    inner->setWidthPercent(100.f);
    inner->setFlexGrow(1.f);
    inner->setFlexShrink(1.f);
    inner->setFlexDirection(Ling::FlexDirection::Column);
    inner->setBg(SettingTheme::popover);
    inner->setBorderRadius(SettingTheme::radiusCtl - edge);
    return inner;
}

namespace {

// 为下拉按钮绑定浮层（选项列表 + 回调），复用全局 gPopup 实现互斥显示
// setValue：回写选中文本到触发按钮（按钮文本由子 Label 控制，不能用 setText 覆盖）
// hints（可选，与 options 等长）：选项行右侧的灰色附注，空串则该行不画
// opts：搜索框 / 最多可见行数（选项多时用；默认关闭）
void bindPopup(Ling::Button* btn, const std::vector<std::wstring>& options, int current,
               std::function<void(int, const std::wstring&)> onChange,
               std::function<void(const std::wstring&)> setValue = nullptr,
               bool headerFromOptions = false, bool compact = false,
               const std::vector<std::wstring>& hints = {},
               const DdlPopupOptions& opts = {})
{
    // 选中值放进共享状态：展开时按「最新选中」渲染首行/排除项，选项被选中后即时更新。
    // 否则 current 是绑定那一刻的值，再次展开看到的还是初始默认项（首行恒为默认选项的 BUG）。
    auto sel = std::make_shared<int>(current);
    gDdlCurrent[btn] = sel;
    btn->onClick.add([btn, options, sel, onChange, setValue, headerFromOptions, compact, hints, opts](Ling::Button*) mutable {
        auto* w = btn->win;
        // 开关切换：若浮层已展开且正好锚定在该按钮上，再次点击仅关闭（toggle 关），不再重开。
        // 注意顺序：全局低级鼠标钩子在消息派发前已先于按钮 onClick 运行，若它在此处关闭了浮层，
        // 这里 gPopup 已为 null，导致"点击第二下仍展开"。因此钩子对点击锚定按钮本身不干预，
        // 由本回调判断是否已展开来切换。
        if ((gPopup && gPopup->anchorButton() == btn)
            || (gInlinePopup && gInlinePopup->anchorNode() == btn)) {
            btn->setBorderWidth(1.f);
            destroyPopup();
            return;
        }
        destroyPopup();
        // 图标触发框（headerFromOptions）：浮层挂在按钮下方，不复刻首行、也不遮盖按钮。
        const bool below = headerFromOptions;
        const bool searchable = opts.searchable && !below && !compact;
        // 展开期间把触发框自己的描边藏起来：浮层顶部与触发框重合，
        // 两条描边叠在一起会多出一圈边，看着"不对"。关闭时再恢复（见下方各处 destroyPopup）。
        if (!below && !searchable) btn->setBorderWidth(0.f);

        // ── 一体面板：浮层顶到触发框上缘并盖住它，面板首行复刻触发框
        //    （同高度/同左右内边距/同字号与箭头），下面直接接选项列表 → 视觉上就是"触发框 + 列表"
        //    合成的一整块圆角面板。
        const float dpi     = (w && w->dpi > 0.f) ? w->dpi : 1.f;
        const float headerH = (btn->h > 0.f) ? btn->h / dpi : 32.f;   // 首行高度严格等于触发框
        const float itemH   = compact ? kDdlCompactItemH : kDdlItemH;
        const float itemGap = compact ? kDdlCompactItemGap : kDdlItemGap;   // 选项之间间距
        const float pad     = compact ? 0.f : kDdlListPad;   // 选项区四周内边距

        // 搜索式下拉：列表包含全部选项（当前项排第一个、正常滚动）；非搜索式仍把当前值放在首行、列表里不重复。
        const int cur = *sel;   // 每次展开都取最新选中项
        // 搜索框（可选）：与选项行同高、同左右留白
        const float searchBlockH = searchable ? headerH : 0.f;
        // 初始可见行数（不含首行里的当前项）：>0 时选项区固定这么高，其余滚轮查看。
        const int initialRows = searchable ? std::max(1, (int)options.size())
                                          : std::max(1, (int)options.size() - 1);
        int shownRows = (opts.maxVisibleRows > 0)
            ? std::min(initialRows, opts.maxVisibleRows) : initialRows;
        const float fixedH = (below || searchable ? 0.f : headerH) + searchBlockH + pad * 2.f;

        // 可用高度：窗口内下拉以宿主客户区为界（place() 还会向上翻转/夹紧），
        // 独立窗口才沿用显示器工作区。空间不足时减少可见行数，而不是把面板压扁
        // 把底部留白裁掉（那正是"底部间距比左右少"的来源）。
        float maxH = 4000.f;
        if (searchable && w) {
            maxH = std::max(120.f, w->h / (w->dpi > 0.f ? w->dpi : 1.f) - 8.f);
        } else if (w && w->hwnd) {
            float sy = 0.f;
            for (Ling::Node* p = btn->parent; p; p = p->parent)
                if (auto* sb = castAs<Ling::ScrollerBox>(p)) sy += sb->getScrollY();
            POINT tl{ static_cast<LONG>(btn->x), static_cast<LONG>(btn->y - sy) };
            ClientToScreen(w->hwnd, &tl);
            MONITORINFO mi{ sizeof(MONITORINFO) };
            if (HMONITOR mon = MonitorFromPoint(tl, MONITOR_DEFAULTTONEAREST)) {
                GetMonitorInfo(mon, &mi);
                maxH = std::max(120.f, (float)(mi.rcWork.bottom - tl.y) - 4.f * dpi);
            }
        }
        if (searchable && maxH < 4000.f) {
            const float pitch = itemH + itemGap;
            const float availListH = std::max(0.f, maxH - fixedH);
            const int fitRows = std::max(1, (int)std::floor((availListH + itemGap) / pitch));
            shownRows = std::min(shownRows, fitRows);
        }
        const float rowN = (float)shownRows;
        // 列表视口只装整行：滚动按整行吸附，视口上下不会露出半行选项；
        // 上下各 4px 留白由外层间隔节点占掉（计入总高，不能堆到面板底部）。
        const float listH = itemH * rowN + itemGap * std::max(0.f, rowN - 1.f);

        const float contentH = fixedH + listH;
        const float totalH = std::min(contentH, maxH);
        // 下拉宽度跟随触发按钮实际宽度（约定：弹层与触发按钮严格等宽），避免"弹出项比下拉栏宽/窄"的错位。
        // 触发按钮未布局出宽度时才退回 dropdownWidth。btn->w 为物理像素，除以 dpi 换算回逻辑尺寸。
        float pw = SettingTheme::dropdownWidth;
        if (!headerFromOptions && btn->w > 0.f && w && w->dpi > 0.f)
            pw = btn->w / w->dpi;

        // 1px 描边不用圆角节点直接 setBorder：描边外沿与圆角 clip 边缘重合会被二次抗锯齿，
        // 四角糊出一圈灰噪点。改成「外环 + 内底」两层实心圆角块叠出 1px 圆环。
        // 代价：窗口四周各多留 edge 个逻辑像素当外环，面板内容整体内缩同样宽度（place() 里把窗口回退对齐触发框）。
        const float edge = (w && w->dpi > 0.f) ? 1.f / w->dpi : 1.f;   // 1 个物理像素对应的逻辑长度
        Ling::Node* box = nullptr;
        if (searchable) {
            gInlinePopup = std::make_unique<SettingUi::InlinePopup>(w, btn, pw + edge * 2.f, totalH + edge * 2.f);
            gInlinePopup->setAttachTop(true);
            box = gInlinePopup->box();
        } else {
            gPopup = std::make_unique<SettingUi::Popup>(w, pw + edge * 2.f, totalH + edge * 2.f);
            if (!below) {
                gPopup->setAttachTop(true);
                gPopup->setHitTransparentTop(headerH * dpi + 1.f);
            }
            box = gPopup->box();
        }
        // 统一弹层外壳：卡片描边色 1px 外环 + popover 内底，首行/选项都挂在内容根下。
        // 浮层与触发框圆角必须一致：展开后首行盖在原触发框位置上，
        // 若两者圆角不同（10 vs 8），同一处的四角会"跳一下"。
        auto* panel = frameDropdownBox(box, dpi);
        if (searchable && gInlinePopup) gInlinePopup->setContentRoot(panel);

        // 首行：复刻触发框（同高/同左右内边距/同字号与箭头），左内边距用触发框自己的值。
        // 图标触发框（below）在按钮下方展开，不复刻首行。
        if (!below && !searchable) {
        const auto btnPad = btn->getPadding();
        auto* head = panel->makeChild<Ling::Button>();
        head->setText(L"");   // 文本/图标都交给子 Label，字体族才能与触发框一致
        head->setHeight(headerH);
        head->setWidthPercent(100.f);
        head->setFlexDirection(Ling::FlexDirection::Row);
        head->setJustifyContent(Ling::Justify::Start);
        head->setAlignItems(Ling::Align::Center);
        head->setPadding(std::get<0>(btnPad), 0.f, std::get<2>(btnPad), 0.f);
        head->setBorderRadius(0.f);
        // 首行＝原来的触发框位置，显示的就是"当前选中项"：用选中底色标出，
        // 悬停取同值 → 鼠标进出不产生变化。点它只是收起（它不是可选项）。
        head->setBg(SettingTheme::popupSelBg);
        head->setHoverBg(SettingTheme::popupSelBg);
        head->onClick.add([btn](Ling::Button*) {   // 点首行（原触发框位置）＝收起
            btn->setBorderWidth(1.f);
            destroyPopup();
        });
        {
            auto* val = head->makeChild<Ling::Label>();
            val->setFontSize(compact ? 12.f : SettingTheme::fontBase);
            val->setColor(compact ? SettingTheme::textTertiary : SettingTheme::popupFg);
            val->setFlexShrink(1.f);
            if (compact) {
                val->setPositionType(Ling::Position::Absolute);
                val->setPosition(Ling::Edge::Left, 0.f);
                val->setPosition(Ling::Edge::Right, 0.f);
                val->setPosition(Ling::Edge::Top, 0.f);
                val->setPosition(Ling::Edge::Bottom, 0.f);
                val->setFlexDirection(Ling::FlexDirection::Row);
                val->setJustifyContent(Ling::Justify::Center);
                val->setAlignItems(Ling::Align::Center);
            }
            // 首行要复刻「触发框当前显示的文字」，不能直接用 options[cur]：
            // 有些下拉的触发框会显示加过前缀的文案（如「保留 7 天」），列表项仍是「7 天」。
            std::wstring shown = (cur >= 0 && cur < (int)options.size()) ? options[cur] : L"";
            for (auto& c : btn->children) {
                if (auto* lab = castAs<Ling::Label>(c.get())) { shown = lab->getText(); break; }
            }
            val->setText(shown);
            if (compact) {
                // 首行同样只占"去掉右侧箭头区"的文字列，和触发框/选项对齐
                val->setPositionType(Ling::Position::Absolute);
                val->setPosition(Ling::Edge::Left, 4.f);
                val->setPosition(Ling::Edge::Right, 22.f);
                val->setPosition(Ling::Edge::Top, 0.f);
                val->setPosition(Ling::Edge::Bottom, 0.f);
                val->setFlexDirection(Ling::FlexDirection::Row);
                val->setJustifyContent(Ling::Justify::Center);
                val->setAlignItems(Ling::Align::Center);
            }
            auto* spacer = head->makeChild<Ling::Node>();
            if (compact) {
                spacer->setWidth(0.f);
                spacer->setFlexGrow(0.f);
            }
            else {
                spacer->setFlexGrow(1.f);
                spacer->setFlexShrink(1.f);
            }
            // 首行不画附注：它复刻的是触发框（只有名字），体积提示只出现在下方的选项行里。
            auto* icon = head->makeChild<FlipVLabel>();   // 垂直镜像的箭头
            icon->setText(Icon::Dropdown);
            icon->setFontFamily(Icon::Family);
            icon->setFontSize(compact ? 12.f : Icon::DropSize);
            icon->setColor(compact ? SettingTheme::textTertiary : SettingTheme::textMuted);
            icon->setFlexShrink(0.f);
            icon->setMarginLeft(compact ? 4.f : 6.f);
            if (compact) {
                icon->setPositionType(Ling::Position::Absolute);
                icon->setPosition(Ling::Edge::Right, 8.f);
                icon->setPosition(Ling::Edge::Top, std::max(0.f, (headerH - 12.f) * 0.5f));
            }
        }
        }

        // ── 搜索框（可选）──────────────────────────────────────────────
        // 与工具栏「文字工具 → 字体」那套搜索框一致：输入即过滤，× 清空，聚焦时仍显示引导文字。
        const std::wstring searchTip = !opts.searchPlaceholder.empty()
            ? opts.searchPlaceholder : Lang::get(L"setting.searchPlaceholder");
        Ling::TextBox* searchBox = nullptr;
        Ling::Button* searchClear = nullptr;
        SearchRow searchRow;
        if (searchable) {
            // 与选项行同高、同左右留白的一行（与快捷翻译语言栏共用 makeSearchRow）
            searchRow = makeSearchRow(panel, headerH, 0.f, 10.f, searchTip,
                [btn]() { btn->setBorderWidth(1.f); destroyPopup(); });
            searchBox = searchRow.box;

            // 有输入时右侧出现「×」：单击清空（清空会经 onTextChanged 刷新列表）
            searchClear = createSearchClearButton(searchRow.wrap, headerH);
        }

        // ── 选项区 ─────────────────────────────────────────────────────
        // 选项多（带搜索 / 限高）时：选项装进一个固定高度的内层滚动区，首行和搜索框不跟着滚；
        // 普通下拉仍直接把列表挂在面板里（整块高度按内容算，行为与以前完全一致）。
        const bool scrollList = searchable || opts.maxVisibleRows > 0;
        Ling::ScrollerBox* listScroll = nullptr;
        Ling::Node* listWrap = nullptr;
        if (scrollList) {
            // 列表上方留白：搜索行/首行与选项之间（总高里已计入）
            if (pad > 0.f) {
                auto* gapTop = panel->makeChild<Ling::Node>();
                gapTop->setHeight(pad);
                gapTop->setFlexShrink(0.f);
            }
            listScroll = panel->makeChild<Ling::ScrollerBox>();
            listScroll->setWidthPercent(100.f);
            listScroll->setHeight(listH);
            listScroll->setFlexShrink(0.f);
            listScroll->setScrollBarVisible(false);   // 下拉不要滚动条：滚轮照常可用
            listScroll->setScrollStep(itemH + itemGap);   // 整行滚动，不裁剪选项
            listWrap = listScroll->content;
        }
        else {
            listWrap = panel->makeChild<Ling::Node>();
        }
        listWrap->setWidthPercent(100.f);
        listWrap->setFlexDirection(Ling::FlexDirection::Column);
        listWrap->setFlexShrink(scrollList ? 0.f : 1.f);
        // 滚动区内只留左右留白：垂直留白已由上下间隔节点提供，
        // 内容里再加一段会让滚动区多出可滚高度，滚到底时底部空出一截。
        listWrap->setPadding(pad, scrollList ? 0.f : pad, pad, scrollList ? 0.f : pad);
        if (scrollList && pad > 0.f) {
            auto* gapBottom = panel->makeChild<Ling::Node>();
            gapBottom->setHeight(pad);
            gapBottom->setFlexShrink(0.f);
        }

        // 行工厂：只依赖入参（搜索重填要在弹层存活期间反复调用，不能抓栈上局部量）。
        // sel：当前选中项 → 常态底色标出（与快捷翻译语言栏一致），否则"默认选中"看不出来。
        auto addRow = [compact, itemH, btn](Ling::Node* host, const std::wstring& text,
                                           const std::wstring& hint, bool sel, std::function<void()> onPick) {
            auto* item = host->makeChild<Ling::Button>();
            item->setText(text);
            item->setHeight(itemH);
            item->setWidthPercent(100.f);
            item->setFlexDirection(Ling::FlexDirection::Row);
            item->setJustifyContent(compact ? Ling::Justify::Center : Ling::Justify::Start);
            item->setAlignItems(Ling::Align::Center);
            item->setPadding(compact ? 4.f : kDdlItemPadX, 0, compact ? 22.f : kDdlItemPadX, 0);
            if (compact) item->setFontSize(12.f);
            item->setBorderRadius(SettingTheme::radiusInner);   // 与外框(10)同心
            item->setColor(SettingTheme::popupFg);
            // 悬停文字必须与常态同色：Button 悬停时会用 hoverColor 覆盖 text，
            // 不设就退回默认深灰(#333333)，在深色浮层上等于看不见。
            item->setHoverColor(SettingTheme::popupFg);
            item->setBg(sel ? SettingTheme::popupSelBg : 0);
            item->setHoverBg(SettingTheme::popupSelBg);
            // 附注（右侧、灰色小字）：把 left-对齐的按钮文本换成「名字 + 弹性空白 + 附注」两段，
            // 附注才会贴到行尾，且下拉宽度变化时名字先收缩、附注保持完整。
            if (!compact && !hint.empty()) {
                item->setText(L"");
                item->setAlignItems(Ling::Align::Center);
                auto* name = item->makeChild<Ling::Label>();
                name->setText(text);
                name->setFontSize(SettingTheme::fontBase);
                name->setColor(SettingTheme::popupFg);
                name->setFlexShrink(1.f);
                auto* gap = item->makeChild<Ling::Node>();
                gap->setFlexGrow(1.f);
                gap->setFlexShrink(1.f);
                auto* tail = item->makeChild<Ling::Label>();
                tail->setText(hint);
                tail->setFontSize(SettingTheme::fontXs);   // 比选项名小一号、浅一档：是提示不是选项名
                tail->setColor(SettingTheme::textTertiary);
                tail->setFlexShrink(0.f);
            }
            item->onClick.add([onPick, btn](Ling::Button*) {
                // 先收起下拉，再执行选项动作：动作里可能打开 Modal（如「自定义」）。
                // destroyPopup 是延后释放，先调用可保证它排在 Modal::open 之前出队，
                // 避免下拉浮层在遮罩上多压一帧。
                btn->setBorderWidth(1.f);   // 恢复触发框描边
                destroyPopup();
                if (onPick) onPick();
            });
            return item;
        };

        // 选中某一项：i < 0 = 只收起（Esc / 点首行），不改值。
        auto pickIndex = [btn, options, onChange, setValue, sel](int i) {
            btn->setBorderWidth(1.f);   // 恢复触发框描边
            destroyPopup();
            if (i < 0 || i >= (int)options.size()) return;
            *sel = i;   // 记住新选中项：下次展开首行/排除项才对
            if (setValue) setValue(options[i]);
            if (onChange) onChange(i, options[i]);
        };

        if (!searchable) {
            // 普通下拉：当前值已经在首行，列表里不再重复它；唯一选项时补一行「无」。
            bool first = true;
            for (int i = 0; i < (int)options.size(); i++) {
                if (i == cur) continue;
                const std::wstring hint = (i < (int)hints.size()) ? hints[i] : std::wstring{};
                auto* item = addRow(listWrap, options[i], hint, false, [pickIndex, i]() { pickIndex(i); });
                if (!first) item->setMarginTop(itemGap);
                first = false;
            }
            if (first) addRow(listWrap, Lang::get(L"setting.none"), L"", false, nullptr);
        }
        else {
            // 搜索态：query 与「第一条命中」共用，输入后回车即选第一条。
            auto query = std::make_shared<std::wstring>();
            auto firstPick = std::make_shared<int>(-1);
            auto* popup = gInlinePopup.get();

            const std::wstring noMatchKey = opts.noMatchKey.empty()
                ? L"setting.noMatch" : opts.noMatchKey;
            auto rebuild = [listWrap, listScroll, options, hints, cur, itemH, itemGap,
                            addRow, pickIndex, query, firstPick, popup, opts, noMatchKey,
                            searchable, headerH, pad, edge, maxRows = opts.maxVisibleRows]() {
                listWrap->removeAllChildren();
                *firstPick = -1;
                // 输入法上屏常带空格：统一走 optLowerTrim（小写 + 去首尾空白）
                const std::wstring q = optLowerTrim(*query);

                bool first = true;
                int shownCount = 0;
                // 当前选中项排第一个，其余保持原顺序 —— 列表本身就是"当前值 + 其他"
                std::vector<int> order;
                order.reserve(options.size());
                if (cur >= 0 && cur < (int)options.size()) order.push_back(cur);
                for (int i = 0; i < (int)options.size(); i++)
                    if (i != cur) order.push_back(i);
                for (int idx : order) {
                    const int i = idx;
                    const std::wstring extra = (i < (int)opts.searchKeys.size())
                        ? opts.searchKeys[i] : std::wstring{};
                    if (!q.empty() && !optHit(options[i], extra, q)) continue;
                    if (*firstPick < 0) *firstPick = i;
                    const std::wstring hint = (i < (int)hints.size()) ? hints[i] : std::wstring{};
                    auto* item = addRow(listWrap, options[i], hint, i == cur, [pickIndex, i]() { pickIndex(i); });
                    if (!first) item->setMarginTop(itemGap);
                    first = false;
                    ++shownCount;
                }
                if (first) makeNoMatchLabel(listWrap, itemH, noMatchKey);
                // 高度随搜索结果自适应：最多 maxRows 行，少了就收缩（整行 + 上下各 4px 留白）
                const int rowsShown = (std::max)(1, shownCount > 0
                    ? (maxRows > 0 ? (std::min)(shownCount, maxRows) : shownCount) : 1);
                const float listNow = itemH * (float)rowsShown
                    + itemGap * (float)(std::max)(0, rowsShown - 1);
                if (listScroll) {
                    listScroll->setHeight(listNow);
                    listScroll->scrollTo(0.f);   // 换了结果集：滚回顶部
                }
                if (popup) {
                    // 必须带上外环（edge*2）：构造时按「内容高 + 外环」定尺寸，
                    // 这里只传内容高会让面板凭空矮 2px，底部 4px 留白被裁成 2px。
                    popup->resizeHeight((searchable ? headerH : 0.f) + listNow + pad * 2.f + edge * 2.f);
                    popup->refresh();
                }
            };

            // 搜索框与宿主同属一个 HWND，输入、光标和 IME 都由 TextBox 原生处理。
            wireSearchBox(searchBox, searchClear, query, rebuild);
            popup->onKeyDown = [query, firstPick, pickIndex](UINT key) {
                if (key == VK_RETURN && !query->empty() && *firstPick >= 0) pickIndex(*firstPick);
                else if (key == VK_ESCAPE) pickIndex(-1);
            };

            rebuild();
        }
        auto onDismiss = [btn]() {
            btn->setBorderWidth(1.f);
            destroyPopup();
        };
        if (searchable) gInlinePopup->onDismiss = onDismiss;
        else {
            gPopup->setAnchor(btn);
            gPopup->onDismiss = onDismiss;
        }
        // 构造窗口内层也会订阅宿主事件；延迟到本次点击派发结束后再打开和聚焦。
        auto* app = Ling::App::get();
        auto* nativePopup = gPopup.get();
        auto* inlinePopup = gInlinePopup.get();
        if (app) {
            app->dq.TryEnqueue([nativePopup, inlinePopup]() {
                if (inlinePopup) inlinePopup->open();
                else if (nativePopup) nativePopup->open();
            });
        } else {
            if (inlinePopup) inlinePopup->open();
            else if (nativePopup) nativePopup->open();
        }
    });
}

// ── 通用按钮工厂（4 变体共享骨架）───────────────────────────────────────
enum class BtnVariant { Primary, Outline, Ghost, Destructive };
Ling::Button* makeBtn(Ling::Node* parent, const std::wstring& text,
                      std::function<void()> onClick, float w, BtnVariant v)
{
    auto* b = parent->makeChild<Ling::Button>();
    b->setText(text);
    b->setHeight(SettingTheme::ctrlH);
    if (w > 0.f) b->setWidth(w);
    else         b->setPadding(SettingTheme::sp4, 0, SettingTheme::sp4, 0);
    b->setBorderRadius(SettingTheme::radiusLg);
    b->setFlexDirection(Ling::FlexDirection::Row);
    b->setJustifyContent(Ling::Justify::Center);
    b->setAlignItems(Ling::Align::Center);
    b->setFontSize(SettingTheme::fontBase);
    switch (v) {
    case BtnVariant::Primary:
        b->setBorder(1.f, SettingTheme::primary);
        b->setBg(SettingTheme::primary);
        b->setColor(SettingTheme::primaryForeground);
        b->setHoverBg(SettingTheme::primaryHover);
        b->setHoverColor(SettingTheme::primaryForeground);
        break;
    case BtnVariant::Outline:
        b->setBorder(1.f, SettingTheme::border);
        b->setBg(SettingTheme::card);
        b->setColor(SettingTheme::foreground);
        b->setHoverBg(SettingTheme::outlineHoverBg);   // 深色下变深，避免"悬停反而更浅"
        b->setHoverColor(SettingTheme::foreground);
        break;
    case BtnVariant::Ghost:
        b->setBorder(0.f, 0);
        b->setBg(0);
        b->setColor(SettingTheme::foreground);
        b->setHoverBg(SettingTheme::accent);
        b->setHoverColor(SettingTheme::foreground);
        break;
    case BtnVariant::Destructive:
        // 清空 / 重置这类破坏性按钮：深色 = 暗红底 + 纯白字；浅色 = 白底亮红字 + 轻描边。
        // 两者悬停都只换底色，文字颜色保持不变。
        b->setBorder(1.f, SettingTheme::destructiveBorder);
        if (SettingTheme::isDark()) {
            b->setBg(SettingTheme::destructiveBg);
            b->setColor(0xFFFFFFFFu);
            b->setHoverBg(SettingTheme::destructiveBorder);
            b->setHoverColor(0xFFFFFFFFu);
        } else {
            constexpr uint32_t kLightDestructiveText{ 0xFF272CFFu };   // 浅色主题专用亮红
            b->setBg(SettingTheme::card);
            b->setColor(kLightDestructiveText);
            b->setHoverBg(SettingTheme::destructiveBg);
            b->setHoverColor(kLightDestructiveText);   // 悬停不变字色
        }
        break;
    }
    if (onClick) {
        b->onClick.add([onClick](Ling::Button*) { onClick(); });
    }
    return b;
}

} // namespace

// ─── SettingUi::Popup：独立 WS_POPUP 顶层浮层窗口 ─────────────────────
//   原浮层挂宿主 win->body 下会被窗口客户区裁剪；独立窗口不再受宿主裁剪，
//   可正常超出界面显示。生命周期由全局 gPopup(unique_ptr) 持有。
Popup::Popup(Ling::WinBase* host, float pw, float totalH)
    : Ling::WinBase(), host(host), pw(pw), totalH(totalH)
{
    // DPI 跟随宿主窗口所在显示器（跨屏时由 WM_DPICHANGED 更新）。
    // GetDpiForSystem 的值来自登录时的主显示器，热插拔后可能未更新，不能用于布局。
    dpi = host->dpi;
    // 置顶属性跟随宿主：设置页不是置顶窗，下拉只需压在宿主之上（owner 关系），
    // 不要无条件 HWND_TOPMOST —— 无主的 topmost 浮层每次出现/销毁都会让宿主
    // 原生标题栏重新结算一次激活态，表现为标题栏闪一下。
    DWORD exStyle = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    if (host && host->hwnd && (GetWindowLongPtrW(host->hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST))
        exStyle |= WS_EX_TOPMOST;
    createNativeWindow(exStyle, WS_POPUP);
    // 归属宿主：浮层销毁/宿主失活时不会去激活另一个顶层窗口，也保证它始终压在宿主之上。
    if (host && host->hwnd && hwnd)
        SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(host->hwnd));
}

Popup::~Popup()
{
    if (sOpen == this) sOpen = nullptr;
    uninstallHook();
    removeHostHooks();
    // WinBase::~WinBase 不会销毁 HWND，需在此显式关闭，否则 hwnd 泄漏为幽灵窗口。
    if (hwnd) close();
}

// 吸附模式下，浮层顶部（被盖住的触发框那一条）对命中测试透明：
//  该区域的点击不落在浮层窗口上，而是直接落到宿主窗口的触发框上 —— 也就是"再点一次触发框收回"
//  走的是和未展开时点击触发框完全一样的路径（点选项、点外部不受影响）。
//  HTTRANSPARENT 只在同一线程的窗口之间生效，宿主与浮层同线程，符合条件。
LRESULT Popup::onHitTest(const POINT pos)
{
    if (hitTransparentTop > 0.f && hwnd) {
        POINT pt{ pos.x, pos.y };   // WM_NCHITTEST 的 lParam 是屏幕坐标
        ScreenToClient(hwnd, &pt);
        if (pt.y >= 0 && (float)pt.y < hitTransparentTop) return HTTRANSPARENT;
    }
    return HTCLIENT;
}

void Popup::onCreated()
{
    body->setBg(0);
    // 内容容器以绝对定位铺满窗口客户区，尺寸随窗口物理尺寸变化。
    listBox = body->makeChild<Ling::ScrollerBox>();
    listBox->setPositionType(Ling::Position::Absolute);
    listBox->setSizePercent(100.f, 100.f);
    listBox->setScrollBarVisible(false);   // 下拉弹层不显示滚动条
}

// 静态成员定义：标记当前打开的浮层，供全局低级鼠标钩子回调使用。
SettingUi::Popup* SettingUi::Popup::sOpen = nullptr;

void Popup::open()
{
    // 物理尺寸与 setSize 一致（dpi 换算），但不再拆成 setSize + place()->setPosition 的多次
    // SetWindowPos。每次 SetWindowPos 都会让窗口在"显示/未显示"边界重新结算一次位置与激活态；
    // 加上这些调用原本不带 SWP_NOACTIVATE，浮层在首次显现前后就可能短暂改写前台/激活状态，
    // 表现为宿主（设置窗口）原生标题栏"失焦→回焦"的闪烁。
    w = pw * dpi;
    h = totalH * dpi;
    place();  // 填充 this->x / this->y（屏幕物理坐标；其内部 setPosition 已含 SWP_NOACTIVATE）
    if (hwnd) {
        // 一次性完成 置顶/定位/显示，并强制 SWP_NOACTIVATE：
        // 浮层带 WS_EX_NOACTIVATE，本就不该参与激活；SWP_SHOWWINDOW 让窗口出现，
        // SWP_NOACTIVATE 保证出现瞬间不夺走宿主激活态，宿主始终保持前台/激活，标题栏不闪。
        // 宿主不是置顶窗时只用 HWND_TOP + owner，不做 topmost 层级切换。
        const bool topmostHost = host && host->hwnd &&
            (GetWindowLongPtrW(host->hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
        SetWindowPos(hwnd, topmostHost ? HWND_TOPMOST : HWND_TOP,
                     (int)x, (int)y, (int)w, (int)h,
                     SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    // 打开即挂全局低级鼠标钩子：点击浮层窗口之外的任何位置（其他进程窗口/宿主空白/桌面）
    // 都能命中并关闭浮层，不再依赖宿主是否失焦/失活。同一时刻仅一个浮层 → sOpen 单例。
    sOpen = this;
    installHook();
    if (host) {
        // 点击宿主窗口区域（popup 之外）→ 关闭浮层。popup 是独立窗口，其自身的
        // 鼠标消息不会传回宿主，故宿主 onMouseDown 即代表点到外部。
        mouseTok = host->onMouseDown.add([this](POINT, bool) {
            if (onDismiss) onDismiss();
            else destroyPopup();
        });
        // 宿主内容滚动 → 重定位到按钮当前可见位置。
        wheelTok = host->onMouseWheel.add([this](POINT, float) { place(); });
    }
    refresh();
}

void Popup::place()
{
    if (!hwnd || !anchor || !host->hwnd) return;
    // anchor->x/y 是"未滚动"的窗口客户区物理坐标，需扣掉祖先 ScrollerBox 的滚动偏移
    // 得按钮当前可见物理位置，再经 ClientToScreen 转成屏幕物理坐标。
    float sy = 0.f;
    for (Ling::Node* p = anchor->parent; p; p = p->parent) {
        if (auto* sb = castAs<Ling::ScrollerBox>(p)) sy += sb->getScrollY();
    }
    // 顶部吸附（下拉一体展开）：浮层左缘/上缘与锚定按钮完全对齐，直接盖住按钮，
    //  两者同宽 + 面板首行复刻按钮 → 展开后看起来就是一整块面板，不做底部翻转。
    if (attachTop) {
        POINT tl{ static_cast<LONG>(anchor->x), static_cast<LONG>(anchor->y - sy) };
        ClientToScreen(host->hwnd, &tl);
        // 面板四周各留了 1px 外环（见 bindPopup），窗口左上角相应回退 1px，
        // 面板内容（首行）才能与触发框严格对齐。
        setPosition(tl.x - (LONG)attachInset, tl.y - (LONG)attachInset);
        return;
    }
    // 触发按钮与浮层之间留 4px（设计单位 → 物理像素）间距，不再紧贴按钮下缘。
    const LONG gap = static_cast<LONG>(4.f * dpi);
    // 默认向下弹出：定位到锚定按钮正下缘 + 间距。
    POINT pt{ static_cast<LONG>(anchor->x), static_cast<LONG>(anchor->y - sy + anchor->h) + gap };
    ClientToScreen(host->hwnd, &pt);
    MONITORINFO mi{ sizeof(MONITORINFO) };
    const HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    if (mon) GetMonitorInfo(mon, &mi);
    LONG px = pt.x;
    LONG py = pt.y;
    // 按钮贴近屏幕右缘时，向左展开到"浮层右缘与按钮右缘对齐"，避免整块浮层出屏。
    const LONG aRight = pt.x + static_cast<LONG>(anchor->w);
    if (mon && px + static_cast<LONG>(w) > mi.rcWork.right - gap)
        px = aRight - static_cast<LONG>(w);
    if (mon && px < mi.rcWork.left) px = mi.rcWork.left;
    // 按钮贴近屏幕底部时，向下弹出会超出工作区被裁剪（发送按钮下拉被截断）→ 翻转向上。
    if (mon && py + static_cast<LONG>(h) > mi.rcWork.bottom) {
        POINT top{ static_cast<LONG>(anchor->x), static_cast<LONG>(anchor->y - sy) };
        ClientToScreen(host->hwnd, &top);
        py = top.y - static_cast<LONG>(h) - gap;
    }
    setPosition(px, py);
}

void Popup::resizeHeight(float newTotalH)
{
    if (!hwnd || newTotalH <= 0.f) return;
    if (std::abs(newTotalH - totalH) < 0.5f) return;
    totalH = newTotalH;
    h = totalH * dpi;
    place();   // 重新算屏幕位置（贴底时可能翻到上面）
    SetWindowPos(hwnd, nullptr, (int)x, (int)y, (int)w, (int)h,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    refresh();
}

void Popup::removeHostHooks()
{
    if (host) {
        host->onMouseDown.remove(mouseTok);
        host->onMouseWheel.remove(wheelTok);
    }
}

// ─── 全局低级鼠标钩子：点击浮层之外的任意位置即关闭 ────────────────────
//   Popup 是带 WS_EX_NOACTIVATE 的独立置顶窗口：点击其他进程窗口时宿主（设置窗口）失焦失活，
//   但 Popup 自身不参与激活、也不会收到任何失活通知，导致其持续悬浮在其他窗口之上。
//   办法：浮层打开期间挂 WH_MOUSE_LL 钩子，捕获全系统鼠标按下事件；若落点不在浮层窗口
//   内（其他进程窗口 / 宿主空白 / 桌面），立即关闭浮层。这是"点击外部即关闭"的确定性实现，
//   不依赖宿主焦点状态机，也天然满足所有下拉互斥（同一时刻仅 sOpen 一个）。
LRESULT CALLBACK Popup::lowLevelProc(int code, WPARAM wParam, LPARAM lParam)
{
    if (code == HC_ACTION) {
        if (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN) {
            if (sOpen && sOpen->hwnd) {
                auto* ms = reinterpret_cast<MSLLHOOKSTRUCT*>(lParam);
                HWND h = WindowFromPoint(ms->pt);
                // 点击落在浮层内（含其内所有自绘子项，均映射到 Popup 单一顶层层 HWND）
                // → 由浮层自身处理；其它任何落点 → 关闭浮层。
                if (h != sOpen->hwnd) {
                    // 左键落在其锚定/触发按钮上 → 交给按钮 onClick 做开关切换（点开/点关），
                    // 钩子不干预。钩子在消息派发前运行，若在此关闭浮层，按钮 onClick 会因 gPopup
                    // 已为 null 而重新展开，"点击第二下关闭"失效。故锚定/触发按钮上的点击留给 onClick 处理。
                    // 注意：触发按钮可与锚定按钮不同（如 Tab ▾ 触发、菜单却左对齐胶囊整体），
                    // 此时须同时识别 trigger，否则点击触发按钮会被当作"外部点击"先关闭、再被 onClick 重开。
                    auto buttonHit = [&](Ling::Button* btn) {
                        if (!btn) return false;
                        float sy = 0.f;
                        for (auto* p = btn->parent; p; p = p->parent)
                            if (auto* sb = castAs<Ling::ScrollerBox>(p)) sy += sb->getScrollY();
                        POINT tl{ static_cast<LONG>(btn->x), static_cast<LONG>(btn->y - sy) };
                        ClientToScreen(sOpen->host->hwnd, &tl);
                        RECT rc{ tl.x, tl.y, tl.x + (LONG)btn->w, tl.y + (LONG)btn->h };
                        return !!PtInRect(&rc, ms->pt);
                    };
                    bool onAnchor = false;
                    if (wParam == WM_LBUTTONDOWN && sOpen->host && sOpen->host->hwnd) {
                        onAnchor = buttonHit(sOpen->anchor) ||
                                   (sOpen->trigger && sOpen->trigger != sOpen->anchor && buttonHit(sOpen->trigger));
                    }
                    if (!onAnchor) {
                        if (sOpen->onDismiss) sOpen->onDismiss();
                        else destroyPopup();
                    }
                }
            }
        }
    }
    // 必须放行，否则会消费全系统的鼠标消息（浮层内部点击、其他进程窗口点击均受影响）。
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

void Popup::installHook()
{
    if (mouseHook) return;
    mouseHook = SetWindowsHookExW(WH_MOUSE_LL, lowLevelProc, GetModuleHandleW(nullptr), 0);
}

void Popup::uninstallHook()
{
    if (mouseHook) {
        UnhookWindowsHookEx(mouseHook);
        mouseHook = nullptr;
    }
}

// ─── 自绘颜色选择器浮层（设置页 / 演示画布的自定义颜色统一入口）────────────
//  复用图片编辑器的取色板 ImageEditColorPicker：色板 / 色相 / 透明度 / 色号 / 吸管 / 预设色。
//  独立 WS_POPUP 顶层窗：不抢宿主激活（WS_EX_NOACTIVATE）、归属宿主（GWLP_HWNDPARENT），
//  点窗口外任意处即关（WH_MOUSE_LL，与 SettingUi::Popup 同一套思路）。
namespace {

class ColorPickerPopup : public Ling::WinBase
{
public:
    ColorPickerPopup(Ling::WinBase* host, Ling::Button* anchor, uint32_t rgba,
        int percent, int minPercent, int maxPercent,
        std::function<void(uint32_t, int)> apply)
        : host_(host), anchor_(anchor), apply_(std::move(apply))
    {
        dpi = (host && host->dpi > 0.f) ? host->dpi : 1.f;
        rgba_ = rgba;
        minPct_ = std::clamp(minPercent, 0, 99);
        maxPct_ = std::clamp(maxPercent, minPct_ + 1, 100);
        percent_ = std::clamp(percent, minPct_, maxPct_);
        DWORD ex = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
        if (host && host->hwnd && (GetWindowLongPtrW(host->hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST))
            ex |= WS_EX_TOPMOST;
        createNativeWindow(ex, WS_POPUP);
        if (host && host->hwnd && hwnd)
            SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(host->hwnd));
    }

    ~ColorPickerPopup()
    {
        unhook();
        if (hwnd) { close(); hwnd = nullptr; }
    }

    void open()
    {
        setSize(kLogicalW, kLogicalH);
        buildPicker();
        place();
        if (hwnd) {
            const bool topmostHost = host_ && host_->hwnd
                && (GetWindowLongPtrW(host_->hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
            SetWindowPos(hwnd, topmostHost ? HWND_TOPMOST : HWND_TOP,
                (int)x, (int)y, (int)w, (int)h,
                SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
        installHook();
        refresh();
    }

    // 立即隐藏 + 解钩（真正的析构由调度队列延后，避免在事件/钩子派发中途销毁窗口）
    void shutdown()
    {
        unhook();
        if (picker_) picker_->cancelPicking();
        if (hwnd && GetFocus() == hwnd && host_ && host_->hwnd) SetFocus(host_->hwnd);
        if (hwnd) hide();
    }

    Ling::WinBase* hostWindow() const { return host_; }
    Ling::Button* anchorButton() const { return anchor_; }
    bool isPicking() const { return picker_ && picker_->isPicking(); }

    bool containsScreenPoint(POINT pt) const
    {
        if (!hwnd) return false;
        RECT wr{};
        return GetWindowRect(hwnd, &wr) && PtInRect(&wr, pt) != FALSE;
    }

    // 鼠标落点是否在触发色块上（落在它上面的点击交给按钮 onClick 做开/关切换）
    bool isAnchorAt(POINT pt) const
    {
        if (!anchor_ || !host_ || !host_->hwnd) return false;
        const RECT rc = anchorScreenRect();
        return PtInRect(&rc, pt) != FALSE;
    }

protected:
    void onCreated() override
    {
        body->setBg(0);
    }

private:
    void buildPicker()
    {
        // 设置页的取色板跟随「软件外观」的深浅色主题（不是截图工具栏主题）；
        // ImageEditTheme 是取色板配色的来源，先把当前软件主题刷进去再建面板。
        ImageEditTheme::apply();
        picker_ = body->makeChild<ImageEditColorPicker>();
        picker_->startFloating(rgba_, percent_, minPct_, maxPct_,
            [this](uint32_t rgba, int pct) {
                rgba_ = rgba;
                percent_ = pct;
                if (apply_) apply_(rgba, pct);
            },
            [this]() { SettingUi::closeColorPicker(host_); },
            false,    // 截图属性栏同款「气泡 + 箭头」外壳（自带描边，不再额外盖框）
            true);    // 配色跟随软件主题（软件外观的浅色 / 深色）
        // 点预设色 = 选完即走（与截图属性栏取色板一致）；点浮层外也能收起
        picker_->setCloseOnPreset(true);
        picker_->attachInput();
        onKeyDown.add([this](UINT key) {
            if (key == VK_ESCAPE) SettingUi::closeColorPicker(host_);
        });
    }
    static constexpr float kLogicalW{ ImageEditColorPicker::kLogicalW };
    static constexpr float kLogicalH{ ImageEditColorPicker::kLogicalH + ToolbarTheme::caretSize };

    RECT anchorScreenRect() const
    {
        RECT rc{};
        if (!anchor_ || !host_ || !host_->hwnd) return rc;
        float sy = 0.f;
        for (Ling::Node* p = anchor_->parent; p; p = p->parent)
            if (auto* sb = castAs<Ling::ScrollerBox>(p)) sy += sb->getScrollY();
        POINT tl{ static_cast<LONG>(anchor_->x), static_cast<LONG>(anchor_->y - sy) };
        POINT br{ tl.x + static_cast<LONG>(anchor_->w), tl.y + static_cast<LONG>(anchor_->h) };
        ClientToScreen(host_->hwnd, &tl);
        ClientToScreen(host_->hwnd, &br);
        return RECT{ tl.x, tl.y, br.x, br.y };
    }

    void place()
    {
        if (!hwnd || !anchor_ || !host_ || !host_->hwnd) return;
        const RECT ar = anchorScreenRect();
        if (ar.right <= ar.left || ar.bottom <= ar.top) return;
        const RECT work = ToolbarChrome::workAreaNear(ar);
        const float anchorCX = (float)(ar.left + ar.right) * 0.5f;
        // 与截图属性栏取色板同一套气泡落点：默认上弹（窗口在色块上方、箭头朝下），
        // 上方空间不够时由 placeBubble 自动翻到下弹；横向超出屏幕时夹紧，箭头仍指向色块。
        const auto p = ToolbarChrome::placeBubble(
            work, (float)ar.top, (float)ar.bottom, w, h, ToolbarTheme::propBubbleGap,
            anchorCX - w * 0.5f, anchorCX, false, tipDown_, arrowX_, x, y);
        tipDown_ = p.tipDown;
        arrowX_ = p.arrowX;
        if (picker_) picker_->setFloatingBubble(arrowX_, tipDown_, false);
        if (p.moved) setPosition(p.x, p.y);
    }

    void installHook()
    {
        if (hook_) return;
        hook_ = SetWindowsHookExW(WH_MOUSE_LL, colorPickerMouseProc, GetModuleHandleW(nullptr), 0);
    }
    void unhook()
    {
        if (hook_) { UnhookWindowsHookEx(hook_); hook_ = nullptr; }
    }

    static LRESULT CALLBACK colorPickerMouseProc(int code, WPARAM wParam, LPARAM lParam);

    Ling::WinBase* host_{ nullptr };
    Ling::Button* anchor_{ nullptr };
    ImageEditColorPicker* picker_{ nullptr };
    std::function<void(uint32_t, int)> apply_;
    uint32_t rgba_{ 0xFFFFFFFFu };
    int percent_{ 100 };
    int minPct_{ 10 };
    int maxPct_{ 100 };
    bool tipDown_{ false };   // 气泡在锚点上方、箭头朝下
    float arrowX_{ 0.f };     // 箭头在窗口内的横坐标（物理像素）
    HHOOK hook_{ nullptr };
};

std::unique_ptr<ColorPickerPopup> gColorPicker;

// 全局低级鼠标钩子：左/右/中键按下在浮层（及其触发色块）之外 → 关闭。
// 吸色模式期间不干预：取色板已 SetCapture，外部点击由取色板自己取色并结束。
LRESULT CALLBACK ColorPickerPopup::colorPickerMouseProc(int code, WPARAM wParam, LPARAM lParam)
{
    if (code == HC_ACTION && gColorPicker && gColorPicker->hwnd
        && (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN)) {
        auto* ms = reinterpret_cast<MSLLHOOKSTRUCT*>(lParam);
        if (!gColorPicker->isPicking() && !gColorPicker->containsScreenPoint(ms->pt)) {
            // 左键点在触发色块上：不在这里关，交给按钮 onClick 判断开关切换
            const bool onAnchor = (wParam == WM_LBUTTONDOWN) && gColorPicker->isAnchorAt(ms->pt);
            if (!onAnchor) SettingUi::closeColorPicker(nullptr);
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

void retireColorPicker()
{
    if (!gColorPicker) return;
    auto pending = std::make_shared<std::unique_ptr<ColorPickerPopup>>(std::move(gColorPicker));
    (*pending)->shutdown();   // 立即隐藏/解钩；窗口析构推迟到调度队列
    auto* app = Ling::App::get();
    if (app) app->dq.TryEnqueue([pending]() mutable { pending->reset(); });
    else pending->reset();
}

} // namespace

bool openColorPicker(Ling::WinBase* host, Ling::Button* anchor,
    uint32_t rgba, int percent, int minPercent, int maxPercent,
    std::function<void(uint32_t rgba, int percent)> onApply)
{
    if (!host || !anchor) return false;
    if (gColorPicker && gColorPicker->anchorButton() == anchor) {
        retireColorPicker();   // 再点同一色块 = 收起
        return false;
    }
    retireColorPicker();
    closePopup(host);          // 与下拉互斥（同宿主的下拉先收起）
    auto popup = std::make_unique<ColorPickerPopup>(host, anchor, rgba, percent,
        minPercent, maxPercent, std::move(onApply));
    popup->open();
    gColorPicker = std::move(popup);
    return true;
}

void closeColorPicker(Ling::WinBase* host)
{
    if (!gColorPicker) return;
    if (host && gColorPicker->hostWindow() != host) return;
    retireColorPicker();
}

bool isColorPickerOpen(Ling::WinBase* host, Ling::Button* anchor)
{
    if (!gColorPicker) return false;
    if (host && gColorPicker->hostWindow() != host) return false;
    if (anchor && gColorPicker->anchorButton() != anchor) return false;
    return true;
}

// ─── SettingUi::HoverTip：悬停气泡（圆角矩形 + 底部小三角）───────────────
//   外壳直接复用工具栏停悬气泡那套 ToolbarChrome::paintPropBubble（一体闭合路径，
//   圆角与三角接缝处不会多出一条描边）；宽度自适应内容 —— 文字少时不强制宽度（贴合文字），
//   只有超过最大宽度 kTipW 的长文本才限宽折行。
namespace {
constexpr float kTipW{ 280.f };     // 气泡最大宽度；文本自然宽超过它才限宽折行
constexpr float kTipPadX{ 12.f };   // 文本左右内边距（比系统 tooltip 宽）
constexpr float kTipPadY{ 8.f };    // 文本上下内边距（比系统 tooltip 高）
constexpr float kTipGap{ 4.f };     // 三角尖端到锚定控件边缘的间距
constexpr float kTipProbeH{ 400.f };// 首次测量的探测高度（只为取折行后的文本高）
// 锚点与气泡之间那一两个像素的缝：光标跨缝时按"已经在气泡上"算，才能移到气泡里
constexpr float kTipJoinSlack{ 12.f };
// 颜色按 RRGGBBAA 解析（Ling::Color 的约定）
// 气泡配色随主题反转：浅色模式深底白字（更醒目），深色模式浅底深字（在暗背景上才跳出来）
uint32_t tipBg() { return SettingTheme::primary; }
uint32_t tipFg() { return SettingTheme::primaryForeground; }
}

// ============================================================================
//  弹层里的「搜索框 + 选项列表」
// ============================================================================
namespace {
constexpr float kOptSearchTop{ 4.f };     // 搜索框上边距
constexpr float kOptSearchH{ 26.f };      // 搜索框高度
constexpr float kOptSearchBottom{ 6.f };  // 搜索框与列表之间

std::wstring optLowerTrim(std::wstring s)
{
    for (auto& c : s) c = (wchar_t)towlower(c);
    size_t b = 0, e = s.size();
    while (b < e && iswspace(s[b])) ++b;
    while (e > b && iswspace(s[e - 1])) --e;
    return s.substr(b, e - b);
}

// 命中判据：选项文字（子串 / 汉字拼音首字母）+ 附加搜索键（如语言代码）
bool optHit(const std::wstring& label, const std::wstring& extra, const std::wstring& q)
{
    if (TextInitials::nameHits(label, q)) return true;
    if (extra.empty()) return false;
    std::wstring key = extra;
    for (auto& c : key) c = (wchar_t)towlower(c);
    return key.find(q) != std::wstring::npos;
}
}

float popupOptionListHeight(int itemCount, float itemH, float itemGap, int maxRows, bool searchable,
    float searchRowH)
{
    const int shown = (maxRows > 0) ? (std::max)(1, (std::min)(itemCount, maxRows))
                                    : (std::max)(1, itemCount);
    const float rowsH = itemH * (float)shown + itemGap * (float)(std::max)(0, shown - 1);
    const float sH = (searchRowH > 0.f) ? searchRowH : itemH;
    // 布局：搜索行 + 上下各 4px 留白包住「只装整行」的滚动区。
    // 留白必须计入总高且由外层间隔节点占掉，否则会全部堆到面板底部（底边比左右宽一截）。
    return sH * (searchable ? 1.f : 0.f) + rowsH + 8.f;
}

// 搜索框那一行（插件页下拉 / 快捷翻译语言栏共用，别再各写一份）：
// 与选项行同高、同左右留白；与宿主同属一个 HWND，直接使用 TextBox 的光标、选区和 IME。
SearchRow makeSearchRow(Ling::Node* parent, float rowH, float sidePad, float textPad,
    const std::wstring& placeholder, std::function<void()> onArrow, float arrowFontSize)
{
    SearchRow r;
    // 整行就是一个"触发框"：选中底色、直角（顶部圆角由面板裁剪）、左侧文字、右侧箭头
    r.wrap = parent->makeChild<Ling::Node>();
    r.wrap->setWidthPercent(100.f);
    r.wrap->setHeight(rowH);
    r.wrap->setFlexShrink(0.f);
    r.wrap->setFlexDirection(Ling::FlexDirection::Row);
    r.wrap->setAlignItems(Ling::Align::Center);
    r.wrap->setPadding(sidePad, 0.f, sidePad, 0.f);
    r.wrap->setBg(SettingTheme::popupSelBg);

    r.box = r.wrap->makeChild<Ling::TextBox>();
    r.box->setWidth(0.f);
    r.box->setFlexGrow(1.f);
    r.box->setFlexShrink(1.f);
    r.box->setHeight(rowH);
    r.box->setBg(0);
    r.box->setBorder(0.f, 0);
    r.box->setBorderRadius(0.f);
    r.box->setPadding(textPad, 0.f, 0.f, 0.f);
    r.box->setFontSize(SettingTheme::fontBase);
    r.box->setColor(SettingTheme::popupFg);
    r.box->setCaretColor(SettingTheme::popupFg);
    r.box->setSelectionBgColor(Ling::Color(0x34C75966u));
    r.box->setPlaceholder(placeholder);
    r.box->setPlaceholderColor(SettingTheme::placeholder);
    r.box->setSingleLine(true);
    r.box->setVerticalCenter(true);

    // 右侧箭头：与弹层首行完全同一套（FlipVLabel，展开态 = 垂直镜像的向上箭头）。
    // 右侧留白与原下拉按钮一致，字号也可随触发按钮覆盖，避免展开后箭头横移或变大小。
    // 用 Button 承载：点击收起、悬停手型光标（与别的可点按钮一致）。
    auto* arrow = r.wrap->makeChild<FlipVButton>();
    const float arrowSize = arrowFontSize > 0.f ? arrowFontSize : Icon::DropSize;
    arrow->setText(Icon::Dropdown);
    arrow->setFontFamily(Icon::Family);
    arrow->setFontSize(arrowSize);
    arrow->setColor(SettingTheme::textMuted);
    arrow->setHoverColor(SettingTheme::popupFg);
    arrow->setBg(0);
    arrow->setHoverBg(0);
    arrow->setBorder(0.f, 0);
    arrow->setBorderRadius(0.f);
    arrow->setPadding(0.f, 0.f, 0.f, 0.f);
    arrow->setFlexShrink(0.f);
    arrow->setWidth(arrowSize);
    arrow->setHeight(16.f);
    arrow->setMarginLeft(6.f);
    arrow->setMarginRight(textPad);
    if (onArrow) arrow->onClick.add([onArrow](Ling::Button*) { onArrow(); });
    return r;
}


template <typename PopupT>
PopupOptionList buildPopupOptionList(PopupT* popup, float extraH,
    const std::vector<std::wstring>& items, int current,
    float itemH, float itemGap, int maxRows, bool searchable,
    const std::wstring& placeholder, const std::vector<std::wstring>& searchKeys,
    std::function<void(int)> onPick, std::function<void()> onCancel,
    float searchRowH, float searchArrowSize)
{
    PopupOptionList out;
    out.height = popupOptionListHeight((int)items.size(), itemH, itemGap, maxRows, searchable, searchRowH);
    Ling::Node* host = popup ? popup->box() : nullptr;
    Ling::WinBase* win = popup ? popup->hostWindow() : nullptr;
    if (!host) return out;

    const std::wstring searchTip = !placeholder.empty()
        ? placeholder : Lang::get(L"setting.searchPlaceholder");
    Ling::TextBox* searchBox = nullptr;
    Ling::Button* searchClear = nullptr;
    SearchRow searchRow;

    if (searchable) {
        // 与插件页下拉共用 makeSearchRow / makeSearchClearButton：同高、同左右留白、同底色
        const float rowH = (searchRowH > 0.f ? searchRowH : itemH);
        searchRow = makeSearchRow(host, rowH, 0.f, 10.f, searchTip, onCancel, searchArrowSize);
        searchBox = searchRow.box;
        searchClear = createSearchClearButton(searchRow.wrap, rowH);
    }

    // 选项多时：列表装进固定高度的内层滚动区，搜索框不跟着滚。
    const bool limited = searchable || maxRows > 0;
    Ling::ScrollerBox* listScroll = nullptr;
    Ling::Node* listHost = nullptr;
    if (limited) {
        // 上方 4px 间隔：搜索行与选项之间（总高里已计入，不能堆到面板底部）
        auto* gapTop = host->makeChild<Ling::Node>();
        gapTop->setHeight(4.f);
        gapTop->setFlexShrink(0.f);
        const float sH = (searchable ? (searchRowH > 0.f ? searchRowH : itemH) : 0.f);
        const float listH = out.height - sH - 8.f;   // 视口只装整行
        listScroll = host->makeChild<Ling::ScrollerBox>();
        listScroll->setWidthPercent(100.f);
        listScroll->setHeight(listH);
        listScroll->setFlexShrink(0.f);
        listScroll->setScrollBarVisible(false);   // 下拉不要滚动条：滚轮照常可用
        listScroll->setScrollStep(itemH + itemGap);   // 整行滚动，不裁剪选项
        listHost = listScroll->content;
        listHost->setWidthPercent(100.f);
        listHost->setFlexDirection(Ling::FlexDirection::Column);
        // 滚动区内只留左右留白：垂直留白由上下间隔节点提供
        listHost->setPadding(4.f, 0.f, 4.f, 0.f);
        auto* gapBottom = host->makeChild<Ling::Node>();
        gapBottom->setHeight(4.f);
        gapBottom->setFlexShrink(0.f);
    }
    else {
        // 不滚动：单独的容器（不能直接拿 host —— 它是 ScrollerBox，清空子节点会把 content 一起删掉）
        listHost = host->makeChild<Ling::Node>();
        listHost->setWidthPercent(100.f);
        listHost->setFlexDirection(Ling::FlexDirection::Column);
        listHost->setPadding(4.f, 4.f, 4.f, 4.f);
    }

    auto addRow = [itemH](Ling::Node* parent, const std::wstring& text, int index, bool sel,
                          std::function<void(int)> onPick) {
        auto* it = parent->makeChild<Ling::Button>();
        it->setText(text);
        it->setHeight(itemH);
        it->setWidthPercent(100.f);
        it->setFlexDirection(Ling::FlexDirection::Row);
        it->setJustifyContent(Ling::Justify::Start);
        it->setAlignItems(Ling::Align::Center);
        it->setPadding(kDdlItemPadX, 0, kDdlItemPadX, 0);
        it->setBorderRadius(SettingTheme::radiusInner);   // 与外框同心
        it->setColor(SettingTheme::popupFg);
        // 悬停文字与常态同色：不设就退回 Button 默认深灰，在深色浮层上看不见
        it->setHoverColor(SettingTheme::popupFg);
        it->setBg(sel ? SettingTheme::popupSelBg : 0);
        it->setHoverBg(SettingTheme::popupSelBg);
        it->onClick.add([onPick, index](Ling::Button*) { if (onPick) onPick(index); });
        return it;
    };

    auto query = std::make_shared<std::wstring>();
    auto firstPick = std::make_shared<int>(-1);
    auto rebuild = [=]() {
        listHost->removeAllChildren();
        *firstPick = -1;
        const std::wstring q = optLowerTrim(*query);
        bool first = true;
        int shownCount = 0;
        // 当前项排第一个，其余保持原顺序（列表本身可正常滚动）
        std::vector<int> order;
        order.reserve(items.size());
        if (current >= 0 && current < (int)items.size()) order.push_back(current);
        for (int i = 0; i < (int)items.size(); i++)
            if (i != current) order.push_back(i);
        for (int idx : order) {
            const int i = idx;
            const std::wstring extra = (i < (int)searchKeys.size()) ? searchKeys[i] : std::wstring{};
            if (!q.empty() && !optHit(items[i], extra, q)) continue;
            if (*firstPick < 0) *firstPick = i;
            auto* it = addRow(listHost, items[i], i, i == current, onPick);
            if (!first) it->setMarginTop(itemGap);
            first = false;
            ++shownCount;
        }
        if (first) makeNoMatchLabel(listHost, itemH, L"setting.noMatch");
        // 高度随结果自适应：最多 maxRows 行，少了就收缩
        if (searchable || maxRows > 0) {
            const int rowsShown = (std::max)(1, shownCount > 0 ? (std::min)(shownCount, maxRows > 0 ? maxRows : shownCount)
                                                              : 1);
            const float listH = itemH * (float)rowsShown + itemGap * (float)(std::max)(0, rowsShown - 1);
            if (listScroll) listScroll->setHeight(listH);
            if (popup) popup->resizeHeight(extraH + (searchable ? (searchRowH > 0.f ? searchRowH : itemH) : 0.f) + listH + 8.f);
        }
        if (listScroll) listScroll->scrollTo(0.f);   // 换了结果集：滚回顶部
        if (win) win->refresh();
    };
    if (searchBox) {
        wireSearchBox(searchBox, searchClear, query, rebuild);
        if constexpr (std::is_same_v<PopupT, InlinePopup>) {
            if (popup) {
                popup->onKeyDown = [query, firstPick, onPick, onCancel](UINT key) {
                    if (key == VK_RETURN && !query->empty() && *firstPick >= 0 && onPick) onPick(*firstPick);
                    else if (key == VK_ESCAPE && onCancel) onCancel();
                };
            }
        }
    }

    rebuild();
    return out;
}

PopupOptionList popupOptionList(InlinePopup* popup, float extraH,
    const std::vector<std::wstring>& items, int current,
    float itemH, float itemGap, int maxRows, bool searchable,
    const std::wstring& placeholder, const std::vector<std::wstring>& searchKeys,
    std::function<void(int)> onPick, std::function<void()> onCancel,
    float searchRowH, float searchArrowSize)
{
    return buildPopupOptionList(popup, extraH, items, current, itemH, itemGap, maxRows,
        searchable, placeholder, searchKeys, std::move(onPick), std::move(onCancel),
        searchRowH, searchArrowSize);
}

PopupOptionList popupOptionList(Popup* popup, float extraH,
    const std::vector<std::wstring>& items, int current,
    float itemH, float itemGap, int maxRows, bool searchable,
    const std::wstring& placeholder, const std::vector<std::wstring>& searchKeys,
    std::function<void(int)> onPick, std::function<void()> onCancel,
    float searchRowH, float searchArrowSize)
{
    return buildPopupOptionList(popup, extraH, items, current, itemH, itemGap, maxRows,
        searchable, placeholder, searchKeys, std::move(onPick), std::move(onCancel),
        searchRowH, searchArrowSize);
}

HoverTip::HoverTip(Ling::WinBase* host) : Ling::WinBase(), host(host)
{
    if (host) {
        dpi = host->dpi;
        // 兜底：按钮 onLeave 偶发漏掉（快速移出/页面重建）时，宿主鼠标移动即可收掉气泡。
        // 只订阅一次；anchor 在每次悬停时更新。光标已经在气泡上就留着（可以点里面的东西）。
        moveTok = host->onMouseMove.add([this](POINT pos) {
            if (!isVisible || !anchor) return;
            if (pos.x == INT_MAX || !anchor->isPosIn(pos)) {
                // 密集控件（卡片网格）不等"光标移到气泡上"的缓冲：锚点一失焦就收，
                // 否则气泡盖住旁边卡片，鼠标移过去既收不掉旧提示、也触发不了新提示
                if (dismissOnLeave_ || !cursorOverTip(kTipJoinSlack)) hideTip();
            }
        });
    }
    createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP);
}

HoverTip::~HoverTip()
{
    if (host) host->onMouseMove.remove(moveTok);
    // WinBase::~WinBase 不销毁 HWND，需显式关闭，否则残留成幽灵窗口。
    if (hwnd) close();
}

void HoverTip::onCreated()
{
    // 光标离开气泡窗口就立刻收（与工具栏的悬停气泡一致）：不依赖宿主收不收得到鼠标消息，
    // 所以从气泡上移去别的窗口也会马上消失。刚弹出时的那次"离开"不算（光标还在外面）。
    onMouseMove.add([this](POINT pos) {
        if (pos.x == INT_MAX || pos.y == INT_MAX) {
            if (enteredTip_) {
                enteredTip_ = false;
                hideTip();
            }
            return;
        }
        enteredTip_ = true;
    });
    auto d2d = Ling::D2D::get();
    if (d2d && d2d->deviceContext) {
        d2d->deviceContext->CreateSolidColorBrush(
            Ling::Color(tipBg()).getD2DColor(), brushBg.GetAddressOf());
    }
    body->setBg(0);
    // 外壳（圆角 + 三角）由 Canvas 手绘；节点层只负责文本。
    canvas = body->makeChild<Ling::Canvas>();
    canvas->setPositionType(Ling::Position::Absolute);
    canvas->setSizePercent(100.f, 100.f);
    content = body->makeChild<Ling::Node>();
    content->setPositionType(Ling::Position::Absolute);
    content->setPosition(Ling::Edge::Left, 0.f);
    content->setPosition(Ling::Edge::Right, 0.f);
    content->setFlexDirection(Ling::FlexDirection::Column);
    content->setAlignItems(Ling::Align::Center);
    content->setJustifyContent(Ling::Justify::Center);
    content->setPadding(kTipPadX, kTipPadY, kTipPadX, kTipPadY);
    // 三角所在一侧让给外壳：文本区避开它（与 paintPropBubble 的 ContentPad 配套）
    ToolbarChrome::applyPropBubbleContentPad(content, tipDown);
    label = content->makeChild<Ling::Label>();
    label->setFontSize(SettingTheme::fontSm);
    label->setColor(Ling::Color(tipFg()));
}

void HoverTip::layout()
{
    Ling::WinBase::layout();
    if (!canvas || !brushBg) return;
    auto ctx = canvas->startPaint();
    if (!ctx) return;
    ctx->Clear(0);
    // 无描边（0.f）：只填 #E5E5E5 底，气泡不带边框
    ToolbarChrome::paintPropBubble(ctx, w, h, dpi, brushBg.Get(), arrowX, tipDown, 0.f);
    canvas->finishPaint();
}

void HoverTip::bind(Ling::Button* btn, const std::wstring& t)
{
    // 每次悬停时才把锚点/文本切到本按钮：同一个气泡实例可服务页面上任意多个「?」。
    btn->onEnter.add([this, btn, t](Ling::Button*) { showFor(btn, t); });
    btn->onLeave.add([this, btn](Ling::Button*) { hideFor(btn); });
}

void HoverTip::showFor(Ling::Node* owner, const std::wstring& t, bool noWrap)
{
    if (!owner) return;
    anchor = owner;
    text = t;
    noWrap_ = noWrap;
    showNow();
}

void HoverTip::hideFor(Ling::Node* owner)
{
    if (anchor != owner) return;
    // 密集控件（卡片网格）：锚点一失焦立刻收，不等光标"移到气泡上"
    if (dismissOnLeave_) {
        hideTip();
        return;
    }
    // 光标正往气泡上挪（含跨过锚点与气泡之间那一两个像素的缝）：留着，
    // 等真的离开气泡时由气泡自身的鼠标离开事件立刻收
    if (cursorOverTip(kTipJoinSlack)) return;
    hideTip();
}

bool HoverTip::cursorOverTip(float inflate) const
{
    if (!isVisible || !hwnd) return false;
    POINT cur{};
    if (!GetCursorPos(&cur)) return false;
    RECT r{};
    if (!GetWindowRect(hwnd, &r)) return false;
    const LONG m = static_cast<LONG>(std::lround(inflate * dpi));
    return cur.x >= r.left - m && cur.x < r.right + m
        && cur.y >= r.top - m && cur.y < r.bottom + m;
}

void HoverTip::hideTip()
{
    if (!isVisible) return;
    enteredTip_ = false;
    hide();
    isVisible = false;
    if (onHidden) onHidden();
}

void HoverTip::showNow()
{
    if (!host || !anchor || !label || !hwnd) return;
    label->setText(text);
    if (!isVisible) settleAtAnchor();
    const float d = dpi > 0.f ? dpi : 1.f;
    // 宽度自适应：先按"不限宽"测一次文本自然宽（物理像素 → 逻辑），
    //   · 自然宽 <= 内容区上限：不强制宽度，气泡贴合文字（含左右内边距）；
    //   · 超过上限：用最大宽度 kTipW，超出的部分由 Text 在该宽度内折行。
    const float maxContentW = kTipW - kTipPadX * 2.f;
    float naturalW = 0.f;
    if (auto lay = Ling::D2D::makeTextLayout(text, SettingTheme::fontSm * d)) {
        DWRITE_TEXT_METRICS m{};
        if (SUCCEEDED(lay->GetMetrics(&m))) naturalW = m.width / d;
    }
    const float textW = std::max(1.f, naturalW);
    // +2 逻辑像素余量：测量与渲染存在亚像素差，贴边会让本该单行的文本被挤成两行。
    // noWrap：忽略 kTipW 上限，按自然宽度展开，保证文件名预览单行显示。
    const float boxW = (noWrap_ || textW <= maxContentW)
        ? (textW + kTipPadX * 2.f + 2.f)
        : kTipW;
    setSize(boxW, kTipProbeH);
    layout();
    const float ch = std::max(1.f, label->h / d);
    present(boxW, ch + kTipPadY * 2.f + ToolbarTheme::caretSize);
}

// 首次显示前先搬到锚点所在屏：气泡窗口默认建在主屏，宿主（设置页 / 图片编辑器）
// 可能显示在另一块缩放不同的屏上。搬过去让 WM_DPICHANGED 落定，再按真实 dpi 量尺寸；
// 反过来的话，系统会在搬家时按建议矩形把已经按目标 dpi 放大过的尺寸再乘一次，首次悬停就错位。
void HoverTip::settleAtAnchor()
{
    if (!host || !anchor || !host->hwnd) return;
    float scrollY = 0.f;
    for (Ling::Node* p = anchor->parent; p; p = p->parent)
        if (auto* sb = castAs<Ling::ScrollerBox>(p)) scrollY += sb->getScrollY();
    POINT anchorScreen{ static_cast<LONG>(anchor->x),
                        static_cast<LONG>(anchor->y - scrollY) };
    ClientToScreen(host->hwnd, &anchorScreen);
    ToolbarChrome::settleDpiAt(this, anchorScreen.x, anchorScreen.y);
}

void HoverTip::showCustom(Ling::Node* owner, float contentW, float contentH,
    std::function<void(Ling::Node*)> build)
{
    if (!host || !owner || !content || !hwnd) return;
    anchor = owner;
    custom_ = true;
    gap_ = 0.f;   // 贴紧锚点：光标从锚点上移直接进气泡，不需要任何缓冲
    if (!customBuilt_) {
        if (label) label->hide();
        if (build) build(content);
        customBuilt_ = true;
    }
    applyCustomContentPad();
    if (!isVisible) settleAtAnchor();
    present(contentW + customPad_ * 2.f,
        contentH + customPad_ * 2.f + ToolbarTheme::caretSize);
}

// 自定义内容：内容区四边离气泡边缘一样远（customPad_）。小三角是从气泡体下方伸出去的，
// 那一侧多让一个 caret，视觉上才和其它三边齐平。
void HoverTip::applyCustomContentPad()
{
    if (!content) return;
    const float caret = ToolbarTheme::caretSize;
    content->setPosition(Ling::Edge::Top, tipDown ? customPad_ : customPad_ + caret);
    content->setPosition(Ling::Edge::Bottom, tipDown ? customPad_ + caret : customPad_);
    content->setPadding(0.f, 0.f, 0.f, 0.f);
}

// 定尺寸 → 定位 → 显示。place() 定下三角位置后再绘一次，避免显示首帧三角错位。
void HoverTip::present(float boxW, float boxH)
{
    setSize(boxW, boxH);
    layout();
    place();
    // place() 可能把气泡翻到锚点下方（tipDown 变了）：自定义内容的内边距要跟着重算
    if (custom_) applyCustomContentPad();
    layout();
    SetWindowPos(hwnd, HWND_TOPMOST, x, y, (int)w, (int)h,
                 SWP_SHOWWINDOW | SWP_NOACTIVATE);
    isVisible = true;
}

void HoverTip::place()
{
    if (!hwnd || !anchor || !host || !host->hwnd) return;
    // anchor->x/y 是"未滚动"的客户区物理坐标：扣掉祖先 ScrollerBox 的滚动偏移才是可见位置
    float sy = 0.f;
    for (Ling::Node* p = anchor->parent; p; p = p->parent)
        if (auto* sb = castAs<Ling::ScrollerBox>(p)) sy += sb->getScrollY();
    POINT tl{ static_cast<LONG>(anchor->x), static_cast<LONG>(anchor->y - sy) };
    POINT br{ static_cast<LONG>(anchor->x + anchor->w), static_cast<LONG>(anchor->y - sy + anchor->h) };
    ClientToScreen(host->hwnd, &tl);
    ClientToScreen(host->hwnd, &br);
    const RECT ref{ tl.x, tl.y, br.x, br.y };
    const float ax = (float)(tl.x + br.x) * 0.5f;   // 锚定控件上缘中点（屏坐标）
    const auto p = ToolbarChrome::placeBubble(ToolbarChrome::workAreaNear(ref),
        (float)tl.y, (float)br.y, w, h, gap_ * dpi,
        ax - w * 0.5f, ax, false, tipDown, arrowX, x, y);
    if (p.tipDown != tipDown) {
        tipDown = p.tipDown;
        ToolbarChrome::applyPropBubbleContentPad(content, tipDown);
    }
    arrowX = p.arrowX;
    if (p.moved) setPosition(p.x, p.y);
    refresh();
}

// ============================================================================
//  浮层管理
// ============================================================================
void closePopup(Ling::WinBase* win)
{
    if (!win || (gPopup && gPopup->hostWindow() == win)
        || (gInlinePopup && gInlinePopup->hostWindow() == win)) destroyPopup();
}

bool hasPopup()
{
    return gPopup != nullptr || gInlinePopup != nullptr;
}

// 等价于 makeChild<T>() 的后半段：手动挂接裸节点并转移所有权
void adoptChild(Ling::Node* parent, Ling::Node* child)
{
    if (!parent || !child) return;
    SettingUi::NodeFriendAccess::Adopt(parent, child);
}

// ─── 末尾留白修剪：沿"视觉最底边"逐层清空末尾节点的底部 margin ──
void trimTrailingGap(Ling::Node* content)
{
    if (!content) return;
    // 从传入容器出发，反复取"最后一个子节点"；它是当前层视觉上最靠底的元素，
    // 其 marginBottom 会在外层已给 contentPadYBottom(20) 的基础上再垫高底部。
    // 逐层清掉该链上每个节点的 marginBottom，同时继续深入该节点的最后一个子节点，
    // 直到到达叶子（无子节点）为止，从而让底部留白只由外层 content 提供。
    // 对 wrap 网格特判（如某些双列 wrap 容器）：最后一行常有两个 cell，只清"最后一个"
    // 会漏掉同行的左列，故按"每行 2 个"的奇偶推最后一行起始下标，只把最后一行所有
    // cell 的 marginBottom 清零（保留中间行的行间距 optionGap），而不影响其它 cell。
    // 注：grid2 双栏现改为 Column+每行独立 Row（见 grid2Cells），不会触发本分支；该特判
    // 仅为其它仍用 flex-wrap 的网格保留。普通容器走 else 分支：清最后一个子节点即可。
    while (!content->children.empty()) {
        auto& children = content->children;
        bool wrapGrid = content->node
            && YGNodeStyleGetFlexWrap(content->node) == YGWrapWrap;
        if (wrapGrid) {
            const int n = (int)children.size();
            const int lastRowStart = (n % 2 == 0) ? (n - 2) : (n - 1);
            for (int i = n - 1; i >= lastRowStart; i--)
                children[i]->setMarginBottom(0.f);
        } else {
            children.back()->setMarginBottom(0.f);
        }
        content = children.back().get();
    }
}

// ============================================================================
//  Section Header：页面标题 + 描述
//  PageHeader：h1(20px zinc-950) + p(12px zinc-500)
//  注意：Ling 不支持粗体，通过字号对比与 muted 色建立层级。
// ============================================================================
Ling::Node* sectionHeader(Ling::Node* parent,
                          const std::wstring& title,
                          const std::wstring& desc,
                          const std::wstring& tip,
                          Ling::Node** outTitleRow)
{
    auto* box = parent->makeChild<Ling::Node>();
    box->setFlexDirection(Ling::FlexDirection::Column);
    box->setMarginBottom(SettingTheme::sectionHeaderBottom);
    box->id = L"__sectionHeader";   // 组标题据此使用"描述→组名 26"的间距

    // 标题行：[标题][?]（问号说明）
    auto* titleRow = box->makeChild<Ling::Node>();
    titleRow->setFlexDirection(Ling::FlexDirection::Row);
    titleRow->setAlignItems(Ling::Align::Center);
    titleRow->setWidthPercent(100.f);
    // 标题行统一最小高度：有「恢复默认」按钮的页面行高是 ctrlH，没有按钮的页面
    // （如插件集成）只有文字高度，会让描述和下方内容整体上移。固定最小高度后各页一致。
    titleRow->setHeight(SettingTheme::ctrlH);

    auto* t = titleRow->makeChild<Ling::Label>();
    t->setText(title);
    t->setFontSize(SettingTheme::font2Xl);
    t->setColor(SettingTheme::textPrimary);
    t->setFlexShrink(1.f);
    helpTipButton(titleRow, tip);

    if (!desc.empty()) {
        auto* d = box->makeChild<Ling::Label>();
        d->setText(desc);
        d->setFontSize(SettingTheme::fontSm);
        d->setColor(SettingTheme::textSecondary);
        d->setMarginTop(SettingTheme::titleDescGap);
    }
    if (outTitleRow) *outTitleRow = titleRow;
    return box;
}

// ============================================================================
//  Group Card：卡片分组容器
//  白底 + zinc-200 描边 + radiusLg + header/content 结构
// ============================================================================
Ling::Node* groupCard(Ling::Node* parent,
                      const std::wstring& cardTitle,
                      const std::wstring& cardDesc)
{
    auto* c = parent->makeChild<Ling::Node>();
    c->setFlexDirection(Ling::FlexDirection::Column);
    c->setWidthPercent(100.f);
    c->setBg(SettingTheme::card);
    c->setBorder(1.f, SettingTheme::border);
    c->setBorderRadius(SettingTheme::radiusLg);
    c->setMarginBottom(SettingTheme::blockGap);

    if (!cardTitle.empty()) {
        auto* hBox = c->makeChild<Ling::Node>();
        hBox->setFlexDirection(Ling::FlexDirection::Column);
        hBox->setWidthPercent(100.f);
        hBox->setPadding(SettingTheme::cardPadX, SettingTheme::cardHeaderPadY,
                         SettingTheme::cardPadX, SettingTheme::cardHeaderPadY);

        auto* hl = hBox->makeChild<Ling::Label>();
        hl->setText(cardTitle);
        hl->setFontSize(SettingTheme::fontXl);
        hl->setColor(SettingTheme::textPrimary);
        if (!cardDesc.empty()) {
            auto* hd = hBox->makeChild<Ling::Label>();
            hd->setText(cardDesc);
            hd->setFontSize(SettingTheme::fontSm);
            hd->setColor(SettingTheme::textSecondary);
            hd->setMarginTop(SettingTheme::sp1);
        }
        // header 与 content 之间的 1px 分隔线
        auto* line = c->makeChild<Ling::Node>();
        line->setHeight(1.f);
        line->setWidthPercent(100.f);
        line->setBg(SettingTheme::border);
    }

    // 内容容器（无论是否有 header 都创建，便于调用方统一使用）
    auto* content = c->makeChild<Ling::Node>();
    content->setFlexDirection(Ling::FlexDirection::Column);
    content->setWidthPercent(100.f);
    content->setPadding(SettingTheme::cardPadX, SettingTheme::cardPadY,
                        SettingTheme::cardPadX, SettingTheme::cardPadY);
    return content;
}

// ============================================================================
//  Group Label：card 内分组小标题
// ============================================================================
// ─── 功能提示（问号说明）───────────────────────────────────────────────
namespace {
    // 设置窗口在 onCreated 里注册进来的悬停气泡（工具栏停悬气泡那套外壳：圆角矩形 + 小三角）。
    // 未注册时 helpTipButton 返回 nullptr —— 构建期不产生问号。
    HoverTip* s_helpTip{ nullptr };
    // 已创建的问号按钮：总开关切换时直接 show/hide，不必重建整页。
    // 页面切换或重建会销毁这些按钮，因此同时记录存活哨兵；遍历时跳过已失效条目。
    struct HelpBtn {
        Ling::Button* btn;
        std::weak_ptr<bool> alive;
    };
    std::vector<HelpBtn> s_helpButtons;

    // 选项说明文案表：键 = 中文选项原文；
    // 英文界面下语言包给的是英文，查不到 → 不出问号）。
    const std::wstring& optionTipFor(const std::wstring& label)
    {
        static const std::map<std::wstring, std::wstring> tips = {
            { L"开机自启", L"登录系统后自动启动" },
            { L"以管理员身份运行", L"避免因权限不足导致快捷键注册失败、无法截取高权限窗口等问题" },
            { L"查找窗口元素", L"截图时识别并框选窗口内的子元素" },
            { L"“取消”弹窗", L"已绘制标注时，截图里按取消会先确认，避免误触丢失内容" },
            { L"截图自动保存", L"按键取消或关闭截图时，自动把选区内容保存至截图目录" },
            { L"滚动后执行", L"鼠标滚轮在贴图上滚动时执行的操作：以光标为中心缩放、朝对向边缘缩放，或调整画面透明度（与贴图编辑工具栏里的「透明度」是同一个值）" },
            { L"自动文本识别", L"贴图后自动进行文本识别" },
            { L"自动缩放窗口", L"贴图超出显示器时自动缩放窗口，完整显示内容" },
            { L"托盘图标", L"在系统托盘显示图标" },
            { L"功能提示", L"在设置项旁显示说明问号，悬停查看" },
            { L"单击托盘执行", L"单击托盘图标的操作，右键仍是托盘菜单" },
            { L"双击后执行", L"双击贴图时执行的操作" },
            { L"默认工具", L"进入全屏画布时默认选中的工具" },
            { L"工具栏贴边", L"贴边时吸附上/下边缘，或收起到顶部，鼠标移到边缘临时显示" },
            { L"编码模式", L"自动使用 H.264，兼容性最好。需要更小的文件体积可选择 H.265；若录制失败，请改回自动。" },
            { L"编码质量", L"质量越高画面越清晰，文件体积也越大" },
            { L"硬件加速", L"使用显卡硬件编码器。驱动或编码器不兼容时可能导致录制失败或崩溃。" },
            { L"视频清晰度", L"输出高度上限：区域更高时等比缩小，不放大" },
            { L"动图清晰度", L"动图的输出高度上限，同样只缩不放" },
            { L"动图格式", L"GIF 兼容最好 / WebP 体积最小 / APNG 无损" },
            { L"麦克风", L"选择录制使用的麦克风，无设备时使用系统默认" },
            { L"截图文件路径", L"截图的保存位置，留空用默认目录" },
            { L"录屏文件路径", L"录屏与动图的保存位置，留空用默认目录" },
            { L"文件保留天数", L"超过该天数的截图/录屏文件会自动清理；「永久保留」则不再自动清理" },
            { L"停用历史记录", L"隐藏侧栏、托盘菜单和快捷键里的历史入口；功能使用不受影响" },
            { L"字典模式", L"点击译文中的英文单词，即可查看详细释义" },
            { L"快捷键提示", L"显示当前工具快捷键" },
            { L"排除工具栏", L"避免录屏工具栏被录入画面" },
            { L"记录操作按键", L"录制时在画面左侧、右侧或底部中心显示当前使用的按键" },
            { L"选框鼠标跟随", L"鼠标穿透模式下：光标靠近选区边缘时，选区整体跟着移动" },
            { L"鼠标高亮提醒", L"录制时在光标下显示半透明色块，便于在画面中定位光标；点击色块或输入色号可自定义颜色" },
            { L"标注默认值", L"设置线迹标注类工具默认宽度，默认是4" },
            { L"记忆工具样式", L"记住上次标注工具样式，下次截图自动复用" },
            // —— 「系统按键」页的条目说明 ——
            { L"工具循环", L"在工具栏的绘图工具之间按顺序循环切换" },
            { L"开始/暂停录制", L"临时全局键：开始/暂停屏幕录制" },
            { L"鼠标穿透", L"临时全局键：启用后鼠标可以正常控制电脑" },
            { L"隐藏/显示工具栏", L"临时全局键：可以隐藏/显示全屏画布工具栏" },
        };
        static const std::wstring empty;
        auto it = tips.find(label);
        return it == tips.end() ? empty : it->second;
    }
}

void attachHelpTip(HoverTip* tip) { s_helpTip = tip; s_helpButtons.clear(); }

void applyFeatureTipsVisibility()
{
    const bool on = Setting::get() && Setting::get()->getFeatureTips();
    // 清理所属页面已销毁的条目，避免列表持续增长
    std::erase_if(s_helpButtons, [](const HelpBtn& hb) { return !hb.alive.lock(); });
    for (auto& hb : s_helpButtons) {
        if (!hb.btn) continue;
        if (on) hb.btn->show(); else hb.btn->hide();
    }
}

HoverTip* helpTip() { return s_helpTip; }

Ling::Button* helpTipButton(Ling::Node* parent, const std::wstring& text)
{
    if (!parent || text.empty()) return nullptr;
    if (!s_helpTip) return nullptr;                                        // 窗口尚未注册气泡
    if (!Setting::get() || !Setting::get()->getFeatureTips()) return nullptr;  // 总开关关闭

    // 问号按钮：用图标字库里的「问题」字形（无圆底/描边）。
    // 常态：neutral 三级文字色（比正文淡，不抢眼），悬停提亮到前景色。
    auto* btn = parent->makeChild<Ling::Button>();
    btn->setText(Icon::Problem);
    btn->setFontFamily(Icon::Family);
    btn->setFontSize(16.f);
    btn->setColor(SettingTheme::faintForeground);
    btn->setHoverColor(SettingTheme::textPrimary);
    btn->setSize(18.f, 18.f);
    btn->setPadding(0.f, 0.f, 0.f, 0.f);
    btn->setMarginLeft(6.f);
    btn->setFlexShrink(0.f);
    btn->setFlexDirection(Ling::FlexDirection::Row);
    btn->setJustifyContent(Ling::Justify::Center);
    btn->setAlignItems(Ling::Align::Center);
    s_helpTip->bind(btn, text);
    s_helpButtons.push_back({ btn, btn->getWeakThis() });
    return btn;
}

// 造一个「标题 + 可选问号」的横向行；
// 返回标题 Label（与旧 groupLabel 返回类型一致，调用方大多忽略返回值）。
static Ling::Label* makeGroupLabelRow(Ling::Node* parent, const std::wstring& text,
                                      const std::wstring& tip)
{
    auto* row = parent->makeChild<Ling::Node>();
    row->setFlexDirection(Ling::FlexDirection::Row);
    row->setAlignItems(Ling::Align::Center);
    row->setWidthPercent(100.f);
    row->setMarginTop(SettingTheme::sp3);
    row->setMarginBottom(SettingTheme::sp2);

    auto* lab = row->makeChild<Ling::Label>();
    lab->setText(text);
    lab->setFontSize(SettingTheme::fontSm);   // 与页面标题下的说明文字同字号（12）
    // 组名用次级灰，避免与正文（textPrimary）同色
    lab->setColor(SettingTheme::textMuted);
    lab->setFlexShrink(1.f);

    helpTipButton(row, tip);
    return lab;
}

Ling::Label* groupLabel(Ling::Node* parent, const std::wstring& text)
{
    return makeGroupLabelRow(parent, text, optionTipFor(text));
}

Ling::Label* groupLabel(Ling::Node* parent, const std::wstring& text, const std::wstring& tip)
{
    return makeGroupLabelRow(parent, text, tip.empty() ? optionTipFor(text) : tip);
}



// ============================================================================
//  Separator：水平 1px zinc-200 分割线
// ============================================================================
Ling::Node* separator(Ling::Node* parent, float marginTop, float marginBottom)
{
    auto* line = parent->makeChild<Ling::Node>();
    line->setHeight(1.f);
    line->setWidthPercent(100.f);
    line->setBg(SettingTheme::border);
    line->setMarginTop(marginTop);
    line->setMarginBottom(marginBottom);
    return line;
}

// ============================================================================
//  Option Row：通用行容器（左 label/desc 区 + 右控件区）
//  chrome=false → 纯行（无卡片背景），配合 groupCard 内容区使用
//  chrome=true  → 独立行（白底 + 描边 + radiusMd），行与行之间留有 gap
// ============================================================================
OptionRowRef optionRow(Ling::Node* parent,
                       const std::wstring& label,
                       const std::wstring& desc,
                       bool chrome,
                       float ctrlH,
                       const std::wstring& helpText)
{
    OptionRowRef r{};
    auto* row = parent->makeChild<Ling::Node>();
    r.row = row;
    // 行高与控件高定了之后，右侧内边距取"控件的上下留白"（(行高-控件高)/2），
    // 这样控件四周（上/下/右）的留白一致，不会一边宽一边窄。
    const float rowH = desc.empty() ? SettingTheme::rowHeightCompact : SettingTheme::rowHeight;
    const float padRight = std::max(0.f, (rowH - ctrlH) * 0.5f);
    if (chrome) {
        row->setHeight(rowH);
        row->setBg(SettingTheme::card);
        row->setBorder(1.f, SettingTheme::border);
        row->setBorderRadius(SettingTheme::radiusRow);   // 与行内控件(8)+内边距(6)同心
        row->setPadding(SettingTheme::sp4, 0, padRight, 0);
        row->setMarginBottom(SettingTheme::optionGap);
    } else {
        row->setHeight(rowH);
        row->setBg(0);
        row->setBorder(0.f, 0);
        row->setPadding(0, 0, 0, 0);
        row->setMarginBottom(SettingTheme::optionGap);
    }
    row->setWidthPercent(100.f);
    row->setFlexDirection(Ling::FlexDirection::Row);
    row->setAlignItems(Ling::Align::Center);

    // Label 区（左 column）
    auto* labelBox = row->makeChild<Ling::Node>();
    r.labelBox = labelBox;
    labelBox->setFlexDirection(Ling::FlexDirection::Column);
    labelBox->setFlexGrow(1.f);
    labelBox->setFlexShrink(1.f);
    // 允许 label/desc 区收缩到文本宽度以下（配合 Text 折行），
    // 否则其 min-content = 最宽单行文字，会把右侧控件区挤出卡片右缘。
    YGNodeStyleSetMinWidth(labelBox->node, 0.f);
    labelBox->setJustifyContent(Ling::Justify::Center);
    labelBox->setMarginRight(SettingTheme::sp3);

    // 标题行：[标题][?]（问号说明）—— 与 desc 同处左 column
    auto* labRow = labelBox->makeChild<Ling::Node>();
    r.labRow = labRow;
    labRow->setFlexDirection(Ling::FlexDirection::Row);
    labRow->setAlignItems(Ling::Align::Center);
    labRow->setWidthPercent(100.f);
    YGNodeStyleSetMinWidth(labRow->node, 0.f);

    auto* lab = labRow->makeChild<Ling::Label>();
    r.label = lab;
    lab->setText(label);
    lab->setFontSize(SettingTheme::fontBase);
    lab->setColor(SettingTheme::textPrimary);
    lab->setFlexShrink(1.f);
    YGNodeStyleSetMinWidth(lab->node, 0.f);

    helpTipButton(labRow, helpText.empty() ? optionTipFor(label) : helpText);

    if (!desc.empty()) {
        auto* d = labelBox->makeChild<Ling::Label>();
        r.desc = d;
        d->setText(desc);
        d->setFontSize(SettingTheme::fontSm);
        d->setColor(SettingTheme::textSecondary);
        d->setMarginTop(2.f);
    }

    // 控件区（右 row，right align）
    auto* ctrlBox = row->makeChild<Ling::Node>();
    r.ctrlBox = ctrlBox;
    ctrlBox->setFlexDirection(Ling::FlexDirection::Row);
    ctrlBox->setJustifyContent(Ling::Justify::End);
    ctrlBox->setAlignItems(Ling::Align::Center);
    ctrlBox->setFlexShrink(0.f);
    return r;
}

// ============================================================================
//  双栏网格容器：把多个 optionRow/toggleRow/selectRow 以 2 列排布
//  视觉：每个选项 = 独立卡片（白底+描边+圆角），两两一行（两列网格）。
//  用法：auto* g = SettingUi::grid2(p); 然后往 g 里 add toggleRow/selectRow(..., chrome=true)，
//       最后调用 SettingUi::grid2Cells(g) 统一拆成"每行 2 列"并等宽排布。
//  宽度保证：grid 是 Column；grid2Cells 把子行按两两一组塞进独立 Row，行内两列用
//   flexGrow(1) + widthPercent(0) 严格等分剩余空间，右列右缘恰好贴行右缘，因此
//   双栏总占宽（两列 + 列间距）与单栏 100% 宽度精确一致（不用 SpaceBetween/flex-wrap，
//   后者对 wrap 多行并不严格按"每行"分配，会造成右列不贴右缘的轻微错位）。
//  注意：子行本身已设 widthPercent(100)，须由 grid2Cells 覆盖为 0 + flexGrow。
// ============================================================================
Ling::Node* grid2(Ling::Node* parent)
{
    auto* g = parent->makeChild<Ling::Node>();
    g->setFlexDirection(Ling::FlexDirection::Column);  // 纵向堆叠"行"，行内两列由 grid2Cells 构造
    g->setWidthPercent(100.f);
    return g;
}

// 半栏布局：整行 100%，列固定 50% − 半个列距；落单时也保持半宽
//（grid2Cells 按 flex 分配，单项会被拉满整行）
Ling::Node* halfRow(Ling::Node* parent)
{
    auto* row = parent->makeChild<Ling::Node>();
    row->setFlexDirection(Ling::FlexDirection::Row);
    row->setWidthPercent(100.f);
    return row;
}

Ling::Node* halfCol(Ling::Node* row, bool right)
{
    auto* col = row->makeChild<Ling::Node>();
    col->setWidthPercent(50.f);
    col->setFlexDirection(Ling::FlexDirection::Column);
    if (right) col->setPaddingLeft(SettingTheme::optionGap * 0.5f);
    else col->setPaddingRight(SettingTheme::optionGap * 0.5f);
    return col;
}

void grid2Cells(Ling::Node* grid)
{
    if (!grid) return;
    // 先把调用方连续 add 进来的直属子行收集下来（此刻它们都是 grid 的直接子节点）
    std::vector<Ling::Node*> cells;
    cells.reserve(grid->children.size());
    for (auto& c : grid->children) cells.push_back(c.get());

    const float cellGap = SettingTheme::optionGap;
    const int total = (int)cells.size();
    for (int i = 0; i < total; i += 2) {
        // 每个"行"是独立 Row：行内两列（末行可能只有左列）用 flexGrow 等分剩余空间
        auto* rowNode = grid->makeChild<Ling::Node>();
        rowNode->setFlexDirection(Ling::FlexDirection::Row);
        rowNode->setWidthPercent(100.f);
        if (i + 2 < total) rowNode->setMarginBottom(cellGap);  // 行间距；末行不设（尾距由 trimTrailingGap 清理）

        for (int col = 0; col < 2 && i + col < total; col++) {
            auto* cell = cells[i + col];
            auto owned = grid->detachChild(cell);      // 从 grid 摘下，解除父子挂接
            adoptChild(rowNode, owned.release());      // 改挂到本行（所有权随之转移）
            // 关键：等分布局 —— 基础宽度归零 + flexGrow 强制两列严格等宽（而非按内容长短分配）。
            // 这样右列右缘必然贴合行右缘，双栏总宽与单栏 100% 一致；列缝由左列的 marginLeft 提供。
            cell->setWidthPercent(0.f);
            cell->setFlexGrow(1.f);
            cell->setFlexShrink(1.f);                  // 窄时允许收缩，不溢出
            cell->setMarginLeft(col == 1 ? cellGap : 0.f);  // 列间留缝
            cell->setMarginBottom(0.f);                // 行间距改由 rowNode 的 marginBottom 承担
            cell->setHeight(SettingTheme::gridItemH);  // 与单栏紧凑行等高
        }
    }
}

// ============================================================================
//  Toggle Row：Switch 行
// ============================================================================
// 轨道色随主题（关：neutral --input；开：轻雪官方绿）—— 见 SettingTheme

namespace {
// 胶囊开关的自绘画布：轨道/滑块都是小尺寸圆形，Composition 的圆角 clip 在 1× 下
// 边缘抗锯齿很粗（放大看是一圈台阶）。这里用 D2D 在 4× 位图上画好，再线性缩小贴回：
// 等效每个物理像素 16 个采样点，圆边过渡更细腻。
class ToggleCanvas : public Ling::Canvas
{
public:
    explicit ToggleCanvas(Ling::WinBase* w) : Ling::Canvas(w) {}
    bool on{ false };
    float scale{ 1.f };
    uint32_t trackColor{ SettingTheme::toggleTrackOff };

    void layout() override
    {
        Ling::Canvas::layout();
        paint();
    }

    void paint()
    {
        auto* ctx = startPaint();
        if (!ctx) return;
        ctx->Clear(0);
        const float d = (win && win->dpi > 0.f) ? win->dpi : 1.f;
        const float W = w, H = h;   // 物理像素
        if (W <= 0.f || H <= 0.f) { finishPaint(); return; }
        constexpr float ss = 4.f;
        const UINT tw = (UINT)std::ceil(W * ss), th = (UINT)std::ceil(H * ss);
        D2D1_BITMAP_PROPERTIES1 props{};
        props.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        props.dpiX = 96.f;
        props.dpiY = 96.f;
        props.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
        if (SUCCEEDED(ctx->CreateBitmap(D2D1::SizeU(tw, th), nullptr, 0, &props, bmp.GetAddressOf()))) {
            Microsoft::WRL::ComPtr<ID2D1Image> prevTarget;
            ctx->GetTarget(prevTarget.GetAddressOf());
            D2D1_MATRIX_3X2_F prevXf{};
            ctx->GetTransform(&prevXf);
            ctx->SetTarget(bmp.Get());
            ctx->SetTransform(D2D1::Matrix3x2F::Scale(ss, ss));
            ctx->Clear(D2D1::ColorF(0, 0.f));
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> track, knob;
            ctx->CreateSolidColorBrush(Ling::Color(trackColor).getD2DColor(), track.GetAddressOf());
            ctx->CreateSolidColorBrush(D2D1::ColorF(1.f, 1.f, 1.f, 1.f), knob.GetAddressOf());
            if (track) {
                const float r = H * 0.5f;   // 胶囊端部 = 高度一半
                ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.f, 0.f, W, H), r, r), track.Get());
            }
            if (knob) {
                const float pad = 2.f * scale * d;
                const float thumb = 20.f * scale * d;
                const float cx = on ? W - pad - thumb * 0.5f : pad + thumb * 0.5f;
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, H * 0.5f), thumb * 0.5f, thumb * 0.5f), knob.Get());
            }
            ctx->SetTarget(prevTarget.Get());
            ctx->SetTransform(prevXf);
            ctx->Flush();   // 刚写完的位图马上当源贴回，必须先 Flush
            // 4× → 1× 的缩小必须用高质量立方滤波（普通双线性只会稀疏取样，台阶仍在）
            ctx->DrawBitmap(bmp.Get(), D2D1::RectF(0.f, 0.f, W, H), 1.f,
                D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        }
        finishPaint();
    }
};
} // namespace

void SoftCircleCanvas::layout()
{
    Ling::Canvas::layout();
    paint();
}

void SoftCircleCanvas::paint()
{
    auto* ctx = startPaint();
    if (!ctx) return;
    ctx->Clear(0);
    const float W = w, H = h;   // 物理像素
    if (W <= 0.f || H <= 0.f) { finishPaint(); return; }
    constexpr float ss = 4.f;   // 与胶囊开关同一套 4× 超采样
    const UINT tw = (UINT)std::ceil(W * ss), th = (UINT)std::ceil(H * ss);
    D2D1_BITMAP_PROPERTIES1 props{};
    props.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    props.dpiX = 96.f;
    props.dpiY = 96.f;
    props.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
    if (SUCCEEDED(ctx->CreateBitmap(D2D1::SizeU(tw, th), nullptr, 0, &props, bmp.GetAddressOf()))) {
        Microsoft::WRL::ComPtr<ID2D1Image> prevTarget;
        ctx->GetTarget(prevTarget.GetAddressOf());
        D2D1_MATRIX_3X2_F prevXf{};
        ctx->GetTransform(&prevXf);
        ctx->SetTarget(bmp.Get());
        ctx->SetTransform(D2D1::Matrix3x2F::Scale(ss, ss));
        ctx->Clear(D2D1::ColorF(0, 0.f));
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> fill;
        ctx->CreateSolidColorBrush(Ling::Color(fillColor).getD2DColor(), fill.GetAddressOf());
        if (fill) {
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(W * 0.5f, H * 0.5f), W * 0.5f, H * 0.5f), fill.Get());
        }
        ctx->SetTarget(prevTarget.Get());
        ctx->SetTransform(prevXf);
        ctx->Flush();   // 高分辨率底图写完再当源贴回
        ctx->DrawBitmap(bmp.Get(), D2D1::RectF(0.f, 0.f, W, H), 1.f,
            D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    }
    finishPaint();
}

void styleToggle(Ling::Button* btn, bool on, float height)
{
    // 44×24 轨道 + 20×20 滑块；无描边。轨道：关闭 neutral --input，开启恒为轻雪官方绿；
    // 滑块恒为纯白（两种状态、两种主题都一样），悬停不产生任何颜色变化。
    // 半径 = 高度一半（胶囊形），不参与"圆角统一 10"。
    // height 可传更小的值（分类弹窗里的小开关 20），其余尺寸按比例缩。
    if (height < 12.f) height = 12.f;
    const float scale = height / kToggleH;
    const float width = 44.f * scale;
    btn->setSize(width, height);
    // 按钮自身不再带圆角 clip / 底色：边框/底色都会在 1× 圆角处产生粗糙 AA，
    // 轨道与滑块统一由 ToggleCanvas 超采样绘制。
    btn->setBorderRadius(0.f);
    btn->setBorderWidth(0.f);
    btn->setText(L"");
    btn->setPadding(0, 0, 0, 0);
    const uint32_t track = on ? SettingTheme::toggleTrackOn : SettingTheme::toggleTrackOff;
    btn->setBg(0);
    btn->setHoverBg(0);   // 悬停不变色
    ToggleCanvas* canvas = nullptr;
    for (auto& ch : btn->children) {
        if (auto* c = castAs<Ling::Canvas>(ch.get())) { canvas = static_cast<ToggleCanvas*>(c); break; }
    }
    if (!canvas) {
        canvas = btn->makeChild<ToggleCanvas>();
        canvas->setPositionType(Ling::Position::Absolute);
        canvas->setPosition(Ling::Edge::Left, 0.f);
        canvas->setPosition(Ling::Edge::Top, 0.f);
    }
    canvas->scale = scale;
    canvas->on = on;
    canvas->trackColor = track;
    canvas->setSize(width, height);
    canvas->paint();   // 已布局过：立即重画（首次布局前 w/h 为 0，paint 会安全跳过，稍后 layout 再画）
}

Ling::Button* toggleRow(Ling::Node* parent,
                        const std::wstring& label,
                        const std::wstring& desc,
                        bool on,
                        std::function<void(bool)> onChange,
                        bool chrome,
                        const std::wstring& helpText)
{
    auto r = optionRow(parent, label, desc, chrome, kToggleH, helpText);   // 右内边距按开关高度算，与上下留白一致
    auto* btn = r.ctrlBox->makeChild<Ling::Button>();
    styleToggle(btn, on);
    btn->onClick.add([btn, on, onChange](Ling::Button*) mutable {
        on = !on;
        styleToggle(btn, on);
        if (onChange) onChange(on);
    });
    return btn;
}

// ============================================================================
//  Select Row：Dropdown Select 行（带左侧 label/desc）
// ============================================================================
Ling::Button* selectDdl(Ling::Node* parent,
                        const std::vector<std::wstring>& options,
                        int current,
                        std::function<void(int, const std::wstring&)> onChange,
                        bool compact,
                        const std::vector<std::wstring>& hints,
                        const std::wstring& displayOverride,
                        const DdlPopupOptions& popupOptions)
{
    // current = -1 表示「没有对应选项的当前值」（如截图回溯的自定义张数）：
    // 触发框用 displayOverride 显示实际值，展开时列出全部选项，不排除任何一项。
    if (current < -1 || current >= (int)options.size()) current = 0;
    auto* btn = parent->makeChild<Ling::Button>();
    btn->setHeight(SettingTheme::ctrlH);
    btn->setBorderRadius(SettingTheme::radiusCtl);   // 与所在行的外框(10)同心
    btn->setBorder(1.f, SettingTheme::input);
    btn->setBg(SettingTheme::inputBg);           // 常态：与卡片同底（不额外加底色）
    btn->setColor(SettingTheme::popupFg);
    btn->setHoverBg(SettingTheme::popupSelBg);   // 底色只在停悬时出现（浅色 F5F4F4 / 深色 424242）
    btn->setHoverColor(SettingTheme::popupFg);
    btn->setHoverBorderColor(0);                 // 停悬不画描边，避免圆角边缘出现毛边
    btn->setFlexDirection(Ling::FlexDirection::Row);
    btn->setJustifyContent(Ling::Justify::Start);
    btn->setAlignItems(Ling::Align::Center);
    btn->setPadding(10.f, 0, 10.f, 0);
    btn->setText(L"");   // 文本与图标由子 Label 控制，需不同字体族

    // 选中值（左，普通字体，宽度不足可收缩截断）
    auto* valueLab = btn->makeChild<Ling::Label>();
    gDdlValueLabels[btn] = valueLab;
    valueLab->setFontSize(compact ? 12.f : SettingTheme::fontBase);
    valueLab->setColor(compact ? SettingTheme::textTertiary : SettingTheme::popupFg);
    valueLab->setFlexShrink(1.f);
    if (compact) {
        // 紧凑下拉：文字只在"按钮去掉右侧箭头区"的范围内居中，左右留白一致
        valueLab->setPositionType(Ling::Position::Absolute);
        valueLab->setPosition(Ling::Edge::Left, 4.f);
        valueLab->setPosition(Ling::Edge::Right, 22.f);   // 右侧箭头区
        valueLab->setPosition(Ling::Edge::Top, 0.f);
        valueLab->setPosition(Ling::Edge::Bottom, 0.f);
        valueLab->setFlexDirection(Ling::FlexDirection::Row);
        valueLab->setJustifyContent(Ling::Justify::Center);
        valueLab->setAlignItems(Ling::Align::Center);
        btn->setText(L"");
        btn->setJustifyContent(Ling::Justify::Start);
        btn->setPadding(4.f, 0, 4.f, 0);
    }
    if (!displayOverride.empty()) valueLab->setText(displayOverride);
    else if (current >= 0 && !options.empty()) valueLab->setText(options[current]);

    // 弹性空白：把下拉图标推到按钮最右侧
    auto* spacer = btn->makeChild<Ling::Node>();
    if (compact) {
        spacer->setWidth(0.f);
        spacer->setFlexGrow(0.f);
    }
    else {
        spacer->setFlexGrow(1.f);
        spacer->setFlexShrink(1.f);
    }

    // 下拉图标（右）
    auto* iconLab = btn->makeChild<Ling::Label>();
    iconLab->setText(Icon::Dropdown);
    iconLab->setFontFamily(Icon::Family);
    iconLab->setFontSize(compact ? 12.f : Icon::DropSize);
    iconLab->setColor(compact ? SettingTheme::textTertiary : SettingTheme::textMuted);
    iconLab->setFlexShrink(0.f);
    iconLab->setMarginLeft(compact ? 4.f : 6.f);
    if (compact) {
        // 紧凑下拉：箭头不参与横向排版，文字占满整行才能真正居中
        iconLab->setPositionType(Ling::Position::Absolute);
        iconLab->setPosition(Ling::Edge::Right, 8.f);
        iconLab->setPosition(Ling::Edge::Top, 4.f);
    }

    bindPopup(btn, options, current, onChange,
        [valueLab](const std::wstring& t) { valueLab->setText(t); }, false, compact, hints,
        popupOptions);
    return btn;
}

void setSelectDdlDisplay(Ling::Button* ddl, const std::wstring& text)
{
    if (!ddl) return;
    auto it = gDdlValueLabels.find(ddl);
    if (it != gDdlValueLabels.end() && it->second) it->second->setText(text);
}

void setSelectDdlCurrent(Ling::Button* ddl, int current)
{
    if (!ddl) return;
    if (auto it = gDdlCurrent.find(ddl); it != gDdlCurrent.end() && it->second)
        *it->second = current;
}


// 方形图标下拉：外观同 Outline 按钮（白底 + 描边），只显示一个图标；点击弹出选项列表
Ling::Button* selectDdlIcon(Ling::Node* parent,
                            const std::wstring& glyph,
                            const std::vector<std::wstring>& options,
                            int current,
                            std::function<void(int, const std::wstring&)> onChange)
{
    auto* btn = btnOutline(parent, glyph, nullptr);
    btn->setFontFamily(Icon::Family);
    btn->setFontSize(16.f);
    btn->setWidth(SettingTheme::ctrlH);
    btn->setHeight(SettingTheme::ctrlH);
    btn->setPadding(0.f, 0.f, 0.f, 0.f);
    btn->setFlexShrink(0.f);
    // 图标：常态为「恢复默认」那种灰；停悬只把图标转纯白，底色沿用 Outline 的停悬底色
    btn->setColor(SettingTheme::textMuted);
    btn->setHoverColor(0xFFFFFFFF);
    btn->setHoverBorderColor(0);   // 同上：停悬不画描边
    // 图标按钮没有文字：弹层首行直接显示当前选项
    bindPopup(btn, options, current, onChange, nullptr, true);
    return btn;
}

Ling::Button* selectRow(Ling::Node* parent,
                        const std::wstring& label,
                        const std::wstring& desc,
                        const std::vector<std::wstring>& options,
                        int current,
                        std::function<void(int, const std::wstring&)> onChange,
                        bool chrome,
                        const std::wstring& helpText)
{
    auto r = optionRow(parent, label, desc, chrome, SettingTheme::ctrlH, helpText);
    auto* btn = selectDdl(r.ctrlBox, options, current, onChange);
    // 触发按钮宽度与弹出项统一为 dropdownWidth(160)，保证二者等宽对齐。
    btn->setWidth(SettingTheme::dropdownWidth);
    btn->setFlexShrink(0.f);
    return btn;
}

// ============================================================================
//  Text Row：单行 Input 行（带左侧 label/desc）
// ============================================================================
Ling::TextBox* textRow(Ling::Node* parent,
                       const std::wstring& label,
                       const std::wstring& desc,
                       const std::wstring& value,
                       const std::wstring& placeholder,
                       std::function<void(const std::wstring&)> onCommit,
                       bool chrome)
{
    auto r = optionRow(parent, label, desc, chrome);
    auto* box = r.ctrlBox->makeChild<Ling::TextBox>();
    box->setWidth(220.f);
    box->setFlexShrink(0.f);
    box->setFlexGrow(1.f);
    box->setHeight(SettingTheme::ctrlH);
    box->setBorderRadius(SettingTheme::radiusCtl);   // 与所在行的外框(10)同心
    box->setBorder(1.f, SettingTheme::input);
    box->setBg(SettingTheme::inputBg);
    box->setColor(SettingTheme::textPrimary);
    box->setPadding(SettingTheme::sp2, SettingTheme::sp1, SettingTheme::sp2, SettingTheme::sp1);
    box->setFontSize(SettingTheme::fontBase);
    box->setVerticalCenter(true);
    box->setPlaceholder(placeholder);
    box->setPlaceholderColor(SettingTheme::placeholder);
    box->setText(value);
    box->onFocusChanged.add([onCommit](Ling::TextBox* tb, bool focused) {
        if (!focused && onCommit) onCommit(tb->getText());
    });
    return box;
}

// ============================================================================
//  Textarea Field（多行 Prompt 大文本框，独立 block）
// ============================================================================
Ling::TextBox* textareaField(Ling::Node* parent,
                             const std::wstring& label,
                             const std::wstring& hint,
                             const std::wstring& value,
                             std::function<void(const std::wstring&)> onCommit)
{
    auto* wrap = parent->makeChild<Ling::Node>();
    wrap->setFlexDirection(Ling::FlexDirection::Column);
    wrap->setWidthPercent(100.f);
    wrap->setBg(SettingTheme::card);
    wrap->setBorder(1.f, SettingTheme::border);
    wrap->setBorderRadius(SettingTheme::radiusLg);
    wrap->setPadding(SettingTheme::cardPadX, SettingTheme::cardPadY,
                     SettingTheme::cardPadX, SettingTheme::cardPadY);
    wrap->setMarginBottom(SettingTheme::blockGap);

    auto* lab = wrap->makeChild<Ling::Label>();
    lab->setText(label);
    lab->setFontSize(SettingTheme::fontXl);
    lab->setColor(SettingTheme::textPrimary);
    lab->setMarginBottom(SettingTheme::sp1);
    if (!hint.empty()) {
        auto* h = wrap->makeChild<Ling::Label>();
        h->setText(hint);
        h->setFontSize(SettingTheme::fontSm);
        h->setColor(SettingTheme::textSecondary);
        h->setMarginBottom(SettingTheme::sp3);
    }
    auto* box = wrap->makeChild<Ling::TextBox>();
    box->setHeight(96.f);
    box->setWidthPercent(100.f);
    box->setBorderRadius(SettingTheme::radiusSm);
    box->setBorder(1.f, SettingTheme::input);
    box->setBg(SettingTheme::inputBg);
    box->setColor(SettingTheme::textPrimary);
    box->setPadding(SettingTheme::sp3, SettingTheme::sp2, SettingTheme::sp3, SettingTheme::sp2);
    box->setFontSize(SettingTheme::fontSm);
    box->setText(value);
    box->onFocusChanged.add([onCommit](Ling::TextBox* tb, bool focused) {
        if (!focused && onCommit) onCommit(tb->getText());
    });
    return box;
}

// ============================================================================
//  Input Field（独立文本输入框，带 label + hint）
// ============================================================================
Ling::TextBox* inputField(Ling::Node* parent,
                          const std::wstring& label,
                          const std::wstring& hint,
                          const std::wstring& value,
                          const std::wstring& placeholder,
                          std::function<void(const std::wstring&)> onCommit,
                          float height)
{
    auto* wrap = parent->makeChild<Ling::Node>();
    wrap->setFlexDirection(Ling::FlexDirection::Column);
    wrap->setWidthPercent(100.f);
    wrap->setMarginBottom(SettingTheme::blockGap);

    if (!label.empty()) {
        auto* lab = wrap->makeChild<Ling::Label>();
        lab->setText(label);
        lab->setFontSize(SettingTheme::fontBase);
        lab->setColor(SettingTheme::textPrimary);
        lab->setMarginBottom(SettingTheme::sp1);
    }
    if (!hint.empty()) {
        auto* h = wrap->makeChild<Ling::Label>();
        h->setText(hint);
        h->setFontSize(SettingTheme::fontXs);
        h->setColor(SettingTheme::textSecondary);
        h->setMarginBottom(SettingTheme::sp2);
    }
    auto* box = wrap->makeChild<Ling::TextBox>();
    float h = height > 0.f ? height : SettingTheme::ctrlH;
    box->setHeight(h);
    box->setWidthPercent(100.f);
    box->setBorderRadius(SettingTheme::radiusSm);
    box->setBorder(1.f, SettingTheme::input);
    box->setBg(SettingTheme::inputBg);
    box->setColor(SettingTheme::textPrimary);
    box->setPadding(SettingTheme::sp2, SettingTheme::sp1, SettingTheme::sp2, SettingTheme::sp1);
    box->setFontSize(SettingTheme::fontBase);
    box->setVerticalCenter(true);
    box->setPlaceholder(placeholder);
    box->setPlaceholderColor(SettingTheme::placeholder);
    box->setText(value);
    box->onFocusChanged.add([onCommit](Ling::TextBox* tb, bool focused) {
        if (!focused && onCommit) onCommit(tb->getText());
    });
    return box;
}

// ============================================================================
//  Sub Tabs：页签样式
//  variant="solid"（默认）: active = primary / inactive = white+border
// ============================================================================
void styleSubTab(Ling::Button* btn, bool on)
{
    btn->setBorderRadius(SettingTheme::radiusLg);
    if (on) {
        btn->setBorder(1.f, SettingTheme::primary);
        btn->setBg(SettingTheme::primary);
        btn->setColor(SettingTheme::primaryForeground);
        btn->setHoverBg(SettingTheme::primary);
        btn->setHoverColor(SettingTheme::primaryForeground);
    } else {
        btn->setBorder(1.f, SettingTheme::border);
        btn->setBg(SettingTheme::card);
        btn->setColor(SettingTheme::textPrimary);
        btn->setHoverBg(SettingTheme::accent);
        btn->setHoverColor(SettingTheme::textPrimary);
    }
}

std::vector<Ling::Button*> subTabs(Ling::Node* parent,
                                    const std::vector<std::wstring>& labels,
                                    int current,
                                    std::function<void(int)> onChange,
                                    std::function<void(Ling::Node* row)> onRight)
{
    std::vector<Ling::Button*> btns;
    auto* row = parent->makeChild<Ling::Node>();
    row->setFlexDirection(Ling::FlexDirection::Row);
    row->setFlexWrap(Ling::Wrap::Wrap);
    row->setWidthPercent(100.f);
    row->setAlignItems(Ling::Align::Center);
    row->setMarginBottom(SettingTheme::blockGap);
    for (int i = 0; i < (int)labels.size(); i++) {
        auto* btn = row->makeChild<Ling::Button>();
        btn->setText(labels[i]);
        btn->setHeight(SettingTheme::ctrlH);
        btn->setPadding(SettingTheme::sp3, 0, SettingTheme::sp3, 0);
        if (i < (int)labels.size() - 1) btn->setMarginRight(SettingTheme::sp2);
        styleSubTab(btn, i == current);
        int idx = i;
        btn->onClick.add([idx, onChange](Ling::Button*) {
            if (onChange) onChange(idx);
        });
        btns.push_back(btn);
    }
    if (onRight) {
        auto* grow = row->makeChild<Ling::Node>();
        grow->setFlexGrow(1.f);
        grow->setFlexShrink(1.f);
        onRight(row);
    }
    return btns;
}

// ============================================================================
//  Segmented Pills：分段胶囊（选中段高亮卡片，自适应宽度）
//  布局：轨道 secondary(zinc100) + 常规圆角(radiusLg)；每段按内容自适应宽度。
//  选中段：primary(黑) 背景 + primaryForeground 文字；未选中：透明背景 + textPrimary。
//  交互：点击段落 → 即时切换选中段（无定时器/绝对定位滑动 → 无动画卡死与滑块丢失问题）。
// ============================================================================
namespace {

// 单个分段控制的状态（由 SegmentedPillsRef::state 持有；无定时器/动画，稳定无卡死）
struct SegPillsState {
    std::vector<Ling::Button*> btns;
    int count{ 0 };
    int current{ 0 };
};

// 切换选中段的视觉：选中段 = primary 底 + primaryForeground 字（浅色=深底白字 / 深色=浅底深字）；
// 未选中透明 + textPrimary 字（hover 微高亮）。与「外观设置」页的分段导航取同一对令牌，两处观感一致。
void styleSegBtn(Ling::Button* btn, bool on)
{
    if (on) {
        btn->setBorder(0.f, 0);
        btn->setBg(SettingTheme::primary);
        btn->setHoverBg(SettingTheme::primary);
        btn->setColor(SettingTheme::primaryForeground);
        btn->setHoverColor(SettingTheme::primaryForeground);
    } else {
        btn->setBorder(0.f, 0);
        btn->setBg(0);
        btn->setHoverBg(SettingTheme::accent);
        btn->setColor(SettingTheme::textPrimary);
        btn->setHoverColor(SettingTheme::textPrimary);
    }
}

} // namespace

SegmentedPillsRef segmentedPills(Ling::Node* parent,
    const std::vector<std::wstring>& labels,
    int current,
    std::function<void(int)> onChange)
{
    SegmentedPillsRef r{};
    if (labels.empty()) return r;

    const int count = (int)labels.size();
    if (current < 0) current = 0;
    if (current >= count) current = count - 1;

    // 轨道：secondary 底 + 常规圆角(radiusLg，非胶囊)；宽度由内容自适应（不等宽拉宽）
    auto* row = parent->makeChild<Ling::Node>();
    r.row = row;
    row->setFlexDirection(Ling::FlexDirection::Row);
    row->setHeight(SettingTheme::ctrlH);
    row->setBorderRadius(SettingTheme::radiusLg);
    row->setBg(SettingTheme::secondary);

    auto state = std::make_shared<SegPillsState>();
    state->count   = count;
    state->current = current;
    r.state = state;

    for (int i = 0; i < count; i++) {
        auto* btn = row->makeChild<Ling::Button>();
        btn->setText(labels[i]);
        btn->setHeight(SettingTheme::ctrlH);
        btn->setPadding(SettingTheme::sp4, 0, SettingTheme::sp4, 0);
        btn->setFontSize(SettingTheme::fontBase);
        btn->setBorderRadius(SettingTheme::radiusLg);
        btn->setFlexDirection(Ling::FlexDirection::Row);
        btn->setJustifyContent(Ling::Justify::Center);
        btn->setAlignItems(Ling::Align::Center);
        styleSegBtn(btn, i == current);

        int idx = i;
        btn->onClick.add([state, idx, onChange](Ling::Button*) {
            if (idx == state->current) return;
            state->current = idx;
            for (int j = 0; j < (int)state->btns.size(); j++)
                styleSegBtn(state->btns[j], j == idx);
            if (onChange) onChange(idx);
        });

        state->btns.push_back(btn);
    }

    // 程序化切换选中段：不触发 onChange（供外部状态同步，避免点击后递归）
    r.select = [state](int idx) {
        if (!state || idx < 0 || idx >= state->count) return;
        if (idx == state->current) return;
        state->current = idx;
        for (int j = 0; j < (int)state->btns.size(); j++)
            styleSegBtn(state->btns[j], j == idx);
    };

    r.btns = state->btns;
    return r;
}

// ============================================================================
//  Card：通用白底卡片容器（不带 header，纯 content box）
// ============================================================================
Ling::Node* card(Ling::Node* parent)
{
    auto* c = parent->makeChild<Ling::Node>();
    c->setFlexDirection(Ling::FlexDirection::Column);
    c->setWidthPercent(100.f);
    c->setBg(SettingTheme::card);
    c->setBorder(1.f, SettingTheme::border);
    c->setBorderRadius(SettingTheme::radiusLg);
    c->setPadding(SettingTheme::cardPadX, SettingTheme::cardPadY,
                  SettingTheme::cardPadX, SettingTheme::cardPadY);
    c->setMarginBottom(SettingTheme::blockGap);
    return c;
}

// ============================================================================
//  Pill / Badge：标签胶囊（selected=default / unselected=outline）
// ============================================================================
void stylePill(Ling::Button* btn, bool selected)
{
    btn->setBorderRadius(SettingTheme::radiusFull);
    if (selected) {
        btn->setBorder(1.f, SettingTheme::primary);
        btn->setBg(SettingTheme::primary);
        btn->setColor(SettingTheme::primaryForeground);
        btn->setHoverBg(SettingTheme::primary);
        btn->setHoverColor(SettingTheme::primaryForeground);
    } else {
        btn->setBorder(1.f, SettingTheme::border);
        btn->setBg(SettingTheme::card);
        btn->setColor(SettingTheme::textPrimary);
        btn->setHoverBg(SettingTheme::accent);
        btn->setHoverColor(SettingTheme::textPrimary);
    }
}

Ling::Button* pill(Ling::Node* row, const std::wstring& label, bool selected)
{
    auto* btn = row->makeChild<Ling::Button>();
    btn->setText(label);
    btn->setHeight(SettingTheme::ctrlSm);
    btn->setPadding(SettingTheme::sp3, 0, SettingTheme::sp3, 0);
    btn->setMargin(0.f, 0.f, SettingTheme::sp2, SettingTheme::sp1 + SettingTheme::sp2);
    stylePill(btn, selected);
    return btn;
}

// ============================================================================
//  Static Box：只读展示框（不可点）
// ============================================================================
Ling::Node* staticBox(Ling::Node* parent, const std::wstring& text, float w, float h)
{
    auto* box = parent->makeChild<Ling::Node>();
    box->setWidth(w);
    box->setHeight(h);
    box->setBorderRadius(SettingTheme::radiusCtl);   // 与所在行的外框(10)同心
    box->setBg(SettingTheme::inputBg);
    box->setBorder(1.f, SettingTheme::input);
    box->setJustifyContent(Ling::Justify::Center);
    box->setAlignItems(Ling::Align::Center);
    auto* label = box->makeChild<Ling::Label>();
    label->setText(text);
    label->setColor(SettingTheme::textMuted);
    return box;
}

// ============================================================================
//  Dashed Add：虚线添加按钮
// ============================================================================
Ling::Button* dashedAdd(Ling::Node* parent, const std::wstring& label,
                        std::function<void()> onClick)
{
    auto* btn = parent->makeChild<Ling::Button>();
    // 文字仅标签、无 "＋" 前缀，字号与正文一致
    btn->setText(label);
    btn->setHeight(40.f);
    btn->setWidthPercent(100.f);
    btn->setBorderRadius(SettingTheme::radiusLg);
    btn->setBorder(1.f, SettingTheme::border);
    btn->setBorderColor(SettingTheme::input);
    btn->setBg(0);
    btn->setColor(SettingTheme::textSecondary);
    btn->setHoverBg(SettingTheme::accent);
    btn->setHoverColor(SettingTheme::textPrimary);
    btn->setHoverBorderColor(SettingTheme::border);
    btn->setMarginBottom(SettingTheme::blockGap);
    btn->onClick.add([onClick](Ling::Button*) { if (onClick) onClick(); });
    return btn;
}

// ============================================================================
//  Button 四变体
// ============================================================================
Ling::Button* btnPrimary(Ling::Node* parent, const std::wstring& text,
                         std::function<void()> onClick, float w)
{
    return makeBtn(parent, text, onClick, w, BtnVariant::Primary);
}
Ling::Button* btnOutline(Ling::Node* parent, const std::wstring& text,
                         std::function<void()> onClick, float w)
{
    return makeBtn(parent, text, onClick, w, BtnVariant::Outline);
}
Ling::Button* btnIconOutline(Ling::Node* parent, const std::wstring& glyph,
                             std::function<void()> onClick, const std::wstring& tip)
{
    auto* b = btnOutline(parent, glyph, std::move(onClick));
    b->setFontFamily(Icon::Family);
    b->setFontSize(16.f);
    b->setWidth(SettingTheme::ctrlH);
    b->setHeight(SettingTheme::ctrlH);
    b->setPadding(0.f, 0.f, 0.f, 0.f);
    b->setFlexShrink(0.f);
    if (!tip.empty()) {
        if (auto* ht = helpTip()) ht->bind(b, tip);
    }
    return b;
}
Ling::Button* btnGhost(Ling::Node* parent, const std::wstring& text,
                       std::function<void()> onClick, float w)
{
    return makeBtn(parent, text, onClick, w, BtnVariant::Ghost);
}
Ling::Button* btnDestructive(Ling::Node* parent, const std::wstring& text,
                             std::function<void()> onClick, float w)
{
    return makeBtn(parent, text, onClick, w, BtnVariant::Destructive);
}

// ============================================================================
//  Callout：提示卡（variant=info/success/warning/destructive）
// ============================================================================
Ling::Node* callout(Ling::Node* parent,
                    const std::wstring& message,
                    CalloutVariant variant,
                    const std::wstring& title)
{
    auto* wrap = parent->makeChild<Ling::Node>();
    wrap->setFlexDirection(Ling::FlexDirection::Column);
    wrap->setWidthPercent(100.f);
    wrap->setBorderRadius(SettingTheme::radiusMd);
    wrap->setPadding(SettingTheme::cardPadX, SettingTheme::cardPadY,
                     SettingTheme::cardPadX, SettingTheme::cardPadY);
    wrap->setMarginBottom(SettingTheme::blockGap);

    uint32_t bgC   = SettingTheme::secondary;
    uint32_t brdC  = SettingTheme::border;
    uint32_t fgC   = SettingTheme::textPrimary;
    switch (variant) {
    case CalloutVariant::Success:
        bgC   = SettingTheme::successBg;
        brdC  = SettingTheme::successBorder;
        fgC   = SettingTheme::successFg;
        break;
    case CalloutVariant::Warning:
        bgC   = SettingTheme::warningBg;
        brdC  = SettingTheme::warningBorder;
        fgC   = SettingTheme::warningFg;
        break;
    case CalloutVariant::Destructive:
        bgC   = SettingTheme::destructiveBg;
        brdC  = SettingTheme::destructiveBorder;
        fgC   = SettingTheme::destructiveFg;
        break;
    case CalloutVariant::Info:
    default:
        bgC   = SettingTheme::infoBg;
        brdC  = SettingTheme::infoBorder;
        fgC   = SettingTheme::infoFg;
        break;
    }
    wrap->setBg(bgC);
    wrap->setBorder(1.f, brdC);

    if (!title.empty()) {
        auto* t = wrap->makeChild<Ling::Label>();
        t->setText(title);
        t->setFontSize(SettingTheme::fontXl);
        t->setColor(fgC);
        t->setMarginBottom(SettingTheme::sp1);
    }
    auto* m = wrap->makeChild<Ling::Label>();
    m->setText(message);
    m->setFontSize(SettingTheme::fontBase);
    m->setColor(fgC);
    m->setFlexGrow(1.f);
    return wrap;
}

// ============================================================================
//  ConfirmDialog：确认弹窗（压暗底 + 居中卡片 + 取消/确定）
// ============================================================================
namespace {
// 对 BGRA 做一次「先横后纵」的盒式模糊（滑动窗口，O(w*h) 与半径无关）；
// 迭代两次就非常接近高斯，且不改变分辨率 —— 绝不能靠"降采样再放大"来糊，
// 放大插值的折点会在文字上留下一层网格/十字纹。
void boxBlurBGRA(std::vector<BYTE>& img, int w, int h, int radius)
{
    if (radius < 1 || w < 2 || h < 2) return;
    std::vector<BYTE> tmp(img.size());
    // 横向（读 img 写 tmp）
    for (int y = 0; y < h; ++y) {
        BYTE* row = img.data() + (size_t)y * w * 4;
        BYTE* dst = tmp.data() + (size_t)y * w * 4;
        for (int c = 0; c < 3; ++c) {
            int lo = 0, hi = -1, sum = 0, cnt = 0;
            for (int x = 0; x < w; ++x) {
                const int wantHi = (std::min)(w - 1, x + radius);
                const int wantLo = (std::max)(0, x - radius);
                while (hi < wantHi) { ++hi; sum += row[(size_t)hi * 4 + c]; ++cnt; }
                while (lo < wantLo) { sum -= row[(size_t)lo * 4 + c]; --cnt; ++lo; }
                dst[(size_t)x * 4 + c] = (BYTE)(sum / (cnt > 0 ? cnt : 1));
            }
        }
        for (int x = 0; x < w; ++x) dst[(size_t)x * 4 + 3] = 255;
    }
    // 纵向（读 tmp 写 img）
    for (int x = 0; x < w; ++x) {
        for (int c = 0; c < 3; ++c) {
            int lo = 0, hi = -1, sum = 0, cnt = 0;
            for (int y = 0; y < h; ++y) {
                const int wantHi = (std::min)(h - 1, y + radius);
                const int wantLo = (std::max)(0, y - radius);
                while (hi < wantHi) { ++hi; sum += tmp[((size_t)hi * w + x) * 4 + c]; ++cnt; }
                while (lo < wantLo) { sum -= tmp[((size_t)lo * w + x) * 4 + c]; --cnt; ++lo; }
                img[((size_t)y * w + x) * 4 + c] = (BYTE)(sum / (cnt > 0 ? cnt : 1));
            }
        }
    }
    for (size_t i = 3; i < img.size(); i += 4) img[i] = 255;
}
}   // namespace

Modal* Modal::s_open = nullptr;

Modal::Modal(Ling::WinBase* host, ModalOptions options)
    : Ling::WinBase(), host_(host), options_(std::move(options))
{
    if (host_ && host_->dpi > 0.f) dpi = host_->dpi;
    // Content 作用域不建窗口：它挂在宿主内容卡片里，宿主保持激活（标题栏不会变灰）。
    if (options_.scope == ModalScope::Content) return;
    // 置顶属性跟随宿主：宿主本身是置顶窗口（如全屏截图覆盖窗）才置顶，否则做成普通弹窗，
    // 免得本窗口失焦后仍悬浮在其他窗口之上。普通宿主下靠 owned 关系依旧盖在宿主之上。
    DWORD exStyle = WS_EX_TOOLWINDOW;
    if (host_ && host_->hwnd && (GetWindowLongPtrW(host_->hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST))
        exStyle |= WS_EX_TOPMOST;
    createNativeWindow(exStyle, WS_POPUP);
    if (host_ && host_->hwnd && hwnd)
        SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(host_->hwnd));
    disableWinAnimation();
}

Modal::~Modal()
{
    if (s_open == this) s_open = nullptr;
    removeHostHooks();
    // Content：宿主还活着就移除页内遮罩并清输入门；宿主销毁路径已把 layer_ 置空。
    if (layer_) {
        // 即使 layer 已随着别处销毁，clearInputBlocker 只比较指针，仍然安全且必须清掉，
        // 否则输入门会一直挂在宿主上。
        if (host_) host_->clearInputBlocker(layer_);
        if (layerAlive_.lock() && layer_->parent) layer_->parent->removeChild(layer_);
        layer_ = nullptr;
    }
    // WinBase 析构不销毁 HWND：不 close 就析构会留下"幽灵窗"，WndProc 重入已释放对象
    if (hwnd && IsWindow(hwnd)) close();
    hwnd = nullptr;
}

// 卡片/标题/正文/自定义内容/按钮行的共同构建：Window 作用域挂在独立窗口 body，
// Content 作用域挂在页内 layer。只有「压暗层的圆角」按作用域不同。
Ling::Node* Modal::buildCard(Ling::Node* root, float radius)
{
    auto* dim = root->makeChild<Ling::Node>();
    dim->setPositionType(Ling::Position::Absolute);
    dim->setPosition(Ling::Edge::Left, 0.f);
    dim->setPosition(Ling::Edge::Top, 0.f);
    dim->setPosition(Ling::Edge::Right, 0.f);
    dim->setPosition(Ling::Edge::Bottom, 0.f);
    dim->setBg(0x00000059);
    if (radius > 0.f) dim->setBorderRadius(radius);

    auto* card = root->makeChild<Ling::Node>();
    card->setWidth(options_.width > 0.f ? options_.width : 320.f);
    card->setFlexDirection(Ling::FlexDirection::Column);
    card->setBg(SettingTheme::card);
    card->setBorder(1.f, SettingTheme::border);
    card->setBorderRadius(SettingTheme::radiusLg);
    card->setPadding(options_.paddingX, options_.paddingY,
        options_.paddingX, options_.paddingY);

    if (!options_.title.empty()) {
        auto* title = card->makeChild<Ling::Label>();
        title->setText(options_.title);
        title->setFontSize(SettingTheme::fontBase);
        title->setColor(SettingTheme::textPrimary);
        title->setMarginBottom(10.f);
    }
    if (!options_.message.empty()) {
        auto* msg = card->makeChild<Ling::Label>();
        msg->setText(options_.message);
        msg->setFontSize(SettingTheme::fontBase);
        msg->setColor(SettingTheme::textPrimary);
        msg->setWidthPercent(100.f);
        msg->setJustifyContent(Ling::Justify::Start);
        msg->setAlignItems(Ling::Align::FlexStart);
    }
    if (options_.build) options_.build(card);

    auto* row = card->makeChild<Ling::Node>();
    row->setFlexDirection(Ling::FlexDirection::Row);
    row->setWidthPercent(100.f);
    row->setJustifyContent(Ling::Justify::End);
    row->setAlignItems(Ling::Align::Center);
    row->setMarginTop(options_.buttonsTop);

    if (!options_.cancelText.empty()) {
        auto* cancel = btnOutline(row, options_.cancelText,
            [this]() { requestCancel(); }, options_.buttonWidth);
        cancel->setMarginRight(8.f);
    }
    btnPrimary(row, options_.confirmText, [this]() { requestConfirm(); }, options_.buttonWidth);
    return card;
}

void Modal::onCreated()
{
    body->setBg(0);
    body->setFlexDirection(Ling::FlexDirection::Row);
    body->setJustifyContent(Ling::Justify::Center);
    body->setAlignItems(Ling::Align::Center);

    // Window 作用域：整块客户区，不切圆角；毛玻璃只用于确认框。
    if (options_.blurBackdrop) {
        blurCanvas_ = body->makeChild<Ling::Canvas>();
        blurCanvas_->setPositionType(Ling::Position::Absolute);
        blurCanvas_->setPosition(Ling::Edge::Left, 0.f);
        blurCanvas_->setPosition(Ling::Edge::Top, 0.f);
        blurCanvas_->setPosition(Ling::Edge::Right, 0.f);
        blurCanvas_->setPosition(Ling::Edge::Bottom, 0.f);
    }
    card_ = buildCard(body.get(), 0.f);

    // 事件订阅放在控件创建之后：TextBox 等先拿到按键，Modal 只做兜底。
    downTok_ = onMouseDown.add([this](POINT pos, bool) {
        if (!done_ && !hitCard(pos)) requestCancel();
    });
    keyTok_ = onKeyDown.add([this](UINT key) {
        if (done_) return;
        if (options_.onKey && options_.onKey(key)) return;
        if (key == VK_ESCAPE) requestCancel();
        else if (key == VK_RETURN && options_.confirmOnEnter) requestConfirm();
    });
    blurTok_ = onBlur.add([this]() {
        if (!done_) requestCancel();
    });
    winDestroyTok_ = onDestroy.add([this]() {
        if (done_) return;
        done_ = true;
        if (s_open == this) s_open = nullptr;
        removeHostHooks();
        hwnd = nullptr;   // 已随 WM_DESTROY 销毁
        auto self = this;
        if (auto* app = Ling::App::get()) app->dq.TryEnqueue([self]() { delete self; });
        else delete self;
    });

    if (host_) {
        hostMoveTok_ = host_->onMoved.add([this]() { if (!done_) place(); });
        hostSizeTok_ = host_->onSizeChanged.add([this]() { if (!done_) place(); });
        hostDpiTok_ = host_->onDpiChanged.add([this]() { if (!done_) place(); });
        hostDestroyTok_ = host_->onDestroy.add([this]() {
            // 宿主正在销毁：不能再 remove 它自己的 onDestroy（正在派发中），
            // 其余钩子逐个摘掉后把 host_ 置空，析构里就不会再回访。
            if (host_) {
                host_->onMouseDown.remove(hostDownTok_);
                host_->onKeyDown.remove(hostKeyTok_);
                host_->onBlur.remove(hostBlurTok_);
                host_->onMoved.remove(hostMoveTok_);
                host_->onSizeChanged.remove(hostSizeTok_);
                host_->onDpiChanged.remove(hostDpiTok_);
                host_ = nullptr;
            }
            if (done_) return;   // finish 已排了 delete
            done_ = true;
            if (s_open == this) s_open = nullptr;
            if (hwnd) ShowWindow(hwnd, SW_HIDE);
            auto self = this;
            if (auto* app = Ling::App::get()) app->dq.TryEnqueue([self]() { delete self; });
            else delete self;
        });
    }
}

void Modal::buildContentLayer()
{
    if (!host_ || !host_->hwnd) return;

    Ling::Node* parent = nullptr;
    if (castAs<WinSetting>(host_)) parent = WinSetting::modalContentHost();
    if (!parent) parent = host_->body.get();
    if (!parent) return;

    layer_ = parent->makeChild<Ling::Node>();
    layer_->setPositionType(Ling::Position::Absolute);
    layer_->setPosition(Ling::Edge::Left, 0.f);
    layer_->setPosition(Ling::Edge::Top, 0.f);
    layer_->setPosition(Ling::Edge::Right, 0.f);
    layer_->setPosition(Ling::Edge::Bottom, 0.f);
    layer_->setBorderRadius(SettingTheme::contentCardRadius);
    layer_->setFlexDirection(Ling::FlexDirection::Row);
    layer_->setJustifyContent(Ling::Justify::Center);
    layer_->setAlignItems(Ling::Align::Center);

    card_ = buildCard(layer_, SettingTheme::contentCardRadius);
    layerAlive_ = layer_->getWeakThis();

    // 先排版拿到卡片/遮罩的精确矩形，再把输入门限定在内容卡片内。
    host_->layout();
    updateInputBlocker();

    // 页内模态：宿主保持激活，只有菜单等遮罩范围外的点击能到宿主。
    hostDownTok_ = host_->onMouseDown.add([this](POINT pos, bool) {
        if (done_) return;
        if (hitCard(pos)) return;
        if (hitContentArea(pos)) {
            // 内容区空白：等同于取消（要恢复下拉原来的显示）。
            requestCancel();
        }
        else {
            // 菜单/侧栏/内容区外：切页由菜单自己处理。这里静默收起，
            // 避免 loadPage 先销毁页面、之后取消回调再去碰旧页控件。
            finish(false, false);
        }
    });
    hostKeyTok_ = host_->onKeyDown.add([this](UINT key) {
        if (done_) return;
        if (options_.onKey && options_.onKey(key)) return;
        if (key == VK_ESCAPE) requestCancel();
        else if (key == VK_RETURN && options_.confirmOnEnter) requestConfirm();
    });
    hostBlurTok_ = host_->onBlur.add([this]() {
        if (!done_) requestCancel();
    });
    hostSizeTok_ = host_->onSizeChanged.add([this]() {
        if (!done_) updateInputBlocker();
    });
    hostDestroyTok_ = host_->onDestroy.add([this]() {
        // 宿主正在销毁：layer 会随宿主一起销毁，不能再 remove 它的 onDestroy。
        if (host_) {
            host_->onMouseDown.remove(hostDownTok_);
            host_->onKeyDown.remove(hostKeyTok_);
            host_->onBlur.remove(hostBlurTok_);
            host_->onSizeChanged.remove(hostSizeTok_);
            if (layer_) host_->clearInputBlocker(layer_);
            layer_ = nullptr;
            host_ = nullptr;
        }
        resultPending_ = false;   // 宿主都没了，结果回调不再有意义
        if (done_) return;        // finish 已排了 teardown/delete
        done_ = true;
        if (s_open == this) s_open = nullptr;
        auto self = this;
        if (auto* app = Ling::App::get()) app->dq.TryEnqueue([self]() { delete self; });
        else delete self;
    });

    // 打开前停在宿主上的 hover / 预览先清掉；宿主不会失焦，标题栏保持正常。
    host_->onMouseMove(POINT{ INT_MAX, INT_MAX });
    if (options_.onShown) options_.onShown();
}

void Modal::updateInputBlocker()
{
    if (!host_ || !host_->hwnd || !layer_) return;
    RECT rc{};
    if (castAs<WinSetting>(host_)) {
        const D2D1_RECT_F r = WinSetting::modalContentRect();
        rc.left = static_cast<LONG>(std::lround(r.left));
        rc.top = static_cast<LONG>(std::lround(r.top));
        rc.right = static_cast<LONG>(std::lround(r.right));
        rc.bottom = static_cast<LONG>(std::lround(r.bottom));
    }
    if (rc.right <= rc.left || rc.bottom <= rc.top) GetClientRect(host_->hwnd, &rc);
    host_->setInputBlocker(layer_, rc);
}

void Modal::teardownContent()
{
    // 先执行结果回调：它要读弹窗里的输入框/标签状态，此时 layer 还没删；
    // 同时已经离开宿主的事件派发，回调里重建页面不会踩到正在派发的控件。
    if (resultPending_ && options_.onResult) {
        auto cb = std::move(options_.onResult);
        options_.onResult = nullptr;
        resultPending_ = false;
        cb(resultOk_);
    }
    removeHostHooks();   // 这里已离开宿主事件派发，可以安全摘钩子
    if (host_ && layer_) host_->clearInputBlocker(layer_);
    if (!layerAlive_.lock()) {
        layer_ = nullptr;
        return;
    }
    if (layer_ && layer_->parent) layer_->parent->removeChild(layer_);
    layer_ = nullptr;
}

void Modal::layout()
{
    Ling::WinBase::layout();
    if (!blurCanvas_ || !blurBmp_) return;
    auto ctx = blurCanvas_->startPaint();
    if (!ctx) return;
    ctx->Clear(0);
    // 原分辨率 1:1 画回去：模糊图与窗口客户区等大
    ctx->DrawBitmap(blurBmp_.Get(), D2D1::RectF(0.f, 0.f, w, h), 1.f,
        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    blurCanvas_->finishPaint();
}

bool Modal::hitCard(POINT pos) const
{
    return card_ && card_->isPosIn(pos);
}

bool Modal::hitContentArea(POINT pos) const
{
    if (!host_ || !host_->hwnd) return false;
    RECT rc{};
    if (castAs<WinSetting>(host_)) {
        const D2D1_RECT_F r = WinSetting::modalContentRect();
        rc.left = static_cast<LONG>(std::lround(r.left));
        rc.top = static_cast<LONG>(std::lround(r.top));
        rc.right = static_cast<LONG>(std::lround(r.right));
        rc.bottom = static_cast<LONG>(std::lround(r.bottom));
    }
    if (rc.right <= rc.left || rc.bottom <= rc.top) GetClientRect(host_->hwnd, &rc);
    return pos.x >= rc.left && pos.x < rc.right && pos.y >= rc.top && pos.y < rc.bottom;
}

void Modal::place()
{
    if (!hwnd || !host_ || !host_->hwnd) return;

    RECT rc{};
    GetClientRect(host_->hwnd, &rc);

    POINT tl{ rc.left, rc.top };
    ClientToScreen(host_->hwnd, &tl);
    const int nw = (std::max)(1L, rc.right - rc.left);
    const int nh = (std::max)(1L, rc.bottom - rc.top);

    w = static_cast<float>(nw);
    h = static_cast<float>(nh);
    x = tl.x;
    y = tl.y;
    // 位置/尺寸直接按物理像素写，不经过 setSize（那会再乘一次 dpi）。
    // HWND_TOP：owned 窗口创建后 owner 关系并不保证立即压到宿主之上，显式抬一层。
    SetWindowPos(hwnd, HWND_TOP, tl.x, tl.y, nw, nh,
        SWP_NOACTIVATE);
    layout();
    refresh();
}

void Modal::prepareBackdrop()
{
    if (!host_ || !host_->hwnd) return;

    RECT rc{};
    GetClientRect(host_->hwnd, &rc);

    POINT tl{ rc.left, rc.top };
    ClientToScreen(host_->hwnd, &tl);
    const int cw = rc.right - rc.left, chh = rc.bottom - rc.top;
    if (cw <= 1 || chh <= 1) return;
    auto pix = Util::captureScreen(tl.x, tl.y, cw, chh);
    if (pix.size() < (size_t)cw * (size_t)chh * 4) return;

    // 真·模糊：可分离盒式模糊迭代两遍（半径按 dpi 缩放，基准 10），
    // 原分辨率 1:1 画回去，不做任何放大插值
    const int radius = (std::max)(2, (int)(10.0 * dpi + 0.5));
    boxBlurBGRA(pix, cw, chh, radius);
    boxBlurBGRA(pix, cw, chh, radius);

    D2D1_BITMAP_PROPERTIES1 prop{
        .pixelFormat{ DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE },
        .dpiX{ 96.0f }, .dpiY{ 96.0f },
        .bitmapOptions{ D2D1_BITMAP_OPTIONS_NONE }
    };
    Ling::D2D::get()->deviceContext->CreateBitmap(
        D2D1::SizeU((UINT32)cw, (UINT32)chh), pix.data(), (UINT32)cw * 4, &prop,
        blurBmp_.GetAddressOf());
}

void Modal::requestConfirm()
{
    if (done_) return;
    finish(true, true);
}

void Modal::requestCancel()
{
    if (done_) return;
    finish(false, true);
}

void Modal::finish(bool ok, bool notify)
{
    if (done_) return;
    done_ = true;
    if (s_open == this) s_open = nullptr;

    if (options_.scope == ModalScope::Content) {
        // 页内遮罩：这里可能正处在宿主的 onMouseDown/onKeyDown 派发中，
        // 不能同步 removeHostHooks（会让事件迭代器失效）；钩子留到 teardown 时再摘。
        // 先把 layer 隐藏，输入门继续保持到 teardown，防止同一次点击落到下层控件。
        if (layer_ && layerAlive_.lock()) layer_->setVisible(false);
        if (host_ && host_->hwnd && GetCapture() == host_->hwnd) ReleaseCapture();
        if (host_ && host_->hwnd && GetForegroundWindow() == host_->hwnd)
            SetFocus(host_->hwnd);
        resultPending_ = notify && options_.onResult != nullptr;
        resultOk_ = ok;
        auto self = this;
        if (auto* app = Ling::App::get()) {
            app->dq.TryEnqueue([self]() {
                self->teardownContent();
                delete self;
            });
        }
        else {
            teardownContent();
            delete self;
        }
        return;
    }

    removeHostHooks();
    // 先隐藏再回调：回调里可能重建页面/打开下一个弹窗；本对象延后一拍析构，
    // 避免在按钮自己的 onClick 调用栈里同步拆掉窗口。
    // 只有「弹窗还拿着前台」时才把焦点还给宿主；若是点到别的程序导致失焦关闭，
    // 不能反过来把前台从用户刚点的窗口抢回来。
    const bool hadFocus = hwnd && GetForegroundWindow() == hwnd;
    if (hwnd && GetCapture() == hwnd) ReleaseCapture();
    if (hwnd) ShowWindow(hwnd, SW_HIDE);
    if (hadFocus && host_ && host_->hwnd && IsWindow(host_->hwnd)) {
        SetForegroundWindow(host_->hwnd);
        SetFocus(host_->hwnd);
    }
    if (notify && options_.onResult) {
        auto cb = std::move(options_.onResult);
        options_.onResult = nullptr;
        cb(ok);
    }
    auto self = this;
    if (auto* app = Ling::App::get()) app->dq.TryEnqueue([self]() { delete self; });
    else delete self;
}

void Modal::removeHostHooks()
{
    if (!host_) return;
    // Content 作用域
    host_->onMouseDown.remove(hostDownTok_);
    host_->onKeyDown.remove(hostKeyTok_);
    host_->onBlur.remove(hostBlurTok_);
    // Window 作用域（hostSizeTok_ 两个作用域都可能用到）
    host_->onMoved.remove(hostMoveTok_);
    host_->onSizeChanged.remove(hostSizeTok_);
    host_->onDpiChanged.remove(hostDpiTok_);
    host_->onDestroy.remove(hostDestroyTok_);
}

Modal* Modal::open(Ling::WinBase* host, ModalOptions options)
{
    if (!host || !host->hwnd || s_open) return nullptr;
    if (options.confirmText.empty()) options.confirmText = Lang::get(L"setting.confirm");

    // 下拉浮层 / 悬停气泡都是置顶窗口，先收掉，避免压在遮罩上方。
    closePopup(host);
    if (auto* tip = helpTip()) tip->hideTip();

    auto* dlg = new Modal(host, std::move(options));
    s_open = dlg;

    if (dlg->options_.scope == ModalScope::Content) {
        dlg->buildContentLayer();
        if (!dlg->layer_) {
            // 宿主没有可用内容容器：按打开失败处理，避免留下一个空 s_open。
            if (s_open == dlg) s_open = nullptr;
            delete dlg;
            return nullptr;
        }
        return dlg;
    }

    dlg->place();
    if (dlg->options_.blurBackdrop) dlg->prepareBackdrop();
    dlg->show();
    dlg->refresh();
    if (dlg->hwnd) {
        // 确认框默认从捕获中排除；设置页内容弹窗按选项允许被截进去。
        if (dlg->options_.excludeFromCapture) App::excludeFromCapture(dlg->hwnd);
        SetWindowPos(dlg->hwnd, HWND_TOP, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SetForegroundWindow(dlg->hwnd);
        SetFocus(dlg->hwnd);
    }
    return dlg;
}

bool Modal::isOpen()
{
    return s_open != nullptr;
}

bool Modal::isOpenFor(Ling::WinBase* host)
{
    return s_open && s_open->host_ == host;
}

bool Modal::isConfirmDialogOpen()
{
    return s_open && s_open->options_.confirmDialogKind;
}

void Modal::dismissFor(Ling::WinBase* host)
{
    if (s_open && s_open->host_ == host) s_open->finish(false, false);
}

// ─── ConfirmDialog：Modal 的 Window 作用域预设 ─────────────────────────
void ConfirmDialog::ask(Ling::WinBase* host, const std::wstring& message,
    std::function<void(bool)> onResult, std::wstring confirmText, std::wstring cancelText,
    bool noticeOnly)
{
    if (Modal::isOpen()) return;   // 同一时刻只弹一个
    if (cancelText.empty() && !noticeOnly) cancelText = Lang::get(L"setting.cancel");

    ModalOptions o;
    o.scope = ModalScope::Window;
    o.message = message;
    o.confirmText = std::move(confirmText);
    o.cancelText = std::move(cancelText);
    o.blurBackdrop = true;
    o.confirmDialogKind = true;
    o.excludeFromCapture = true;
    o.onResult = std::move(onResult);
    Modal::open(host, std::move(o));
}

bool ConfirmDialog::isOpen()
{
    return Modal::isConfirmDialogOpen();
}
Ling::Button* makeSearchClearButton(Ling::Node* parent, float rowH, float rightPad)
{
    return createSearchClearButton(parent, rowH, rightPad);
}
} // namespace SettingUi
