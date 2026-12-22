#include "pch.h"
#include "Win/AnnotHost.h"
#include "Tool/ToolSub.h"
#include "Tool/IconCodes.h"
#include "ShapeRect.h"
#include "RoundBox.h"
#include "ShapeMagnifier.h"
#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace {
	constexpr float kDefaultZoom = 1.5f;
	constexpr float kMinZoom = 1.f;
	constexpr float kMaxZoom = 10.f;
	constexpr float kZoomStep = 0.1f;

	bool shiftDown()
	{
		return (GetKeyState(VK_SHIFT) & 0x8000) != 0;
	}
}

ShapeMagnifier::ShapeMagnifier(AnnotHost* win) : ShapeBase(win)
{
	auto* d2d = Ling::D2D::get();
	auto color = win->toolSub ? win->toolSub->getSelectedColor()
		: Ling::Color(Icon::ColorActive).getD2DColor();
	d2d->deviceContext->CreateSolidColorBrush(color, brush.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(color, brushPaint.GetAddressOf());
	strokeWidth = win->toolSub ? std::max(1.f, win->toolSub->getSliderVal()) : 1.f;
	isDash = win->toolSub ? win->toolSub->isLineDash : false;
	if (isDash) strokeStyle = ShapeRect::makeDashStroke(strokeWidth);
}

void ShapeMagnifier::effectiveRadii(const D2D1_RECT_F& r, float out[4]) const
{
	if (uniformPct_) {
		const float rr = std::clamp(radiusPct_, 0.f, 100.f) / 100.f * RoundBox::maxRadius(r);
		for (int i = 0; i < 4; ++i) out[i] = rr;
		return;
	}
	float clamped[4]{};
	RoundBox::clamp(r, radius_, clamped);
	for (int i = 0; i < 4; ++i) out[i] = clamped[i];
}

Microsoft::WRL::ComPtr<ID2D1PathGeometry> ShapeMagnifier::roundedGeo(const D2D1_RECT_F& r, float pad,
	bool useCornerRadii, bool followOriginRadii) const
{
	ComPtr<ID2D1PathGeometry> geo;
	if (r.right - r.left < 0.f || r.bottom - r.top < 0.f) return geo;
	const D2D1_RECT_F rr = D2D1::RectF(r.left - pad, r.top - pad, r.right + pad, r.bottom + pad);
	float radii[4];
	if (useCornerRadii) {
		effectiveRadii(rr, radii);
	}
	else if (followOriginRadii && hasOrigin()) {
		// 镜片没有自己的圆角控件：圆角形状跟随来源区域按比例缩放。
		float originRadii[4]{};
		effectiveRadii(originRect, originRadii);
		const float originMax = RoundBox::maxRadius(originRect);
		const float zoomMaxRadius = RoundBox::maxRadius(rr);
		for (int i = 0; i < 4; ++i)
			radii[i] = originMax > 0.001f ? originRadii[i] / originMax * zoomMaxRadius : 0.f;
	}
	else {
		const float radius = std::min(rr.right - rr.left, rr.bottom - rr.top) * 0.5f;
		for (int i = 0; i < 4; ++i) radii[i] = radius;
	}
	return RoundBox::build(Ling::D2D::get()->d2dFactory.Get(), rr, radii);
}

bool ShapeMagnifier::hitRounded(const D2D1_RECT_F& r, float x, float y, float pad) const
{
	if (r.right <= r.left || r.bottom <= r.top) return false;
	auto geo = roundedGeo(r, pad, false, true);
	if (!geo) return false;
	BOOL inside = FALSE;
	return SUCCEEDED(geo->FillContainsPoint(D2D1::Point2F(x, y), nullptr, &inside)) && inside;
}

bool ShapeMagnifier::hitOrigin(const float x, const float y, const float pad) const
{
	if (!hasOrigin()) return false;
	auto geo = roundedGeo(originRect, pad, true);
	if (!geo) return false;
	BOOL inside = FALSE;
	return SUCCEEDED(geo->FillContainsPoint(D2D1::Point2F(x, y), nullptr, &inside)) && inside;
}

bool ShapeMagnifier::zoomCoversOrigin() const
{
	return hasOrigin() && hasZoom()
		&& zoomRect.left < originRect.right && zoomRect.right > originRect.left
		&& zoomRect.top < originRect.bottom && zoomRect.bottom > originRect.top;
}

float ShapeMagnifier::zoomTimes() const
{
	const float sw = originRect.right - originRect.left;
	if (sw <= 1e-3f) return kDefaultZoom;
	return (zoomRect.right - zoomRect.left) / sw;
}

void ShapeMagnifier::initZoomFromOrigin()
{
	const float sw = originRect.right - originRect.left;
	const float sh = originRect.bottom - originRect.top;
	const float lw = sw * kDefaultZoom;
	const float lh = sh * kDefaultZoom;
	// 默认就和来源区域叠在一起（同心）：画完先看到盖在来源上的镜片，
	// 之后可以把镜片拖到旁边看细节。
	const float scx = (originRect.left + originRect.right) * 0.5f;
	const float scy = (originRect.top + originRect.bottom) * 0.5f;
	const float lx = scx - lw * 0.5f;
	const float ly = scy - lh * 0.5f;
	zoomRect = D2D1::RectF(lx, ly, lx + lw, ly + lh);
}

// 来源与镜片之间的渐变连接：取两个真实轮廓（圆角矩形 / 圆的边界）的凸包，并挖掉两者
// 内部，剩下的部分才是连接两个图形的过渡带。
void ShapeMagnifier::paintGradientLink(ID2D1DeviceContext* ctx, const D2D1_COLOR_F& color)
{
	if (!ctx || !hasOrigin() || !hasZoom()) return;
	auto originGeo = roundedGeo(originRect, 0.f, true);
	auto zoomGeo = roundedGeo(zoomRect, 0.f, false, true);
	if (!originGeo || !zoomGeo) return;

	// 沿轮廓均匀取点，求两图形轮廓点的凸包（外轮廓切线）。
	std::vector<D2D1_POINT_2F> contourPts;
	auto collect = [&contourPts](ID2D1Geometry* geo) {
		float len = 0.f;
		if (!geo || FAILED(geo->ComputeLength(nullptr, 0.25f, &len)) || len <= 0.01f) return;
		const int n = 96;
		for (int i = 0; i < n; ++i) {
			D2D1_POINT_2F pt{}, tangent{};
			if (SUCCEEDED(geo->ComputePointAtLength(len * (float)i / n, nullptr, 0.25f, &pt, &tangent)))
				contourPts.push_back(pt);
		}
	};
	collect(originGeo.Get());
	collect(zoomGeo.Get());
	if (contourPts.size() < 3) return;
	std::sort(contourPts.begin(), contourPts.end(), [](const D2D1_POINT_2F& a, const D2D1_POINT_2F& b) {
		return a.x != b.x ? a.x < b.x : a.y < b.y;
	});
	auto cross = [](const D2D1_POINT_2F& a, const D2D1_POINT_2F& b, const D2D1_POINT_2F& c) {
		return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
	};
	std::vector<D2D1_POINT_2F> outline(contourPts.size() * 2);
	int k = 0;
	for (const auto& p : contourPts) {
		while (k >= 2 && cross(outline[k - 2], outline[k - 1], p) <= 0.f) --k;
		outline[k++] = p;
	}
	for (int i = (int)contourPts.size() - 2, t = k + 1; i >= 0; --i) {
		while (k >= t && cross(outline[k - 2], outline[k - 1], contourPts[i]) <= 0.f) --k;
		outline[k++] = contourPts[i];
	}
	if (k < 4) return;
	outline.resize(k - 1);

	auto* factory = Ling::D2D::get()->d2dFactory.Get();
	ComPtr<ID2D1PathGeometry> outlineGeo;
	if (FAILED(factory->CreatePathGeometry(outlineGeo.GetAddressOf())) || !outlineGeo) return;
	{
		ComPtr<ID2D1GeometrySink> sink;
		if (FAILED(outlineGeo->Open(sink.GetAddressOf())) || !sink) return;
		sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);
		sink->BeginFigure(outline[0], D2D1_FIGURE_BEGIN_FILLED);
		for (size_t i = 1; i < outline.size(); ++i) sink->AddLine(outline[i]);
		sink->EndFigure(D2D1_FIGURE_END_CLOSED);
		sink->Close();
	}

	// 挖掉两个图形自身的内部：渐变只出现在两图形之间的连接处。
	D2D1_RECT_F box{ outline[0].x, outline[0].y, outline[0].x, outline[0].y };
	for (const auto& p : outline) {
		box.left = std::min(box.left, p.x); box.top = std::min(box.top, p.y);
		box.right = std::max(box.right, p.x); box.bottom = std::max(box.bottom, p.y);
	}
	box.left -= 4.f; box.top -= 4.f; box.right += 4.f; box.bottom += 4.f;
	auto makeOutsideMask = [&](ID2D1Geometry* shape) -> ComPtr<ID2D1PathGeometry> {
		ComPtr<ID2D1PathGeometry> rectGeo;
		if (FAILED(factory->CreatePathGeometry(rectGeo.GetAddressOf())) || !rectGeo) return {};
		{
			ComPtr<ID2D1GeometrySink> rs;
			if (FAILED(rectGeo->Open(rs.GetAddressOf())) || !rs) return {};
			rs->SetFillMode(D2D1_FILL_MODE_WINDING);
			rs->BeginFigure(D2D1::Point2F(box.left, box.top), D2D1_FIGURE_BEGIN_FILLED);
			rs->AddLine(D2D1::Point2F(box.right, box.top));
			rs->AddLine(D2D1::Point2F(box.right, box.bottom));
			rs->AddLine(D2D1::Point2F(box.left, box.bottom));
			rs->EndFigure(D2D1_FIGURE_END_CLOSED);
			rs->Close();
		}
		ComPtr<ID2D1PathGeometry> clip;
		if (FAILED(factory->CreatePathGeometry(clip.GetAddressOf())) || !clip) return clip;
		ComPtr<ID2D1GeometrySink> sink;
		if (FAILED(clip->Open(sink.GetAddressOf())) || !sink) return {};
		sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);
		if (FAILED(rectGeo->CombineWithGeometry(shape, D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.Get())))
			return {};
		sink->Close();
		return clip;
	};
	auto maskOriginPath = makeOutsideMask(originGeo.Get());
	auto maskZoomPath = makeOutsideMask(zoomGeo.Get());
	if (!maskOriginPath || !maskZoomPath) return;

	D2D1_GRADIENT_STOP stops[2]{};
	stops[0].position = 0.f;
	stops[0].color = color;
	stops[0].color.a *= 0.08f;
	stops[1].position = 1.f;
	stops[1].color = color;
	stops[1].color.a *= 0.27f;
	ComPtr<ID2D1GradientStopCollection> collection;
	if (FAILED(ctx->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP,
		collection.GetAddressOf())) || !collection) return;
	ComPtr<ID2D1LinearGradientBrush> gradient;
	auto props = D2D1::LinearGradientBrushProperties(
		D2D1::Point2F((originRect.left + originRect.right) * 0.5f, (originRect.top + originRect.bottom) * 0.5f),
		D2D1::Point2F((zoomRect.left + zoomRect.right) * 0.5f, (zoomRect.top + zoomRect.bottom) * 0.5f));
	if (FAILED(ctx->CreateLinearGradientBrush(props, collection.Get(), gradient.GetAddressOf())) || !gradient) return;

	// 层对象必须在 PopLayer 之前一直活着：不能放在 lambda 的局部变量里随函数返回销毁，
	// 否则后面信息栏的 blitSoft 切目标时层状态不干净，拖动时左上角信息栏会闪。
	ComPtr<ID2D1Layer> layerOrigin, layerZoom;
	auto pushMask = [&](ID2D1PathGeometry* clip, ComPtr<ID2D1Layer>& layer) {
		if (FAILED(ctx->CreateLayer(nullptr, layer.GetAddressOf())) || !layer) return false;
		ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clip,
			D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix()), layer.Get());
		return true;
	};
	const bool pushedOrigin = pushMask(maskOriginPath.Get(), layerOrigin);
	const bool pushedZoom = pushMask(maskZoomPath.Get(), layerZoom);
	ctx->FillGeometry(outlineGeo.Get(), gradient.Get());
	if (pushedZoom) ctx->PopLayer();
	if (pushedOrigin) ctx->PopLayer();
}
void ShapeMagnifier::paint(ID2D1DeviceContext* ctx)
{
	if (!ctx) return;
	if (!hasOrigin() && !hasZoom()) return;
	auto originGeo = hasOrigin() ? roundedGeo(originRect, 0.f, true) : nullptr;
	ComPtr<ID2D1PathGeometry> zoomGeo;
	if (hasZoom()) zoomGeo = roundedGeo(zoomRect, 0.f, false, true);

	auto c = brush->GetColor();
	c.a *= opacity;

	// 渐变连接画在来源与镜片下面。
	if (hasOrigin() && hasZoom()) paintGradientLink(ctx, c);

	// 镜片内容：从底图直接取「来源区域」放大画进镜片，裁剪到镜片的满圆角矩形。
	ID2D1Bitmap* backdrop = zoomGeo ? win->annotSampleBitmap() : nullptr;
	if (backdrop) {
		const D2D1_SIZE_U px = backdrop->GetPixelSize();
		D2D1_RECT_F s = originRect;
		s.left = std::clamp(s.left, 0.f, (float)px.width);
		s.top = std::clamp(s.top, 0.f, (float)px.height);
		s.right = std::clamp(s.right, 0.f, (float)px.width);
		s.bottom = std::clamp(s.bottom, 0.f, (float)px.height);
		if (s.right > s.left && s.bottom > s.top) {
			ComPtr<ID2D1Layer> layer;
			const bool pushed = SUCCEEDED(ctx->CreateLayer(nullptr, layer.GetAddressOf())) && layer;
			if (pushed) ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), zoomGeo.Get(),
				D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix()), layer.Get());
			ctx->DrawBitmap(backdrop, zoomRect, 1.f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, s);
			if (pushed) ctx->PopLayer();
		}
	}

	brushPaint->SetColor(c);
	// 来源轮廓 + 镜片边框
	const bool covered = zoomCoversOrigin();
	if (originGeo) {
		if (!covered || !zoomGeo) {
			ctx->DrawGeometry(originGeo.Get(), brushPaint.Get(), strokeWidth, strokeStyle.Get());
		}
		else {
			auto* factory = Ling::D2D::get()->d2dFactory.Get();
			const float pad = strokeWidth + 4.f;
			const D2D1_RECT_F box{ originRect.left - pad, originRect.top - pad,
				originRect.right + pad, originRect.bottom + pad };
			// 没被镜片挡住的来源轮廓：照常画实线（镜片里面那段裁掉，不画）。
			ComPtr<ID2D1PathGeometry> rectGeo, outsideMask;
			if (SUCCEEDED(factory->CreatePathGeometry(rectGeo.GetAddressOf())) && rectGeo) {
				ComPtr<ID2D1GeometrySink> rs;
				if (SUCCEEDED(rectGeo->Open(rs.GetAddressOf())) && rs) {
					rs->SetFillMode(D2D1_FILL_MODE_WINDING);
					rs->BeginFigure(D2D1::Point2F(box.left, box.top), D2D1_FIGURE_BEGIN_FILLED);
					rs->AddLine(D2D1::Point2F(box.right, box.top));
					rs->AddLine(D2D1::Point2F(box.right, box.bottom));
					rs->AddLine(D2D1::Point2F(box.left, box.bottom));
					rs->EndFigure(D2D1_FIGURE_END_CLOSED);
					rs->Close();
				}
				if (SUCCEEDED(factory->CreatePathGeometry(outsideMask.GetAddressOf())) && outsideMask) {
					ComPtr<ID2D1GeometrySink> cs;
					if (SUCCEEDED(outsideMask->Open(cs.GetAddressOf())) && cs
						&& SUCCEEDED(rectGeo->CombineWithGeometry(zoomGeo.Get(), D2D1_COMBINE_MODE_EXCLUDE,
							nullptr, cs.Get())))
						cs->Close();
					else
						outsideMask.Reset();
				}
			}
			ComPtr<ID2D1Layer> outsideLayer;
			const bool outsidePushed = outsideMask
				&& SUCCEEDED(ctx->CreateLayer(nullptr, outsideLayer.GetAddressOf())) && outsideLayer;
			if (outsidePushed) {
				ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), outsideMask.Get(),
					D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix()), outsideLayer.Get());
				ctx->DrawGeometry(originGeo.Get(), brushPaint.Get(), strokeWidth, strokeStyle.Get());
				ctx->PopLayer();
			}
			else {
				ctx->DrawGeometry(originGeo.Get(), brushPaint.Get(), strokeWidth, strokeStyle.Get());
			}

		}
	}
	if (zoomGeo) ctx->DrawGeometry(zoomGeo.Get(), brushPaint.Get(), strokeWidth, strokeStyle.Get());
}

