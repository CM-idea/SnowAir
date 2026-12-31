#include "pch.h"
#include "Win/AnnotHost.h"
#include "Tool/ToolSub.h"
#include "Tool/IconCodes.h"
#include "ShapeRect.h"
#include "RoundBox.h"
#include "LinkGeom.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
	constexpr float kPi = 3.14159265358979323846f;

	// 圆角矩形命中：四角按圆弧判定，其余按矩形判定。正方形圆角拉满后即为圆形，
	// 此时包围盒四角不属于形状本体，不应命中选中或擦除。
	bool hitRoundedRect(float x, float y, const D2D1_RECT_F& r, const float rad[4], float pad)
	{
		const float L = r.left - pad, T = r.top - pad, R = r.right + pad, B = r.bottom + pad;
		if (x < L || x > R || y < T || y > B) return false;
		float rr[4];
		for (int i = 0; i < 4; i++) rr[i] = std::max(0.f, rad[i] + pad);
		auto corner = [&](float cx, float cy, float radius) {
			const float dx = x - cx, dy = y - cy;
			return dx * dx + dy * dy <= radius * radius;
		};
		if (rr[0] > 0.f && x < L + rr[0] && y < T + rr[0]) return corner(L + rr[0], T + rr[0], rr[0]);
		if (rr[1] > 0.f && x > R - rr[1] && y < T + rr[1]) return corner(R - rr[1], T + rr[1], rr[1]);
		if (rr[2] > 0.f && x > R - rr[2] && y > B - rr[2]) return corner(R - rr[2], B - rr[2], rr[2]);
		if (rr[3] > 0.f && x < L + rr[3] && y > B - rr[3]) return corner(L + rr[3], B - rr[3], rr[3]);
		return true;
	}
}

