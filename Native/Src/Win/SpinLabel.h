#pragma once
#include <include/Ling.h>
#include <chrono>

// 会自转的图标 Label。旋转走 Composition 标量动画（合成线程跑，不占 UI 线程、不用定时器）。
class SpinLabel : public Ling::Label
{
public:
	explicit SpinLabel(Ling::WinBase* w) : Ling::Label(w) {}

	void startSpin()
	{
		auto compositor = visual.Compositor();
		auto anim = compositor.CreateScalarKeyFrameAnimation();
		anim.InsertKeyFrame(1.0f, 360.f, compositor.CreateLinearEasingFunction());
		anim.Duration(std::chrono::milliseconds(900));
		anim.IterationBehavior(winrt::Windows::UI::Composition::AnimationIterationBehavior::Forever);
		visual.StartAnimation(L"RotationAngleInDegrees", anim);
	}

	void stopSpin()
	{
		visual.StopAnimation(L"RotationAngleInDegrees");
		visual.RotationAngleInDegrees(0.f);
	}

protected:
	void layout() override
	{
		Ling::Label::layout();
		// 绕自身中心转：CenterPoint 是视觉局部坐标，必须等 layout 拿到真实 w/h 再设
		visual.CenterPoint({ w * 0.5f, h * 0.5f, 0.f });
	}
};
