#pragma once
#include <cstddef>
#include <utility>
#include <vector>

namespace ImageTransform {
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
