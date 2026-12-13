#pragma once
#include <include/Ling.h>
#include <cstdint>
#include <functional>
#include <memory>

// 图片编辑器内嵌取色板（设计稿 1239_3297）：不是独立弹窗，而是挂进编辑器浮层容器的
// 绝对定位节点 —— 跟着编辑窗口一起裁剪/移动，输入框直接用宿主窗口的键盘焦点。
// 210×292 面板 = 182×140 圆角色板 + 吸管 + 色相条 + 透明度条 + 色值行（#RRGGBB）
// + 透明度百分比输入 + 6 个预设色；色值、百分比与色板/滑条双向联动。
// 位置：浮在画布内容区里，右缘距内容区右缘 12，纵向以锚定行居中，并夹在窗口内。
class ImageEditColorPicker : public Ling::Node
{
public:
    explicit ImageEditColorPicker(Ling::WinBase* w);
    ~ImageEditColorPicker() override;

    // anchor：触发的颜色行按钮；contentArea：画布内容区（定位参考）。
    // 必须在触发它的那次点击派发结束后调用（宿主通过调度队列延后），
    // 否则"点面板外面关闭"会立刻接住同一次按下。
    void start(Ling::Button* anchor, Ling::Node* contentArea, uint32_t rgba, int percent,
        int minPercent, int maxPercent,
        std::function<void(uint32_t rgba, int percent)> apply,
        std::function<void()> dismiss);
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
