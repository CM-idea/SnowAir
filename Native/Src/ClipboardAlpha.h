#pragma once
#include <Windows.h>
#include <algorithm>
#include <cstddef>

// 剪贴板 24bpp CF_DIB 没有 alpha 通道：透明/半透明像素必须先按白底铺平，不能直接丢掉 A。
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

// 把 count 个 BGRA 像素铺到纯白背景并输出紧凑的 BGR（供 24bpp CF_DIB 使用）。
inline void flattenOverWhite(const BYTE* src, int count, BYTE* dst, bool premultiplied)
{
	for (int i = 0; i < count; ++i) {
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
		src += 4;
		dst += 3;
	}
}

} // namespace ClipboardAlpha