void ShapeMagnifier::paintDragger(ID2D1DeviceContext* ctx)
{
	if (!ctx || !hasOrigin()) return;
	// 来源区域：选框 + 四角角柄 + 四个圆角控点（与 ShapeRect 的矩形控件一致）；
	// 镜片也有选框和四角角柄，但不带圆角控点（圆角跟随来源区域）。
	auto drawBox = [&](const D2D1_RECT_F& r) {
		const auto sel = selectionRect(r);
		ctx->DrawRectangle(sel, brushHandleBorder.Get(), win->dpi, selectionStroke());
		const D2D1_POINT_2F corners[4]{
			{ sel.left, sel.top }, { sel.right, sel.top },
			{ sel.right, sel.bottom }, { sel.left, sel.bottom }
		};
		for (const auto& p : corners) paintHandle(ctx, D2D1::RectF(p.x, p.y, p.x, p.y));
	};
	if (activePart_ == 0) {
		drawBox(originRect);
		const float inset = 14.f * win->dpi;
		for (int i = 10; i <= 13; i++)
			paintCornerDot(ctx, cornerDotPos(i, originRect, inset), false);
		// 被镜片挡住的来源轮廓只是选中「来源区域」时的控件示意，不属于绘制内容、不随导出。
		if (zoomCoversOrigin()) {
			auto originGeo = roundedGeo(originRect, 0.f, true);
			auto zoomGeo = roundedGeo(zoomRect, 0.f, false, true);
			if (originGeo && zoomGeo) {
				ComPtr<ID2D1Layer> layer;
				if (SUCCEEDED(ctx->CreateLayer(nullptr, layer.GetAddressOf())) && layer) {
					ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), zoomGeo.Get(),
						D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix()), layer.Get());
					const float thinW = std::max(1.f, win->dpi);
					ctx->DrawGeometry(originGeo.Get(), brushHandleBorder.Get(), thinW, selectionStroke());
					ctx->PopLayer();
				}
			}
		}
	}
	else if (hasZoom()) {
		drawBox(zoomRect);
	}
}

