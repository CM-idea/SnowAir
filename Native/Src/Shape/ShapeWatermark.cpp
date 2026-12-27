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
	// 和文字/线条等所有标注同一口径：工具滑条负责把逻辑值换成宿主 dpi 下的像素值，
	// 这里保存的是“标注坐标（底图像素）”里的字号，不再在本类里另除一次 dpi。
	// 钉图缩放由宿主的 annotToClientMatrix() 统一施加，不在水印里二次缩放。
	fontSize = std::max(12.f, win->toolSub->getSliderVal());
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
	fontFamily = win->toolSub->textFontFamily;
	rebuildFormat();
}

void ShapeWatermark::rebuildFormat()
{
	format.Reset();
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->dwriteFactory) return;
	Ling::D2D::get()->dwriteFactory->CreateTextFormat(
		fontFamily.empty() ? L"Microsoft YaHei UI" : fontFamily.c_str(), nullptr,
		DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
		fontSize, L"zh-cn", format.GetAddressOf());
}

void ShapeWatermark::syncToolFromShape() const
{
	if (!win || !win->toolSub) return;
	auto* ts = win->toolSub.get();
	// 未输入文字的占位提示不是用户内容，不能回填成真实水印文字。
	ts->watermarkText = sticky_ ? text : std::wstring{};
	ts->watermarkAngle = angleDeg;
	ts->textFontFamily = fontFamily;
	if (brush) {
		auto c = brush->GetColor();
		ts->watermarkOpacity = std::clamp((int)std::lround(c.a * 100.f), 10, 100);
		// 水印透明度单独回填；色板只匹配 RGB，不带透明度。
		c.a = 1.f;
		ts->selectColorByValue(ShapeBase::packColor(c));
	}
	// 与水印 applyStyle 同一单位口径：这里传标注像素值，由属性栏换算回逻辑滑条值。
	ts->setShapeSliderVal(L"watermark", fontSize);
}

bool ShapeWatermark::scaleBy(float pivotX, float pivotY, float angleRad, float sx, float sy)
{
	float lsx = 1.f, lsy = 1.f;
	ShapeBase::localScaleFor(angle, angleRad, sx, sy, lsx, lsy);
	if (!ShapeArea::scaleBy(pivotX, pivotY, angleRad, sx, sy)) return false;
	const float factor = std::sqrt(std::max(0.f, std::fabs(lsx * lsy)));
	if (factor > 0.001f && std::fabs(factor - 1.f) > 0.001f) {
		fontSize = std::max(2.f, fontSize * factor);
		rebuildFormat();
	}
	return true;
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
	// 和水印文字全程留在标注坐标：覆盖范围用宿主给的内容矩形，当前世界变换
	// （截图的 1:1、钉图的取景倍率、拼图的画板缩放）由宿主统一施加。
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> contentMask;
	const float radius = std::clamp(win->annotContentCornerRadius(), 0.f, std::min(rw, rh) * 0.5f);
	if (radius > 0.5f) {
		Ling::D2D::get()->d2dFactory->CreateRoundedRectangleGeometry(
			D2D1::RoundedRect(vp, radius, radius), contentMask.GetAddressOf());
	}
	if (contentMask)
		ctx->PushLayer(D2D1::LayerParameters(vp, contentMask.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), layer.Get());
	else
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
