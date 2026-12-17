#pragma once
#include <include/Ling.h>
#include "ToolbarTheme.h"

class ToolSub;
class ImageEditColorPicker;
// 「自定义颜色」色块：七彩虹渐变块。颜色面板与白板属性栏共用同一份绘制，
// 避免两处各画一套导致外观漂移。
void PaintCustomColorSwatch(Ling::Canvas* canvas, float dpi);

// 截图工具栏的颜色二级面板：内部复用图片编辑器的取色窗（色板 / 色相 / 透明度 / 色号 / 吸管）；
// 取色窗在浮窗模式下自己画带描边、带箭头的底板，这里只负责窗口定位和颜色回调。
class ToolColorPanel : public Ling::WinBase
{
public:
	explicit ToolColorPanel(ToolSub* owner);
	~ToolColorPanel();
	void open(const RECT& workArea);
	void closePanel();
	bool isOpen() const { return open_; }
	void refreshSelection();
	void updatePosition(const RECT& workArea);
	void hideHoverTip() {}
	void raiseTopmost();
	void applyOwnerDpi();
	void refreshSize();
	void setBorderless(bool on);
private:
	void onCreated() override;
	void onMinMaxInfo(MINMAXINFO* mmi) override;
	void applyTipDirection(bool tipDown);
	void buildPicker();
	void destroyPicker();
	void pollOutsideClick();
private:
	ToolSub* owner;
	ImageEditColorPicker* picker_{ nullptr };
	float arrowX{ 0.f };
	bool tipDown_{ false };
	bool open_{ false };
	bool borderless_{ false };
	bool applying_{ false };
	bool mouseDown_{ false };
	static constexpr UINT kOutsideClickTimerId{ 0x7A13 };
	static constexpr float marginTop{ ToolbarTheme::caretSize };
};
