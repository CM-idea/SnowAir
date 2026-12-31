#include "pch.h"
#include "Win/AnnotHost.h"
#include "Tool/ToolSub.h"
#include "ShapeArrow.h"
#include "ShapeLink.h"
#include <algorithm>
#include <cmath>
#include <random>

using Microsoft::WRL::ComPtr;

ShapeArrow::ShapeArrow(AnnotHost* win, int headOverride, bool dimension) : ShapeBase(win)
{
	auto toolSub = win->toolSub.get();
	auto d2d = Ling::D2D::get();
	auto color = toolSub->getSelectedColor();
	color.a *= std::clamp(toolSub->rectOpacity, 10, 100) / 100.f;
	d2d->deviceContext->CreateSolidColorBrush(color, brush.GetAddressOf());
	strokeWidth = toolSub->getSliderVal();
	headStyle = headOverride >= 0 ? headOverride : toolSub->arrowHead;
	isDimension_ = dimension;
	// 尺寸属于「标注」组：线型/线宽读标注组的，箭头组的曲线·圆点端点不参与
	isDash = isDimension_ ? toolSub->isLineDash : toolSub->isArrowDash;
	isRound = isDimension_ ? toolSub->isLineRound : toolSub->isArrowRound;
	curved_ = isDimension_ ? false : toolSub->isArrowCurve;
	endKind_ = isDimension_ ? 0 : toolSub->arrowEnd;
	if (headStyle == ToolSub::ArrowFun) {
		// 每条趣味箭头固定一套随机量（只在创建时算一次，拖动/重绘不变）
		static std::mt19937 rng{ std::random_device{}() };
		std::uniform_real_distribution<float> dist(-1.f, 1.f);
		funLoopScale = 1.f + dist(rng) * 0.15f;
		funLoopRot = dist(rng) * (7.f * 3.14159265f / 180.f);
	}
	ensureStrokeStyle();
}

ShapeArrow::~ShapeArrow()
{
}

bool ShapeArrow::penBegin(float x, float y)
{
	poly.endDrag();
	poly.linkStart = ArrowLink{};
	poly.linkEnd = ArrowLink{};
	poly.penStraight.clear();
	poly.penPreview = false;
	if (headStyle == ToolSub::ArrowFun || isDimension_) {
		// 趣味箭头、标注（尺寸）箭头固定 A → B 两点、一次成型：不使用钢笔多点；
		// 先只落 A，预览阶段把 B 临时放到鼠标处，第二次左键确定 B 并由宿主自动收笔。
		poly.pen = false;
		poly.pts.assign(1, D2D1::Point2F(x, y));
		twoPointClickActive_ = true;
		twoPointClickFinish_ = false;
		twoPointClickStart_ = D2D1::Point2F(x, y);
		creating = false;
		rebuild();
		return true;
	}
	poly.pen = true;
	poly.pts.assign(1, D2D1::Point2F(x, y));
	creating = false;
	rebuild();
	return true;
}

void ShapeArrow::penAddPoint(float x, float y, bool straight)
{
	if (!poly.pen && twoPointClickActive_) {
		// 第二次左键就是 B 点：按拖拽绘制相同的收尾步骤（最短长度约束）成型。
		poly.syncFromEnds(twoPointClickStart_.x, twoPointClickStart_.y, x, y);
		twoPointClickFinish_ = true;
		ensureMinLength();
		ShapeLink::sync(win, poly);
		rebuild();
		return;
	}
	if (!poly.pen || poly.pts.empty()) return;
	// 落点与预览共用同一套死区：按下瞬间指针与最后一帧预览的微小偏差被吸收，
	// 落下的坐标就是屏幕上已经成型的那条曲线，不会因这一点偏差重解
	const auto pt = poly.penUpdatePreview(x, y, straight, win->dpi);
	x = pt.x;
	y = pt.y;
	const auto last = poly.pts.back();
	if (std::hypot(x - last.x, y - last.y) < 0.5f) return;
	poly.pts.push_back(D2D1::Point2F(x, y));
	poly.penStraight.push_back(straight);
	poly.penPreview = false;
	rebuild();
}

void ShapeArrow::penPreviewPoint(float x, float y, bool straight)
{
	if (!poly.pen && twoPointClickActive_) {
		poly.syncFromEnds(twoPointClickStart_.x, twoPointClickStart_.y, x, y);
		rebuild();
		return;
	}
	if (!poly.pen || poly.pts.empty()) return;
	poly.penUpdatePreview(x, y, straight, win->dpi);
	rebuild();
}

void ShapeArrow::penClearPreview()
{
	if (twoPointClickActive_) return;   // A→B 预览的 B 由第二下点击替换，不在收笔时清掉
	poly.penPreview = false;
	rebuild();
}

