#pragma once
#include <Windows.h>
#include <uxtheme.h>
#include <cstdint>
#include "Setting.h"
#include "Win/SettingTheme.h"

// 托盘菜单 / 贴图右键菜单共用外观：配色（跟随「软件主题」）+ 常用尺寸。
// 从 Tray.cpp 抽出，避免两套菜单各自维护一份配色。
//
// 尺寸单位为逻辑像素。菜单 DPI 按弹出位置所在显示器计算（GetDpiForSystem 不可靠）：
// 先 settleDpiAt 处理 WM_DPICHANGED，再算尺寸，避免二次缩放。
namespace MenuTheme
{
	struct Palette { uint32_t bg, border, fg, hover, hoverFg, sep; };

	// 菜单配色随「软件外观 → 软件主题」：跟随系统(0) 读系统 / 浅色(1) / 深色(2)。
	inline Palette palette()
	{
		Palette p;
		const int mode = Setting::get() ? Setting::get()->getAppTheme() : 1;
		const bool dark = (mode == 2) || (mode == 0 && !SettingTheme::sysIsLight());
		// 与软件主题共用 neutral 色板：菜单 = popover 浮层语义
		const auto& t = SettingTheme::paletteFor(dark);
		p.bg = t.popover;                 // 浅色 #FFFFFF / 深色 #171717
		p.border = t.sidebarBorder;       // 浅色 #E5E5E5 / 深色 rgba(255,255,255,.10)
		p.fg = t.popoverForeground;       // 浅色 #0A0A0A / 深色 #FAFAFA
		p.hover = t.accent;               // 浅色 #F5F5F5 / 深色 #262626
		p.hoverFg = t.accentForeground;   // 浅色 #171717 / 深色 #FAFAFA
		p.sep = t.border;                 // 浅色 #E5E5E5 / 深色 rgba(255,255,255,.10)
		return p;
	}

	// —— 尺寸（逻辑像素，和托盘菜单一致）——
	inline constexpr int kMenuW{ 168 };
	inline constexpr int kRowH{ 28 };
	inline constexpr int kMenuPadY{ 4 };
	inline constexpr int kSepMarginX{ 10 };
	inline constexpr int kItemMarginX{ 4 };
	inline constexpr int kItemPadX{ 12 };
	inline constexpr int kItemRadius{ 4 };
	inline constexpr int kMenuRadius{ 8 };
	inline constexpr int kSepH{ 11 };
}
