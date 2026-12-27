#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>
#include "ImageTransform.h"
#include "ShadowBlur.h"

namespace PinShadow {
	// 无边框贴图悬停时的投影：与选择框默认阴影同一档（宽度 10，黑色约 25% 透明度）。
	constexpr int kHoverShadowWidth{ 10 };
	constexpr uint32_t kHoverShadowColor{ 0x00000040 };

	struct Result {
		std::vector<uint8_t> pixels;
		int width{};
		int height{};
		int pad{};
		float radius{};
	};

	// 点到圆角矩形边界的带符号距离：内部为负、外部为正。
	inline float roundedRectDistance(float px, float py, float w, float h, float radius)
	{
		const float qx = std::fabs(px - w * 0.5f) - (w * 0.5f - radius);
		const float qy = std::fabs(py - h * 0.5f) - (h * 0.5f - radius);
		const float ox = std::max(qx, 0.f), oy = std::max(qy, 0.f);
		return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.f) - radius;
	}

	// 把一个像素在目标圆角矩形内的覆盖率转换成抗锯齿值。
	inline float roundedRectCoverage(float px, float py, float w, float h, float radius)
	{
		if (radius <= 0.01f) return 1.f;
		return std::clamp(0.5f - roundedRectDistance(px, py, w, h, radius), 0.f, 1.f);
	}

	// 贴图专用：从源截图导出结果中裁出纯内容（丢掉源阴影），按贴图的最终圆角
	// 重新合成同样的阴影和圆角遮罩。源图圆角小于等于最终圆角；裁大圆角会多收
	// 掉原图仍不透明的角，避免贴图圆角处露出直角的方块。
	inline Result rebuild(const std::vector<uint8_t>& source, int sourceW, int sourceH,
		const ImageTransform::PixelRect& exported, float finalRadius, bool drawShadow = true)
	{
		Result out;
		const int cw = exported.width(), ch = exported.height();
		if (cw <= 0 || ch <= 0 || sourceW <= 0 || sourceH <= 0
			|| exported.left < 0 || exported.top < 0
			|| exported.right > sourceW || exported.bottom > sourceH
			|| source.size() < (size_t)sourceW * sourceH * 4u) return out;
		const float rad = std::clamp(finalRadius, 0.f, std::min(cw, ch) * 0.5f);
		const int sw = std::max(0, exported.shadowWidth);
		const int pad = ShadowBlur::padding(sw);
		const int outW = cw + pad * 2, outH = ch + pad * 2;

		if (sw > 0 && drawShadow) {
			const uint32_t rgba = exported.shadowColor;
			const uint8_t r = (uint8_t)((rgba >> 24) & 0xFFu);
			const uint8_t g = (uint8_t)((rgba >> 16) & 0xFFu);
			const uint8_t b = (uint8_t)((rgba >> 8) & 0xFFu);
			const uint8_t a = (uint8_t)(rgba & 0xFFu);
			const float dy = ShadowBlur::offsetY(sw);
			auto shadow = ShadowBlur::make(cw, ch, pad, rad, dy, sw, r, g, b, a);
			if (shadow.width != outW || shadow.height != outH || shadow.bgra.empty()) return out;
			out.pixels = std::move(shadow.bgra);
		}
		else {
			out.pixels.assign((size_t)outW * outH * 4u, 0);
		}

		for (int y = 0; y < ch; ++y) {
			for (int x = 0; x < cw; ++x) {
				const float coverage = roundedRectCoverage(x + 0.5f, y + 0.5f, (float)cw, (float)ch, rad);
				if (coverage <= 0.f) continue;
				const size_t si = ((size_t)(exported.top + y) * sourceW + (exported.left + x)) * 4u;
				const size_t di = ((size_t)(pad + y) * outW + (pad + x)) * 4u;
				const float sa = source[si + 3] / 255.f * coverage;
				const float sr = source[si + 2] * coverage;
				const float sg = source[si + 1] * coverage;
				const float sb = source[si + 0] * coverage;
				const float inv = 1.f - sa;
				out.pixels[di + 0] = (uint8_t)std::lround(std::min(255.f, sb + out.pixels[di + 0] * inv));
				out.pixels[di + 1] = (uint8_t)std::lround(std::min(255.f, sg + out.pixels[di + 1] * inv));
				out.pixels[di + 2] = (uint8_t)std::lround(std::min(255.f, sr + out.pixels[di + 2] * inv));
				out.pixels[di + 3] = (uint8_t)std::lround(std::min(255.f, sa * 255.f + out.pixels[di + 3] * inv));
			}
		}
		out.width = outW;
		out.height = outH;
		out.pad = pad;
		out.radius = rad;
		return out;
	}
}