void ShapeArrow::penFinish()
{
	if (!twoPointClickActive_) return;
	twoPointClickActive_ = false;
	twoPointClickFinish_ = false;
	rebuild();
}

// 二次选中后修改样式时，仅应用属性（线宽 / 虚线 / 圆头）。
// 箭头形态（常规 / 大 / 趣味 / 双箭头 / 标注箭头）属于工具形态，不回写到已绘制的箭头。
void ShapeArrow::applyStyle()
{
	auto* ts = win->toolSub.get();
	if (!ts) return;
	strokeWidth = std::max(1.f, ts->getSliderVal());
	isDash = isDimension_ ? ts->isLineDash : ts->isArrowDash;
	isRound = isDimension_ ? ts->isLineRound : ts->isArrowRound;
	if (!isDimension_) {
		curved_ = ts->isArrowCurve;
		endKind_ = ts->arrowEnd;
	}
	auto color = ts->getSelectedColor();
	color.a *= std::clamp(ts->rectOpacity, 10, 100) / 100.f;
	brush->SetColor(color);
	ensureStrokeStyle();
	win->refresh();
}

// 反向同步：把本形状的属性写回工具状态，供重新打开该标注的工具时展示。
void ShapeArrow::syncToolFromShape() const
{
	auto* ts = win->toolSub.get();
	if (!ts) return;
	D2D1_COLOR_F c{};
	if (brush) c = brush->GetColor();
	ts->rectOpacity = std::clamp((int)std::lround(c.a * 100.f), 10, 100);
	// 尺寸属于「标注」组：只回写标注组的线型/线宽，不碰箭头组的形态与开关
	if (isDimension_) {
		ts->lineKind = ToolSub::LineDimension;
		ts->isLineDash = isDash;
		ts->isLineRound = isRound;
		ts->setShapeSliderVal(L"line", strokeWidth);
		return;
	}
	ts->arrowHead = headStyle;
	ts->isArrowDash = isDash;
	ts->isArrowRound = isRound;
	ts->isArrowCurve = curved_;
	ts->arrowEnd = endKind_;
	ts->setShapeSliderVal(L"arrow", strokeWidth);
}

UINT32 ShapeArrow::styleColorValue() const
{
	D2D1_COLOR_F c{};
	if (brush) c = brush->GetColor();
	c.a = 1.f;   // 透明度由 rectOpacity 单独回填，色板只匹配 RGB
	return ShapeBase::packColor(c);
}

bool ShapeArrow::isBig() const
{
	return headStyle == ToolSub::ArrowBig;
}

bool ShapeArrow::isFun() const
{
	return headStyle == ToolSub::ArrowFun;
}

float ShapeArrow::arrowSize() const
{
	// 箭头身宽缩放 2.5（传入 buildBigArrow* 的身宽）
	return std::max(1.f, strokeWidth) * 2.5f;
}

void ShapeArrow::resetFree()
{
	poly.freeStart = false;
	poly.freeEnd = false;
	poly.breakHoverKey = -1;
}

// —— 连线（箭头这一侧）：全部委托给 ShapeLink ——
bool ShapeArrow::hasLink() const { return ShapeLink::hasLink(poly); }
// 拖动中提示点**只跟着起点**（起点吸附在起笔那个形状上，沿边缘随鼠标方向滑）。
// 拖进目标形状时终点也会吸附，但那时点不能跟着终点跑到目标上 —— 目标不需要点提示
bool ShapeArrow::linkStartPoint(D2D1_POINT_2F& out) const
{
	if (!poly.linkStart.shape || poly.pts.size() < 2) return false;
	out = poly.pts.front();
	return true;
}
ShapeBase* ShapeArrow::linkStartShape() const { return poly.linkStart.shape; }
bool ShapeArrow::linkButtonPos(D2D1_POINT_2F& out) const { return ShapeLink::linkButtonPos(poly, out); }
bool ShapeArrow::hitLinkButton(const float x, const float y, const float dpi) const
{
	return ShapeLink::hitLinkButton(poly, x, y, dpi);
}
void ShapeArrow::syncLinks() { ShapeLink::sync(win, poly); }

bool ShapeArrow::noShaftLabel() const
{
	// 大箭头头部太大、趣味箭头杆身有弯，文字挂在"中点"上都不成立
	return isBig() || isFun();
}

