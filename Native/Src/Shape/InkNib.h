#pragma once
#include <algorithm>
#include <cmath>

// 手写笔笔尖模型：压力决定基准半径；倾斜 / 旋转把笔尖从圆形拉成椭圆。
// 约定：屏幕坐标 y 向下，angle 为长轴方向（弧度，顺时针为正）。
// 鼠标 / 触摸没有这些数据时，major = minor = 1，退化为圆笔尖。
namespace InkNib
{
	struct Shape
	{
		float major{ 1.f }; // 长轴 / 基准半径
		float minor{ 1.f }; // 短轴 / 基准半径
		float angle{ 0.f }; // 长轴方向（弧度）
	};

	inline Shape shape(float tiltX, float tiltY, float rotationDeg, bool hasTilt, bool hasRotation)
	{
		Shape s;
		const float tilt = hasTilt ? std::min(1.f, std::hypot(tiltX, tiltY) / 90.f) : 0.f;
		s.major = 1.f + 0.35f * tilt;
		if (hasRotation) {
			// 有旋转传感器：扁笔尖的方向由旋转给出；倾斜时进一步压扁
			s.minor = 0.55f * (1.f - 0.45f * tilt);
			s.angle = rotationDeg * 0.01745329252f;
		}
		else if (hasTilt) {
			// 没有旋转传感器：笔杆倒向就是扁笔尖的长轴方向
			s.minor = 1.f - 0.45f * tilt;
			s.angle = std::atan2(tiltY, tiltX);
		}
		return s;
	}

	// 椭圆沿单位法线 (nx, ny) 的支撑半径（即该方向上的半宽）/ 基准半径
	inline float support(const Shape& s, float nx, float ny)
	{
		const float c = std::cos(s.angle), sn = std::sin(s.angle);
		const float alongMajor = nx * c + ny * sn;
		const float alongMinor = -nx * sn + ny * c;
		return std::sqrt((s.major * alongMajor) * (s.major * alongMajor)
			+ (s.minor * alongMinor) * (s.minor * alongMinor));
	}
}
