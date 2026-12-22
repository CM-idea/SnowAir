#pragma once
#include <algorithm>
#include <windows.h>

// 剪切板快捷浮窗的显示位置（与设置项内部值 0..4 一一对应）。
// 0 = 默认位置：浮窗中心落在鼠标上（旧行为）。
// 1 = 中下 ↓：鼠标下方水平居中；放不下时翻到上方。
// 2 = 中上 ↑：鼠标上方水平居中；放不下时翻到下方。
// 3 = 右上 ↗：鼠标右上方；右边放不下翻到左侧，上边放不下翻到下方。
// 4 = 右下 ↘：鼠标右下方；右边/下边放不下时各自翻到对侧。
// 下拉显示顺序为：默认 / 中上 / 中下 / 右上 / 右下（见 kUiOrder）。
namespace ClipboardPlacement {
	inline constexpr int kPositionCount = 5;
	inline constexpr int kUiOrder[kPositionCount]{ 0, 2, 1, 3, 4 };

	inline int uiIndexToPosition(int uiIndex)
	{
		if (uiIndex < 0 || uiIndex >= kPositionCount) return 0;
		return kUiOrder[uiIndex];
	}

	inline int positionToUiIndex(int position)
	{
		position = std::clamp(position, 0, kPositionCount - 1);
		for (int i = 0; i < kPositionCount; ++i)
			if (kUiOrder[i] == position) return i;
		return 0;
	}

	inline void resolve(const RECT& work, POINT pt, int width, int height, int gap,
		int position, int& x, int& y)
	{
		const int left = work.left, top = work.top;
		const int right = work.right, bottom = work.bottom;
		position = std::clamp(position, 0, kPositionCount - 1);
		if (position == 0) {
			x = pt.x - width / 2;
			y = pt.y - height / 2;
		}
		else if (position == 1) {   // 中下 ↓
			x = pt.x - width / 2;
			y = pt.y + gap;
			if (y + height > bottom) y = pt.y - gap - height;
		}
		else if (position == 2) {   // 中上 ↑
			x = pt.x - width / 2;
			y = pt.y - gap - height;
			if (y < top) y = pt.y + gap;
		}
		else if (position == 3) {   // 右上 ↗
			x = pt.x + gap;
			y = pt.y - gap - height;
			if (x + width > right) x = pt.x - gap - width;
			if (y < top) y = pt.y + gap;
		}
		else {                      // 右下 ↘
			x = pt.x + gap;
			y = pt.y + gap;
			if (x + width > right) x = pt.x - gap - width;
			if (y + height > bottom) y = pt.y - gap - height;
		}
		const int maxX = (std::max)(left, right - width);
		const int maxY = (std::max)(top, bottom - height);
		x = std::clamp(x, left, maxX);
		y = std::clamp(y, top, maxY);
	}
}