// 折线长度中点（图像坐标）：文本工具悬停在线段中间时在那儿显示"可以打字"的空白
bool ShapeArrow::shaftMidPoint(float& mx, float& my) const
{
	const std::vector<D2D1_POINT_2F> drawn = poly.pen ? poly.renderPoints() : poly.pts;
	const auto& pts = drawn;
	if (pts.size() < 2) return false;
	float total = 0.f;
	for (size_t i = 1; i < pts.size(); i++)
		total += std::hypot(pts[i].x - pts[i - 1].x, pts[i].y - pts[i - 1].y);
	if (total < 2.f) return false;
	const float half = total * 0.5f;
	float walk = 0.f;
	for (size_t i = 1; i < pts.size(); i++) {
		const float seg = std::hypot(pts[i].x - pts[i - 1].x, pts[i].y - pts[i - 1].y);
		if (walk + seg >= half) {
			const float t = seg > 0.f ? (half - walk) / seg : 0.f;
			mx = pts[i - 1].x + (pts[i].x - pts[i - 1].x) * t;
			my = pts[i - 1].y + (pts[i].y - pts[i - 1].y) * t;
			return true;
		}
		walk += seg;
	}
	mx = pts.back().x;
	my = pts.back().y;
	return true;
}

float ShapeArrow::shaftLength() const
{
	const std::vector<D2D1_POINT_2F> drawn = poly.pen ? poly.renderPoints() : poly.pts;
	const auto& pts = drawn;
	if (pts.size() < 2) return 0.f;
	float total = 0.f;
	for (size_t i = 1; i < pts.size(); i++)
		total += std::hypot(pts[i].x - pts[i - 1].x, pts[i].y - pts[i - 1].y);
	return total;
}

float ShapeArrow::shaftAngle() const
{
	const auto& pts = poly.pts;
	if (pts.size() < 2) return 0.f;
	return std::atan2(pts.back().y - pts.front().y, pts.back().x - pts.front().x);
}

bool ShapeArrow::toggleFreeEndpoint(float x, float y)
{
	if (!isSelected()) return false;
	if (!poly.toggleFreeAt(x, y, win->dpi)) return false;
	win->refresh();
	return true;
}

void ShapeArrow::ensureStrokeStyle()
{
	strokeStyle.Reset();
	headStrokeStyle.Reset();
	auto factory = Ling::D2D::get()->d2dFactory.Get();
	// 轴线：虚线只作用于它；头部：永远实线。两者 cap/join 都跟「圆头」
	strokeStyle = ArrowParts::makeShaftStyle(factory, strokeWidth, isRound, isDash);
	headStrokeStyle = ArrowParts::makeHeadStyle(factory, isRound);
}

void ShapeArrow::makeBigPath()
{
	bigPath.Reset();
	// 点按落笔时用钢笔采样点（含当前预览点），既跟上鼠标也沿锚点解出的曲线走；
	// 普通两点拖拽保持原来的直线轮廓，不受曲线开关影响。
	const auto pts = poly.pen ? poly.renderPoints() : poly.pts;
	if (pts.size() < 2) return;
	const auto outline = ArrowPolyState::buildBigArrowPolygon(pts, arrowSize());
	if (outline.size() < 3) return;
	auto d2d = Ling::D2D::get();
	d2d->d2dFactory->CreatePathGeometry(bigPath.ReleaseAndGetAddressOf());
	ComPtr<ID2D1GeometrySink> sink;
	bigPath->Open(sink.GetAddressOf());
	// 折角自交时 ALTERNATE 会挖出缺口，用 WINDING 填实
	sink->SetFillMode(D2D1_FILL_MODE_WINDING);
	sink->BeginFigure(outline[0], D2D1_FIGURE_BEGIN_FILLED);
	for (size_t i = 1; i < outline.size(); i++)
		sink->AddLine(outline[i]);
	sink->EndFigure(D2D1_FIGURE_END_CLOSED);
	sink->Close();
}

void ShapeArrow::ensureMinLength()
{
	if (poly.pts.size() < 2) return;
	float length = 0.f;
	for (size_t i = 1; i < poly.pts.size(); i++)
		length += std::hypot(poly.pts[i].x - poly.pts[i - 1].x, poly.pts[i].y - poly.pts[i - 1].y);
	const float minLen = isBig()
		? arrowSize() + 8.f * win->dpi
		: isFun()
			? std::max(48.f * win->dpi, strokeWidth * 7.f)
			: std::max(24.f * win->dpi, strokeWidth * 6.f);
	if (length >= minLen) return;
	auto& a = poly.pts[poly.pts.size() - 2];
	auto& b = poly.pts.back();
	const float dx = b.x - a.x, dy = b.y - a.y;
	const float cur = std::hypot(dx, dy);
	float ux = 1.f, uy = 0.f;
	if (cur >= 1.f) { ux = dx / cur; uy = dy / cur; }
	const float need = minLen - (length - cur);
	b.x = a.x + ux * std::max(need, minLen * 0.25f);
	b.y = a.y + uy * std::max(need, minLen * 0.25f);
	rebuild();
}

void ShapeArrow::rebuild()
{
	if (isBig()) makeBigPath();
	else bigPath.Reset();
}