ShapeRect::ShapeRect(AnnotHost* win, int kind, int sides) :ShapeBase(win), draggers{
	D2D1::RectF(0,0,0,0),
	D2D1::RectF(0,0,0,0),
	D2D1::RectF(0,0,0,0),
	D2D1::RectF(0,0,0,0),
	D2D1::RectF(0,0,0,0),
	D2D1::RectF(0,0,0,0),
	D2D1::RectF(0,0,0,0),
	D2D1::RectF(0,0,0,0) }
{
	auto toolSub = win->toolSub.get();
	auto d2d = Ling::D2D::get();
	d2d->deviceContext->CreateSolidColorBrush(toolSub->getSelectedColor(), brush.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(toolSub->getSelectedColor(), brushPaint.GetAddressOf());
	opacity = std::clamp(toolSub->rectOpacity, 10, 100) / 100.f;
	strokeWidth = toolSub->getSliderVal();
	kind_ = (kind >= Rect && kind <= Check) ? kind : Rect;
	sides_ = std::clamp(sides, 3, 20);
	isFill = toolSub->isRectFill && !isMarkKind(kind_);
	// 叉号 / 对勾属于「标注」组：虚线 / 圆头都跟着标注组自己的开关
	isDash = (isMarkKind(kind_) ? toolSub->isLineDash : toolSub->isRectDash) && !isFill;
	isRound = toolSub->isLineRound;
	// 圆角按百分比（0–100）存：100 = 该形状能到的最大圆角，跟着形状尺寸走
	radiusPct_ = std::clamp(toolSub->cornerRadius, 0.f, 100.f);
	uniformPct_ = true;
	if (isDash) strokeStyle = makeDashStroke(strokeWidth);
	if (isMarkKind(kind_)) markStrokeStyle = makeMarkStroke(isDash, strokeWidth, isRound);
}

ShapeRect::~ShapeRect()
{
}

void ShapeRect::setSides(int n)
{
	const int v = std::clamp(n, 3, 20);
	if (v == sides_) return;
	sides_ = v;
	win->refresh();
}

void ShapeRect::setCornerRadius(float pct)
{
	const float v = std::clamp(pct, 0.f, 100.f);
	if (std::fabs(v - radiusPct_) < 0.01f && uniformPct_) return;
	radiusPct_ = v;
	uniformPct_ = true;   // 滑条 = 四角统一；圆角点拖过的独立半径让位
	win->refresh();
}

// 二次选中后修改样式时，把当前工具状态重新应用到本形状（所有标注共用同一套逻辑）。
void ShapeRect::applyStyle()
{
	auto* ts = win->toolSub.get();
	if (!ts) return;
	strokeWidth = std::max(1.f, ts->getSliderVal());
	// 叉号 / 对勾是两条线，填充没有意义（填充会把线围成的区域涂掉）
	isFill = ts->isRectFill && !isMarkKind(kind_);
	// 叉号 / 对勾属于「标注」组：虚线 / 圆头都跟着标注组自己的开关
	isDash = (isMarkKind(kind_) ? ts->isLineDash : ts->isRectDash) && !isFill;
	isRound = ts->isLineRound;
	strokeStyle = isDash ? makeDashStroke(strokeWidth) : nullptr;
	if (isMarkKind(kind_)) markStrokeStyle = makeMarkStroke(isDash, strokeWidth, isRound);
	brush->SetColor(ts->getSelectedColor());
	opacity = std::clamp(ts->rectOpacity, 10, 100) / 100.f;
	// 圆角仅在统一百分比模式下跟随；已单独拖动的角不被覆盖。
	if (uniformPct_ && std::fabs(ts->cornerRadius - radiusPct_) >= 0.01f)
		setCornerRadius(ts->cornerRadius);
	win->refresh();
}

// 反向同步：把本形状的属性写回工具状态，供重新打开该标注的工具时展示。
void ShapeRect::syncToolFromShape() const
{
	auto* ts = win->toolSub.get();
	if (!ts) return;
	// 叉号 / 对勾属于「标注」形态：同步标注组的线型与线宽，不是形状/箭头工具的形态
	if (isMarkKind(kind_)) {
		ts->lineKind = (kind_ == Cross) ? ToolSub::LineCross : ToolSub::LineCheck;
		ts->isLineDash = isDash;
		ts->isLineRound = isRound;
		ts->setShapeSliderVal(L"line", strokeWidth);
		return;
	}
	ts->isEllipse = false;
	ts->isRectFill = isFill;
	ts->isRectDash = isDash;
	ts->rectKind = kind_ == Polygon ? ToolSub::PolygonShape
		: (kind_ == Star ? ToolSub::StarShape
			: (kind_ == Diamond ? ToolSub::DiamondShape
				: (kind_ == Custom ? ToolSub::CustomShape : ToolSub::RectShape)));
	ts->cornerRadius = std::clamp(radiusPct_, 0.f, 100.f);
	if (ts->cornerRadius > 0.f) ts->lastCornerRadius = ts->cornerRadius;
	ts->rectOpacity = (int)std::lround(opacity * 100.f);
	if (kind_ == Polygon) ts->polygonSides = sides_;
	else if (kind_ == Star) ts->starPoints = sides_;
	ts->setShapeSliderVal(L"rect", strokeWidth);
}

UINT32 ShapeRect::styleColorValue() const
{
	D2D1_COLOR_F c{};
	if (brush) c = brush->GetColor();
	return ShapeBase::packColor(c);
}

// 百分比 → 矩形的像素半径：100% = 短边的一半（胶囊/椭圆状）
float ShapeRect::pctRadiusPx() const
{
	return std::clamp(radiusPct_, 0.f, 100.f) / 100.f * RoundBox::maxRadius(rect);
}

// 命中实际形状：直接用画出来的几何做"包含点"判定，不再按外接矩形算 ——
// 星形的凹口、圆角多边形被切掉的角，都不会再"点空白也选中"
bool ShapeRect::hitShapeLocal(float lx, float ly, bool includeInterior) const
{
	auto geo = shapeGeo();
	if (!geo) return false;
	const D2D1_POINT_2F p{ lx, ly };
	BOOL inside = FALSE;
	if (includeInterior
		&& SUCCEEDED(geo->FillContainsPoint(p, nullptr, &inside)) && inside)
		return true;
	// 描边骑在轮廓线上：命中带取半个线宽 + 4px
	const float pad = strokeWidth * 0.5f + 4.f * win->dpi;
	inside = FALSE;
	return SUCCEEDED(geo->StrokeContainsPoint(p, pad, nullptr, nullptr, &inside)) && inside;
}

Microsoft::WRL::ComPtr<ID2D1PathGeometry> ShapeRect::buildShape() const
{
	auto factory = Ling::D2D::get()->d2dFactory.Get();
	if (isMarkKind(kind_)) return buildMarkPath();
	if (!hasCornerDots()) return buildPolyPath();
	float rr[4];
	effectiveRadii(rr);
	return RoundBox::build(factory, rect, rr);
}

// 叉号 / 对勾：整体按外接矩形缩放，只描边（不填充），控点仍是四个角
Microsoft::WRL::ComPtr<ID2D1PathGeometry> ShapeRect::buildMarkPath() const
{
	auto factory = Ling::D2D::get()->d2dFactory.Get();
	const float w = rect.right - rect.left;
	const float h = rect.bottom - rect.top;
	if (!factory || w < 1.f || h < 1.f) return nullptr;
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> path;
	if (FAILED(factory->CreatePathGeometry(path.GetAddressOf())) || !path) return nullptr;
	Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
	if (FAILED(path->Open(sink.GetAddressOf())) || !sink) return nullptr;
	sink->SetFillMode(D2D1_FILL_MODE_WINDING);
	auto line = [&](D2D1_POINT_2F a, D2D1_POINT_2F b) {
		sink->BeginFigure(a, D2D1_FIGURE_BEGIN_HOLLOW);
		sink->AddLine(b);
		sink->EndFigure(D2D1_FIGURE_END_OPEN);
		};
	if (kind_ == Cross) {
		// 端点留半个线宽：圆头端点不会被外接框裁掉一半
		const float p = strokeWidth * 0.5f;
		line(D2D1::Point2F(rect.left + p, rect.top + p), D2D1::Point2F(rect.right - p, rect.bottom - p));
		line(D2D1::Point2F(rect.right - p, rect.top + p), D2D1::Point2F(rect.left + p, rect.bottom - p));
	}
	else {
		// 标准勾形：两段夹角严格 90°（两臂各 45°）。
		// 外接框 = 形状框：勾铺满选框（选框紧贴笔画，不再像以前那样框比勾大一圈、左下全空）。
		// 框的宽高比由 markAspect 固定，所以映射到框上仍等比 —— 非等比拖拽不会把 90° 拉歪。
		const float p = strokeWidth * 0.5f;
		// 中心线区域按笔画半径内缩半个线宽：圆头端点 / 圆角连接都画不出选框外
		const float iw = (std::max)(2.f, w - strokeWidth);
		const float ih = (std::max)(2.f, h - strokeWidth);
		const float l = rect.left + p, t = rect.top + p;
		const float t1 = 0.42f;   // 短臂
		const float t2 = 0.95f;   // 长臂
		const D2D1_POINT_2F corner{ l + iw * (t1 / (t1 + t2)), t + ih };
		const D2D1_POINT_2F start{ l, t + ih * (1.f - t1 / t2) };
		const D2D1_POINT_2F end{ l + iw, t };
		sink->BeginFigure(start, D2D1_FIGURE_BEGIN_HOLLOW);
		sink->AddLine(corner);
		sink->AddLine(end);
		sink->EndFigure(D2D1_FIGURE_END_OPEN);
	}
	sink->Close();
	return path;
}

void ShapeRect::effectiveRadii(float out[4]) const
{
	if (!uniformPct_) {
		for (int i = 0; i < 4; i++) out[i] = radius[i];
		return;
	}
	const float rr = pctRadiusPx();
	for (int i = 0; i < 4; i++) out[i] = rr;
}

// 多边形/星形：在内接椭圆上均匀取点；星形外顶点与内顶点交替（内半径 0.45）。
// 圆角 = 每个顶点按百分比倒圆（二次贝塞尔在相邻两条边的切点上过渡）
Microsoft::WRL::ComPtr<ID2D1PathGeometry> ShapeRect::buildPolyGeometry(
	const D2D1_RECT_F& r, int kind, int sides, float radiusPct)
{
	auto factory = Ling::D2D::get()->d2dFactory.Get();
	const float w = r.right - r.left;
	const float h = r.bottom - r.top;
	if (!factory || w < 1.f || h < 1.f) return nullptr;
	const float cx = (r.left + r.right) * 0.5f;
	const float cy = (r.top + r.bottom) * 0.5f;
	const float rx = w * 0.5f, ry = h * 0.5f;
	// 自定义花形：8 个圆瓣沿椭圆均分，瓣间在内缩点相接（二次贝塞尔，控制点在外顶上）
	if (kind == Custom) {
		const int lobes = 8;
		const float kInner = 0.76f;
		const float step = 2.f * kPi / (float)lobes;
		const float t0 = -kPi * 0.5f;
		auto at = [&](float ang, float k) {
			return D2D1::Point2F(cx + std::cos(ang) * rx * k, cy + std::sin(ang) * ry * k);
			};
		Microsoft::WRL::ComPtr<ID2D1PathGeometry> path;
		if (FAILED(factory->CreatePathGeometry(path.GetAddressOf())) || !path) return nullptr;
		Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
		if (FAILED(path->Open(sink.GetAddressOf())) || !sink) return nullptr;
		sink->SetFillMode(D2D1_FILL_MODE_WINDING);
		sink->BeginFigure(at(t0 - step * 0.5f, kInner), D2D1_FIGURE_BEGIN_FILLED);
		for (int i = 0; i < lobes; i++) {
			const float a = t0 + (float)i * step;
			sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
				at(a, 1.f), at(a + step * 0.5f, kInner)));
		}
		sink->EndFigure(D2D1_FIGURE_END_CLOSED);
		sink->Close();
		return path;
	}
	const int n = std::clamp(sides, 3, 20);
	const bool star = kind == Star;
	// 菱形 = 内接椭圆上的四个顶点（上 / 右 / 下 / 左）
	const int count = (kind == Diamond) ? 4 : (star ? n * 2 : n);
	const float inner = 0.45f;
	std::vector<D2D1_POINT_2F> v((size_t)count);
	for (int i = 0; i < count; i++) {
		const float t = -kPi * 0.5f + (float)i * 2.f * kPi / (float)count;   // 顶点朝上
		const float k = (star && (i & 1)) ? inner : 1.f;
		v[(size_t)i] = D2D1_POINT_2F{ cx + std::cos(t) * rx * k, cy + std::sin(t) * ry * k };
	}
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> path;
	if (FAILED(factory->CreatePathGeometry(path.GetAddressOf())) || !path) return nullptr;
	Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
	if (FAILED(path->Open(sink.GetAddressOf())) || !sink) return nullptr;
	sink->SetFillMode(D2D1_FILL_MODE_WINDING);
	const float pct = std::clamp(radiusPct, 0.f, 100.f) / 100.f;   // 100% = 顶点能倒的最大圆角
	// 无圆角 = 纯尖角：直接连顶点（星形的尖必须是尖的，不能走倒角分支）
	if (pct <= 0.f) {
		sink->BeginFigure(v[0], D2D1_FIGURE_BEGIN_FILLED);
		for (int i = 1; i < count; i++) sink->AddLine(v[(size_t)i]);
		sink->EndFigure(D2D1_FIGURE_END_CLOSED);
		sink->Close();
		return path;
	}
	for (int i = 0; i < count; i++) {
		const auto cur = v[(size_t)i];
		const auto prev = v[(size_t)((i + count - 1) % count)];
		const auto next = v[(size_t)((i + 1) % count)];
		const float lenIn = std::hypot(cur.x - prev.x, cur.y - prev.y);
		const float lenOut = std::hypot(next.x - cur.x, next.y - cur.y);
		// 顶点两侧各留 t 的直线段，中间用二次贝塞尔倒圆；t 不超过相邻边的一半
		const float t = pct * 0.45f * std::min(lenIn, lenOut);
		D2D1_POINT_2F p0 = cur, p1 = cur;
		if (lenIn > 1e-3f) {
			p0 = { cur.x + (prev.x - cur.x) / lenIn * t, cur.y + (prev.y - cur.y) / lenIn * t };
		}
		if (lenOut > 1e-3f) {
			p1 = { cur.x + (next.x - cur.x) / lenOut * t, cur.y + (next.y - cur.y) / lenOut * t };
		}
		if (i == 0) sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_FILLED);
		else sink->AddLine(p0);
		// 二次贝塞尔：控制点 = 顶点，终点 = 出边的切点（p1）；写反会变成"拐到顶点再折回来"
		if (t > 0.5f) sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(cur, p1));
		else sink->AddLine(cur);
	}
	sink->EndFigure(D2D1_FIGURE_END_CLOSED);
	sink->Close();
	return path;
}

