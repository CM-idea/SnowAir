#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace ImageTransform {
	// 位图里真正有内容的像素范围（闭开区间），不含导出效果加的透明阴影/圆角留白。
	// 语义固定为“底图像素坐标”，钉图取景、标注和水印共用这一套坐标。
	struct PixelRect {
		int left{};
		int top{};
		int right{};
		int bottom{};
		int width() const { return right - left; }
		int height() const { return bottom - top; }
		// 供视口滤镜/贴图描边使用的圆角半径（底图像素）。
		// 导出方直接回传实际烘焙半径；根据 Alpha 通道估算时为保守值，直角或无法判断时为 0。
		float cornerRadius{};
		// 截图导出时的阴影配方；贴图去掉源阴影后按自己的最终圆角按原样重建。
		// 与 cornerRadius 一样只在 applyEffects 完成后的回传里有效。
		int shadowWidth{};
		uint32_t shadowColor{};
	};

	// 扫描 BGRA 的 alpha，找不被透明导出装饰包住的内容边界。
	// 阴影是很低的非零 alpha（本软件的选区阴影最高约 25%），不能把“alpha != 0”
	// 当内容；用 50% 作为几何边界。圆角抗锯齿仍会落在边界上，圆角本身另由宿主决定。
	// 没有达到阈值的内容（纯半透明图 / 全透明图）无从判断，退回整张位图，不能凭颜色猜。
	inline PixelRect opaqueContentRect(const BYTE* bgra, int width, int height,
		BYTE alphaThreshold = 128)
	{
		if (!bgra || width <= 0 || height <= 0) return {};
		const PixelRect full{ 0, 0, width, height };
		const BYTE* bytes = reinterpret_cast<const BYTE*>(bgra);
		int left = width, top = height, right = -1, bottom = -1;
		int topRowLeft = width;
		for (int y = 0; y < height; ++y) {
			const BYTE* row = bytes + static_cast<size_t>(y) * static_cast<size_t>(width) * 4u;
			int x0 = 0;
			while (x0 < width && row[static_cast<size_t>(x0) * 4u + 3u] < alphaThreshold) ++x0;
			if (x0 == width) continue;
			int x1 = width - 1;
			while (x1 > x0 && row[static_cast<size_t>(x1) * 4u + 3u] < alphaThreshold) --x1;
			left = std::min(left, x0);
			if (y < top) {
				top = y;
				topRowLeft = x0;
			}
			right = std::max(right, x1);
			bottom = y;
		}
		if (right < left || bottom < top) return full;
		// 圆角矩形的第一条不透明行只会出现在上边直段，首列相对外接框左缘
		// 内缩量随抗锯齿会略小于真实半径；取两倍内缩量作为保守蒙版，宁可多裁
		// 一点圆角处的水印，也绝不把水印画到透明装饰区。直角矩形该值为 0。
		const int maxRadius = std::min(right - left + 1, bottom - top + 1) / 2;
		const float cornerRadius = (float)std::clamp((topRowLeft - left) * 2, 0, maxRadius);
		return { left, top, right + 1, bottom + 1, cornerRadius };
	}

	// 就地左右翻转 BGRA 像素：逐行镜像，中间像素列不动。
	inline void flipHorizontal(std::vector<BYTE>& px, int width, int height)
	{
		if (width <= 1 || height <= 0 || px.size() < (size_t)width * (size_t)height * 4) return;
		const size_t stride = (size_t)width * 4;
		for (int y = 0; y < height; ++y) {
			BYTE* row = px.data() + (size_t)y * stride;
			for (int x = 0; x < width / 2; ++x)
				for (int c = 0; c < 4; ++c)
					std::swap(row[(size_t)x * 4 + c], row[(size_t)(width - 1 - x) * 4 + c]);
		}
	}

	// 就地上下翻转 BGRA 像素：逐行镜像，奇数行的中间一行不动。
	inline void flipVertical(std::vector<BYTE>& px, int width, int height)
	{
		if (width <= 0 || height <= 1 || px.size() < (size_t)width * (size_t)height * 4) return;
		const size_t stride = (size_t)width * 4;
		for (int y = 0; y < height / 2; ++y) {
			BYTE* top = px.data() + (size_t)y * stride;
			BYTE* bottom = px.data() + (size_t)(height - 1 - y) * stride;
			for (size_t i = 0; i < stride; ++i) std::swap(top[i], bottom[i]);
		}
	}
}