void ShapeArrow::drawPolyline(ID2D1DeviceContext* ctx, const std::vector<D2D1_POINT_2F>& pts,
	D2D1_POINT_2F* tipFrom, float headBack)
{
	// 轴线（杆身）：虚线只作用于这条路径
	auto factory = Ling::D2D::get()->d2dFactory.Get();
	auto path = isFun()
		? ArrowParts::funShaftPath(factory, pts, funLoopScale, funLoopRot, tipFrom, headBack)
		: ArrowParts::shaftPath(factory, pts);
	if (path) ctx->DrawGeometry(path.Get(), brush.Get(), strokeWidth, strokeStyle.Get());
}

// 实际画出来的折线：曲线箭头把两点杆身换成一条打弯的采样折线，
// 绘制 / 命中 / 包围盒三处共用，避免"画的是弯的、点的是直的"。
std::vector<D2D1_POINT_2F> ShapeArrow::drawnPoints() const
{
	const auto base = poly.renderPoints();
	if (!curved_ || poly.pen || poly.pts.size() != 2 || base.size() < 2) return base;
	const auto a = base.front();
	const auto b = base.back();
	const float dx = b.x - a.x, dy = b.y - a.y;
	const float len = std::hypot(dx, dy);
	if (len < 1.f) return base;
	const float nx = -dy / len, ny = dx / len;
	const float bow = len * 0.22f;
	const D2D1_POINT_2F c{ (a.x + b.x) * 0.5f + nx * bow, (a.y + b.y) * 0.5f + ny * bow };
	const int steps = 24;
	std::vector<D2D1_POINT_2F> out;
	out.reserve((size_t)steps + 1);
	for (int i = 0; i <= steps; i++) {
		const float t = (float)i / (float)steps;
		const float u = 1.f - t;
		out.push_back(D2D1::Point2F(
			u * u * a.x + 2.f * u * t * c.x + t * t * b.x,
			u * u * a.y + 2.f * u * t * c.y + t * t * b.y));
	}
	return out;
}

// 线端装饰：平头 = 端部一道垂直线；圆点 = 端部一个实心圆
void ShapeArrow::paintEnds(ID2D1DeviceContext* ctx, const std::vector<D2D1_POINT_2F>& pts)
{
	if (endKind_ == 0 || pts.size() < 2 || !brush) return;
	const float w = std::max(1.f, strokeWidth);
	auto tangentAt = [&](bool atEnd, D2D1_POINT_2F& p, D2D1_POINT_2F& n) {
		const size_t i = atEnd ? pts.size() - 1 : 0;
		const size_t j = atEnd ? pts.size() - 2 : 1;
		p = pts[i];
		const float dx = p.x - pts[j].x, dy = p.y - pts[j].y;
		const float l = std::hypot(dx, dy);
		n = (l < 1.f) ? D2D1::Point2F(0.f, 1.f) : D2D1::Point2F(-dy / l, dx / l);
		};
	auto drawOne = [&](bool atEnd) {
		D2D1_POINT_2F p{}, n{};
		tangentAt(atEnd, p, n);
		if (endKind_ == 1) {
			const float half = w * 1.6f;
			ctx->DrawLine(D2D1::Point2F(p.x - n.x * half, p.y - n.y * half),
				D2D1::Point2F(p.x + n.x * half, p.y + n.y * half), brush.Get(), w);
		}
		else {
			// 直径 = 线宽 × 3：1px 细线也有 3px 的圆点，否则端点小到看不清
			const float r = w * 1.5f;
			ctx->FillEllipse(D2D1::Ellipse(p, r, r), brush.Get());
		}
		};
	drawOne(false);
	drawOne(true);
}

