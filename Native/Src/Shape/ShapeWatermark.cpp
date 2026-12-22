#include "pch.h"
#include "Win/AnnotHost.h"
#include "Tool/ToolSub.h"
#include "History.h"
#include "ShapeWatermark.h"
#include <algorithm>

ShapeWatermark::ShapeWatermark(AnnotHost* win) : ShapeArea(win)
{
	Ling::D2D::get()->deviceContext->CreateSolidColorBrush(
		win->toolSub->getSelectedColor(), brush.GetAddressOf());
	applyStyle();
}

void ShapeWatermark::setViewport(const D2D1_RECT_F& vp)
{
	rect = vp;
	updateDraggers();
}

void ShapeWatermark::applyStyle()
{
	if (!win->toolSub) return;
	fontSize = std::max(12.f, win->toolSub->getSliderVal() / std::max(0.01f, win->dpi));
	angleDeg = win->toolSub->watermarkAngle;
	text = win->toolSub->watermarkText;
	// 输入过文字的水印视为"已确认"：切到其它绘图工具也保留
	sticky_ = !text.empty();
	if (text.empty()) text = L"请输入文字...";
	if (brush) {
		auto c = win->toolSub->getSelectedColor();
		c.a = std::clamp(win->toolSub->watermarkOpacity, 10, 100) / 100.f;
		brush->SetColor(c);
	}
	format.Reset();
	const std::wstring& fam = win->toolSub->textFontFamily;
	Ling::D2D::get()->dwriteFactory->CreateTextFormat(
		fam.empty() ? L"Microsoft YaHei UI" : fam.c_str(), nullptr,
		DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
		fontSize, L"zh-cn", format.GetAddressOf());
}

void ShapeWatermark::paint(ID2D1DeviceContext* ctx)
{
	if (!format || !brush) return;
	// 视口滤镜覆盖的永远是"整张底图"：这里按宿主当前画板**现算**一次，
	// 不用等 setViewport 重新同步。否则画板尺寸一变（图片编辑器拖入布局 / 改画布），
	// 水印还按旧矩形（甚至空画板时压根没建成）画，得再点一次工具才生效。
	D2D1_RECT_F vp = win->annotContentRect();
	if (vp.right - vp.left < 2.f || vp.bottom - vp.top < 2.f) vp = rect;
	const float rw = vp.right - vp.left;
	const float rh = vp.bottom - vp.top;
	if (rw < 2.f || rh < 2.f) return;

	// 按字宽步长 + 交错行
	DWRITE_TEXT_METRICS metrics{};
	Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
	Ling::D2D::get()->dwriteFactory->CreateTextLayout(
		text.c_str(), (UINT32)text.size(), format.Get(), 4096.f, fontSize * 2.f, layout.GetAddressOf());
	float textW = fontSize * 4.f;
	if (layout && SUCCEEDED(layout->GetMetrics(&metrics)))
		textW = metrics.widthIncludingTrailingWhitespace;
	const float stepX = textW + fontSize * 1.6f;
	const float stepY = fontSize * 2.1f;
	const float half = std::hypot(rw, rh) * 0.5f + std::max(stepX, stepY);
	const float cx = (vp.left + vp.right) * 0.5f;
	const float cy = (vp.top + vp.bottom) * 0.5f;

	Microsoft::WRL::ComPtr<ID2D1Layer> layer;
	if (FAILED(ctx->CreateLayer(nullptr, layer.GetAddressOf()))) return;
	ctx->PushLayer(D2D1::LayerParameters(vp), layer.Get());
	D2D1_MATRIX_3X2_F old{};
	ctx->GetTransform(&old);
	ctx->SetTransform(D2D1::Matrix3x2F::Rotation(-angleDeg, { cx, cy }) * old);
	int row = 0;
	for (float y = -half; y < half; y += stepY, ++row) {
		const float rowOffset = (row % 2) * (stepX * 0.5f);
		for (float x = -half + rowOffset; x < half; x += stepX) {
			ctx->DrawText(text.c_str(), (UINT32)text.size(), format.Get(),
				D2D1::RectF(cx + x, cy + y - fontSize * 0.35f, cx + x + stepX, cy + y + fontSize * 1.2f),
				brush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
		}
	}
	ctx->SetTransform(old);
	ctx->PopLayer();
}