Microsoft::WRL::ComPtr<ID2D1PathGeometry> ShapeRect::buildPolyPath() const
{
	return buildPolyGeometry(rect, kind_, sides_, radiusPct_);
}

Microsoft::WRL::ComPtr<ID2D1PathGeometry> ShapeRect::shapeGeo() const
{
	unsigned long long key = 1469598103934665603ULL;
	auto mix = [&key](float v) {
		unsigned int bits = 0;
		std::memcpy(&bits, &v, sizeof(bits));
		key ^= (unsigned long long)bits;
		key *= 1099511628211ULL;
	};
	mix(rect.left); mix(rect.top); mix(rect.right); mix(rect.bottom);
	mix((float)kind_); mix((float)sides_); mix(radiusPct_);
	mix(radius[0]); mix(radius[1]); mix(radius[2]); mix(radius[3]);
	mix(uniformPct_ ? 1.f : 0.f); mix(strokeWidth);
	mix(isFill ? 1.f : 0.f); mix(win ? win->dpi : 1.f);
	if (geoKeyValid_ && geoCache_ && key == geoKey_) return geoCache_;
	geoCache_ = buildShape();
	geoKey_ = key;
	geoKeyValid_ = geoCache_ != nullptr;
	return geoCache_;
}

// 控件的包围盒：多边形/星形/菱形/花形按实际路径 + 描边宽度取，而不是整块 rect。
// 否则三角形下方那一大片空白也会被算进选框，选框明显大于看得见的图形。
D2D1_RECT_F ShapeRect::chromeBox() const
{
	if (!tightChrome()) return rect;
	unsigned long long key = 1469598103934665603ULL;
	auto mix = [&key](float v) {
		unsigned int bits = 0;
		std::memcpy(&bits, &v, sizeof(bits));
		key ^= (unsigned long long)bits;
		key *= 1099511628211ULL;
	};
	mix(rect.left); mix(rect.top); mix(rect.right); mix(rect.bottom);
	mix((float)kind_); mix((float)sides_); mix(radiusPct_); mix(strokeWidth);
	if (chromeCache_.right > chromeCache_.left && key == chromeKey_) return chromeCache_;
	chromeCache_ = rect;
	if (auto path = shapeGeo()) {
		D2D1_RECT_F b{};
		const float sw = std::max(strokeWidth, 1.f);
		if (SUCCEEDED(path->GetWidenedBounds(sw, nullptr, nullptr, &b))
			&& b.right > b.left && b.bottom > b.top)
			chromeCache_ = b;
	}
	chromeKey_ = key;
	return chromeCache_;
}

