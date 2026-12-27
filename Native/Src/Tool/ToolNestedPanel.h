#pragma once
#include <include/Ling.h>
#include "ToolbarTheme.h"
#include "PropSlider.h"
#include <functional>

class ToolSub;
class ColorSwatchCanvas;

// 属性栏二级气泡：圆角滑条 / 水印角度 / 包浆水印位置+大小
class ToolNestedPanel : public Ling::WinBase
{
public:
	enum class Kind { None, Corner, WmAngle, WmOpacity, PatinaWm, Emoji, BoardOpacity, PenOpacity, RectOpacity, ShapeSides, TextStroke };
	explicit ToolNestedPanel(ToolSub* owner);
	~ToolNestedPanel();
	void openCorner(const RECT& workArea, Ling::Button* anchor);
	void openWmAngle(const RECT& workArea, Ling::Button* anchor);
	// 水印不透明度：与角度同款单滑条气泡
	void openWmOpacity(const RECT& workArea, Ling::Button* anchor);
	void openPatinaWm(const RECT& workArea, Ling::Button* anchor);
	void openEmoji(const RECT& workArea, Ling::Button* anchor);
	void openBoardOpacity(const RECT& workArea, Ling::Button* anchor, float value);
	// 荧光笔透明度：与水印角度同款单滑条气泡
	void openPenOpacity(const RECT& workArea, Ling::Button* anchor);
	// 矩形/椭圆/多边形/星形整体不透明度：同款单滑条气泡
	void openRectOpacity(const RECT& workArea, Ling::Button* anchor);
	// 多边形边数 / 星形角数（3–20）：与水印角度同款单滑条气泡
	void openShapeSides(const RECT& workArea, Ling::Button* anchor, bool star);
	// 文字描边：色块选择 + 粗细滑条
	void openTextStroke(const RECT& workArea, Ling::Button* anchor);
	void refreshTextStrokeSwatch();
	// 从所属属性栏的当前状态回刷本气泡的滑条（值来源在创建滑条时登记，
	// 新增气泡无需再改外部 switch）；抑制回调，不改标注样式
	void syncFromOwner();
	void closePanel();
	bool isOpen() const { return open_; }
	Kind kind() const { return kind_; }
	bool shapeSidesFor(bool star) const { return open_ && kind_ == Kind::ShapeSides && sidesStar_ == star; }
	bool tipDown() const { return tipDown_; }
	void updatePosition(const RECT& workArea);
	void hideHoverTip() { if (tip) tip->hide(); }
	// 图片编辑器等嵌入场景：气泡去掉外描边（与二级属性栏保持一致）
	void setBorderless(bool on) { borderless_ = on; if (open_) refresh(); }
private:
	void onCreated() override;
	void layout() override;
	void onMinMaxInfo(MINMAXINFO* mmi) override;
	void paintChrome(ID2D1DeviceContext* ctx);
	void clearContent();
	void place(const RECT& workArea, Ling::Button* anchor);
	void finishOpen(const RECT& workArea, Ling::Button* anchor, float logicW, float logicH = 0.f);
	// 按所属属性栏当前所在显示器校正缩放；有尺寸记录时同步重建窗口大小
	void applyOwnerDpi();
	float logicW_{ 0.f }, logicH_{ 0.f };
	void prepareContentRow();
	void applyTipDirection(bool tipDown);
	void rebuildPatinaWmRow();
	void rebuildEmojiGrid();
	Ling::Button* makeIconBtn(const wchar_t* icon, const std::wstring& tip, bool active, std::function<void()> onClick);
	PropSlider::Pair addSlider(float minV, float maxV, float val, std::function<void(float)> onChange,
		std::function<float()> valueGetter = nullptr);
private:
	ToolSub* owner;
	Kind kind_{ Kind::None };
	Ling::Node* contentNode{ nullptr };
	Ling::Canvas* chromeCanvas{ nullptr };
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushBg;
	std::unique_ptr<class Tip> tip;
	Ling::Button* anchorBtn{ nullptr };
	RECT workArea_{};
	float arrowX{ 0.f };
	bool tipDown_{ false };
	bool open_{ false };
	bool needPaint_{ false };
	bool borderless_{ false };
	bool sidesStar_{ false };   // ShapeSides 当前调的是星形（否则多边形）
	// 当前内容的滑条（悬停时在滑条上方显示说明；多边形/星形还会在画布上预览形状）
	Ling::Slider* activeSlider_{ nullptr };
	Ling::Label* activeValue_{ nullptr };
	std::function<float()> sliderValueGetter_;   // 当前滑条显示值的唯一来源（owner 成员）
	Ling::Button* textStrokeTrigger_{ nullptr };
	Ling::Node* textStrokeRing_{ nullptr };
	ColorSwatchCanvas* textStrokeSwatch_{ nullptr };
	std::wstring sliderTip_;
	bool sliderHover_{ false };
	bool suppressChange_{ false };   // 程序化同步滑条显示值时不派发 onChange（避免回写刚选中的标注）
	bool sidesHover_{ false };
	bool opacityHover_{ false };   // 荧光笔透明度滑条悬停：画布上显示半透明笔迹预览
	inline static float btnSize{ 42.f };
	inline static float iconInner{ 34.f };
	static constexpr float marginTop{ ToolbarTheme::caretSize };
};
