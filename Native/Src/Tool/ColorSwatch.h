#pragma once
#include <include/Ling.h>
#include <algorithm>
#include <cmath>

// 颜色色块：棋盘格底 + 颜色 + 描边全部在同一块 Canvas 里画完。
// 不再用「Label 底色 + 底层棋盘 Canvas」两层叠加，避免半透明色块圆角处
// 两层抗锯齿边缘叠在一起出现锯齿/毛边。
class ColorSwatchCanvas : public Ling::Canvas
{
public:
	explicit ColorSwatchCanvas(Ling::WinBase* w) : Ling::Canvas(w) {}

	void setBg(const Ling::Color& color) override
	{
		bg_ = color;
		markPaintDirty();
	}
	void setBg(UINT32 rgba)
	{
		bg_ = Ling::Color(rgba);
		markPaintDirty();
	}
	void setBorder(float width, const Ling::Color& color)
	{
		borderW_ = width;
		border_ = color;
		markPaintDirty();
	}
	void setBorder(float width, UINT32 rgba)
	{
		borderW_ = width;
		border_ = Ling::Color(rgba);
		markPaintDirty();
	}
	void setBorderRadius(float r)
	{
		radius_ = r;
		markPaintDirty();
	}

	void layout() override
	{
		Ling::Canvas::layout();
		paint();
	}
	void repaint() override
	{
		paint();
	}

private:
	void paint()
	{
		auto ctx = startPaint();
		if (!ctx) return;
		const float W = w, H = h;
		ctx->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
		if (W > 0.f && H > 0.f) {
			const float dpi = (win && win->dpi > 0.f) ? win->dpi : 1.f;
			const float r = std::round((std::min)({ radius_ * dpi, W * 0.5f, H * 0.5f }));
			Microsoft::WRL::ComPtr<ID2D1Factory> fac;
			ctx->GetFactory(fac.GetAddressOf());
			Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> geo;
			if (fac) {
				fac->CreateRoundedRectangleGeometry(
					D2D1::RoundedRect(D2D1::RectF(0.f, 0.f, W, H), r, r),
					geo.GetAddressOf());
			}
			if (geo) {
				const D2D1_LAYER_PARAMETERS1 lp = D2D1::LayerParameters1(
					D2D1::InfiniteRect(), geo.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
				ctx->PushLayer(&lp, nullptr);
			}

			const float cell = (std::max)(3.f, 4.f * dpi);
			Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> light, dark;
			ctx->CreateSolidColorBrush(D2D1::ColorF(0.92f, 0.92f, 0.92f, 1.f), light.GetAddressOf());
			ctx->CreateSolidColorBrush(D2D1::ColorF(0.70f, 0.70f, 0.70f, 1.f), dark.GetAddressOf());
			if (light && dark) {
				int row = 0;
				for (float y = 0.f; y < H; y += cell, ++row) {
					int col = 0;
					for (float x = 0.f; x < W; x += cell, ++col) {
						ID2D1SolidColorBrush* br = ((row + col) & 1) ? dark.Get() : light.Get();
						ctx->FillRectangle(D2D1::RectF(x, y,
							(std::min)(x + cell, W), (std::min)(y + cell, H)), br);
					}
				}
			}
			if (bg_.a > 0) {
				Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> bg;
				ctx->CreateSolidColorBrush(bg_.getD2DColor(), bg.GetAddressOf());
				if (bg) ctx->FillRectangle(D2D1::RectF(0.f, 0.f, W, H), bg.Get());
			}
			if (geo) ctx->PopLayer();

			if (borderW_ > 0.f && border_.a > 0) {
				const float bw = (std::max)(1.f, std::round(borderW_ * dpi));
				const float inset = bw * 0.5f;
				const float br = (std::max)(0.f, r - inset);
				Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> border;
				ctx->CreateSolidColorBrush(border_.getD2DColor(), border.GetAddressOf());
				if (border)
					ctx->DrawRoundedRectangle(
						D2D1::RoundedRect(D2D1::RectF(inset, inset, W - inset, H - inset), br, br),
						border.Get(), bw);
			}
		}
		finishPaint();
	}

private:
	Ling::Color bg_{ 0 };
	Ling::Color border_{ 0 };
	float borderW_{ 0.f };
	float radius_{ 4.f };
};