// D2D CUSTOM dash 长度会再乘 strokeWidth，这里按目标像素反算，避免粗线几乎看不出虚线
Microsoft::WRL::ComPtr<ID2D1StrokeStyle> ShapeRect::makeDashStroke(float strokeWidth)
{
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle> style;
	const float sw = std::max(strokeWidth, 1.f);
	float dashes[] = { 10.f / sw, 8.f / sw };
	Ling::D2D::get()->d2dFactory->CreateStrokeStyle(
		D2D1::StrokeStyleProperties(
			D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
			D2D1_LINE_JOIN_MITER, 10.f, D2D1_DASH_STYLE_CUSTOM, 0.f),
		dashes, ARRAYSIZE(dashes), style.GetAddressOf());
	return style;
}

// 叉 / 勾：圆头 + 圆角连接。默认的斜接（miter）在勾的尖角会戳出一根长刺，看着就不像标准勾
Microsoft::WRL::ComPtr<ID2D1StrokeStyle> ShapeRect::makeMarkStroke(bool dashed, float strokeWidth, bool roundCap)
{
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle> style;
	const float sw = std::max(strokeWidth, 1.f);
	float dashes[] = { 10.f / sw, 8.f / sw };
	// 圆头开关同时管端点和连接点：开 = 圆头 + 圆角连接；关 = 平头 + 斜接（勾的 90° 角
	// 用斜接刚好是干净直角，不会像锐角那样戳出长刺）
	const auto cap = roundCap ? D2D1_CAP_STYLE_ROUND : D2D1_CAP_STYLE_FLAT;
	const auto join = roundCap ? D2D1_LINE_JOIN_ROUND : D2D1_LINE_JOIN_MITER;
	Ling::D2D::get()->d2dFactory->CreateStrokeStyle(
		D2D1::StrokeStyleProperties(cap, cap, cap, join, 4.f,
			dashed ? D2D1_DASH_STYLE_CUSTOM : D2D1_DASH_STYLE_SOLID, 0.f),
		dashed ? dashes : nullptr, dashed ? ARRAYSIZE(dashes) : 0, style.GetAddressOf());
	return style;
}

D2D1_POINT_2F ShapeRect::center() const
{
	return ShapeBase::boxCenter(rect);
}

