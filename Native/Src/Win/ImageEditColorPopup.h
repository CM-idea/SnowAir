#pragma once
#include <include/Ling.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

// 图片编辑器内嵌取色板（设计稿 1239_3297）：不是独立弹窗，而是挂进编辑器浮层容器的
// 绝对定位节点 —— 跟着编辑窗口一起裁剪/移动，输入框直接用宿主窗口的键盘焦点。
// 200×292 面板 = 174×140 圆角色板 + 吸管 + 色相条 + 透明度条 + 色值行（#RRGGBB）
// + 透明度百分比输入 + 6 个预设色；色值、百分比与色板/滑条双向联动。
// 位置：浮在画布内容区里，右缘距内容区右缘 12，纵向以锚定行居中，并夹在窗口内。
class ImageEditColorPicker : public Ling::Node
{
public:
    static constexpr float kLogicalW{ 200.f };
    static constexpr float kLogicalH{ 292.f };

    explicit ImageEditColorPicker(Ling::WinBase* w);
    ~ImageEditColorPicker() override;

    // anchor：触发的颜色行按钮；contentArea：画布内容区（定位参考）。
    // 立即建好整个面板（面板底板 + 色板 + 滑条 + 控件），保证第一次绘制就是完整状态。
    void start(Ling::Button* anchor, Ling::Node* contentArea, uint32_t rgba, int percent,
        int minPercent, int maxPercent,
        std::function<void(uint32_t rgba, int percent)> apply,
        std::function<void()> dismiss);
    // 独立浮窗模式（截图工具栏）：面板铺在弹出窗口的 body 里。
    // ownChrome=false 时底板改画截图属性栏的气泡（描边 + 箭头），窗口高度多出箭头区。
    void startFloating(uint32_t rgba, int percent, int minPercent, int maxPercent,
        std::function<void(uint32_t rgba, int percent)> apply,
        std::function<void()> dismiss, bool ownChrome = false);
    // 外部（例如属性栏换色）同步当前颜色，不触发 apply 回调，也不打断输入/吸色。
    void setFloatingColor(uint32_t rgba, int percent);
    // 截图浮窗模式下更新气泡箭头位置 / 朝向 / 是否隐藏描边。
    void setFloatingBubble(float arrowX, bool tipDown, bool borderless);
    // 点选底部预设色后是否顺带收起面板（截图工具栏用：选完色立即回画布，少一层干扰）。
    void setCloseOnPreset(bool on);
    // 吸色开始/结束通知（用于临时把截图压暗层排除出抓屏）。
    void setPickingChanged(std::function<void(bool)> changed);
    void cancelPicking();
    // 吸管取色的冻屏背景：宿主导出冻结整屏 BGRA（top-down）+ 屏幕原点；
    // 提供后吸管和放大镜从冻屏画面取色，未提供时仍走实时屏幕。
    using FrozenSnapshotProvider = std::function<bool(POINT& origin, int& width, int& height,
        std::vector<BYTE>& bgra)>;
    void setFrozenSnapshotProvider(FrozenSnapshotProvider provider);
    // 挂鼠标监听：由宿主在触发它的那次点击派发结束后延后调用，
    // 否则开面板的那次按下会被当成「点面板外面」而立刻关闭。
    void attachInput();
    // 窗口缩放 / 右栏滚动后重新定位
    void place();
    // 该客户区坐标是否落在面板上（用定位时记下的矩形，不依赖布局结果）
    bool hitTest(POINT clientPos) const;
    // 是否正处于吸色模式（吸色期间画布不再响应鼠标，单击只用于取色）
    bool isPicking() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