void ShapeMagnifier::mouseMove(const float x, const float y)
{
	hoverDraggerIndex = -1;
	if (!hasOrigin() && !hasZoom()) return;
	const float band = std::max(8.f * win->dpi, strokeWidth * 0.5f + 4.f * win->dpi);
	if (isSelected() && hasOrigin() && activePart_ == 0) {
		const int dot = hitCornerDot(x, y, originRect);
		if (dot >= 0) { hoverDraggerIndex = dot; return; }
		const int h = hitBoxEdgeOrCorner(x, y, originRect, band);
		if (h >= 0) { hoverDraggerIndex = h; return; }
	}
	if (isSelected() && hasZoom() && activePart_ == 1) {
		const int h = hitBoxEdgeOrCorner(x, y, zoomRect, band);
		if (h >= 0) { hoverDraggerIndex = 20 + h; return; }
	}
	if (hasOrigin() && hitOrigin(x, y, band)) { hoverDraggerIndex = 8; return; }
	if (hasZoom() && hitRounded(zoomRect, x, y, band)) { hoverDraggerIndex = 8; return; }
}

void ShapeMagnifier::mouseDown(const float x, const float y)
{
	if (!hasZoom()) {
		// 新建：按下点 → 拖出来源区域；松开后再生成镜片。
		dragMode_ = DragMode::Create;
		pressPt_ = { x, y };
		originRect = D2D1::RectF(x, y, x, y);
		zoomRect = D2D1::RectF(0.f, 0.f, 0.f, 0.f);
		uniformPct_ = true;
		radiusPct_ = 100.f;
		activePart_ = 0;
		hoverDraggerIndex = -1;
		win->refresh();
		return;
	}
	mouseMove(x, y);
	if (isSelected() && hasOrigin() && activePart_ == 0) {
		if (hoverDraggerIndex >= 10 && hoverDraggerIndex <= 13) {
			dragMode_ = DragMode::DragCornerDot;
			dotSlot_ = hoverDraggerIndex - 10;
			dotPressX_ = x;
			dotPressY_ = y;
			// 百分比统一圆角先在按下时落成像素，之后才能从当前值继续拖。
			if (uniformPct_) {
				const float rr = std::clamp(radiusPct_, 0.f, 100.f) / 100.f * RoundBox::maxRadius(originRect);
				for (float& r : radius_) r = rr;
				uniformPct_ = false;
			}
			for (int i = 0; i < 4; ++i) dotStart_[i] = radius_[i];
			return;
		}
		if (hoverDraggerIndex >= 0 && hoverDraggerIndex <= 7) {
			dragMode_ = DragMode::ResizeOrigin;
			dragZoom_ = zoomTimes();
			dragZoomCx_ = (zoomRect.left + zoomRect.right) * 0.5f;
			dragZoomCy_ = (zoomRect.top + zoomRect.bottom) * 0.5f;
			beginScale(originRect, 0.f, hoverDraggerIndex, x, y);
			return;
		}
	}
	if (isSelected() && hasZoom() && hoverDraggerIndex >= 20 && hoverDraggerIndex <= 27) {
		dragMode_ = DragMode::ResizeZoom;
		activePart_ = 1;
		beginScale(zoomRect, 0.f, hoverDraggerIndex - 20, x, y);
		return;
	}
	if (hoverDraggerIndex == 8) {
		const float band = strokeWidth * 0.5f + 4.f * win->dpi;
		if (hasOrigin() && hitOrigin(x, y, band)) {
			dragMode_ = DragMode::MoveBoth;
			activePart_ = 0;
			moveOffsetX_ = x - originRect.left;
			moveOffsetY_ = y - originRect.top;
		}
		else if (hasZoom() && hitRounded(zoomRect, x, y, band)) {
			dragMode_ = DragMode::MoveZoom;
			activePart_ = 1;
			moveOffsetX_ = x - zoomRect.left;
			moveOffsetY_ = y - zoomRect.top;
		}
	}
}

