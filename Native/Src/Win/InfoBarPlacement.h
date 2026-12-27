#pragma once
#include <algorithm>
#include <vector>
#include <d2d1.h>

// 选区左上角信息栏的落点（宿主客户区，物理像素）。
// 目标：尽量放在选区/命中元素的框外，避开主工具栏、属性栏等独立窗口。
// 顺序遵循现有交互：优先上方；悬停查找元素时可先落下方；放不下再试右侧、左侧。
// 四个方向都找不到空位（例如选区铺满整个屏幕且工具栏也占满外沿）才退回框内兜底。
namespace InfoBarPlacement {
	inline bool overlaps(const D2D1_RECT_F& a, const D2D1_RECT_F& b)
	{
		constexpr float eps{ 0.01f };
		return a.left < b.right - eps && a.right > b.left + eps
			&& a.top < b.bottom - eps && a.bottom > b.top + eps;
	}

	inline D2D1_RECT_F resolve(const D2D1_RECT_F& bounds, const D2D1_RECT_F& target,
		float width, float height, float gap, bool preferBelow, float fallbackInset,
		const std::vector<D2D1_RECT_F>& avoid)
	{
		const float maxX = (std::max)(bounds.left, bounds.right - width);
		const float maxY = (std::max)(bounds.top, bounds.bottom - height);
		auto clampX = [&](float x) { return std::clamp(x, bounds.left, maxX); };
		auto clampY = [&](float y) { return std::clamp(y, bounds.top, maxY); };
		auto blocked = [&](const D2D1_RECT_F& r, bool checkTarget) {
			if (checkTarget && overlaps(r, target)) return true;
			for (const auto& o : avoid)
				if (overlaps(r, o)) return true;
			return false;
		};
		auto inBounds = [&](const D2D1_RECT_F& r) {
			constexpr float eps{ 0.01f };
			return r.left >= bounds.left - eps && r.top >= bounds.top - eps
				&& r.right <= bounds.right + eps && r.bottom <= bounds.bottom + eps;
		};
		auto make = [](float left, float top, float w, float h) {
			return D2D1::RectF(left, top, left + w, top + h);
		};

		const float cx = (target.left + target.right - width) * 0.5f;
		const float cy = (target.top + target.bottom - height) * 0.5f;
		const float xs[]{ clampX(target.left), clampX(target.right - width), clampX(cx) };
		const float ys[]{ clampY(target.top), clampY(target.bottom - height), clampY(cy) };
		D2D1_RECT_F chosen{};
		bool found = false;

		auto accept = [&](const D2D1_RECT_F& r) {
			if (!found && inBounds(r) && !blocked(r, true)) {
				chosen = r;
				found = true;
			}
		};
		auto tryAbove = [&]() {
			const float top = target.top - gap - height;
			if (top >= bounds.top) for (float x : xs) accept(make(x, top, width, height));
		};
		auto tryBelow = [&]() {
			const float top = target.bottom + gap;
			if (top + height <= bounds.bottom + 0.01f)
				for (float x : xs) accept(make(x, top, width, height));
		};
		auto tryRight = [&]() {
			const float left = target.right + gap;
			if (left + width <= bounds.right + 0.01f)
				for (float y : ys) accept(make(left, y, width, height));
		};
		auto tryLeft = [&]() {
			const float left = target.left - gap - width;
			if (left >= bounds.left) for (float y : ys) accept(make(left, y, width, height));
		};

		tryAbove();
		if (preferBelow) tryBelow();
		if (!found) tryRight();
		if (!found) tryLeft();
		if (!found && !preferBelow) tryBelow();
		if (found) return chosen;

		// 只能压在选区上时，至少躲开工具栏等窗口：先按原规则左上，再试另外三个内角。
		const float inset = (std::max)(0.f, fallbackInset);
		const float ix{ clampX(target.left + inset) };
		const float rx{ clampX(target.right - inset - width) };
		const float iy{ clampY(target.top + inset) };
		const float by{ clampY(target.bottom - inset - height) };
		for (const auto& r : { make(ix, iy, width, height), make(rx, iy, width, height),
			make(ix, by, width, height), make(rx, by, width, height) }) {
			if (inBounds(r) && !blocked(r, false)) return r;
		}
		return make(ix, iy, width, height);
	}
}