void ShapeRect::toLocal(float x, float y, float& lx, float& ly) const
{
	ShapeBase::boxToLocal(rect, angle, x, y, lx, ly);
}

void ShapeRect::withRotation(ID2D1DeviceContext* ctx, const std::function<void()>& draw)
{
	ShapeBase::withBoxRotation(ctx, rect, angle, draw);
}

// —— 连线（矩形这一侧）——
// 点转回局部坐标后判"在不在框里"：没填充的矩形内部也算"落在形状里"，
// 这样从形状里起笔就能连上（用户要的手感）
bool ShapeRect::hitLinkBody(const float x, const float y) const
{
	float lx = 0.f, ly = 0.f;
	toLocal(x, y, lx, ly);
	if (kind_ != Rect) return hitShapeLocal(lx, ly, true);
	// 可见的**描边**也算落在形状上：描边骑在边缘线上，外半圈在几何之外，
	// 不补这点容差，贴着描边起笔就联不上。容差 = 描边半宽 + 1px。
	const float pad = strokeWidth * 0.5f + 1.f;
	const D2D1_RECT_F r{ rect.left - pad, rect.top - pad, rect.right + pad, rect.bottom + pad };
	return LinkGeom::insideRect(r, lx, ly);
}

D2D1_POINT_2F ShapeRect::linkCenter() const
{
	return center();
}

// 局部方向角 → 矩形边缘交点（四角圆角要贴着圆弧收），再转回世界坐标
bool ShapeRect::linkEdgePoint(const float localAngle, D2D1_POINT_2F& out) const
{
	if (isMarkKind(kind_)) return false;
	const float hw = (rect.right - rect.left) * 0.5f;
	const float hh = (rect.bottom - rect.top) * 0.5f;
	if (hw < 0.5f || hh < 0.5f) return false;
	if (kind_ == Rect) {
		D2D1_POINT_2F local{};
		if (!LinkGeom::edgeOnRect(hw, hh, radius, localAngle, local)) return false;
		out = LinkGeom::rotateAbout(center(), local, angle);
		return true;
	}
	// 多边形 / 星形 / 菱形 / 花形：连线控点必须落在实际画出来的轮廓上，
	// 不能落在外接矩形边上（那会跑到形状外面的空白里）。
	// 在局部坐标系里从中心沿射线二分，找 FillContainsPoint 的边界点。
	const float ux = std::cos(localAngle), uy = std::sin(localAngle);
	float maxT = FLT_MAX;
	if (std::fabs(ux) > 1e-6f) maxT = (std::min)(maxT, hw / std::fabs(ux));
	if (std::fabs(uy) > 1e-6f) maxT = (std::min)(maxT, hh / std::fabs(uy));
	if (maxT == FLT_MAX || maxT <= 0.f) return false;
	const D2D1_POINT_2F c = center();
	float lo = 0.f, hi = maxT;
	// 用 FillContainsPoint（纯轮廓内部）判断，不能用 hitShapeLocal —— 后者把描边命中容差
	// 也算进去，会把边界往外推半个线宽 + 4px，控点和箭头就悬在描边外侧了。
	auto geo = shapeGeo();
	if (!geo) return false;
	for (int i = 0; i < 18; ++i) {
		const float mid = (lo + hi) * 0.5f;
		BOOL inside = FALSE;
		if (SUCCEEDED(geo->FillContainsPoint(D2D1::Point2F(c.x + ux * mid, c.y + uy * mid), nullptr, &inside))
			&& inside)
			lo = mid;
		else
			hi = mid;
	}
	if (lo <= 0.5f) return false;
	out = LinkGeom::rotateAbout(c, D2D1_POINT_2F{ ux * lo, uy * lo }, angle);
	return true;
}

void ShapeRect::updateDraggers()
{
	ShapeBase::layoutBoxDraggers(draggers, selectionRect(rect), draggerSize * 0.5f);
}

void ShapeRect::paint(ID2D1DeviceContext* ctx)
{
	withRotation(ctx, [&] {
		// 四角可不同圆角，走自建路径（D2D 的 RoundedRect 只支持统一半径）
		auto geo = shapeGeo();
		if (!geo) return;
		auto c = brush->GetColor();
		c.a *= opacity;
		brushPaint->SetColor(c);
		if (isFill) ctx->FillGeometry(geo.Get(), brushPaint.Get());
		else if (isMarkKind(kind_))
			ctx->DrawGeometry(geo.Get(), brushPaint.Get(), strokeWidth, markStrokeStyle.Get());
		else ctx->DrawGeometry(geo.Get(), brushPaint.Get(), strokeWidth, strokeStyle.Get());
	});
}

void ShapeRect::paintDragger(ID2D1DeviceContext* ctx)
{
	// 选框 + 四角 + 圆角点；旋转改为「角外一圈悬停」，不再有独立旋转柄
	withRotation(ctx, [&] {
		// 多边形/星形等按实际描边包围盒画，选框贴着看得见的轮廓
		const auto box = chromeBox();
		const auto sel = selectionRect(box);
		ctx->DrawRectangle(sel, brushHandleBorder.Get(), win->dpi, selectionStroke());
		const D2D1_POINT_2F corners[4]{
			{ sel.left, sel.top }, { sel.right, sel.top },
			{ sel.right, sel.bottom }, { sel.left, sel.bottom }
		};
		for (const auto& p : corners) paintHandle(ctx, D2D1::RectF(p.x, p.y, p.x, p.y));
		// 圆角点：四角内侧各一个（只有矩形有圆角）
		if (hasCornerDots()) {
			const float inset = 14.f * win->dpi;
			static const int dotCorners[4]{ 0, 2, 4, 6 };
			for (int i = 10; i <= 13; i++) {
				const bool active = (dotCorner == dotCorners[i - 10]);
				paintCornerDot(ctx, cornerDotPos(i, rect, inset), active);
			}
		}
	});
}

