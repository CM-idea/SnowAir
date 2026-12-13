#pragma once
#include <functional>
#include <include/Ling.h>

// 鼠标悬停提示。包的是系统 tooltip 控件（comctl32 的 TOOLTIPS_CLASS），
// 用 TTF_TRACK 模式：位置由我们自己算，什么时候显示/隐藏也由我们自己说。
//
// 一个窗口配一个实例，宿主窗口负责持有它。
// tooltip 是独立顶层小窗（不设 owner，原因见 Tip.cpp 的 CreateWindowEx 注释），
// 与宿主之间只通过 TOOLINFO.hwnd 关联。
// 因为要 hwnd，所以只能在 onCreated() 里建，不能在构造函数里建。
//
// 显示要等 1 秒（鼠标只是路过时不该弹东西），隐藏立刻。
class Tip
{
public:
	Tip(Ling::WinBase* win);
	~Tip();
	// 最省事的接法：鼠标进按钮就排上提示，离开就收。文字固定不变。
	void bind(Ling::Button* btn, const std::wstring& text);
	// 提示的底边中点贴在 owner 上边缘处，位置由 owner 的布局结果算，调用方不用管坐标。
	void showAbove(Ling::Node* owner, const std::wstring& text);
	// 自己指定锚点（屏幕坐标，物理像素）：提示的底边中点对齐到 (screenX, screenY)。
	// 同一个 owner 反复调用可以让提示跟着鼠标走（滑块的数值提示就是这么做的）。
	void showAt(Ling::Node* owner, float screenX, float screenY, const std::wstring& text);
	// 只有当前提示确实属于 owner 时才隐藏。
	// 必须带上 owner：多个控件的 hover 回调触发顺序不固定，
	// 无条件 hide() 会把别人刚显示出来的提示误关掉。
	void hide(Ling::Node* owner);
	void hide();
	// 把提示气泡从屏幕捕获里摘出去。气泡是独立的顶层窗口，宿主窗口被摘出去它不跟着走，
	// 得单独说一声。录屏工具条（ToolVideo）用得上，别的工具条不需要
	void excludeFromCapture();
	// 悬停后多久弹出：截图工具栏 1000ms；图片编辑器右栏跟随编辑器气泡「进入即弹」
	void setDelayMs(UINT ms) { delayMs = ms; }
public:
	// 宿主可设置：返回 true 时不弹提示（例如页面被气泡 / 遮罩盖住，下层控件不该再冒提示）
	std::function<bool()> suppressed;
public:
	// 锚点相对控件上边缘往里的距离：提示压在控件上边缘 4 像素处，与 2.4.25 的观感一致。
	// 自己算锚点的调用方（比如跟着鼠标走的滑块提示）也用它，免得两处数值不一样。
	static constexpr float anchorInset{ 4.f };
private:
	// 真正把提示摆出来/更新掉，1 秒计时到点后才会走到这里。
	void showNow();
	// showAt 的内部实现：bottomY 是锚点所在控件的底边屏幕坐标，用于上方放不下时翻到下方
	void showAtInternal(Ling::Node* owner, float screenX, float screenY, float bottomY,
		const std::wstring& text);
	// 按最终尺寸算左上角：默认贴锚点上方，上方不够翻到下方，再夹取到锚点所在显示器工作区
	void place(int w, int h, int& outX, int& outY) const;
	// 向控件要它自己按当前字体/文字排出来的气泡尺寸（TTM_GETBUBBLESIZE，失败回退窗口矩形）。
	// 这是唯一可信的尺寸来源，不再用窗口当前可能还没定稿的矩形去推算。
	SIZE bubbleSize();
	// 按锚点所在显示器切换字体；dpi 没变则什么都不做
	void applyDpiForPoint(float screenX, float screenY);
private:
	Ling::WinBase* win;
	HWND tipHwnd{ nullptr };
	// 当前字体是按哪块屏的缩放建的（0 = 还没建过）
	float tipDpi_{ 0.f };
	HFONT tipFont_{ nullptr };
	// 当前提示的归属节点。只做指针比较，不解引用 —— 控件被销毁后这个指针可能是野的。
	Ling::Node* owner{ nullptr };
	std::wstring text;
	float anchorX{ 0.f }, anchorY{ 0.f };
	// 锚点所在控件的底边（showAt 的调用方没有控件时按锚点往下算一点）
	float anchorBottomY{ 0.f };
	// visible: 提示已经在屏上；否则要么没提示，要么正在等那 1 秒
	bool visible{ false };
	winrt::event_token timerTok{};
	// 宿主失活时收气泡（tooltip 无 owner，不随宿主自动隐藏）
	winrt::event_token activateTok{};
	// 定时器 id 要避开宿主窗口里其他人在用的（ToolVideo 用 100，Ling 的 TextBox 从 0x4200 起）
	static constexpr UINT timerId{ 0x5100 };
	// 悬停多久后弹出。截图工具栏 1 秒；图片编辑器右栏跟随编辑器气泡的「进入即弹」
	UINT delayMs{ 1000 };
};