void ShapeMagnifier::mouseDrag(const float x, const float y)
{
	if (dragMode_ == DragMode::Create) {
		const float dx = x - pressPt_.x, dy = y - pressPt_.y;
		if (shiftDown()) {
			// Shift：解除 1:1 限制，拉成任意宽高比的圆角矩形。
			originRect = D2D1::RectF(std::min(pressPt_.x, x), std::min(pressPt_.y, y),
				std::max(pressPt_.x, x), std::max(pressPt_.y, y));
		}
		else {
			// 默认 1:1 —— 满圆角矩形显示为正圆（与截图一致）。
			const float side = std::max(std::fabs(dx), std::fabs(dy));
			const float sx = dx < 0.f ? -side : side;
			const float sy = dy < 0.f ? -side : side;
			originRect = D2D1::RectF(std::min(pressPt_.x, pressPt_.x + sx),
				std::min(pressPt_.y, pressPt_.y + sy),
				std::max(pressPt_.x, pressPt_.x + sx),
				std::max(pressPt_.y, pressPt_.y + sy));
		}
		win->refresh();
		return;
	}
	if (dragMode_ == DragMode::DragCornerDot) {
		// 与 ShapeRect 的圆角点同一套：向内拖 = 加大圆角；这里统一调四角。
		const float dx = x - dotPressX_, dy = y - dotPressY_;
		const float sx = (dotSlot_ == 0 || dotSlot_ == 3) ? 1.f : -1.f;
		const float sy = (dotSlot_ == 0 || dotSlot_ == 1) ? 1.f : -1.f;
		const float inward = (dx * sx + dy * sy) * 0.70710678f;
		const float maxR = RoundBox::maxRadius(originRect);
		float base = 0.f;
		for (float r : dotStart_) base = std::max(base, r);
		const float v = std::clamp(base + inward, 0.f, maxR);
		for (float& r : radius_) r = v;
		win->refresh();
		return;
	}
	if (dragMode_ == DragMode::ResizeOrigin) {
		// 和普通矩形相反：来源区域默认保持等比，按住 Shift 才解除比例（可拉成非 1:1）。
		originRect = dragScale(x, y, !shiftDown());
		// 来源形状改变，镜片同步成同样的形状（同宽高比、同圆角比例，按拖动前的倍数缩放）。
		const float sw = originRect.right - originRect.left;
		const float sh = originRect.bottom - originRect.top;
		if (sw > 0.001f && sh > 0.001f) {
			const float lw = sw * dragZoom_, lh = sh * dragZoom_;
			zoomRect = D2D1::RectF(dragZoomCx_ - lw * 0.5f, dragZoomCy_ - lh * 0.5f,
				dragZoomCx_ + lw * 0.5f, dragZoomCy_ + lh * 0.5f);
		}
		win->refresh();
		return;
	}
	if (dragMode_ == DragMode::ResizeZoom) {
		// 镜片只能等比放大缩小（保持与来源相同的形状），最小到 1:1（和来源等大）；Shift 不解除比例。
		D2D1_RECT_F next = dragScale(x, y, true);
		const float minW = originRect.right - originRect.left;
		const float minH = originRect.bottom - originRect.top;
		const float nw = next.right - next.left;
		const float nh = next.bottom - next.top;
		if (nw > 0.f && nh > 0.f && (nw < minW || nh < minH)) {
			// 以本次缩放固定的锚点为准，把镜片等比拉回 1:1 的下限，不改变拖拽参照边。
			const float ratio = std::max(minW / nw, minH / nh);
			next = D2D1::RectF(
				scaleAnchor.x + (next.left - scaleAnchor.x) * ratio,
				scaleAnchor.y + (next.top - scaleAnchor.y) * ratio,
				scaleAnchor.x + (next.right - scaleAnchor.x) * ratio,
				scaleAnchor.y + (next.bottom - scaleAnchor.y) * ratio);
		}
		zoomRect = next;
		win->refresh();
		return;
	}
	if (dragMode_ == DragMode::MoveZoom) {
		const float w = zoomRect.right - zoomRect.left;
		const float h = zoomRect.bottom - zoomRect.top;
		const float nx = x - moveOffsetX_, ny = y - moveOffsetY_;
		zoomRect = D2D1::RectF(nx, ny, nx + w, ny + h);
		win->refresh();
		return;
	}
	if (dragMode_ == DragMode::MoveBoth) {
		// 拖来源区域（也就是两块重叠时的中心）= 整体移动：来源和镜片一起走。
		const float nx = x - moveOffsetX_, ny = y - moveOffsetY_;
		const float dx = nx - originRect.left, dy = ny - originRect.top;
		originRect = offsetRect(originRect, dx, dy);
		if (hasZoom()) zoomRect = offsetRect(zoomRect, dx, dy);
		win->refresh();
		return;
	}
}

