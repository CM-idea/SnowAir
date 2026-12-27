#include "pch.h"
#include "Win/AnnotHost.h"
#include "Tool/ToolSub.h"
#include "Tool/IconCodes.h"
#include "ShapeRect.h"
#include "RoundBox.h"
#include "ShapeMagnifier.h"
#include <algorithm>
#include <cmath>
#include <utility>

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

	struct HullPoint {
		D2D1_POINT_2F pt{};
		int src{ 0 };   // 0 = 来源区域，1 = 镜片
	};

	// 解析采样圆角矩形轮廓（四段圆弧 + 直边端点）。
	// 拖动放大镜每帧都要算连接，不能走 D2D ComputeLength / ComputePointAtLength：
	// 它每次调用都要从路径头重新累加弧长，上百次采样会明显掉帧。
	void collectRoundedContour(const D2D1_RECT_F& r, const float radii[4], int src,
		std::vector<HullPoint>& pts)
	{
		const float l = r.left, t = r.top, rt = r.right, b = r.bottom;
		const float rl = std::max(0.f, radii[0]);   // 左上
		const float rr = std::max(0.f, radii[1]);   // 右上
		const float rb = std::max(0.f, radii[2]);   // 右下
		const float bl = std::max(0.f, radii[3]);   // 左下
		auto add = [&pts, src](float x, float y) {
			pts.push_back({ D2D1::Point2F(x, y), src });
		};
		constexpr int kArc = 8;
		auto arc = [&](float cx, float cy, float rad, float a0, float a1) {
			if (rad <= 0.01f) { add(cx, cy); return; }
			for (int i = 0; i <= kArc; ++i) {
				const float a = a0 + (a1 - a0) * static_cast<float>(i) / kArc;
				add(cx + std::cos(a) * rad, cy + std::sin(a) * rad);
			}
		};
		constexpr float kPi = 3.14159265358979323846f;
		constexpr float kHalfPi = kPi * 0.5f;
		add(l + rl, t); add(rt - rr, t);
		arc(rt - rr, t + rr, rr, -kHalfPi, 0.f);
		add(rt, b - rb);
		arc(rt - rb, b - rb, rb, 0.f, kHalfPi);
		add(l + bl, b);
		arc(l + bl, b - bl, bl, kHalfPi, kPi);
		add(l, t + rl);
		arc(l + rl, t + rl, rl, kPi, kHalfPi * 3.f);
	}

	bool hullFromPoints(std::vector<HullPoint> pts, std::vector<HullPoint>& out)
	{
		if (pts.size() < 3) return false;
		std::sort(pts.begin(), pts.end(), [](const HullPoint& a, const HullPoint& b) {
			return a.pt.x != b.pt.x ? a.pt.x < b.pt.x : a.pt.y < b.pt.y;
		});
		auto cross = [](const D2D1_POINT_2F& a, const D2D1_POINT_2F& b, const D2D1_POINT_2F& c) {
			return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
		};
		std::vector<HullPoint> hull(pts.size() * 2);
		int k = 0;
		for (const auto& p : pts) {
			while (k >= 2 && cross(hull[k - 2].pt, hull[k - 1].pt, p.pt) <= 0.f) --k;
			hull[k++] = p;
		}
		for (int i = (int)pts.size() - 2, t = k + 1; i >= 0; --i) {
			while (k >= t && cross(hull[k - 2].pt, hull[k - 1].pt, pts[i].pt) <= 0.f) --k;
			hull[k++] = pts[i];
		}
		if (k < 4) return false;
		hull.resize(k - 1);
		out = std::move(hull);
		return true;
	}

	// 两轮廓的凸包（带来源标记）：渐变连接带与直线切线共用同一组外包络。
	bool buildHull(const D2D1_RECT_F& origin, const float oRadii[4],
		const D2D1_RECT_F& zoom, const float zRadii[4], std::vector<HullPoint>& out)
	{
		std::vector<HullPoint> pts;
		pts.reserve(84);
		collectRoundedContour(origin, oRadii, 0, pts);
		collectRoundedContour(zoom, zRadii, 1, pts);
		return hullFromPoints(std::move(pts), out);
	}

	// 解析支撑点：圆角矩形是中心对称凸图形，方向 (dx,dy) 所在象限对应角的
	// 「圆心 + 半径 * 方向」即中心连线与轮廓边缘的交点。O(1) 纯算术。
	D2D1_POINT_2F supportPoint(const D2D1_RECT_F& r, const float radii[4], float dx, float dy)
	{
		const float rl = std::max(0.f, radii[0]);
		const float rr = std::max(0.f, radii[1]);
		const float rb = std::max(0.f, radii[2]);
		const float bl = std::max(0.f, radii[3]);
		if (dx >= 0.f && dy <= 0.f)
			return D2D1::Point2F(r.right - rr + dx * rr, r.top + rr + dy * rr);
		if (dx > 0.f && dy > 0.f)
			return D2D1::Point2F(r.right - rb + dx * rb, r.bottom - rb + dy * rb);
		if (dx <= 0.f && dy >= 0.f)
			return D2D1::Point2F(r.left + bl + dx * bl, r.bottom - bl + dy * bl);
		return D2D1::Point2F(r.left + rl + dx * rl, r.top + rl + dy * rl);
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

bool ShapeMagnifier::zoomPulledOut() const
{
	if (!hasOrigin() || !hasZoom()) return false;
	const float ox = std::max(0.f, std::min(originRect.right, zoomRect.right)
		- std::max(originRect.left, zoomRect.left));
	const float oy = std::max(0.f, std::min(originRect.bottom, zoomRect.bottom)
		- std::max(originRect.top, zoomRect.top));
	const float area = (originRect.right - originRect.left) * (originRect.bottom - originRect.top);
	if (area <= 1e-3f) return false;
	// 同心/轻微错开时仍算重叠，至少拖出约一半才允许双击切换连接方式。
	return ox * oy <= area * 0.5f;
}

float ShapeMagnifier::zoomTimes() const
{
	const float sw = originRect.right - originRect.left;
	if (sw <= 1e-3f) return kDefaultZoom;
	return (zoomRect.right - zoomRect.left) / sw;
}

bool ShapeMagnifier::toggleLinkMode(float x, float y)
{
	if (!hasZoom()) return false;
	// 镜片尚未拖出来源区域时不响应双击：同心/仍大面积重叠时容易误触，
	// 也几乎没有可见的连接段可切换。
	if (!zoomPulledOut()) return false;
	const float band = std::max(8.f * win->dpi, strokeWidth * 0.5f + 4.f * win->dpi);
	if (!hitRounded(zoomRect, x, y, band)) return false;
	linkMode_ = static_cast<LinkMode>((static_cast<int>(linkMode_) + 1) % 3);
	win->refresh();
	return true;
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
void ShapeMagnifier::paintGradientLink(ID2D1DeviceContext* ctx, const D2D1_COLOR_F& color,
	ID2D1PathGeometry* originGeo, ID2D1PathGeometry* zoomGeo,
	const float oRadii[4], const float zRadii[4])
{
	if (!ctx || !originGeo || !zoomGeo) return;

	// 解析取轮廓凸包（外轮廓切线），复用本帧已建好的两个几何。
	std::vector<HullPoint> outline;
	if (!buildHull(originRect, oRadii, zoomRect, zRadii, outline)) return;

	auto* factory = Ling::D2D::get()->d2dFactory.Get();
	ComPtr<ID2D1PathGeometry> outlineGeo;
	if (FAILED(factory->CreatePathGeometry(outlineGeo.GetAddressOf())) || !outlineGeo) return;
	{
		ComPtr<ID2D1GeometrySink> sink;
		if (FAILED(outlineGeo->Open(sink.GetAddressOf())) || !sink) return;
		sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);
		sink->BeginFigure(outline[0].pt, D2D1_FIGURE_BEGIN_FILLED);
		for (size_t i = 1; i < outline.size(); ++i) sink->AddLine(outline[i].pt);
		sink->EndFigure(D2D1_FIGURE_END_CLOSED);
		sink->Close();
	}

	// 挖掉两个图形自身的内部：渐变只出现在两图形之间的连接处。
	D2D1_RECT_F box{ outline[0].pt.x, outline[0].pt.y, outline[0].pt.x, outline[0].pt.y };
	for (const auto& p : outline) {
		box.left = std::min(box.left, p.pt.x); box.top = std::min(box.top, p.pt.y);
		box.right = std::max(box.right, p.pt.x); box.bottom = std::max(box.bottom, p.pt.y);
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
	auto maskOriginPath = makeOutsideMask(originGeo);
	auto maskZoomPath = makeOutsideMask(zoomGeo);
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

// 直线切线：从凸包里取「一端在来源、一端在镜片」的两条外公切线，
// 只画两条直线，不画渐变带。凸包与渐变模式共用，切换时轮廓不会跳。
void ShapeMagnifier::paintTangentLines(ID2D1DeviceContext* ctx,
	const float oRadii[4], const float zRadii[4])
{
	if (!ctx || !hasOrigin() || !hasZoom()) return;

	std::vector<HullPoint> hull;
	if (buildHull(originRect, oRadii, zoomRect, zRadii, hull)) {
		// 凸包上「来源 ↔ 镜片」的跨界边就是外公切线；采样精度会让切点附近出现
		// 几条很短的相邻跨界边，按中心连线两侧各取最长的一条，保证只画两条干净直线。
		const D2D1_POINT_2F c0{ (originRect.left + originRect.right) * 0.5f,
			(originRect.top + originRect.bottom) * 0.5f };
		const D2D1_POINT_2F c1{ (zoomRect.left + zoomRect.right) * 0.5f,
			(zoomRect.top + zoomRect.bottom) * 0.5f };
		const float dx = c1.x - c0.x, dy = c1.y - c0.y;
		const float dlen = std::hypot(dx, dy);
		const float nx = dlen > 1e-3f ? -dy / dlen : 0.f;
		const float ny = dlen > 1e-3f ? dx / dlen : 1.f;
		const float midX = (c0.x + c1.x) * 0.5f, midY = (c0.y + c1.y) * 0.5f;
		struct Tangent { D2D1_POINT_2F a, b; float len; };
		Tangent best[2]{};
		const int n = (int)hull.size();
		for (int i = 0; i < n; ++i) {
			const HullPoint& a = hull[i];
			const HullPoint& b2 = hull[(i + 1) % n];
			if (a.src == b2.src) continue;
			const float len = std::hypot(b2.pt.x - a.pt.x, b2.pt.y - a.pt.y);
			if (len < 2.f) continue;
			const float side = ((a.pt.x + b2.pt.x) * 0.5f - midX) * nx
				+ ((a.pt.y + b2.pt.y) * 0.5f - midY) * ny;
			int slot = side >= 0.f ? 0 : 1;
			if (len > best[slot].len) best[slot] = { a.pt, b2.pt, len };
		}
		int drawn = 0;
		for (const auto& t : best) {
			if (t.len <= 0.f) continue;
			ctx->DrawLine(t.a, t.b, brushPaint.Get(), std::max(1.f, strokeWidth * 0.75f), strokeStyle.Get());
			++drawn;
		}
		if (drawn > 0) return;
	}
	// 两图形互相包含 / 完全重叠时没有外公切线，退化为边缘直线
	paintEdgeLine(ctx, oRadii, zRadii);
}

// 边缘直线：沿两中心连线方向，从来源轮廓边缘连到镜片轮廓边缘，
// 只画两块之间的空隙，不穿过来源或镜片、不挡住放大画面。
void ShapeMagnifier::paintEdgeLine(ID2D1DeviceContext* ctx,
	const float oRadii[4], const float zRadii[4])
{
	if (!ctx || !hasOrigin() || !hasZoom()) return;
	const D2D1_POINT_2F c0{ (originRect.left + originRect.right) * 0.5f,
		(originRect.top + originRect.bottom) * 0.5f };
	const D2D1_POINT_2F c1{ (zoomRect.left + zoomRect.right) * 0.5f,
		(zoomRect.top + zoomRect.bottom) * 0.5f };
	float dx = c1.x - c0.x, dy = c1.y - c0.y;
	const float d = std::hypot(dx, dy);
	if (d < 1e-3f) return;   // 同心重叠：没有空隙可连
	dx /= d; dy /= d;
	const D2D1_POINT_2F p0 = supportPoint(originRect, oRadii, dx, dy);
	const D2D1_POINT_2F p1 = supportPoint(zoomRect, zRadii, -dx, -dy);
	if ((p1.x - p0.x) * dx + (p1.y - p0.y) * dy < 2.f) return;

	ctx->DrawLine(p0, p1, brushPaint.Get(), std::max(1.f, strokeWidth * 0.75f), strokeStyle.Get());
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
	brushPaint->SetColor(c);

	// 半径只算一次，与 roundedGeo 的 followOriginRadii 同口径，供三种连接复用。
	float oRadii[4]{}, zRadii[4]{};
	if (hasOrigin()) effectiveRadii(originRect, oRadii);
	if (hasOrigin() && hasZoom()) {
		const float om = RoundBox::maxRadius(originRect);
		const float zm = RoundBox::maxRadius(zoomRect);
		for (int i = 0; i < 4; ++i)
			zRadii[i] = om > 0.001f ? oRadii[i] / om * zm : 0.f;
	}

	// 连接画在来源与镜片下面：三种方式双击镜片循环切换。
	if (hasOrigin() && hasZoom()) {
		switch (linkMode_) {
		case LinkMode::Tangents: paintTangentLines(ctx, oRadii, zRadii); break;
		case LinkMode::EdgeLine: paintEdgeLine(ctx, oRadii, zRadii); break;
		default: paintGradientLink(ctx, c, originGeo.Get(), zoomGeo.Get(), oRadii, zRadii); break;
		}
	}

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
		radius_[0], radius_[1], radius_[2], radius_[3], radiusPct_, uniformPct_ ? 1.f : 0.f,
		static_cast<float>(linkMode_) };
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
	if (s.size() >= 15) {
		linkMode_ = static_cast<LinkMode>(std::clamp((int)std::lround(s[14]), 0, 2));
	}
}