std::vector<float> ShapeRect::editSnapshot() const
{
	return { rect.left, rect.top, rect.right, rect.bottom, angle,
		radius[0], radius[1], radius[2], radius[3], radiusPct_, uniformPct_ ? 1.f : 0.f };
}

void ShapeRect::applyEditSnapshot(const std::vector<float>& s)
{
	if (s.size() < 11) return;
	rect = D2D1::RectF(s[0], s[1], s[2], s[3]);
	angle = s[4];
	radius[0] = s[5];
	radius[1] = s[6];
	radius[2] = s[7];
	radius[3] = s[8];
	radiusPct_ = s[9];
	uniformPct_ = s[10] > 0.5f;
	updateDraggers();
}

bool ShapeRect::translateBy(float dx, float dy)
{
	rect = offsetRect(rect, dx, dy);
	updateDraggers();
	return true;
}

D2D1_RECT_F ShapeRect::bounds() const
{
	// 多边形/星形等的控件盒是"实际描边包围盒"，本身已含描边宽度，不再额外加半个描边
	const bool tight = tightChrome();
	const auto r = rotatedBounds(tight ? chromeBox() : rect, angle);
	const float pad = (tight ? 0.f : strokeWidth * 0.5f) + 2.f * win->dpi;
	return D2D1::RectF(r.left - pad, r.top - pad, r.right + pad, r.bottom + pad);
}

bool ShapeRect::rotateBy(float pivotX, float pivotY, float deltaRad)
{
	const auto c = center();
	const auto nc = rotatePoint(c.x, c.y, pivotX, pivotY, deltaRad);
	const float hw = (rect.right - rect.left) * 0.5f;
	const float hh = (rect.bottom - rect.top) * 0.5f;
	rect = D2D1::RectF(nc.x - hw, nc.y - hh, nc.x + hw, nc.y + hh);
	angle += deltaRad;
	updateDraggers();
	return true;
}

bool ShapeRect::scaleBy(float pivotX, float pivotY, float angleRad, float sx, float sy)
{
	const auto c = center();
	const auto nc = scalePoint(c.x, c.y, pivotX, pivotY, angleRad, sx, sy);
	float lsx = 1.f, lsy = 1.f;
	localScaleFor(angle, angleRad, sx, sy, lsx, lsy);
	// 叉 / 勾：两轴用同一个缩放系数，组合缩放（非等比）也不会把 90° 角拉歪
	if (isMarkKind(kind_)) lsx = lsy = (lsx + lsy) * 0.5f;
	const float w = std::max(2.f, (rect.right - rect.left) * lsx);
	const float h = std::max(2.f, (rect.bottom - rect.top) * lsy);
	rect = D2D1::RectF(nc.x - w * 0.5f, nc.y - h * 0.5f, nc.x + w * 0.5f, nc.y + h * 0.5f);
	updateDraggers();
	return true;
}