void ShapeMagnifier::mouseUp(const float x, const float y)
{
	if (dragMode_ == DragMode::Create) {
		const float minSide = 4.f * win->dpi;
		if (originRect.right - originRect.left >= minSide && originRect.bottom - originRect.top >= minSide) {
			initZoomFromOrigin();
			hoverDraggerIndex = 8;
		}
		else {
			originRect = D2D1::RectF(0.f, 0.f, 0.f, 0.f);
		}
	}
	resetDrag();
	win->refresh();
}

void ShapeMagnifier::mouseWheel(const float x, const float y, const short delta)
{
	if (!hasZoom() || !hasOrigin()) return;
	const float band = strokeWidth * 0.5f + 4.f * win->dpi;
	if (hitOrigin(x, y, band)) {
		// 悬停在来源区域（与镜片重叠时以来源为准，和拖动命中一致）：滚轮调描边粗细。
		const float next = strokeWidth + (delta < 0 ? -win->dpi : win->dpi);
		const float applied = win->toolSub ? win->toolSub->setShapeSliderVal(L"line", next) : strokeWidth;
		if (applied == strokeWidth) return;
		strokeWidth = applied;
		if (isDash) strokeStyle = ShapeRect::makeDashStroke(strokeWidth);
		win->refresh();
		return;
	}
	if (!hitRounded(zoomRect, x, y, band)) return;
	// 悬停在镜片：滚轮放大缩小镜片（以镜片中心为锚，保持形状同步）。
	const float cur = zoomTimes();
	const float next = std::clamp(cur + (delta > 0 ? kZoomStep : -kZoomStep), kMinZoom, kMaxZoom);
	if (std::fabs(next - cur) < 1e-4f) return;
	const float sw = originRect.right - originRect.left;
	const float sh = originRect.bottom - originRect.top;
	const float cx = (zoomRect.left + zoomRect.right) * 0.5f;
	const float cy = (zoomRect.top + zoomRect.bottom) * 0.5f;
	const float hw = sw * next * 0.5f;
	const float hh = sh * next * 0.5f;
	zoomRect = D2D1::RectF(cx - hw, cy - hh, cx + hw, cy + hh);
	win->refresh();
}

