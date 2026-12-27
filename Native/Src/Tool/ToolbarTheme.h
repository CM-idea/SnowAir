#pragma once
#include <cstdint>
#include "ToolbarStore.h"
#include "IconCodes.h"

// 主栏 / 属性栏间距
namespace ToolbarTheme
{
	inline constexpr float shadowPad{ 0.f };
	inline constexpr float borderRadius{ 10.f };
	inline constexpr float hoverRadius{ 8.f };
	inline constexpr float borderWidth{ 1.f };

	// 主栏：【12】拖拽【12】工具…【24】；工具本体间距 20
	inline constexpr float paddingLeft{ 12.f };
	inline float paddingRight{ 24.f };
	inline constexpr float dragGap{ 12.f };
	inline constexpr float dragIconSize{ 24.f };
	inline constexpr float iconGap{ 20.f };
	// 分隔线本体到两侧按钮本体的间距（线侧 margin = splitterGap - 按钮 hoverInset）
	inline constexpr float splitterGap{ 12.f };
	// 工具栏分隔线统一规格（以截图工具栏为标准）：1×18 细竖线，在 42 高的工具栏槽内垂直居中。
	// 截图栏 / 长截图栏 / 录屏栏 / 图片编辑底栏全部从这里取值，勿再各自写一套。
	inline constexpr float splitterWidth{ 1.f };
	inline constexpr float splitterHeight{ 18.f };

	// 属性栏 / 色板：左右各 16，项间距 16
	inline float propPad{ 12.f };
	inline float propGap{ 16.f };
	inline float propBtnSize{ 42.f };
	inline float propIconInner{ 34.f };
	// 主栏/属性栏图标字号（随「工具栏尺寸」大中小切换）
	inline float iconSize{ 24.f };
	inline constexpr float caretSize{ 6.f };
	// 属性气泡与主栏/上级栏的统一间距
	inline constexpr float propBubbleGap{ 2.f };
	inline constexpr float sliderWidth{ 100.f };
	// 一级 / 二级属性栏滑条右侧数值区（共用，勿在子面板再写一套）
	inline constexpr float sliderValueWidth{ 28.f };
	// 滑条轨道控件 ↔ 数值：比 propGap 更紧（与属性气泡内边距一致）
	inline constexpr float sliderValueGap{ 8.f };
	// 圆角滑条：轨 4 / 钮 14 / neutral 轨·官方绿·neutral 钮
	// 颜色随工具栏主题刷新（见文件末尾 refresh()），故不再写 constexpr。
	inline constexpr float sliderTrackH{ 4.f };
	inline constexpr float sliderThumbR{ 7.f };
	inline uint32_t sliderTrack{ SettingTheme::kLight.accent };
	inline uint32_t sliderFill{ SettingTheme::brandGreen };
	inline uint32_t sliderThumb{ SettingTheme::kLight.foreground };

	// 色块统一：18
	inline constexpr float swatchSize{ 18.f };
	inline constexpr float swatchRing{ 22.f };
	inline constexpr float swatchRadius{ 2.f };

	// —— 主题色（运行时随 ToolbarStore::current() 刷新，勿再写 constexpr／勿当编译期常量用）——
	inline uint32_t background{ SettingTheme::kLight.popover };
	inline uint32_t hoverBg{ SettingTheme::kLight.accent };
	inline uint32_t border{ SettingTheme::kLight.border };
	inline uint32_t splitter{ SettingTheme::kLight.border };
	inline uint32_t dragHandleColor{ (SettingTheme::kLight.foreground & 0xFFFFFF00u) | 0x80u };
	// 图标色（工具栏按钮）：正常/停悬同色 / 禁用 / 选中 / 框选
	inline uint32_t iconNormal{ SettingTheme::kLight.foreground };
	inline uint32_t iconDisabled{ (SettingTheme::kLight.foreground & 0xFFFFFF00u) | 0x66u };
	inline uint32_t iconActive{ SettingTheme::brandGreen };
	inline uint32_t selection{ SettingTheme::brandGreen };

	// 选区左上角信息条
	inline constexpr float infoHeight{ 36.f };
	inline constexpr float infoRadius{ 10.f };
	inline constexpr float infoPadX{ 12.f };
	inline constexpr float infoIconSlot{ 24.f };    // 锁 / 圆角 / 阴影
	inline constexpr float infoIconGap{ 8.f };
	inline constexpr float infoSplitterGap{ 10.f };
	inline constexpr float infoSwatchGap{ 8.f };
	// 圆角滑条宽 / 数值宽：与属性栏 PropSlider 同一套 ToolbarTheme::sliderWidth / sliderValueWidth
	// 与选区间距：与主工具栏相同，见 CutMask（strokeWidth + 2×dpi）
	inline constexpr float infoFontSize{ 14.f };
	inline constexpr uint32_t infoBg{ 0x1E1E1EBFu };
	inline constexpr uint32_t infoText{ 0xFFFFFFE6u };
	inline constexpr uint32_t infoIconMuted{ 0xFFFFFFB3u }; // ~70% 白，深底上的默认图标

	// 把指定色板刷进运行时变量（图片编辑器等需要指定主题的场景用）
	inline void applyColors(const ToolbarStore::Colors& c)
	{
		auto withAlpha = [](uint32_t rgba, uint32_t a) { return (rgba & 0xFFFFFF00u) | a; };
		// 背景 / 停悬底
		background = c.primary;
		hoverBg = c.hover;
		// 描边 / 分隔线：图标色 10% 透明度，铺在主题底上正好合成 neutral 的 --border
		// （浅色 #0A0A0A@10% → ≈#E5E5E5；深色 #FAFAFA@10% on #171717 → #2E2E2E）
		border = withAlpha(c.icon, 0x1Au);
		splitter = withAlpha(c.icon, 0x1Au);
		dragHandleColor = withAlpha(c.icon, 0x80u);
		// 滑条
		sliderTrack = c.hover;
		sliderFill = c.accent;
		sliderThumb = c.icon;
		// 图标（停悬与常态同一色，不再细分）
		iconNormal = c.icon;
		iconDisabled = withAlpha(c.icon, 0x66u);
		iconActive = c.accent;
		selection = c.selection;
		// 工具栏按钮大量直接用 Icon::ColorNormal / ColorDisabled → 同步过去
		Icon::ColorNormal = c.icon;
		Icon::ColorDisabled = withAlpha(c.icon, 0x66u);
	}

	// 覆盖色板：图片编辑器等场景要求属性栏跟随软件主题而不是工具栏外观设置。
	// 设置后 refresh() 也使用覆盖色板（ToolbarWindow::initChrome 创建窗口时会调 refresh）。
	inline bool overrideActive{ false };
	inline ToolbarStore::Colors overridePalette{};
	inline void setOverride(const ToolbarStore::Colors& c)
	{
		overrideActive = true;
		overridePalette = c;
		applyColors(c);
	}
	inline void clearOverride() { overrideActive = false; }

	// 把 ToolbarStore::current() 的色板刷进上面的运行时变量。
	// 调用时机：工具栏窗口创建时（各 Tool*.cpp 的 onCreated 首行）与设置页切换主题时。
	inline void refresh()
	{
		applyColors(overrideActive ? overridePalette : ToolbarStore::current());
	}
}