void ShapeRect::mouseDrag(const float x, const float y)
{
	// 叉 / 勾：按下后先保留固定大小，真正拖出 3px 才开始按框定义大小
	if (markPress_) {
		const float jitter = 3.f * win->dpi;
		if (!markSized_ && (std::abs(x - markPressX_) > jitter || std::abs(y - markPressY_) > jitter))
			markSized_ = true;
		if (markSized_) {
			// 按天然比例铺开：勾恒为 90°、选框恒贴着笔画，不会被拖扁
			const float aspect = markAspect(kind_);
			const float dw = std::abs(x - markPressX_);
			const float dh = std::abs(y - markPressY_);
			const float bw = std::max(dw, dh * aspect);
			const float bh = bw / aspect;
			const float left = (x >= markPressX_) ? markPressX_ : markPressX_ - bw;
			const float top = (y >= markPressY_) ? markPressY_ : markPressY_ - bh;
			rect = D2D1::RectF(left, top, left + bw, top + bh);
			updateDraggers();
			win->refresh();
		}
		return;
	}
	if (hoverDraggerIndex >= 10 && hoverDraggerIndex <= 13) {
		// 圆角点：向内拖 = 加大圆角。位移先转回局部坐标，再投影到"指向框内"的对角线方向。
		float dx = x - dotPressX, dy = y - dotPressY;
		if (std::fabs(angle) > 1e-6f) {
			const float ca = std::cos(-angle), sa = std::sin(-angle);
			const float nx = dx * ca - dy * sa, ny = dx * sa + dy * ca;
			dx = nx; dy = ny;
		}
		const int slot = dotSlot(hoverDraggerIndex);
		const float sx = (slot == 0 || slot == 3) ? 1.f : -1.f;
		const float sy = (slot == 0 || slot == 1) ? 1.f : -1.f;
		const float inward = (dx * sx + dy * sy) * 0.70710678f;
		const float maxR = RoundBox::maxRadius(rect);
		if (dotDragAll) {
			// 未选中该点 → 四角一起调（以四角最大值为基准，通常四角相等）
			float base = 0.f;
			for (float r : dotStart) base = std::max(base, r);
			const float v = std::clamp(base + inward, 0.f, maxR);
			for (auto& r : radius) r = v;
		}
		else {
			// 已单击选中该点 → 只调这一个角；上限按"其余三角固定"算，可以到整条短边
			const float maxOne = RoundBox::maxRadiusFor(rect, dotStart, slot);
			radius[slot] = std::clamp(dotStart[slot] + inward, 0.f, maxOne);
		}
		// 圆角是"这个标注自己的"属性：不回写工具，新标注仍按默认/属性栏设置
		win->refresh();
		return;
	}
	if (hoverDraggerIndex == 9) {
		// 角外一圈拖动 = 旋转：按增量转，按下时形状不会突然跳角；Shift 吸附到 8 个朝向
		const auto c = center();
		float next = rotateStartAngle + (std::atan2(y - c.y, x - c.x) - rotateStartAtan);
		if (GetKeyState(VK_SHIFT) & 0x8000) next = snapRotation8(next);
		angle = next;
		updateDraggers();
		return;
	}
	if (hoverDraggerIndex == 8) {
		const float w = rect.right - rect.left;
		const float h = rect.bottom - rect.top;
		rect.left = x - pressX;
		rect.top = y - pressY;
		rect.right = rect.left + w;
		rect.bottom = rect.top + h;
		updateDraggers();
		return;
	}
	// 缩放：固定对边（角=对角，边=对边中点），Shift 等比；
	// 叉 / 勾恒定等比 —— 天然比例是 90° 角成立的前提，任何柄拖出来都不拉歪
	const auto vis = dragScale(x, y, isMarkKind(kind_) || (GetKeyState(VK_SHIFT) & 0x8000) != 0);
	if (scaleCreating || !tightChrome()) {
		// 新建 / 矩形：视觉盒就是 rect 本身
		rect = vis;
	}
	else {
		// 多边形/星形：拖的是"实际描边包围盒"，按同一比例把逻辑矩形映射过去
		const auto& ref = scaleRefBox_;
		const auto& r0 = scaleRefRect_;
		const float sx = (vis.right - vis.left) / std::max(1.f, ref.right - ref.left);
		const float sy = (vis.bottom - vis.top) / std::max(1.f, ref.bottom - ref.top);
		rect = D2D1::RectF(
			vis.left + (r0.left - ref.left) * sx, vis.top + (r0.top - ref.top) * sy,
			vis.left + (r0.right - ref.left) * sx, vis.top + (r0.bottom - ref.top) * sy);
	}
	updateDraggers();
}

void ShapeRect::mouseDown(const float x, const float y)
{
	// 叉 / 勾：单击以按点为心落一个默认大小的标记；按住拖则按天然比例自定义大小
	if (isMarkKind(kind_) && hoverDraggerIndex == -1) {
		if (rect.right - rect.left < 1.f || rect.bottom - rect.top < 1.f) {
			// 新建（还没有几何）：默认 48 高、按天然比例取宽
			const float half = 24.f * win->dpi;
			const float hw = half * markAspect(kind_);
			rect = D2D1::RectF(x - hw, y - half, x + hw, y + half);
			markPress_ = true;
			markSized_ = false;
			markPressX_ = x;
			markPressY_ = y;
			pressX = x - rect.left;
			pressY = y - rect.top;
			updateDraggers();
			win->refresh();
			return;
		}
		// 已存在的叉 / 勾：点在框内空白处 = 整体移动（不再重置成默认尺寸）
		pressX = x - rect.left;
		pressY = y - rect.top;
		hoverDraggerIndex = 8;
		return;
	}
	if (hoverDraggerIndex == -1) {
		beginScale(rect, angle, -1, x, y);   // 新建：按下点就是固定角
		hoverDraggerIndex = 4;
		return;
	}
	if (hoverDraggerIndex == 9) {
		const auto c = center();
		rotateStartAngle = angle;
		rotateStartAtan = std::atan2(y - c.y, x - c.x);
		return;
	}
	if (hoverDraggerIndex >= 10 && hoverDraggerIndex <= 13) {
		// 按下本身不改变选中态：本次是"整体调"还是"单角调"，看该点此前是否已被单击选中
		dotPressIndex = hoverDraggerIndex;
		dotDragAll = (dotCorner != cornerFromDotSlot(dotSlot(hoverDraggerIndex)));
		// 之前是"百分比统一圆角"的话，先把当前值落成像素，拖起来才不会从 0 跳
		if (uniformPct_) {
			const float rr = pctRadiusPx();
			for (auto& r : radius) r = rr;
			uniformPct_ = false;
		}
		for (int i = 0; i < 4; i++) dotStart[i] = radius[i];
		dotPressX = x;
		dotPressY = y;
		return;
	}
	if (hoverDraggerIndex == 8) {
		pressX = x - rect.left;
		pressY = y - rect.top;
		return;
	}
	// 缩放柄画在视觉盒（真实描边包围盒）上：以它为参照拖，再把比例映射回 rect
	scaleRefBox_ = chromeBox();
	scaleRefRect_ = rect;
	beginScale(scaleRefBox_, angle, hoverDraggerIndex, x, y);
}

void ShapeRect::mouseUp(const float x, const float y)
{
	// 叉 / 勾：落定（单击 = 固定大小，拖选 = 拖出的大小）
	if (markPress_) {
		markPress_ = false;
		markSized_ = false;
		updateDraggers();
		win->refresh();
		return;
	}
	// 圆角点上"单击不拖" = 选中/取消选中这个角；拖动（真的改了圆角）不动选中态
	if (dotPressIndex >= 10 && dotPressIndex <= 13) {
		if (std::hypot(x - dotPressX, y - dotPressY) < 3.f * win->dpi) {
			const int corner = cornerFromDotSlot(dotSlot(dotPressIndex));
			dotCorner = (dotCorner == corner) ? -1 : corner;
			win->refresh();
		}
		dotPressIndex = -1;
	}
	updateDraggers();
}

