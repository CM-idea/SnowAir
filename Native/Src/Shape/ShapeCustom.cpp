#include "pch.h"
#include "Win/AnnotHost.h"
#include "Tool/ToolSub.h"
#include "ShapeCustom.h"
#include "ShapeRect.h"
#include <algorithm>
#include <cmath>

ShapeCustom::ShapeCustom(AnnotHost* win) : ShapeBase(win)
{
	poly.pen = true;   // 本形状只有钢笔锚点，没有拖框那一套
	initBrushes();
	applyStyle();
}

ShapeCustom::~ShapeCustom()
{
}

void ShapeCustom::initBrushes()
{
	auto d2d = Ling::D2D::get();
	const auto c = (win && win->toolSub) ? win->toolSub->getSelectedColor() : D2D1::ColorF(1.f, 1.f, 1.f, 1.f);
	d2d->deviceContext->CreateSolidColorBrush(c, brush.ReleaseAndGetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(c, brushPaint.ReleaseAndGetAddressOf());
}

std::unique_ptr<ShapeBase> ShapeCustom::clone(AnnotHost* host) const
{
	auto p = std::make_unique<ShapeCustom>(*this);
	p->win = host;
	p->isUndo = false;
	p->brush.Reset();
	p->brushPaint.Reset();
	p->path.Reset();
	p->initBrushes();
	p->rebuild();
	return p;
}

// 路径重建：沿用箭头钢笔那套曲率连续求解（ArrowPolyState::penSegments），
// 只做两处调整：
//  · 闭环时把起点作为"收口点"交给求解器（起点仍只算一个锚点，不追加重复锚点）；
//  · 求解不按直线段切分行程 —— 曲线段的手柄只由锚点位置决定，某一段改成直角
//    只影响它自己，不会把相邻两段之外的曲率带偏。
void ShapeCustom::rebuild()
{
	path.Reset();
	strokeBox_ = localBox();   // 兜底：路径没建起来时退回锚点盒
	if (poly.pts.size() < 2) return;
	auto factory = Ling::D2D::get()->d2dFactory.Get();
	if (!factory) return;

	// 拖动锚点时暂时不画"即将绘出的一段"（预览段）：用户这时是要拖之前的锚点，
	// 预览线跟着指针甩过去只会干扰判断。已画出的线照常显示，抬手后预览自然恢复。
	const int n = (int)poly.pts.size();

	// 预览点已经吸附回起点：按闭环预览
	const bool previewOnStart = poly.penPreview && n >= 3
		&& std::hypot(poly.penPreviewPt.x - poly.pts[0].x, poly.penPreviewPt.y - poly.pts[0].y) <= 2.f;
	const bool ring = (closed_ || previewOnStart) && n >= 3;

	// 求解副本：点列与预览保持现状，直线标记全部清空（不让它切分行程）
	// 预览段的直线标记也要清：它一旦参与求解，penSegments 会把预览段当成行程边界，
	// 把整条行程的端部切线锁成「最后一个锚点 → 指针」的方向 —— 双击/Shift 之后
	// 已画出的段会跟着指针变形，落点提交时又清掉标记变回去，观感就是"抖一下再弹回"。
	// 直线只在作画时生效（下面的 segStraightAt），不参与切线求解。
	ArrowPolyState solve = poly;
	solve.penStraight.clear();
	solve.penPreviewStraight = false;
	solve.penCacheValid = false;
	std::vector<ArrowPolyState::PenSeg> segs;
	if (ring) {
		solve.penPreview = false;
		segs = solve.penSegmentsRing();
	}
	else {
		if (penDragAnchor_ >= 0) solve.penPreview = false;   // 拖锚点时不并入预览点
		segs = solve.penSegments();
	}
	if (segs.empty()) return;

	const int segCount = (int)segs.size();
	const bool hasPreviewSeg = !ring && segCount > n - 1;   // 预览点真的并进了点列
	// 第 seg 段是否走直线：闭环末段看收口段的标记，预览末段看预览的直线标记
	auto segStraightAt = [&](int seg) -> bool {
		if (seg < 0 || seg >= segCount) return false;
		if (ring && seg == segCount - 1) return closed_ ? closedSegStraight_ : poly.penPreviewStraight;
		if (hasPreviewSeg && seg == segCount - 1) return poly.penPreviewStraight;
		return seg < (int)poly.penStraight.size() && poly.penStraight[(size_t)seg];
	};

	Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
	if (FAILED(factory->CreatePathGeometry(path.ReleaseAndGetAddressOf())) || !path) return;
	if (FAILED(path->Open(sink.GetAddressOf())) || !sink) { path.Reset(); return; }
	sink->SetFillMode(D2D1_FILL_MODE_WINDING);
	sink->BeginFigure(segs.front().p0, D2D1_FIGURE_BEGIN_FILLED);
	// 逐段收一下控制点：把两个手柄在"弦方向"上的投影夹进 [0, 弦长]。
	// 投影跑到起点后面 / 越过终点时，这段就会回勾成一根小毛刺；
	// 只沿弦方向把控制点推回边界，手柄的方向和侧向凸起都保留，
	// 所以正常曲线完全不变，也不会像"改直线"那样把形状画直。
	for (int i = 0; i < segCount; ++i) {
		const auto& sg = segs[(size_t)i];
		bool straight = sg.line || segStraightAt(i);
		const float cx = sg.p1.x - sg.p0.x, cy = sg.p1.y - sg.p0.y;
		const float chord = std::hypot(cx, cy);
		if (!straight && (chord < 1.5f
			|| !std::isfinite(sg.c1.x) || !std::isfinite(sg.c1.y)
			|| !std::isfinite(sg.c2.x) || !std::isfinite(sg.c2.y)))
			straight = true;
		if (straight) {
			sink->AddLine(sg.p1);
			continue;
		}
		const float ux = cx / chord, uy = cy / chord;
		D2D1_POINT_2F c1 = sg.c1, c2 = sg.c2;
		const float p1 = (c1.x - sg.p0.x) * ux + (c1.y - sg.p0.y) * uy;
		const float p2 = (c2.x - sg.p0.x) * ux + (c2.y - sg.p0.y) * uy;
		const float n1 = std::clamp(p1, 0.f, chord) - p1;
		const float n2 = std::clamp(p2, 0.f, chord) - p2;
		c1 = D2D1::Point2F(c1.x + ux * n1, c1.y + uy * n1);
		c2 = D2D1::Point2F(c2.x + ux * n2, c2.y + uy * n2);
		sink->AddBezier(D2D1::BezierSegment(c1, c2, sg.p1));
	}
	sink->EndFigure(ring ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
	sink->Close();
	updateStrokeBox();
}

void ShapeCustom::updateStrokeBox()
{
	strokeBox_ = localBox();
	if (!path) return;
	D2D1_RECT_F b{};
	const float sw = std::max(strokeWidth, 1.f);
	// 用实际描边样式（圆头圆角）取包围盒，选框才和画出来的轮廓一致
	if (SUCCEEDED(path->GetWidenedBounds(sw, strokeStyle.Get(), nullptr, &b))
		&& b.right > b.left && b.bottom > b.top)
		strokeBox_ = b;
}

void ShapeCustom::ensureStroke()
{
	// 端点/连接都用圆头：默认的平头 + 斜接（miter）在粗线时，端头是方角、急转处
	// 还会甩出长尖刺，而且尺寸随线宽线性放大 —— 细线看不出、越粗越像"毛刺"。
	// 圆头圆角在粗细变化下都是圆的，不会随线宽冒出尖角。
	strokeStyle.Reset();
	auto factory = Ling::D2D::get()->d2dFactory.Get();
	if (!factory || strokeWidth <= 0.f) return;
	const float sw = std::max(strokeWidth, 1.f);
	float dashes[] = { 10.f / sw, 8.f / sw };   // D2D 的虚线长度会再乘线宽，这里按像素反算
	D2D1_STROKE_STYLE_PROPERTIES props(
		D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
		D2D1_LINE_JOIN_ROUND, 2.f,
		isDash ? D2D1_DASH_STYLE_CUSTOM : D2D1_DASH_STYLE_SOLID, 0.f);
	factory->CreateStrokeStyle(props, isDash ? dashes : nullptr,
		isDash ? (UINT32)ARRAYSIZE(dashes) : 0, strokeStyle.GetAddressOf());
}

D2D1_RECT_F ShapeCustom::localBox() const
{
	if (poly.pts.empty()) return D2D1::RectF(0.f, 0.f, -1.f, -1.f);
	float l = poly.pts.front().x, r = l, t = poly.pts.front().y, b = t;
	for (const auto& p : poly.pts) {
		l = std::min(l, p.x); r = std::max(r, p.x);
		t = std::min(t, p.y); b = std::max(b, p.y);
	}
	return D2D1::RectF(l, t, r, b);
}

void ShapeCustom::toLocal(float x, float y, float& lx, float& ly) const
{
	boxToLocal(localBox(), boxAngle_, x, y, lx, ly);
}

void ShapeCustom::bakeRotation()
{
	if (std::fabs(boxAngle_) < 1e-6f) return;
	const auto c = boxCenter(localBox());
	for (auto& p : poly.pts) p = rotatePoint(p.x, p.y, c.x, c.y, boxAngle_);
	boxAngle_ = 0.f;
}

void ShapeCustom::paint(ID2D1DeviceContext* ctx)
{
	if (!brushPaint) return;
	if (poly.pts.size() >= 2) {
		if (!path) rebuild();
		if (path) {
			auto c = (brush ? brush->GetColor() : D2D1::ColorF(1.f, 1.f, 1.f, 1.f));
			c.a *= opacity;
			brushPaint->SetColor(c);
			// 与矩形同一套：几何按未旋转坐标存，整体绕选框中心转 boxAngle_
			withBoxRotation(ctx, localBox(), boxAngle_, [&] {
				// 填充：开放路径按 D2D 规则隐式闭合，所以留缺口也能正常填
				if (isFill && !penActive_) ctx->FillGeometry(path.Get(), brushPaint.Get());
				if (strokeWidth > 0.f)
					ctx->DrawGeometry(path.Get(), brushPaint.Get(), strokeWidth, strokeStyle.Get());
				});
		}
	}
	// 点按过程中实时显示锚点（收笔前没有选中态，拿不到 paintDragger）。
	// 只有一个锚点时 paintArrowPolyHandles 会直接跳过，这里单独把首点画出来，
	// 否则第一次落点看不见任何反馈。
	if (penActive_ && !poly.pts.empty()) {
		withBoxRotation(ctx, localBox(), boxAngle_, [&] { paintPenAnchors(ctx, true); });
	}
}

// 锚点手柄：两个点以上交给共用的曲线锚点绘制；只有一个点时单独画一个，
// 否则首个落点没有任何视觉反馈（paint 与 paintDragger 共用）。
void ShapeCustom::paintPenAnchors(ID2D1DeviceContext* ctx, bool dragging)
{
	if (poly.pts.empty()) return;
	if (poly.pts.size() >= 2)
		paintArrowPolyHandles(ctx, poly, win->dpi, brushHandleFill.Get(), brushHandleBorder.Get(),
			brushHandleShadow.Get(), dragging, false);
	else {
		const auto p = poly.pts.front();
		paintHandle(ctx, D2D1::RectF(p.x, p.y, p.x, p.y));
	}
}

void ShapeCustom::paintDragger(ID2D1DeviceContext* ctx)
{
	if (poly.pts.empty()) return;
	// 控件跟着选框角度一起转（与矩形同一套 withRotation 手法）
	withBoxRotation(ctx, localBox(), boxAngle_, [&] {
		// 锚点模式与选框模式互斥：两种控件同时出现时，锚点和选框角柄长得一样，
		// 分不清哪个能拖锚点、哪个是缩放 —— 所以按模式只画其中一套。
		if (win->anchorModeActive()) {
			// 锚点模式：只画锚点与框选框
			paintPenAnchors(ctx, dragAnchor_ >= 0);
			if (!selAnchors_.empty()) {
				Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> focus;
				ctx->CreateSolidColorBrush(D2D1::ColorF(0.18f, 0.62f, 1.f, 1.f), focus.GetAddressOf());
				if (focus) {
					for (int i : selAnchors_) {
						if (i < 0 || i >= (int)poly.pts.size()) continue;
						ctx->DrawEllipse(D2D1::Ellipse(poly.pts[(size_t)i], 7.f * win->dpi, 7.f * win->dpi),
							focus.Get(), 2.f * win->dpi);
					}
				}
			}
			if (anchorMarquee_) {
				const auto r = marqueeRect();
				ctx->DrawRectangle(r, brushHandleBorder.Get(), win->dpi, selectionStroke());
			}
			return;
		}
		// 默认模式：选框 + 四角缩放柄（可整体拖移 / 缩放 / 旋转），不显示锚点。
		// 盒子取实际描边包围盒：曲线会鼓出锚点盒，描边还有半个线宽
		const auto sel = selectionRect(strokeBox());
		ctx->DrawRectangle(sel, brushHandleBorder.Get(), win->dpi, selectionStroke());
		static const int corners[] = { 0, 2, 4, 6 };
		for (int i : corners) {
			D2D1_POINT_2F p{ sel.left, sel.top };
			if (i == 2) p = D2D1::Point2F(sel.right, sel.top);
			else if (i == 4) p = D2D1::Point2F(sel.right, sel.bottom);
			else if (i == 6) p = D2D1::Point2F(sel.left, sel.bottom);
			paintHandle(ctx, D2D1::RectF(p.x, p.y, p.x, p.y));
		}
		});
}

D2D1_RECT_F ShapeCustom::marqueeRect() const
{
	return D2D1::RectF(std::min(marqueePress_.x, marqueeCur_.x), std::min(marqueePress_.y, marqueeCur_.y),
		std::max(marqueePress_.x, marqueeCur_.x), std::max(marqueePress_.y, marqueeCur_.y));
}

void ShapeCustom::applyStyle()
{
	auto* ts = win->toolSub.get();
	if (!ts) return;
	strokeWidth = std::max(1.f, ts->getSliderVal());
	isFill = ts->isRectFill;
	isDash = ts->isRectDash && !isFill;
	opacity = std::clamp(ts->rectOpacity, 10, 100) / 100.f;
	if (brush) brush->SetColor(ts->getSelectedColor());
	ensureStroke();
	rebuild();
	win->refresh();
}

void ShapeCustom::syncToolFromShape() const
{
	auto* ts = win->toolSub.get();
	if (!ts) return;
	ts->isEllipse = false;
	ts->rectKind = ToolSub::CustomShape;
	ts->isRectFill = isFill;
	ts->isRectDash = isDash;
	ts->rectOpacity = (int)std::lround(opacity * 100.f);
	ts->setShapeSliderVal(L"rect", strokeWidth);
}

UINT32 ShapeCustom::styleColorValue() const
{
	D2D1_COLOR_F c{};
	if (brush) c = brush->GetColor();
	return ShapeBase::packColor(c);
}

// ---------------- 钢笔式点按 ----------------

bool ShapeCustom::penBegin(float x, float y)
{
	poly.endDrag();
	poly.pen = true;
	poly.pts.assign(1, D2D1::Point2F(x, y));
	poly.penStraight.clear();
	poly.penBreak.assign(1, false);
	poly.penPreview = false;
	penUndo_.clear();
	closed_ = false;
	boxAngle_ = 0.f;
	penActive_ = true;
	rebuild();
	return true;
}

// 吸附：落点/预览点靠近第一个锚点时贴到起点（首尾精确重合，不自动收笔）
D2D1_POINT_2F ShapeCustom::snapToStart(float x, float y) const
{
	if (poly.pts.size() < 2) return D2D1::Point2F(x, y);
	const auto& s = poly.pts.front();
	const float d = std::hypot(x - s.x, y - s.y);
	return (d <= 12.f * win->dpi) ? s : D2D1::Point2F(x, y);
}

void ShapeCustom::penAddPoint(float x, float y, bool straight)
{
	if (!poly.pen || poly.pts.empty()) return;
	// 吸附回起点：不再追加一个重合锚点（首尾两个锚点重叠会让曲线在该点打结、形状不圆润），
	// 起点只算一个锚点 —— 直接记"请求闭合"，由宿主收笔成闭环。
	const auto snapped = snapToStart(x, y);
	if (snapped.x == poly.pts.front().x && snapped.y == poly.pts.front().y) {
		if (poly.pts.size() >= 3) {
			poly.penPreview = false;
			closeRequested_ = true;
			rebuild();
		}
		return;
	}
	// 与箭头共用同一套死区：落下的坐标就是屏幕上已经成型的曲线
	const auto pt = poly.penUpdatePreview(x, y, straight, win->dpi);
	x = pt.x;
	y = pt.y;
	// 与任何已有锚点重合都不落点：近零长度的段会让曲率求解退化、画出小毛刺；
	// 绘制中双击旧锚点切换断点时，第一下也不会再叠一个重合锚点
	for (const auto& p : poly.pts) {
		if (std::hypot(x - p.x, y - p.y) < 1.5f * win->dpi) return;
	}
	pushPenStep();   // 落点前记一步：Ctrl+Z 能逐级退回
	poly.pts.push_back(D2D1::Point2F(x, y));
	poly.penStraight.push_back(straight);
	poly.penBreak.resize(poly.pts.size(), false);   // 新锚点默认不断开
	poly.penPreview = false;
	rebuild();
}

void ShapeCustom::penPreviewPoint(float x, float y, bool straight)
{
	if (!poly.pen || poly.pts.empty()) return;
	float lx = x, ly = y;
	toLocal(x, y, lx, ly);
	// 指针完全停在已落下的锚点上：用户这时是要拖这个锚点，先把预览段收起来，
	// 免得预览线从锚点往指针方向甩出去干扰判断。首个锚点除外（那里是"点回收笔"的闭环预览）。
	const int hover = anchorAt(lx, ly, 9.f * win->dpi);
	if (hover >= 1) {
		poly.penPreview = false;
		rebuild();
		return;
	}
	const auto snapped = snapToStart(x, y);
	if (snapped.x == poly.pts.front().x && snapped.y == poly.pts.front().y) {
		// 预览也吸到起点：收笔前就能看到"首尾接上"的闭环，且起点不重复计锚点
		poly.penPreviewStraight = straight;
		poly.penPreview = true;
		poly.penPreviewPt = snapped;
	}
	else {
		poly.penUpdatePreview(x, y, straight, win->dpi);
	}
	rebuild();
}

void ShapeCustom::penClearPreview()
{
	poly.penPreview = false;
	rebuild();
}

// 点按中按住已落下的锚点：拖它（不追加新锚点）
bool ShapeCustom::penAnchorBegin(float x, float y, float dpi)
{
	if (!penActive_ || poly.pts.empty()) return false;
	float lx = x, ly = y;
	toLocal(x, y, lx, ly);
	const int idx = anchorAt(lx, ly, 9.f * dpi);
	if (idx < 0) return false;
	// 先只记下"按在哪个锚点上"，松手前不决定是点还是拖：
	//  · 原地松手 = 单击（在起点上是"收笔闭合"，其它锚点不做事）；
	//  · 移动超过阈值 = 拖拽这个锚点。
	penClickAnchor_ = idx;
	penDragAnchor_ = -1;
	penDragPress_ = D2D1::Point2F(lx, ly);
	penDragOrigin_ = poly.pts;
	penDragStepPushed_ = false;
	poly.penPreview = false;   // 按下期间不画预览段，免得从旧位置甩出一条橡皮筋
	rebuild();
	return true;
}

void ShapeCustom::penAnchorDrag(float x, float y)
{
	float lx = x, ly = y;
	toLocal(x, y, lx, ly);
	// 还没确定是点还是拖：超过阈值才升级成拖动
	if (penDragAnchor_ < 0) {
		if (penClickAnchor_ < 0) return;
		const float th = std::max(3.f * win->dpi, 3.f);
		if (std::hypot(lx - penDragPress_.x, ly - penDragPress_.y) < th) return;
		penDragAnchor_ = penClickAnchor_;
	}
	if (penDragAnchor_ >= (int)poly.pts.size() || penDragAnchor_ >= (int)penDragOrigin_.size()) return;
	const float dx = lx - penDragPress_.x, dy = ly - penDragPress_.y;
	if (std::fabs(dx) < 0.5f && std::fabs(dy) < 0.5f) return;
	// 同一次拖动只记一步：撤销时整次拖回按下前的位置
	if (!penDragStepPushed_) {
		pushPenStep(&penDragOrigin_);
		penDragStepPushed_ = true;
	}
	poly.pts[(size_t)penDragAnchor_] =
		D2D1::Point2F(penDragOrigin_[(size_t)penDragAnchor_].x + dx,
			penDragOrigin_[(size_t)penDragAnchor_].y + dy);
	rebuild();
	if (win) win->refresh();
}

void ShapeCustom::penAnchorEnd(float x, float y)
{
	const bool wasClick = penDragAnchor_ < 0;
	const int clickIdx = penClickAnchor_;
	penDragAnchor_ = -1;
	penClickAnchor_ = -1;
	penDragOrigin_.clear();
	// 单击起点 = 收笔闭合：仍走 penAddPoint 的吸附逻辑（起点只算一个锚点）
	if (wasClick && clickIdx == 0) penAddPoint(x, y, false);
}

bool ShapeCustom::penHoverAnchor(float x, float y, float dpi) const
{
	if (!penActive_ || poly.pts.empty()) return false;
	float lx = x, ly = y;
	toLocal(x, y, lx, ly);
	return anchorAt(lx, ly, 9.f * dpi) >= 0;
}

// 记一步：把"当前"锚点状态压栈。任何会改变锚点集合的操作之前都调用一次，
// Ctrl+Z 就能按操作顺序逐级退回（删了点也能先恢复它，再退上一个落点）。
void ShapeCustom::pushPenStep(const std::vector<D2D1_POINT_2F>* ptsOverride)
{
	PenStep st;
	st.pts = ptsOverride ? *ptsOverride : poly.pts;
	st.straight = poly.penStraight;
	st.brk = poly.penBreak;
	st.closeRequested = closeRequested_;
	if (penUndo_.size() >= 512) penUndo_.erase(penUndo_.begin());
	penUndo_.push_back(std::move(st));
}

bool ShapeCustom::penUndoStep()
{
	if (!poly.pen || penUndo_.empty()) return false;
	PenStep st = std::move(penUndo_.back());
	penUndo_.pop_back();
	poly.pts = std::move(st.pts);
	poly.penStraight = std::move(st.straight);
	poly.penBreak = std::move(st.brk);
	closeRequested_ = st.closeRequested;
	poly.penPreview = false;
	penDragAnchor_ = -1;
	penClickAnchor_ = -1;
	penDragOrigin_.clear();
	rebuild();
	if (win) win->refresh();
	return true;
}

// 绘制中删除一个锚点：指针停在某个锚点上就删它，否则删最后落的一个。
// 只剩一个锚点时不再删（那等于把整条形状删掉，不是这里的语义）。
bool ShapeCustom::penRemoveAnchorAt(float x, float y, float dpi)
{
	if (!poly.pen || poly.pts.size() <= 1) return false;
	float lx = x, ly = y;
	toLocal(x, y, lx, ly);
	const int idx = anchorAt(lx, ly, 9.f * dpi);
	if (idx < 0) return penRemoveLastAnchor();
	pushPenStep();
	poly.pts.erase(poly.pts.begin() + idx);
	// 段标记（n-1 个）跟着锚点走：删掉锚点 idx 后，它前面那段保留、后面那段随之消失
	if (!poly.penStraight.empty()) {
		if (idx < (int)poly.penStraight.size()) poly.penStraight.erase(poly.penStraight.begin() + idx);
		else poly.penStraight.pop_back();
	}
	if (idx < (int)poly.penBreak.size()) poly.penBreak.erase(poly.penBreak.begin() + idx);
	poly.penPreview = false;
	closeRequested_ = false;
	rebuild();
	if (win) win->refresh();
	return true;
}

bool ShapeCustom::penRemoveLastAnchor()
{
	if (!poly.pen || poly.pts.size() <= 1) return false;
	pushPenStep();
	poly.pts.pop_back();
	if (!poly.penStraight.empty()) poly.penStraight.pop_back();
	if (!poly.penBreak.empty()) poly.penBreak.pop_back();
	poly.penPreview = false;
	closeRequested_ = false;
	rebuild();
	if (win) win->refresh();
	return true;
}

void ShapeCustom::penFinish()
{
	// 点回起点收笔 = 闭环；右键收笔 = 留一个缺口（可正常填充/描边）
	poly.penPreview = false;
	penUndo_.clear();   // 收笔后撤销交给历史记录，绘制中的步骤栈作废
	penActive_ = false;
	closed_ = closeRequested_ && poly.pts.size() >= 3;
	closeRequested_ = false;
	rebuild();
	if (win) win->refresh();
}

// ---------------- 选中编辑 ----------------

int ShapeCustom::anchorAt(float x, float y, float pad) const
{
	int best = -1;
	float bestD = pad;
	for (int i = 0; i < (int)poly.pts.size(); ++i) {
		const float d = std::hypot(x - poly.pts[(size_t)i].x, y - poly.pts[(size_t)i].y);
		if (d <= bestD) { bestD = d; best = i; }
	}
	return best;
}

bool ShapeCustom::bodyHit(float x, float y)
{
	if (poly.pts.size() < 2) return false;
	if (!path) rebuild();
	if (!path) return false;
	const D2D1_POINT_2F p{ x, y };
	BOOL inside = FALSE;
	// 填充态：开放路径按 D2D 规则隐式闭合，内部也算命中
	if (isFill && SUCCEEDED(path->FillContainsPoint(p, nullptr, &inside)) && inside)
		return true;
	const float pad = strokeWidth * 0.5f + 6.f * win->dpi;
	inside = FALSE;
	return SUCCEEDED(path->StrokeContainsPoint(p, pad, nullptr, nullptr, &inside)) && inside;
}

void ShapeCustom::mouseMove(const float x, const float y)
{
	// 控件都是"未旋转"坐标里的：先把指针换算过去，和矩形（boxToLocal）同一套
	float lx = x, ly = y;
	toLocal(x, y, lx, ly);
	// 控件盒 = 实际描边包围盒（曲线会鼓出锚点盒、描边还有半个线宽）
	const auto box = strokeBox();
	// 锚点模式：只做锚点拖拽与框选，不给选框缩放/旋转/整体移动
	if (win->anchorModeActive()) {
		const int a = anchorAt(lx, ly, 7.f * win->dpi);
		if (a >= 0) {
			hoverDraggerIndex = 100 + a;
			return;
		}
		const float pad = 4.f * win->dpi;
		const bool inBox = lx >= box.left - pad && lx <= box.right + pad
			&& ly >= box.top - pad && ly <= box.bottom + pad;
		hoverDraggerIndex = inBox ? 8 : -1;
		return;
	}
	// 锚点模式关闭：锚点不参与拖动，选中态只做选框缩放/旋转与整体移动；
	// 离开锚点模式时把锚点选择状态一起清掉（下次进入不会残留上一次的高亮）
	selAnchors_.clear();
	anchorMarquee_ = false;
	if (isSelected()) {
		const int edge = hitBoxEdgeOrCorner(lx, ly, box, std::max(8.f * win->dpi, 6.f * win->dpi));
		if (edge == 0 || edge == 2 || edge == 4 || edge == 6) {
			hoverDraggerIndex = edge;
			return;
		}
		const int rotCorner = hitRotateRing(lx, ly, box);
		if (rotCorner >= 0) {
			hoverDraggerIndex = 9;
			rotateCorner_ = rotCorner;
			return;
		}
		// 已选中时选框内部即可整体拖动（曲线形状内部不一定落在笔迹上）
		const float pad = 4.f * win->dpi;
		if (lx >= box.left - pad && lx <= box.right + pad && ly >= box.top - pad && ly <= box.bottom + pad) {
			hoverDraggerIndex = 8;
			return;
		}
	}
	hoverDraggerIndex = bodyHit(lx, ly) ? 8 : -1;
}

void ShapeCustom::mouseDown(const float x, const float y)
{
	float lx = x, ly = y;
	toLocal(x, y, lx, ly);
	dragAnchor_ = -1;
	dragBody_ = false;
	dragHandle_ = -1;
	dragRotating_ = false;
	dragOrigin_.clear();
	// 锚点模式：按在锚点上拖锚点（已框选则整组一起动），按在别处起框选
	if (win->anchorModeActive()) {
		if (hoverDraggerIndex >= 100) {
			const int a = std::clamp(hoverDraggerIndex - 100, 0, (int)poly.pts.size() - 1);
			if (std::find(selAnchors_.begin(), selAnchors_.end(), a) == selAnchors_.end()) {
				selAnchors_.clear();
				selAnchors_.push_back(a);
			}
			dragAnchor_ = a;
			dragPress_ = D2D1::Point2F(lx, ly);
			dragOrigin_ = poly.pts;
			return;
		}
		anchorMarquee_ = true;
		marqueePress_ = D2D1::Point2F(lx, ly);
		marqueeCur_ = marqueePress_;
		return;
	}
	selAnchors_.clear();
	const auto b = strokeBox();
	if (hoverDraggerIndex == 9) {
		// 角外一圈拖动 = 旋转：与矩形一致 —— 角度累加在 boxAngle_ 上，几何不动。
		// 旋转中心与按下角度都用世界坐标（该中心是旋转不动点，未旋转/世界坐标里是同一个点）
		rotCenter_ = boxCenter(localBox());
		rotStartAngle_ = boxAngle_;
		rotPressAngle_ = std::atan2(y - rotCenter_.y, x - rotCenter_.x);
		dragRotating_ = true;
		dragOrigin_ = poly.pts;
		return;
	}
	if (hoverDraggerIndex == 0 || hoverDraggerIndex == 2
		|| hoverDraggerIndex == 4 || hoverDraggerIndex == 6) {
		dragHandle_ = hoverDraggerIndex;
		dragBox_ = b;
		dragOrigin_ = poly.pts;
		return;
	}
	if (hoverDraggerIndex == 8) {
		dragBody_ = true;
		dragPress_ = D2D1::Point2F(lx, ly);
		dragOrigin_ = poly.pts;
	}
}

void ShapeCustom::mouseDrag(const float x, const float y)
{
	// 旋转必须用世界坐标 + 按下时记的角度：如果先换算到"当前角度"的本地坐标，
	// 每帧都在用上一帧的角度解释指针，形成自反馈 —— 表现就是抖、不跟手。
	if (dragRotating_) {
		const auto c = rotCenter_;
		float a = rotStartAngle_ + (std::atan2(y - c.y, x - c.x) - rotPressAngle_);
		if (GetKeyState(VK_SHIFT) & 0x8000) a = snapRotation8(a);
		boxAngle_ = a;
		win->refresh();
		return;
	}
	float lx = x, ly = y;
	toLocal(x, y, lx, ly);
	// 框选锚点：只更新选框，松手时才结算选中的锚点
	if (anchorMarquee_) {
		marqueeCur_ = D2D1::Point2F(lx, ly);
		win->refresh();
		return;
	}
	if (dragOrigin_.empty()) return;
	if (dragAnchor_ >= 0 && dragAnchor_ < (int)poly.pts.size()) {
		// 锚点拖动：整组选中锚点按同一个位移走（未框选时就是自己一个）
		poly.pts = dragOrigin_;
		const float dx = lx - dragPress_.x, dy = ly - dragPress_.y;
		for (int i : selAnchors_) {
			if (i < 0 || i >= (int)poly.pts.size()) continue;
			poly.pts[(size_t)i] = D2D1::Point2F(
				dragOrigin_[(size_t)i].x + dx, dragOrigin_[(size_t)i].y + dy);
		}
	}
	else if (dragHandle_ >= 0) {
		// 四角缩放：固定对角，把按下时的锚点快照线性映射到新选框
		const auto& r = dragBox_;
		const float minDim = 8.f * win->dpi;
		float l = r.left, t = r.top, rt = r.right, bt = r.bottom;
		if (dragHandle_ == 0) { l = std::min(lx, r.right - minDim); t = std::min(ly, r.bottom - minDim); }
		else if (dragHandle_ == 2) { rt = std::max(lx, r.left + minDim); t = std::min(ly, r.bottom - minDim); }
		else if (dragHandle_ == 4) { rt = std::max(lx, r.left + minDim); bt = std::max(ly, r.top + minDim); }
		else { l = std::min(lx, r.right - minDim); bt = std::max(ly, r.top + minDim); }
		const float sx = (rt - l) / std::max(1.f, r.right - r.left);
		const float sy = (bt - t) / std::max(1.f, r.bottom - r.top);
		poly.pts = dragOrigin_;
		for (auto& p : poly.pts) {
			p.x = l + (p.x - r.left) * sx;
			p.y = t + (p.y - r.top) * sy;
		}
	}
	else if (dragBody_) {
		const float dx = lx - dragPress_.x, dy = ly - dragPress_.y;
		poly.pts = dragOrigin_;
		for (auto& p : poly.pts) { p.x += dx; p.y += dy; }
	}
	rebuild();
	win->refresh();
}

// 锚点模式下从画布空白处起手框选：直接接管这次按下（不必先按到形状上）
bool ShapeCustom::anchorMarqueeBegin(float x, float y)
{
	if (!win->anchorModeActive()) return false;
	float lx = x, ly = y;
	toLocal(x, y, lx, ly);
	selAnchors_.clear();
	anchorMarquee_ = true;
	marqueePress_ = D2D1::Point2F(lx, ly);
	marqueeCur_ = marqueePress_;
	return true;
}

void ShapeCustom::mouseUp(const float x, const float y){
	(void)x; (void)y;
	// 框选收尾：落在框内的锚点全部选中（小框视为点空白，清空选择）
	if (anchorMarquee_) {
		anchorMarquee_ = false;
		const auto r = marqueeRect();
		selAnchors_.clear();
		if (r.right - r.left > 2.f * win->dpi || r.bottom - r.top > 2.f * win->dpi) {
			for (int i = 0; i < (int)poly.pts.size(); ++i) {
				const auto& p = poly.pts[(size_t)i];
				if (p.x >= r.left && p.x <= r.right && p.y >= r.top && p.y <= r.bottom)
					selAnchors_.push_back(i);
			}
		}
		win->refresh();
	}
	dragAnchor_ = -1;
	dragBody_ = false;
	dragHandle_ = -1;
	dragRotating_ = false;
	dragOrigin_.clear();
	poly.endDrag();
}

void ShapeCustom::mouseWheel(const float x, const float y, const short delta)
{
	(void)x; (void)y;
	auto* ts = win->toolSub.get();
	if (!ts) return;
	const auto next = strokeWidth + (delta < 0 ? -win->dpi : win->dpi);
	const auto applied = ts->setShapeSliderVal(L"rect", next);
	if (applied == strokeWidth) return;
	strokeWidth = applied;
	ensureStroke();
	rebuild();
	win->refresh();
}

void ShapeCustom::setCursor()
{
	if (applyUnselectedHoverCursor()) return;
	if (hoverDraggerIndex >= 100) SetCursor(LoadCursor(nullptr, IDC_HAND));
	else if (hoverDraggerIndex == 8 && win->anchorModeActive()) SetCursor(LoadCursor(nullptr, IDC_CROSS));
	else if (hoverDraggerIndex == 9) {
		// 旋转拖动中固定用 0° 字形光标：按当前角度现造光标每 15° 卡一下，手感像齿轮
		setRotateCursor(rotateCorner_, win->annotDraggingNow() ? 0.f : boxAngle_);
	}
	else if (hoverDraggerIndex == 0 || hoverDraggerIndex == 4) SetCursor(LoadCursor(nullptr, IDC_SIZENWSE));
	else if (hoverDraggerIndex == 2 || hoverDraggerIndex == 6) SetCursor(LoadCursor(nullptr, IDC_SIZENESW));
	else if (hoverDraggerIndex == 8) SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
	else SetCursor(LoadCursor(nullptr, IDC_ARROW));
}

bool ShapeCustom::toggleStraightAt(float x, float y, float dpi)
{
	float lx = x, ly = y;
	toLocal(x, y, lx, ly);
	const int idx = anchorAt(lx, ly, 8.f * dpi);
	if (idx < 0) return false;
	const int n = (int)poly.pts.size();
	if (n < 3) return false;
	// 闭环时点 0 的两侧是「末段」和「首段」，必须用环形索引，否则会漏掉/误伤别的段
	const bool ring = closed_;
	const int segCount = ring ? n : n - 1;
	int segA = idx - 1;
	int segB = idx;
	if (ring) segA = (idx - 1 + n) % n;
	auto segIsStraight = [&](int seg) -> bool {
		if (seg < 0 || seg >= segCount) return true;   // 不存在的段不参与判定
		if (ring && seg == segCount - 1) return closedSegStraight_;
		return seg < (int)poly.penStraight.size() && poly.penStraight[(size_t)seg];
	};
	// 相邻两段里只要还有一段是曲线 → 一起变直角；都已是直角 → 一起变回弧形
	bool any = false, makeStraight = false;
	for (int s : { segA, segB }) {
		if (s < 0 || s >= segCount) continue;
		any = true;
		if (!segIsStraight(s)) makeStraight = true;
	}
	if (!any) return false;
	// penStraight 只存 0..n-2（闭环末段单独存在 closedSegStraight_），快照长度因此一致
	poly.penStraight.resize((size_t)(ring ? n - 1 : segCount), false);
	for (int s : { segA, segB }) {
		if (s < 0 || s >= segCount) continue;
		if (ring && s == segCount - 1) closedSegStraight_ = makeStraight;
		else poly.penStraight[(size_t)s] = makeStraight;
	}
	rebuild();
	win->refresh();
	return true;
}

bool ShapeCustom::toggleBreakAt(float x, float y, float dpi)
{
	// 只在按在锚点上时切换：双击空白仍然是正常落点，不会误触发
	float lx = x, ly = y;
	toLocal(x, y, lx, ly);
	const int idx = anchorAt(lx, ly, 8.f * dpi);
	if (idx <= 0) return false;   // 首个锚点本来就是一个起点，没有可断开的前一段
	pushPenStep();
	poly.penBreak.resize(poly.pts.size(), false);
	poly.penBreak[(size_t)idx] = !poly.penBreak[(size_t)idx];
	rebuild();
	win->refresh();
	return true;
}

bool ShapeCustom::hitErase(const float x, const float y)
{
	// 锚点模式下已选中：整个选框都算可命中 —— 否则曲线内部拖不出框选框（
	// 只有落在笔迹上才能按下，框选多个锚点会很别扭）
	if (win->anchorModeActive() && isSelected()) {
		const auto b = bounds();
		const float pad = 4.f * win->dpi;
		if (x >= b.left - pad && x <= b.right + pad && y >= b.top - pad && y <= b.bottom + pad)
			return true;
	}
	float lx = x, ly = y;
	toLocal(x, y, lx, ly);
	return bodyHit(lx, ly);
}

// ---------------- 变换 ----------------

std::vector<float> ShapeCustom::editSnapshot() const
{
	const size_t n = poly.pts.size();
	std::vector<float> v;
	v.reserve(1 + n * 2 + n + 3);
	v.push_back((float)n);
	for (const auto& p : poly.pts) { v.push_back(p.x); v.push_back(p.y); }
	// 逐段直线标记（n-1 个）
	for (size_t i = 0; i + 1 < n; ++i)
		v.push_back(i < poly.penStraight.size() && poly.penStraight[i] ? 1.f : 0.f);
	// 逐锚点断点标记（n 个）
	for (size_t i = 0; i < n; ++i)
		v.push_back(i < poly.penBreak.size() && poly.penBreak[i] ? 1.f : 0.f);
	v.push_back(closed_ ? 1.f : 0.f);
	v.push_back(closedSegStraight_ ? 1.f : 0.f);
	v.push_back(boxAngle_);
	return v;
}

void ShapeCustom::applyEditSnapshot(const std::vector<float>& s)
{
	if (s.size() < 3) return;
	const size_t n = (size_t)std::max(0, (int)std::lround(s[0]));
	const size_t straightCount = n > 1 ? n - 1 : 0;
	// 布局：n + 锚点(2n) + 逐段直线(n-1) + 逐锚点断点(n) + 闭环 + 闭环末段直线 + 选框角度
	if (s.size() < 1 + n * 2 + straightCount + n + 3) return;
	poly.pts.clear();
	poly.pts.reserve(n);
	size_t k = 1;
	for (size_t i = 0; i < n; ++i) {
		poly.pts.push_back(D2D1::Point2F(s[k], s[k + 1]));
		k += 2;
	}
	poly.penStraight.assign(straightCount, false);
	for (size_t i = 0; i < straightCount; ++i) poly.penStraight[i] = s[k + i] > 0.5f;
	k += straightCount;
	poly.penBreak.assign(n, false);
	for (size_t i = 0; i < n; ++i) poly.penBreak[i] = s[k + i] > 0.5f;
	k += n;
	closed_ = s[k] > 0.5f;
	closedSegStraight_ = s[k + 1] > 0.5f;
	boxAngle_ = s[k + 2];
	closeRequested_ = false;
	rebuild();
}

bool ShapeCustom::translateBy(float dx, float dy)
{
	if (poly.pts.empty()) return false;
	for (auto& p : poly.pts) { p.x += dx; p.y += dy; }
	rebuild();
	return true;
}

D2D1_RECT_F ShapeCustom::bounds() const
{
	// 控件盒 = 实际描边包围盒（已含半个线宽）；显示时整体绕选框中心转 boxAngle_
	const auto sb = strokeBox();
	if (rectEmpty(sb)) return D2D1::RectF(0.f, 0.f, -1.f, -1.f);
	const auto r = rotatedBounds(sb, boxAngle_);
	const float pad = 2.f * win->dpi;
	return D2D1::RectF(r.left - pad, r.top - pad, r.right + pad, r.bottom + pad);
}

bool ShapeCustom::rotateBy(float pivotX, float pivotY, float deltaRad)
{
	if (poly.pts.empty()) return false;
	// 先把选框角度烘进点坐标（= 当前显示位置），再绕 pivot 整体旋转
	bakeRotation();
	for (auto& p : poly.pts) p = rotatePoint(p.x, p.y, pivotX, pivotY, deltaRad);
	rebuild();
	return true;
}

bool ShapeCustom::scaleBy(float pivotX, float pivotY, float angleRad, float sx, float sy)
{
	if (poly.pts.empty()) return false;
	bakeRotation();
	for (auto& p : poly.pts)
		p = scalePoint(p.x, p.y, pivotX, pivotY, angleRad, sx, sy);
	rebuild();
	return true;
}
