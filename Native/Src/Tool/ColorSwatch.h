#pragma once
#include <include/Ling.h>
#include <algorithm>
#include <cmath>

// 颜色色块：棋盘格底 + 颜色 + 描边统一由这一份实现绘制。
// 截图工具栏的 ColorSwatchCanvas 与选区信息栏的投影色块共用，避免样式/间距各画一套。
inline void PaintColorSwatch(ID2D1DeviceContext* ctx, float originX, float originY, float W, float H, float dpi,
	const Ling::Color& bg, float borderW, const Ling::Color& border, float radiusLogical)
{
	if (!ctx || W <= 0.f || H <= 0.f) return;
	dpi = (dpi > 0.f) ? dpi : 1.f;
	const float r = std::round((std::min)({ radiusLogical * dpi, W * 0.5f, H * 0.5f }));
	Microsoft::WRL::ComPtr<ID2D1Factory> fac;
	ctx->GetFactory(fac.GetAddressOf());
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> geo;
	if (fac) {
		fac->CreateRoundedRectangleGeometry(
			D2D1::RoundedRect(D2D1::RectF(originX, originY, originX + W, originY + H), r, r),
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
				ctx->FillRectangle(D2D1::RectF(originX + x, originY + y,
					originX + (std::min)(x + cell, W), originY + (std::min)(y + cell, H)), br);
			}
		}
	}
	if (bg.a > 0) {
		Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> fill;
		ctx->CreateSolidColorBrush(bg.getD2DColor(), fill.GetAddressOf());
		if (fill) ctx->FillRectangle(D2D1::RectF(originX, originY, originX + W, originY + H), fill.Get());
	}
	if (geo) ctx->PopLayer();

	if (borderW > 0.f && border.a > 0) {
		const float bw = (std::max)(1.f, std::round(borderW * dpi));
		const float inset = bw * 0.5f;
		const float br = (std::max)(0.f, r - inset);
		Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> outline;
		ctx->CreateSolidColorBrush(border.getD2DColor(), outline.GetAddressOf());
		if (outline)
			ctx->DrawRoundedRectangle(
				D2D1::RoundedRect(D2D1::RectF(originX + inset, originY + inset,
					originX + W - inset, originY + H - inset), br, br),
				outline.Get(), bw);
	}
}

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
		ctx->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
		const float dpi = (win && win->dpi > 0.f) ? win->dpi : 1.f;
		PaintColorSwatch(ctx, 0.f, 0.f, w, h, dpi, bg_, borderW_, border_, radius_);
		finishPaint();
	}

private:
	Ling::Color bg_{ 0 };
	Ling::Color border_{ 0 };
	float borderW_{ 0.f };
	float radius_{ 4.f };
};