void ShapeRect::mouseMove(const float x, const float y)
{
	hoverDraggerIndex = -1;
	if (!isSelected()) dotCorner = -1; // 取消选中后，圆角点回到"整体调整"态
	float lx, ly;
	toLocal(x, y, lx, ly);
	// 圆角点最优先（它在四角内侧，不能被角缩放/框内移动抢走）
	if (isSelected() && hasCornerDots()) {
		const int dot = hitCornerDot(lx, ly, rect);
		if (dot >= 0) {
			hoverDraggerIndex = dot;
			return;
		}
	}
	// 命中顺序：角/边控点优先，旋转环只吃控点以外的近角区域。否则鼠标落在角柄外半圈
	// 会被判成旋转，缩放很容易误触发。
	const float band = std::max(8.f * win->dpi, strokeWidth * 0.5f + 4.f * win->dpi);
	float eff[4];
	effectiveRadii(eff);
	// 多边形/星形等的控件贴在真实描边上：命中与绘制用同一个盒子
	const auto box = chromeBox();
	// 未选中时，命中范围跟随实际形状：圆角切掉角部，拉满为圆形时包围盒四角不响应。
	if (kind_ == Rect && !isSelected() && !hitRoundedRect(lx, ly, rect, eff, band)) return;
	const int edge = hitBoxEdgeOrCorner(lx, ly, box, band);
	if (edge >= 0) {
		hoverDraggerIndex = edge;
		return;
	}
	const int rotCorner = isSelected() ? hitRotateRing(lx, ly, box) : -1;
	if (rotCorner >= 0) {
		hoverDraggerIndex = 9;
		rotateCorner = rotCorner;
		return;
	}
	if (kind_ != Rect) {
		// 多边形/星形：按实际轮廓判 —— 描边附近一定命中；填充或已选中时内部也能拖
		if (hitShapeLocal(lx, ly, isFill || isSelected())) hoverDraggerIndex = 8;
		return;
	}
	const float half = strokeWidth * 0.5f + 4.f * win->dpi;
	const bool inOuter = hitRoundedRect(lx, ly, rect, eff, half);
	if (!inOuter) return;
	// 填充：整块可点；描边：未选中只靠上面的边命中，选中后中空也可拖
	if (isFill || isSelected())
		hoverDraggerIndex = 8;
}

void ShapeRect::mouseWheel(const float x, const float y, const short delta)
{
	if (isFill && hasCornerDots()) {
		// 滚轮 = 整体调整（四角一起），与圆角点的"整体拖动"一致
		if (uniformPct_) {
			const float next = std::clamp(radiusPct_ + (delta < 0 ? -5.f : 5.f), 0.f, 100.f);
			if (next == radiusPct_) return;
			radiusPct_ = next;
			win->refresh();
			return;
		}
		float mx = 0.f;
		for (float r : radius) mx = std::max(mx, r);
		if (mx <= 0.f) return;
		const float step = win->dpi;
		const float next = std::clamp(mx + (delta < 0 ? -step : step), win->dpi, 100.f * win->dpi);
		if (next == mx) return;
		for (auto& r : radius) r = next;
		// 同上：滚轮也是只改这个标注
		win->refresh();
		return;
	}
	auto next = strokeWidth + (delta < 0 ? -win->dpi : win->dpi);
	auto applied = win->toolSub->setShapeSliderVal(L"rect", next);
	if (applied == strokeWidth) return;
	strokeWidth = applied;
	if (isDash) strokeStyle = makeDashStroke(strokeWidth);
	win->refresh();
}

void ShapeRect::setCursor()
{
	if (applyUnselectedHoverCursor()) return;
	if (hoverDraggerIndex == 9) {
		// 旋转拖动中固定用 0° 字形光标：按当前角度现造光标每 15° 卡一下，手感像齿轮
		setRotateCursor(rotateCorner, win->annotDraggingNow() ? 0.f : angle);
	}
	else if (hoverDraggerIndex == 0 || hoverDraggerIndex == 4) {
		SetCursor(LoadCursor(nullptr, IDC_SIZENWSE));
	}
	else if (hoverDraggerIndex == 1 || hoverDraggerIndex == 5) {
		SetCursor(LoadCursor(nullptr, IDC_SIZENS));
	}
	else if (hoverDraggerIndex == 2 || hoverDraggerIndex == 6) {
		SetCursor(LoadCursor(nullptr, IDC_SIZENESW));
	}
	else if (hoverDraggerIndex == 3 || hoverDraggerIndex == 7) {
		SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
	}
	else if (hoverDraggerIndex == 8) {
		SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
	}
	else {
		SetCursor(LoadCursor(nullptr, IDC_ARROW));
	}
}

bool ShapeRect::hitErase(const float x, const float y)
{
	float lx, ly;
	toLocal(x, y, lx, ly);
	if (kind_ != Rect) {
		// 擦除：描边 / 填充内部都算，空的地方（星形凹口、圆角切掉处）不算
		return hitShapeLocal(lx, ly, isFill);
	}
	const float half = strokeWidth * 0.5f + win->dpi;
	float eff[4];
	effectiveRadii(eff);
	return hitRoundedRect(lx, ly, rect, eff, half);
}
