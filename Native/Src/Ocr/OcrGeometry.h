#pragma once
#include "OcrTypes.h"

#include <algorithm>
#include <vector>

// 识别结果的几何后处理（系统 OCR / PP-OCRv6 轻量 / PP-OCRv6 标准共用）。
// 在 OcrService::recognize 统一调用，避免三个引擎的小图结果各自出现相邻行框互相侵入：
//   · 下游 estimateLineInk 会把邻行笔画量进本行 → 字号偏大叠字；
//   · regionBg 在框外圈取色会取到邻行文字 → 纯色底被采成别的颜色。
namespace OcrGeometry {
	inline void clampHorizontalRegionOverlap(std::vector<OcrRegion>& regions)
	{
		const size_t n = regions.size();
		std::vector<float> cy(n, 0.f);
		for (size_t i = 0; i < n; ++i)
			cy[i] = regions[i].y + regions[i].h * 0.5f;
		for (size_t i = 0; i < n; ++i) {
			auto& ri = regions[i];
			if (ri.vertical || ri.rotated) continue;
			float top = ri.y, bottom = ri.y + ri.h;
			for (size_t j = 0; j < n; ++j) {
				if (j == i) continue;
				const auto& rj = regions[j];
				if (rj.vertical || rj.rotated) continue;
				const float ov = (std::min)(ri.x + ri.w, rj.x + rj.w) - (std::max)(ri.x, rj.x);
				if (ov < (std::min)(ri.w, rj.w) * 0.20f) continue;
				const float dy = cy[j] - cy[i];
				if (dy > 0.5f) bottom = (std::min)(bottom, (cy[i] + cy[j]) * 0.5f);
				else if (dy < -0.5f) top = (std::max)(top, (cy[i] + cy[j]) * 0.5f);
			}
			if (bottom - top >= 2.f) {
				ri.y = top;
				ri.h = bottom - top;
			}
		}
	}
}