void ShapeArrow::paint(ID2D1DeviceContext* ctx)
{
	if (poly.pts.empty()) return;
	// 线上文字处要把这条线断开：洞只剪自己这条线，交叉的别的标注不受影响
	const bool mask = win && win->pushPunchMask(ctx, this);
	bool popped = false;
	auto popMask = [&] { if (mask && !popped) { ctx->PopLayer(); popped = true; } };
	// 连线端点先贴回形状边缘（形状可能刚被拖动/缩放，甚至已经被删掉）
	ShapeLink::sync(win, poly);
	if (isBig()) {
		if (!bigPath) makeBigPath();
		if (bigPath) ctx->FillGeometry(bigPath.Get(), brush.Get());
		popMask();
		return;
	}
	// 钢笔形状按锚点生成平滑曲线；普通形状原样使用折线
	const auto pts = drawnPoints();
	if (pts.size() < 2) { popMask(); return; }
	auto factory = Ling::D2D::get()->d2dFactory.Get();
	const auto start = pts.front();
	const auto startNext = pts[1];
	const auto end = pts.back();
	const auto endPrev = pts[pts.size() - 2];
	// 趣味箭头的头部要跟着杆身走，不能按起终点连线
	D2D1_POINT_2F funTipFrom = endPrev;
	// 头部长度以线宽为基准，且不超过箭头的 16%：箭头越短，头部同步收缩，
	// 避免头部落在末端弯曲段上导致 V 形偏斜
	const float baseHeadLen = 10.f + strokeWidth * 2.f;
	const float chordLen = std::hypot(end.x - start.x, end.y - start.y);
	const float funHeadLen = std::min(baseHeadLen * 1.3f,
		std::max(chordLen * 0.16f, 14.f + strokeWidth));
	const float funHeadScale = funHeadLen / std::max(baseHeadLen, 1.f);
	if (poly.pen) {
		// 钢笔曲线直接按贝塞尔渲染，与命中/包围盒的采样几何一致
		auto path = ArrowParts::penPath(factory, poly);
		if (path) ctx->DrawGeometry(path.Get(), brush.Get(), strokeWidth, strokeStyle.Get());
	}
	else {
		drawPolyline(ctx, pts, isFun() ? &funTipFrom : nullptr, funHeadLen);
	}
	const auto headFrom = isFun() ? funTipFrom : endPrev;
	// 箭头头部：圆头同样作用到它，且永远实线
	// 圆点箭头 = 与左右箭头同一条轴线，只是两头换成实心圆（不画箭头/端杆）
	if (endKind_ == 2) {
	}
	else if (headStyle == ToolSub::ArrowAnnot) {
		auto bars = ArrowParts::annotBarsPath(factory, pts, strokeWidth);
		if (bars) ctx->DrawGeometry(bars.Get(), brush.Get(), strokeWidth, headStrokeStyle.Get());
	}
	else if (headStyle == ToolSub::ArrowBoth) {
		if (auto head = ArrowParts::openHeadPath(factory, startNext, start, strokeWidth, 1.1f))
			ctx->DrawGeometry(head.Get(), brush.Get(), strokeWidth, headStrokeStyle.Get());
		if (auto head = ArrowParts::openHeadPath(factory, endPrev, end, strokeWidth, 1.1f))
			ctx->DrawGeometry(head.Get(), brush.Get(), strokeWidth, headStrokeStyle.Get());
	}
	else {
		if (auto head = ArrowParts::openHeadPath(factory, headFrom, end, strokeWidth,
			isFun() ? funHeadScale : 1.1f))
			ctx->DrawGeometry(head.Get(), brush.Get(), strokeWidth, headStrokeStyle.Get());
	}
	// 线端装饰（平头 / 圆点）画在头部之上，端点更清楚
	paintEnds(ctx, pts);
	popMask();
}

void ShapeArrow::paintDragger(ID2D1DeviceContext* ctx)
{
	const bool dragging = poly.drag != ArrowPolyState::DragKind::None;
	// 大箭头与普通箭头同一套控点（端点/断点/虚中点）；
	// 趣味箭头、尺寸只给两个端点；钢笔式曲线也不再暴露"加折点"的虚点
	paintArrowPolyHandles(ctx, poly, win->dpi,
		brushHandleFill.Get(), brushHandleBorder.Get(), brushHandleShadow.Get(),
		dragging, !isFun() && !isDimension_ && !poly.pen);
	// 锚点模式：被选中的锚点加一圈高亮，框选范围画虚线框（与自定义形状一致）
	if (!win->anchorModeActive() || !anchorEditable()) return;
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
}

D2D1_RECT_F ShapeArrow::marqueeRect() const
{
	return D2D1::RectF(std::min(marqueePress_.x, marqueeCur_.x), std::min(marqueePress_.y, marqueeCur_.y),
		std::max(marqueePress_.x, marqueeCur_.x), std::max(marqueePress_.y, marqueeCur_.y));
}

int ShapeArrow::anchorIndexAt(float x, float y, float pad) const
{
	int best = -1;
	float bestD = pad;
	for (int i = 0; i < (int)poly.pts.size(); ++i) {
		const float d = std::hypot(x - poly.pts[(size_t)i].x, y - poly.pts[(size_t)i].y);
		if (d <= bestD) { bestD = d; best = i; }
	}
	return best;
}

bool ShapeArrow::anchorMarqueeBegin(float x, float y)
{
	if (!win->anchorModeActive() || !anchorEditable()) return false;
	selAnchors_.clear();
	anchorMarquee_ = true;
	marqueePress_ = D2D1::Point2F(x, y);
	marqueeCur_ = marqueePress_;
	return true;
}

int ShapeArrow::hoverFromHit(const ArrowHitInfo& h) const
{
	if (h.kind == ArrowHitInfo::Start) return 0;
	if (h.kind == ArrowHitInfo::End) return 1;
	if (h.kind == ArrowHitInfo::Break && h.insertAfter >= 0) return 100 + h.insertAfter;
	if (h.kind == ArrowHitInfo::Break) return 10 + std::max(0, h.pointIndex);
	if (h.kind == ArrowHitInfo::Move) return 8;
	return -1;
}