void ShapeMagnifier::setCursor()
{
	if (applyUnselectedHoverCursor()) return;
	const int hi = hoverDraggerIndex >= 20 ? hoverDraggerIndex - 20 : hoverDraggerIndex;
	if (hi == 0 || hi == 4) SetCursor(LoadCursor(nullptr, IDC_SIZENWSE));
	else if (hi == 1 || hi == 5) SetCursor(LoadCursor(nullptr, IDC_SIZENS));
	else if (hi == 2 || hi == 6) SetCursor(LoadCursor(nullptr, IDC_SIZENESW));
	else if (hi == 3 || hi == 7) SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
	else if (hoverDraggerIndex == 8) SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
	else SetCursor(LoadCursor(nullptr, IDC_ARROW));
}

bool ShapeMagnifier::hitErase(const float x, const float y)
{
	const float pad = strokeWidth * 0.5f + win->dpi;
	if (hitRounded(zoomRect, x, y, pad)) return true;
	return hitOrigin(x, y, pad);
}

bool ShapeMagnifier::translateBy(float dx, float dy)
{
	if (hasOrigin()) originRect = offsetRect(originRect, dx, dy);
	if (hasZoom()) zoomRect = offsetRect(zoomRect, dx, dy);
	return true;
}

D2D1_RECT_F ShapeMagnifier::bounds() const
{
	if (!hasOrigin() && !hasZoom()) return D2D1::RectF(0.f, 0.f, -1.f, -1.f);
	D2D1_RECT_F r = hasZoom() ? zoomRect : originRect;
	if (hasZoom() && hasOrigin()) r = unionRect(r, originRect);
	const float pad = strokeWidth * 0.5f + 2.f * win->dpi;
	return D2D1::RectF(r.left - pad, r.top - pad, r.right + pad, r.bottom + pad);
}

