#pragma once
#include <Windows.h>
#include <shellscalingapi.h>
#include <cmath>
#include <functional>
#include <include/Ling.h>

// 统一 DPI 取数口：任何显示在屏幕上的 UI 都以它所在显示器为准。
// 返回值是缩放倍数（1.0 = 96 DPI），可直接与逻辑值相乘。
namespace DpiUtil
{
	// DPI 缺失或无效时统一回退到 100%。该函数是唯一的归一化入口，调用方不得重复实现。
	inline float normalized(float dpi)
	{
		return dpi > 0.001f ? dpi : 1.f;
	}

	// 逻辑值（DIP，96 DPI 下的设计值）→ 当前缩放下的物理像素。
	inline float px(float dip, float dpi)
	{
		return dip * normalized(dpi);
	}

	// 反向换算唯一口径：物理像素 → 逻辑值。和 px() 成对使用；
	// 禁止在业务代码里再写 /dpi、/max(0.01f, dpi)、dpi > 0 ? dpi : 1 之类的私有版本。
	inline float fromPx(float physical, float dpi)
	{
		return physical / normalized(dpi);
	}

	inline float dpiForMonitor(HMONITOR monitor)
	{
		if (!monitor) return 1.f;
		UINT x = 96, y = 96;
		if (SUCCEEDED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &x, &y)) && x > 0)
			return x / 96.f;
		return 1.f;
	}

	inline float dpiForWindow(HWND hwnd)
	{
		if (!hwnd) return 1.f;
		const UINT d = GetDpiForWindow(hwnd);
		if (d > 0) return d / 96.f;
		return dpiForMonitor(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
	}

	inline float dpiForRect(const RECT& screenRect)
	{
		return dpiForMonitor(MonitorFromRect(&screenRect, MONITOR_DEFAULTTONEAREST));
	}

	inline float dpiForPoint(const POINT& screenPt)
	{
		return dpiForMonitor(MonitorFromPoint(screenPt, MONITOR_DEFAULTTONEAREST));
	}

	// —— 窗口采纳 DPI 的唯一入口（截图工具栏 / 属性栏 / 弹层 / 贴图共用） ——
	// 和 ToolbarWindow::applyDpi 同一套：dpi 真变了才重推子节点；用 appliedDpi 记住
	// “上次按哪个缩放算过窗口尺寸”，同一个 dpi 不会重复触发 onAdopted。
	// 调用方在 onAdopted 里只做同一件事：按新 dpi 重新 setSize / 重排。
	inline bool applyWindowDpi(Ling::WinBase* win, float scale, float& appliedDpi,
		const std::function<void()>& onAdopted)
	{
		if (!win || !win->hwnd || scale <= 0.f) return false;
		if (std::fabs(scale - win->dpi) > 0.01f) {
			win->dpi = scale;
			win->body->applyDpiChange();
		}
		if (std::fabs(scale - appliedDpi) < 0.01f) return false;
		appliedDpi = scale;
		if (onAdopted) onAdopted();
		return true;
	}

	// 按窗口当前所在显示器采纳一次 dpi（拖到另一块屏 / 首次出现在目标屏后调用）。
	inline bool adoptWindowMonitorDpi(Ling::WinBase* win, float& appliedDpi,
		const std::function<void()>& onAdopted)
	{
		if (!win || !win->hwnd) return false;
		return applyWindowDpi(win, dpiForWindow(win->hwnd), appliedDpi, onAdopted);
	}
}