std::vector<float> ShapeArrow::editSnapshot() const
{
	std::vector<float> s{ strokeWidth, (float)poly.pts.size() };
	s.reserve(2 + poly.pts.size() * 2);
	for (const auto& p : poly.pts) {
		s.push_back(p.x);
		s.push_back(p.y);
	}
	return s;
}

void ShapeArrow::applyEditSnapshot(const std::vector<float>& s)
{
	if (s.size() < 2) return;
	strokeWidth = s[0];
	const int n = std::max(0, (int)s[1]);
	poly.pts.clear();
	for (int i = 0; i < n; ++i) {
		const size_t base = 2 + (size_t)i * 2;
		if (base + 1 >= s.size()) break;
		poly.pts.push_back({ s[base], s[base + 1] });
	}
	rebuild();
}

bool ShapeArrow::translateBy(float dx, float dy)
{
	poly.translate(dx, dy);
	rebuild();
	return true;
}

D2D1_RECT_F ShapeArrow::bounds() const
{
	if (poly.pts.empty()) return D2D1::RectF(0.f, 0.f, -1.f, -1.f);
	const std::vector<D2D1_POINT_2F> drawn = (poly.pen || curved_) ? drawnPoints() : poly.pts;
	if (drawn.empty()) return D2D1::RectF(0.f, 0.f, -1.f, -1.f);
	float l = drawn[0].x, t = drawn[0].y, r = l, b = t;
	for (const auto& p : drawn) {
		l = (std::min)(l, p.x); t = (std::min)(t, p.y);
		r = (std::max)(r, p.x); b = (std::max)(b, p.y);
	}
	// 大箭头/趣味箭头的身宽和圈会超出折线本身，按线宽放宽；
	// 趣味箭头的圈比杆身宽一圈，单独给更大的余量（框选/组选框不裁掉它）
	const float pad = isFun() ? (std::max)(12.f * win->dpi, strokeWidth * 4.f)
		: (std::max)(8.f * win->dpi, strokeWidth * 2.5f);
	return D2D1::RectF(l - pad, t - pad, r + pad, b + pad);
}

bool ShapeArrow::rotateBy(float pivotX, float pivotY, float deltaRad)
{
	if (poly.pts.empty()) return false;
	for (auto& p : poly.pts) p = rotatePoint(p.x, p.y, pivotX, pivotY, deltaRad);
	rebuild();
	return true;
}

bool ShapeArrow::scaleBy(float pivotX, float pivotY, float angleRad, float sx, float sy)
{
	if (poly.pts.empty()) return false;
	for (auto& p : poly.pts) p = scalePoint(p.x, p.y, pivotX, pivotY, angleRad, sx, sy);
	rebuild();
	return true;
}

void ShapeArrow::mouseDrag(const float x, const float y)
{
	// 框选锚点：只更新选框，松手时才结算
	if (anchorMarquee_) {
		marqueeCur_ = D2D1::Point2F(x, y);
		win->refresh();
		return;
	}
	// 锚点整组拖动：按按下时的快照 + 统一位移
	if (draggingAnchors_ && !anchorDragOrigin_.empty()) {
		poly.pts = anchorDragOrigin_;
		const float dx = x - anchorDragPress_.x, dy = y - anchorDragPress_.y;
		for (int i : selAnchors_) {
			if (i < 0 || i >= (int)poly.pts.size()) continue;
			poly.pts[(size_t)i] = D2D1::Point2F(
				anchorDragOrigin_[(size_t)i].x + dx, anchorDragOrigin_[(size_t)i].y + dy);
		}
		rebuild();
		return;
	}
	if (poly.drag == ArrowPolyState::DragKind::None) return;
	float mx = x, my = y;
	const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
	if (shiftDown && poly.dragFree
		&& (poly.drag == ArrowPolyState::DragKind::Start || poly.drag == ArrowPolyState::DragKind::End)
		&& poly.dragOrigin.size() >= 2) {
		const auto pivot = (poly.drag == ArrowPolyState::DragKind::Start)
			? poly.dragOrigin.back() : poly.dragOrigin.front();
		constrainToEightDirections(pivot.x, pivot.y, x, y, mx, my);
	}
	poly.dragTo(mx, my);
	// 联动只由"起笔落在矩形里"产生（mouseDown 里那次 bindAtEndpoint），
	// 所以拖这一端只做两件事：已连上的沿边缘滑，没连上的就跟手。
	ShapeLink::dragEndpoint(win, poly, creating, mx, my);
	rebuild();
}

