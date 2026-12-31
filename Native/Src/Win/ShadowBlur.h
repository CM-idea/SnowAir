#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

// 截图选区阴影：连续的圆角蒙版 + 三次盒式模糊（高斯近似），
// 预览和导出烘焙共用同一份像素结果，避免“预览一圈圈、落盘另一套”。
namespace ShadowBlur {
	// 阴影外观的唯一参数口径：透明留白与向下偏移都由宽度值统一推导。
	inline int padding(int shadowWidth) { return std::max(0, shadowWidth) * 2; }
	inline float offsetY(int shadowWidth) { return std::max(1.f, shadowWidth * 0.15f); }
	// 单次盒式模糊半径；三次同半径卷积的理论支持半径为 3k，九宫格拉伸的中段必须避开这段圆角影响。
	inline int kernelRadius(int shadowWidth)
	{
		const float sigma = std::max(0.5f, shadowWidth * 0.5f);
		return std::max(1, (int)std::lround(sigma - 0.5f));
	}

	struct Bitmap {
		int width{};
		int height{};
		std::vector<uint8_t> bgra;   // 预乘 BGRA，可直接建 D2D 位图
	};

	inline void boxBlur(std::vector<float>& buf, std::vector<float>& tmp, int w, int h, int radius)
	{
		const float inv = 1.f / (float)(radius * 2 + 1);
		// 水平：buf → tmp
		for (int y = 0; y < h; ++y) {
			float* row = buf.data() + (size_t)y * w;
			float* dst = tmp.data() + (size_t)y * w;
			float sum = 0.f;
			for (int i = 0; i <= radius && i < w; ++i) sum += row[i];
			for (int x = 0; x < w; ++x) {
				dst[x] = sum * inv;
				const int add = x + radius + 1;
				if (add < w) sum += row[add];
				const int sub = x - radius;
				if (sub >= 0) sum -= row[sub];
			}
		}
		// 垂直：tmp → buf
		for (int x = 0; x < w; ++x) {
			float sum = 0.f;
			for (int i = 0; i <= radius && i < h; ++i) sum += tmp[(size_t)i * w + x];
			for (int y = 0; y < h; ++y) {
				buf[(size_t)y * w + x] = sum * inv;
				const int add = y + radius + 1;
				if (add < h) sum += tmp[(size_t)add * w + x];
				const int sub = y - radius;
				if (sub >= 0) sum -= tmp[(size_t)sub * w + x];
			}
		}
	}

	// contentW/H：真实内容尺寸；pad：四周透明余量；radius：内容圆角；offsetY：向下偏移；
	// shadowWidth：投影外观里的宽度值（当前 0–64），作为柔化尺度而不是描边层数。
	inline Bitmap make(int contentW, int contentH, int pad, float radius, float offsetY,
		int shadowWidth, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
	{
		Bitmap out;
		if (contentW <= 0 || contentH <= 0 || shadowWidth <= 0) return out;
		const int w = contentW + pad * 2;
		const int h = contentH + pad * 2;
		out.width = w;
		out.height = h;
		std::vector<float> buf((size_t)w * h, 0.f), tmp((size_t)w * h, 0.f);

		// 阴影形状 = 与内容同样的圆角矩形，整体向下偏移。边界会被后面的模糊化开，
		// 因此这里只需按像素中心生成连续覆盖的实心蒙版。
		const float l = (float)pad, t = (float)pad + offsetY;
		const float right = l + contentW, bottom = t + contentH;
		const float rad = std::clamp(radius, 0.f, std::min((float)contentW, (float)contentH) * 0.5f);
		for (int y = 0; y < h; ++y) {
			const float py = y + 0.5f;
			if (py < t || py > bottom) continue;
			for (int x = 0; x < w; ++x) {
				const float px = x + 0.5f;
				if (px < l || px > right) continue;
				const float cx = std::clamp(px, l + rad, right - rad);
				const float cy = std::clamp(py, t + rad, bottom - rad);
				const float dx = px - cx, dy = py - cy;
				if (dx * dx + dy * dy <= rad * rad) buf[(size_t)y * w + x] = 1.f;
			}
		}

		// 三次同半径盒式模糊的方差 = k(k+1)，取 k≈sigma-0.5 近似高斯；
		// 宽度 10 → sigma=5px、k=5，柔和过渡约 15px，固定 pad=20 足够容纳尾部。
		const int k = kernelRadius(shadowWidth);
		for (int pass = 0; pass < 3; ++pass) boxBlur(buf, tmp, w, h, k);

		out.bgra.resize((size_t)w * h * 4);
		const float baseA = std::max(0.08f, a / 255.f);
		for (size_t i = 0, n = (size_t)w * h; i < n; ++i) {
			const float alpha = std::clamp(buf[i], 0.f, 1.f) * baseA;
			const uint8_t alphaByte = (uint8_t)std::lround(alpha * 255.f);
			out.bgra[i * 4 + 0] = (uint8_t)std::lround(b * alpha);
			out.bgra[i * 4 + 1] = (uint8_t)std::lround(g * alpha);
			out.bgra[i * 4 + 2] = (uint8_t)std::lround(r * alpha);
			out.bgra[i * 4 + 3] = alphaByte;
		}
		return out;
	}
}
