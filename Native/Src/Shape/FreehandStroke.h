#pragma once
#include <d2d1.h>
#include <wrl/client.h>
#include <vector>
#include <cstdint>

// 软笔速度/转折→压力变粗细；硬笔等宽；一次填充。
// ink 非空且与 pts 等长时（手写笔实测压力/倾斜/旋转）优先按真实笔尖变粗细，
// 不再用速度模拟；鼠标/触摸仍走原来的路径。
namespace FreehandStroke
{
	struct InkSample
	{
		float pressure{ 0.5f }; // 0..1
		float tiltX{ 0.f };     // 度，-90..90
		float tiltY{ 0.f };     // 度，-90..90
		float rotation{ 0.f };  // 度，0..360（顺时针）
	};

	// roundCap：笔迹两端的收头形态（true 圆头 / false 平头），跟随画笔属性栏的「圆头」
	// hasTilt / hasRotation：设备是否上报并信任倾斜 / 旋转（全 0 时不能靠数值判断）
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> outline(
		ID2D1Factory* factory,
		const std::vector<D2D1_POINT_2F>& pts,
		float strokeWidth,
		bool softPen,
		const std::vector<int64_t>& times = {},
		bool roundCap = true,
		const std::vector<InkSample>* ink = nullptr,
		bool hasTilt = false,
		bool hasRotation = false);
}
