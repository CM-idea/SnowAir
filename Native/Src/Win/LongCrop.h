#pragma once
#include <algorithm>

// 长截图导出时的裁剪矩形（源图像素）：输入四边各裁掉多少，输出保留下来的半开区间。
// 与交互端的三条最小保留约束独立做一次安全夹紧，保证任何情况下都不会导出空图或越界。
namespace LongCrop {
	struct Rect {
		int x0{ 0 }, y0{ 0 }, x1{ 0 }, y1{ 0 };
		int width() const { return x1 - x0; }
		int height() const { return y1 - y0; }
	};
	inline Rect resolve(int imgW, int imgH, int trimTop, int trimBottom, int trimLeft, int trimRight)
	{
		Rect r;
		r.y0 = std::clamp(trimTop, 0, std::max(0, imgH - 1));
		r.y1 = std::clamp(imgH - trimBottom, r.y0 + 1, imgH);
		r.x0 = std::clamp(trimLeft, 0, std::max(0, imgW - 1));
		r.x1 = std::clamp(imgW - trimRight, r.x0 + 1, imgW);
		return r;
	}
}