bool ShapeMagnifier::scaleBy(float pivotX, float pivotY, float angleRad, float sx, float sy)
{
	auto mapRect = [&](const D2D1_RECT_F& r) {
		if (r.right <= r.left || r.bottom <= r.top) return r;
		const auto a = scalePoint(r.left, r.top, pivotX, pivotY, angleRad, sx, sy);
		const auto b = scalePoint(r.right, r.bottom, pivotX, pivotY, angleRad, sx, sy);
		return D2D1::RectF(std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y));
	};
	originRect = mapRect(originRect);
	zoomRect = mapRect(zoomRect);
	return true;
}

void ShapeMagnifier::applyStyle()
{
	auto* ts = win->toolSub.get();
	if (!ts) return;
	strokeWidth = std::max(1.f, ts->getSliderVal());
	isDash = ts->isLineDash;
	strokeStyle = isDash ? ShapeRect::makeDashStroke(strokeWidth) : nullptr;
	const auto color = ts->getSelectedColor();
	if (brush) brush->SetColor(color);
	if (brushPaint) brushPaint->SetColor(color);
	win->refresh();
}

void ShapeMagnifier::syncToolFromShape() const
{
	auto* ts = win->toolSub.get();
	if (!ts) return;
	ts->lineKind = ToolSub::LineMagnifier;
	ts->isLineDash = isDash;
	ts->setShapeSliderVal(L"line", strokeWidth);
}

UINT32 ShapeMagnifier::styleColorValue() const
{
	if (!brush) return 0;
	return ShapeBase::packColor(brush->GetColor());
}

std::vector<float> ShapeMagnifier::editSnapshot() const
{
	return { originRect.left, originRect.top, originRect.right, originRect.bottom,
		zoomRect.left, zoomRect.top, zoomRect.right, zoomRect.bottom,
		radius_[0], radius_[1], radius_[2], radius_[3], radiusPct_, uniformPct_ ? 1.f : 0.f };
}

void ShapeMagnifier::applyEditSnapshot(const std::vector<float>& s)
{
	if (s.size() < 8) return;
	originRect = D2D1::RectF(s[0], s[1], s[2], s[3]);
	zoomRect = D2D1::RectF(s[4], s[5], s[6], s[7]);
	if (s.size() >= 14) {
		for (int i = 0; i < 4; ++i) radius_[i] = s[8 + i];
		radiusPct_ = s[12];
		uniformPct_ = s[13] > 0.5f;
	}
}