void ShapeArrow::mouseDown(const float x, const float y)
{
	// 锚点模式：按在锚点上拖锚点（已框选则整组一起动），按在别处起框选
	if (win->anchorModeActive() && isSelected() && anchorEditable()) {
		if (hoverDraggerIndex >= 100) {
			const int ai = std::clamp(hoverDraggerIndex - 100, 0, (int)poly.pts.size() - 1);
			if (std::find(selAnchors_.begin(), selAnchors_.end(), ai) == selAnchors_.end()) {
				selAnchors_.clear();
				selAnchors_.push_back(ai);
			}
			draggingAnchors_ = true;
			anchorDragPress_ = D2D1::Point2F(x, y);
			anchorDragOrigin_ = poly.pts;
			return;
		}
		anchorMarqueeBegin(x, y);
		return;
	}
	selAnchors_.clear();
	// 只有"新建箭头"这一步才允许把折线重置成一个点。已选中的箭头被再点一下时，
	// 若它的 hoverDraggerIndex 恰好是 -1（比如刚编辑过线上文字、没跑过 mouseMove），
	// 旧代码会 setTwo(点,点) —— 整条箭头被缩成一团（只剩三个控点挤在一起）
	if ((hoverDraggerIndex == -1 && !isSelected()) || poly.pts.size() < 2) {
		poly.setTwo(x, y, x, y);
		creating = true;
		// 落点落在矩形/椭圆里就从那儿起笔（端点吸附到形状边缘）
		ShapeLink::bindAtEndpoint(win, poly, true, x, y);
		lastHit.kind = ArrowHitInfo::End;
		lastHit.pointIndex = 1;
		lastHit.insertAfter = -1;
		hoverDraggerIndex = 1;
		poly.beginDrag(lastHit, x, y);
		poly.dragFree = true; // 落笔始终自由拖终点
		rebuild();
		return;
	}
	creating = false;
	poly.beginDrag(lastHit, x, y);
	rebuild();
}

void ShapeArrow::mouseUp(const float x, const float y)
{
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
		return;
	}
	if (draggingAnchors_) {
		draggingAnchors_ = false;
		anchorDragOrigin_.clear();
		poly.endDrag();
		rebuild();
		return;
	}
	(void)x; (void)y;
	// 点击虚中点后几乎没拖：去掉共线折点，避免无意义拐点造成外形毛刺/缺口
	if (poly.drag == ArrowPolyState::DragKind::Break && poly.dragOrigin.size() == poly.pts.size()
		&& poly.dragPointIndex > 0 && poly.dragPointIndex + 1 < (int)poly.pts.size()) {
		const auto& a = poly.pts[poly.dragPointIndex - 1];
		const auto& b = poly.pts[poly.dragPointIndex];
		const auto& c = poly.pts[poly.dragPointIndex + 1];
		const float move = std::hypot(b.x - poly.dragOrigin[poly.dragPointIndex].x,
			b.y - poly.dragOrigin[poly.dragPointIndex].y);
		const float ab = std::hypot(b.x - a.x, b.y - a.y);
		const float bc = std::hypot(c.x - b.x, c.y - b.y);
		const float ac = std::hypot(c.x - a.x, c.y - a.y);
		if (move < 3.f * win->dpi && ab + bc <= ac + 1.5f * win->dpi)
			poly.pts.erase(poly.pts.begin() + poly.dragPointIndex);
	}
	poly.endDrag();
	creating = false;
	ensureMinLength();
	ShapeLink::sync(win, poly);   // 收尾：端点再贴一次边缘（ensureMinLength 可能动过它）
	rebuild();
}

bool ShapeArrow::hitFunBody(float x, float y) const
{
	if (!isFun() || poly.pts.size() < 2) return false;
	auto factory = Ling::D2D::get()->d2dFactory.Get();
	if (!factory) return false;
	const auto start = poly.front();
	const auto end = poly.back();
	const auto endPrev = poly.pts[poly.pts.size() - 2];
	D2D1_POINT_2F tipFrom = endPrev;
	const float baseHeadLen = 10.f + strokeWidth * 2.f;
	const float chordLen = std::hypot(end.x - start.x, end.y - start.y);
	const float headLen = std::min(baseHeadLen * 1.3f,
		std::max(chordLen * 0.16f, 14.f + strokeWidth));
	const float headScale = headLen / std::max(baseHeadLen, 1.f);
	const float tol = strokeWidth * 0.5f + 6.f * win->dpi;
	auto test = [&](ID2D1Geometry* geo) {
		if (!geo) return false;
		BOOL inside = FALSE;
		const D2D1_POINT_2F p{ x, y };
		return geo->StrokeContainsPoint(p, tol, nullptr, nullptr, &inside) == S_OK && inside;
	};
	auto shaft = ArrowParts::funShaftPath(factory, poly.pts, funLoopScale, funLoopRot, &tipFrom, headLen);
	if (test(shaft.Get())) return true;
	auto head = ArrowParts::openHeadPath(factory, tipFrom, end, strokeWidth, headScale);
	return test(head.Get());
}

