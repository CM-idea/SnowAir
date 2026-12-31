#pragma once
#include <Windows.h>
#include <algorithm>
#include <cstddef>

// 透明像素离开 D2D 合成链路时要恢复成外部格式的约定：
//   · PNG / WebP 使用直通 alpha，预乘 BGRA 必须先 unpremultiply，否则半透明边会被二次压暗；
//   · 无 alpha 的格式（剪贴板 24bpp CF_DIB、JPEG/BMP）要先按白底铺平，不能直接丢掉 A。
// 输入有两种约定，必须由调用方说明：
//   · premultiplied=true ：D2D 合成出来的预乘 BGRA（如截图圆角/投影、贴图合成结果），
//                          白底结果 = c + (255 - a)；
//   · premultiplied=false：loadImagePixels / 剪贴板历史解出的直通 BGRA，
//                          白底结果 = (c * a + 255 * (255 - a) + 127) / 255。
namespace ClipboardAlpha {

// 是否有任意非不透明像素（只看每个 BGRA 像素的第 4 字节）。
inline bool hasTransparency(const BYTE* data, size_t pixels)
{
	if (!data) return false;
	for (size_t i = 0; i < pixels; ++i)
		if (data[i * 4 + 3] != 255) return true;
	return false;
}

// D2D 预乘 BGRA → 直通 BGRA（PNG / WebP 编码前用）。a=0 的 RGB 无意义，统一清零；
// a=255 原样；中间值除以 alpha 并四舍五入，恢复轮廓边缘原本的颜色。
inline void unpremultiplyInPlace(BYTE* data, size_t pixels)
{
	if (!data) return;
	for (size_t i = 0; i < pixels; ++i) {
		BYTE* p = data + i * 4;
		const unsigned a = p[3];
		if (a == 0) {
			p[0] = p[1] = p[2] = 0;
		}
		else if (a < 255) {
			for (int c = 0; c < 3; ++c)
				p[c] = (BYTE)(std::min(255u, (p[c] * 255u + a / 2u) / a));
		}
	}
}

namespace detail
{
	// 把单个 BGRA 像素铺到白底，写 dst 的前三个字节。
	inline void flattenPixel(const BYTE* src, BYTE* dst, bool premultiplied)
	{
		const int a = src[3];
		if (a == 255) {
			dst[0] = src[0];
			dst[1] = src[1];
			dst[2] = src[2];
		}
		else if (a == 0) {
			dst[0] = dst[1] = dst[2] = 255;
		}
		else if (premultiplied) {
			const int white = 255 - a;
			dst[0] = (BYTE)(std::min)(255, (int)src[0] + white);
			dst[1] = (BYTE)(std::min)(255, (int)src[1] + white);
			dst[2] = (BYTE)(std::min)(255, (int)src[2] + white);
		}
		else {
			for (int c = 0; c < 3; ++c)
				dst[c] = (BYTE)(((int)src[c] * a + 255 * (255 - a) + 127) / 255);
		}
	}
}

// 把带 alpha 的 BGRA 铺到不透明的纯白底，输出仍是 BGRA（供 JPEG / BMP 等无 alpha 容器）。
inline void flattenOverWhiteBgra(const BYTE* src, int count, BYTE* dst, bool premultiplied)
{
	for (int i = 0; i < count; ++i) {
		detail::flattenPixel(src, dst, premultiplied);
		dst[3] = 255;
		src += 4;
		dst += 4;
	}
}

// 把 count 个 BGRA 像素铺到纯白背景并输出紧凑的 BGR（供 24bpp CF_DIB 使用）。
inline void flattenOverWhite(const BYTE* src, int count, BYTE* dst, bool premultiplied)
{
	for (int i = 0; i < count; ++i) {
		detail::flattenPixel(src, dst, premultiplied);
		src += 4;
		dst += 3;
	}
}

} // namespace ClipboardAlpha