bool ShapeArrow::hitBody(float x, float y)
{
	if (poly.pen || curved_) {
		// 曲线（钢笔 / 曲线箭头）偏离锚点连线，命中按实际绘制路径判
		const auto pts = drawnPoints();
		const float tol = strokeWidth * 0.5f + 6.f * win->dpi;
		for (size_t i = 1; i < pts.size(); i++) {
			if (ArrowPolyState::pointToSegDist(x, y, pts[i - 1], pts[i]) <= tol) return true;
		}
		return false;
	}
	if (poly.hit(x, y, win->dpi, false, false).kind != ArrowHitInfo::None) return true;
	return hitFunBody(x, y);
}

void ShapeArrow::mouseMove(const float x, const float y)
{
	ShapeLink::sync(win, poly);   // 命中/悬停都按"贴回边缘之后"的端点算
	// 锚点模式：只做锚点拖拽与框选（与自定义形状同一套），不再给端点/断点/整体移动
	if (win->anchorModeActive() && isSelected() && anchorEditable()) {
		const int ai = anchorIndexAt(x, y, 7.f * win->dpi);
		if (ai >= 0) {
			hoverDraggerIndex = 100 + ai;
			return;
		}
		const auto b = bounds();
		const float pad = 4.f * win->dpi;
		hoverDraggerIndex = (x >= b.left - pad && x <= b.right + pad
			&& y >= b.top - pad && y <= b.bottom + pad) ? 8 : -1;
		return;
	}
	selAnchors_.clear();   // 离开锚点模式：清掉锚点高亮，下次进入不残留
	anchorMarquee_ = false;
	const bool dragging = poly.drag != ArrowPolyState::DragKind::None;
	// 大箭头与普通箭头同一套命中/断点逻辑；趣味箭头、尺寸保持两点式，不响应"加点"
	const bool allowVirtual = isSelected() && !isFun() && !isDimension_ && !poly.pen;
	lastHit = poly.hit(x, y, win->dpi, dragging, allowVirtual);
	// 趣味箭头画出来的杆身/圈比折线粗得多：中心线 ±8px 之外也要能命中，
	// 否则点着看得见的笔画却选不中/拖不动。
	if (isFun() && lastHit.kind == ArrowHitInfo::None && hitFunBody(x, y))
		lastHit.kind = ArrowHitInfo::Move;
	if (poly.pen && lastHit.kind == ArrowHitInfo::None && hitBody(x, y))
		lastHit.kind = ArrowHitInfo::Move;
	if (lastHit.kind == ArrowHitInfo::Break && lastHit.insertAfter >= 0)
		poly.breakHoverKey = lastHit.insertAfter + 1000;
	else if (lastHit.kind == ArrowHitInfo::Break)
		poly.breakHoverKey = lastHit.pointIndex;
	else
		poly.breakHoverKey = -1;
	hoverDraggerIndex = hoverFromHit(lastHit);
	// 禁止在 mouseMove 里同步 refresh：会与 WM_SETCURSOR 重入卡死
}

void ShapeArrow::mouseWheel(const float x, const float y, const short delta)
{
	(void)x; (void)y;
	auto next = strokeWidth + (delta < 0 ? -win->dpi : win->dpi);
	auto applied = win->toolSub->setShapeSliderVal(L"arrow", next);
	if (applied == strokeWidth) return;
	strokeWidth = applied;
	ensureStrokeStyle();
	rebuild();
	win->refresh();
}

void ShapeArrow::setCursor()
{
	if (applyUnselectedHoverCursor()) return;
	// 控点（端点/断点）：点按手型；杆身：移动
	if (hoverDraggerIndex == 0 || hoverDraggerIndex == 1 || hoverDraggerIndex >= 10)
		SetCursor(LoadCursor(nullptr, IDC_HAND));
	else if (hoverDraggerIndex == 8 && win->anchorModeActive())
		SetCursor(LoadCursor(nullptr, IDC_CROSS));
	else if (hoverDraggerIndex == 8)
		SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
	else
		SetCursor(LoadCursor(nullptr, IDC_ARROW));
}

bool ShapeArrow::hitErase(const float x, const float y)
{
	return hitBody(x, y);
}

void ShapeArrow::constrainToEightDirections(const float anchorX, const float anchorY, const float mouseX, const float mouseY, float& targetX, float& targetY)
{
	float dx = mouseX - anchorX;
	float dy = mouseY - anchorY;
	float absX = fabsf(dx);
	float absY = fabsf(dy);
	if (absY <= absX * 0.41421356237f) {
		targetX = anchorX + dx;
		targetY = anchorY;
	}
	else if (absX <= absY * 0.41421356237f) {
		targetX = anchorX;
		targetY = anchorY + dy;
	}
	else {
		float span = absX > absY ? absX : absY;
		targetX = anchorX + (dx >= 0.f ? span : -span);
		targetY = anchorY + (dy >= 0.f ? span : -span);
	}
}
