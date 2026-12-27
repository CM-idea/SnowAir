#include "pch.h"
#include "App.h"
#include "Util.h"
#include "History.h"
#include "Win/AnnotHost.h"
#include "Tool/ToolSub.h"
#include "ShapeText.h"
#include "RoundBox.h"
#include "LinkGeom.h"
#include "../Lang.h"
#include <random>

using Microsoft::WRL::ComPtr;

namespace {
	// 编辑插入符的颜色：主题绿（与选中控点的描边同一支绿 0x34C759）。
	// 用文字自身的颜色（白/黑）在深浅底图上都不够显眼，绿色一眼能看见。
	constexpr uint32_t kCaretColor{ 0x34C759 };

	// 把 GetGlyphRunOutline 吐出的字形轮廓平移到该 run 的 baseline 位置。
	// IDWriteGeometrySink 就是 ID2D1SimplifiedGeometrySink；这里只做点坐标平移。
	class OffsetGeometrySink final : public ID2D1SimplifiedGeometrySink
	{
	public:
		OffsetGeometrySink(ID2D1SimplifiedGeometrySink* sink, float ox, float oy)
			: sink_(sink), ox_(ox), oy_(oy) {
			sink_->AddRef();
		}
		~OffsetGeometrySink() { sink_->Release(); }

		STDMETHOD_(ULONG, AddRef)() override { return InterlockedIncrement(&ref_); }
		STDMETHOD_(ULONG, Release)() override {
			const ULONG n = InterlockedDecrement(&ref_);
			if (n == 0) delete this;
			return n;
		}
		STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override {
			if (!ppv) return E_POINTER;
			if (riid == __uuidof(IUnknown) || riid == __uuidof(ID2D1SimplifiedGeometrySink)) {
				*ppv = this;
				AddRef();
				return S_OK;
			}
			*ppv = nullptr;
			return E_NOINTERFACE;
		}

		STDMETHOD_(void, SetFillMode)(D2D1_FILL_MODE fillMode) override { sink_->SetFillMode(fillMode); }
		STDMETHOD_(void, SetSegmentFlags)(D2D1_PATH_SEGMENT vertexFlags) override { sink_->SetSegmentFlags(vertexFlags); }
		STDMETHOD_(void, BeginFigure)(D2D1_POINT_2F startPoint, D2D1_FIGURE_BEGIN figureBegin) override {
			sink_->BeginFigure(pt(startPoint), figureBegin);
		}
		STDMETHOD_(void, AddLines)(const D2D1_POINT_2F* points, UINT32 pointsCount) override {
			if (!points || pointsCount == 0) return;
			std::vector<D2D1_POINT_2F> tmp(points, points + pointsCount);
			for (auto& p : tmp) p = pt(p);
			sink_->AddLines(tmp.data(), pointsCount);
		}
		STDMETHOD_(void, AddBeziers)(const D2D1_BEZIER_SEGMENT* beziers, UINT32 beziersCount) override {
			if (!beziers || beziersCount == 0) return;
			std::vector<D2D1_BEZIER_SEGMENT> tmp(beziers, beziers + beziersCount);
			for (auto& b : tmp) {
				b.point1 = pt(b.point1);
				b.point2 = pt(b.point2);
				b.point3 = pt(b.point3);
			}
			sink_->AddBeziers(tmp.data(), beziersCount);
		}
		STDMETHOD_(void, EndFigure)(D2D1_FIGURE_END figureEnd) override { sink_->EndFigure(figureEnd); }
		STDMETHOD(Close)() override { return sink_->Close(); }

	private:
		D2D1_POINT_2F pt(D2D1_POINT_2F p) const { return D2D1::Point2F(p.x + ox_, p.y + oy_); }
		ID2D1SimplifiedGeometrySink* sink_{};
		float ox_{}, oy_{};
		LONG ref_{ 1 };
	};

	class TextOutlineRenderer final : public IDWriteTextRenderer
	{
	public:
		explicit TextOutlineRenderer(ID2D1SimplifiedGeometrySink* sink) : sink_(sink) {}

		STDMETHOD_(ULONG, AddRef)() override { return InterlockedIncrement(&ref_); }
		STDMETHOD_(ULONG, Release)() override {
			const ULONG n = InterlockedDecrement(&ref_);
			if (n == 0) delete this;
			return n;
		}
		STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override {
			if (!ppv) return E_POINTER;
			if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteTextRenderer)) {
				*ppv = this;
				AddRef();
				return S_OK;
			}
			*ppv = nullptr;
			return E_NOINTERFACE;
		}

		STDMETHOD(IsPixelSnappingDisabled)(void*, BOOL* disabled) override {
			if (disabled) *disabled = TRUE;
			return S_OK;
		}
		STDMETHOD(GetCurrentTransform)(void*, DWRITE_MATRIX* transform) override {
			if (transform) *transform = DWRITE_MATRIX{ 1.f, 0.f, 0.f, 1.f, 0.f, 0.f };
			return S_OK;
		}
		STDMETHOD(GetPixelsPerDip)(void*, FLOAT* ppd) override {
			if (ppd) *ppd = 1.f;
			return S_OK;
		}
		STDMETHOD(DrawGlyphRun)(void*, FLOAT baselineOriginX, FLOAT baselineOriginY,
			DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN* glyphRun,
			const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown*) override {
			if (!glyphRun || !glyphRun->fontFace || !glyphRun->glyphCount) return S_OK;
			auto* sink = new OffsetGeometrySink(sink_, baselineOriginX, baselineOriginY);
			const HRESULT hr = glyphRun->fontFace->GetGlyphRunOutline(
				glyphRun->fontEmSize,
				glyphRun->glyphIndices,
				glyphRun->glyphAdvances,
				glyphRun->glyphOffsets,
				glyphRun->glyphCount,
				glyphRun->isSideways,
				(glyphRun->bidiLevel & 1) != 0,
				sink);
			sink->Release();
			return hr;
		}
		STDMETHOD(DrawUnderline)(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override {
			return S_OK;
		}
		STDMETHOD(DrawStrikethrough)(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) override {
			return S_OK;
		}
		STDMETHOD(DrawInlineObject)(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override {
			return S_OK;
		}

	private:
		ID2D1SimplifiedGeometrySink* sink_{};
		LONG ref_{ 1 };
	};
}

ShapeText::ShapeText(AnnotHost* win, bool bubble, bool burst) : ShapeBase(win),
	borderPadding{ 6.f * win->dpi },
	bubble_{ bubble && !burst },
	burst_{ burst },
	draggers(4, D2D1::RectF(0, 0, 0, 0))
{
	setAttr();
	float dashes[] = { 2.f, 2.f };
	Ling::D2D::get()->d2dFactory->CreateStrokeStyle(
		D2D1::StrokeStyleProperties(
			D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_ROUND,
			D2D1_LINE_JOIN_MITER, 10.f, D2D1_DASH_STYLE_CUSTOM, 0.f),
		dashes, ARRAYSIZE(dashes), dashedStrokeStyle.GetAddressOf());
	if (isFrame()) {
		// 气泡 / 爆裂：字号与文字工具默认字号一致（标注滑条是线宽，不是字号），
		// 描边用标注的线宽。默认不再塞「请输入文字」：空框就是空框，创建后直接进编辑显示光标
		fontSize = 24.f * win->dpi;
		bubbleRadius_ = 14.f * win->dpi;
		bubbleStroke_ = std::max(1.f, win->toolSub->getSliderVal());
		// 气泡 / 爆裂属于「标注」组：线型读标注组自己的虚线 / 圆头
		frameDash_ = win->toolSub->isLineDash;
		frameRound_ = win->toolSub->isLineRound;
		updateFrameStyle();   // 落笔这一刻取工具条当前的虚线/圆头状态
		if (burst_) initBurstJitter();
		// 气泡 / 爆裂的文字：右栏输入框里预填过内容就直接带上
		if (!win->toolSub->lineFrameText.empty()) text = win->toolSub->lineFrameText;
		makeTextLayout();
		syncRectFromLayout();
		if (bubble_) updateBubbleTail();
	}
}

ShapeText::~ShapeText() {}

void ShapeText::updateDraggers()
{
	const float half = draggerSize * 0.5f;
	const D2D1_RECT_F sr = selectionRect(rect);
	draggers[0] = D2D1::RectF(sr.left - half, sr.top - half, sr.left + half, sr.top + half);
	draggers[1] = D2D1::RectF(sr.right - half, sr.top - half, sr.right + half, sr.top + half);
	draggers[2] = D2D1::RectF(sr.left - half, sr.bottom - half, sr.left + half, sr.bottom + half);
	draggers[3] = D2D1::RectF(sr.right - half, sr.bottom - half, sr.right + half, sr.bottom + half);
}

void ShapeText::syncRectFromLayout()
{
	float textW = 0.f, textH = 0.f;
	if (textLayout && !text.empty()) {
		DWRITE_TEXT_METRICS m{};
		textLayout->GetMetrics(&m);
		textW = m.widthIncludingTrailingWhitespace;
		textH = m.height;
	}
	if (isFrame()) {
		// 气泡/爆裂：只保证装得下文字（四周留白 + 最小尺寸），不把用户拖大的框缩回去
		const float pad = 16.f * win->dpi;
		const float minW = std::max(textW + pad * 2.f, 120.f * win->dpi);
		const float minH = std::max(textH + pad * 2.f, 52.f * win->dpi);
		if (rect.right - rect.left < minW) rect.right = rect.left + minW;
		if (rect.bottom - rect.top < minH) rect.bottom = rect.top + minH;
		if (bubble_) updateBubbleTail();
		updateDraggers();
		return;
	}
	if (!textLayout) return;
	rect.right = rect.left + textW + borderPadding * 2.f;
	// 线上文字（行距被压过）要把最后一行下伸的那点余量补进高度，否则洞/编辑框比字矮
	rect.bottom = rect.top + textH + (attachTo ? attachLineSlack : 0.f) + borderPadding * 2.f;
	updateDraggers();
}

// 气泡外框：圆角矩形 + 尾巴，**一条闭合路径**画出。
// 不用"圆角矩形 ∪ 三角形"：并集在圆角处会留接缝（底边落在直边上就悬空、落在弧上就露弦）。
// 现在沿圆角轮廓按角度走一圈，走到"嘴"（尾巴根部）时跳过那一小段，直接连到尾巴尖 ——
// 轮廓与尾巴天然是同一条线，任何圆角大小、任何尾巴位置都接得上。
ComPtr<ID2D1PathGeometry> ShapeText::buildBubbleGeometry() const
{
	constexpr float kPi = 3.14159265358979323846f;
	auto factory = Ling::D2D::get()->d2dFactory.Get();
	const float w = rect.right - rect.left;
	const float h = rect.bottom - rect.top;
	if (!factory || w < 1.f || h < 1.f) return nullptr;
	const float rr = std::min(bubbleRadius_, std::min(w, h) * 0.5f);
	const float radii[4]{ rr, rr, rr, rr };
	const float hw = w * 0.5f, hh = h * 0.5f;
	const float cx = (rect.left + rect.right) * 0.5f;
	const float cy = (rect.top + rect.bottom) * 0.5f;
	// 尾巴尖在框内：不画尾巴
	const bool tailInside = bubbleTail_.x > rect.left && bubbleTail_.x < rect.right
		&& bubbleTail_.y > rect.top && bubbleTail_.y < rect.bottom;
	if (tailInside) return RoundBox::build(factory, rect, radii);

	const float hb = std::min(std::max(8.f * win->dpi, std::min(w, h) * 0.09f), std::min(w, h) * 0.3f);
	float dx = bubbleTail_.x - cx, dy = bubbleTail_.y - cy;
	if (std::fabs(dx) < 1e-4f && std::fabs(dy) < 1e-4f) dy = 1.f;
	const float th = std::atan2(dy, dx);
	const float radiiO[4]{ rr, rr, rr, rr };
	// 轮廓上按方向角取点（直边/圆角统一由 LinkGeom 算，和采样用同一套数学）
	auto edgeAt = [&](float a, D2D1_POINT_2F& out) {
		D2D1_POINT_2F p{};
		if (!LinkGeom::edgeOnRect(hw, hh, radiiO, a, p)) return false;
		out = D2D1_POINT_2F{ cx + p.x, cy + p.y };
		return true;
	};
	D2D1_POINT_2F pMid{};
	if (!edgeAt(th, pMid)) return RoundBox::build(factory, rect, radii);
	// 嘴的半角宽：轮廓上的弦长 ≈ 2R·sin(delta)
	const float R = std::max(1.f, std::hypot(pMid.x - cx, pMid.y - cy));
	const float delta = std::atan2(hb, R);
	const float mouthA = th + delta;              // 嘴的一侧
	const float span = 2.f * kPi - 2.f * delta;   // 绕轮廓一圈（跳过嘴）

	ComPtr<ID2D1PathGeometry> path;
	if (FAILED(factory->CreatePathGeometry(path.GetAddressOf())) || !path) return nullptr;
	ComPtr<ID2D1GeometrySink> sink;
	if (FAILED(path->Open(sink.GetAddressOf())) || !sink) return nullptr;
	sink->SetFillMode(D2D1_FILL_MODE_WINDING);
	D2D1_POINT_2F start{};
	if (!edgeAt(mouthA, start)) return RoundBox::build(factory, rect, radii);
	sink->BeginFigure(start, D2D1_FIGURE_BEGIN_FILLED);
	const int steps = 480;   // 约 0.75° 一段：圆弧看不出棱角
	for (int i = 1; i <= steps; i++) {
		D2D1_POINT_2F p{};
		if (!edgeAt(mouthA + span * (float)i / (float)steps, p)) continue;
		sink->AddLine(p);
	}
	sink->AddLine(bubbleTail_);   // 嘴的另一侧直接连到尾巴尖
	sink->EndFigure(D2D1_FIGURE_END_CLOSED);
	sink->Close();
	return path;
}

// 每个爆裂一份固定随机参数：每段 2 个系数 —— 弧度伸缩 + 沿弦法线的小偏移。
// 顶点/端点保持模板原样，所以抖动只改变"每条弧鼓多少"，不会把尖角拉出毛刺。
// 只在创建时生成一次，之后 resize/重绘都用同一份。
void ShapeText::initBurstJitter()
{
	std::random_device rd;
	std::mt19937 gen(rd());
	std::uniform_real_distribution<float> dist(-1.f, 1.f);
	burstJitter_.assign(16 * 2, 0.f);
	for (auto& v : burstJitter_) v = dist(gen);
}

// 爆裂外框：直接采用产品给的 Vector 74.svg 路径（637×521 的 16 段三次贝塞尔），
// 按当前 rect 等比铺满；每个实例只对"弧的鼓度"做固定随机化，顶点位置不动。
ComPtr<ID2D1PathGeometry> ShapeText::buildBurstGeometry() const
{
	auto factory = Ling::D2D::get()->d2dFactory.Get();
	const float w = rect.right - rect.left;
	const float h = rect.bottom - rect.top;
	if (!factory || w < 1.f || h < 1.f) return nullptr;
	constexpr float kSvgW = 637.f, kSvgH = 521.f;
	const float sx = w / kSvgW, sy = h / kSvgH;
	struct Cubic {
		float c1x, c1y, c2x, c2y, x, y;
	};
	// Vector 74.svg：M 182.424 1.334 + 16×C … Z
	static const Cubic segs[] = {
		{ 182.424f,   1.334f, 181.681f,  71.072f, 152.281f, 123.086f },
		{ 122.880f, 175.100f,   1.567f, 163.536f,   1.567f, 163.536f },
		{   1.567f, 163.536f,  66.912f, 196.215f,  70.179f, 251.479f },
		{  73.445f, 306.744f,  15.953f, 346.667f,  15.953f, 346.667f },
		{  15.953f, 346.667f, 109.368f, 322.828f, 142.035f, 371.591f },
		{ 174.702f, 420.354f, 152.281f, 504.534f, 152.281f, 504.534f },
		{ 152.281f, 504.534f, 223.332f, 424.424f, 318.067f, 437.428f },
		{ 412.801f, 450.431f, 438.638f, 519.334f, 438.638f, 519.334f },
		{ 438.638f, 519.334f, 425.335f, 429.836f, 477.423f, 399.796f },
		{ 529.512f, 369.755f, 605.794f, 389.834f, 605.794f, 389.834f },
		{ 605.794f, 389.834f, 549.408f, 321.063f, 552.675f, 262.548f },
		{ 555.942f, 204.032f, 634.567f, 163.536f, 634.567f, 163.536f },
		{ 634.567f, 163.536f, 556.908f, 179.790f, 501.374f, 134.278f },
		{ 445.840f,  88.766f, 468.781f,   1.334f, 468.781f,   1.334f },
		{ 468.781f,   1.334f, 441.361f,  68.162f, 333.560f,  87.667f },
		{ 225.758f, 107.172f, 182.424f,   1.334f, 182.424f,   1.334f },
	};
	auto X = [&](float v) { return rect.left + v * sx; };
	auto Y = [&](float v) { return rect.top + v * sy; };
	const bool jittered = burstJitter_.size() >= 16 * 2;
	// 八个尖角统一修成 45° 尖角（和星形一样），而不是让两条曲线在尖点处几乎相切：
	// 取尖点两侧的谷点，算"向内的角平分线"，把两条切向各偏 22.5°。
	// 这样 miter 比例只有约 2.6，尖得干净，不会像原路径的 8° cusp 那样甩长刺。
	struct V2 { float x, y; };
	auto vnorm = [](V2 v) { const float l = std::hypot(v.x, v.y); return l > 1e-5f ? V2{ v.x / l, v.y / l } : V2{ 1.f, 0.f }; };
	auto vrot = [](V2 v, float a) {
		const float c = std::cos(a), s = std::sin(a);
		return V2{ v.x * c - v.y * s, v.x * s + v.y * c };
	};
	auto vdot = [](V2 a, V2 b) { return a.x * b.x + a.y * b.y; };
	D2D1_POINT_2F c1Sharp[16]{}, c2Sharp[16]{};
	bool hasC1[16]{}, hasC2[16]{};
	static const int tipSegs[] = { 1, 3, 5, 7, 9, 11, 13, 15 };
	for (int k : tipSegs) {
		D2D1_POINT_2F tip, prev, next;
		if (k == 15) {
			tip = D2D1::Point2F(182.424f, 1.334f);
			prev = D2D1::Point2F(segs[14].x, segs[14].y);
			next = D2D1::Point2F(segs[0].x, segs[0].y);
		}
		else {
			tip = D2D1::Point2F(segs[k].x, segs[k].y);
			prev = D2D1::Point2F(segs[k - 1].x, segs[k - 1].y);
			next = D2D1::Point2F(segs[k + 1].x, segs[k + 1].y);
		}
		const V2 up{ prev.x - tip.x, prev.y - tip.y };
		const V2 un{ next.x - tip.x, next.y - tip.y };
		const float lp = std::hypot(up.x, up.y), ln = std::hypot(un.x, un.y);
		if (lp < 1e-3f || ln < 1e-3f) continue;
		const V2 b = vnorm(V2{ up.x + un.x, up.y + un.y });
		const V2 a = vrot(b, 0.39269908f);    // +22.5°
		const V2 c = vrot(b, -0.39269908f);   // -22.5°
		const bool aIsPrev = vdot(a, up) > vdot(c, up);
		const V2 ePrev = aIsPrev ? a : c;
		const V2 eNext = aIsPrev ? c : a;
		const float L = 0.26f * std::min(lp, ln);
		c2Sharp[k] = D2D1::Point2F(tip.x + ePrev.x * L, tip.y + ePrev.y * L);
		hasC2[k] = true;
		const int outSeg = (k + 1) % 16;
		c1Sharp[outSeg] = D2D1::Point2F(tip.x + eNext.x * L, tip.y + eNext.y * L);
		hasC1[outSeg] = true;
	}
	ComPtr<ID2D1PathGeometry> path;
	if (FAILED(factory->CreatePathGeometry(path.GetAddressOf())) || !path) return nullptr;
	ComPtr<ID2D1GeometrySink> sink;
	if (FAILED(path->Open(sink.GetAddressOf())) || !sink) return nullptr;
	sink->SetFillMode(D2D1_FILL_MODE_WINDING);
	sink->BeginFigure(D2D1::Point2F(X(182.424f), Y(1.334f)), D2D1_FIGURE_BEGIN_FILLED);
	for (size_t i = 0; i < ARRAYSIZE(segs); ++i) {
		const auto& s = segs[i];
		const float startX = (i == 0) ? 182.424f : segs[i - 1].x;
		const float startY = (i == 0) ? 1.334f : segs[i - 1].y;
		float c1x = s.c1x, c1y = s.c1y, c2x = s.c2x, c2y = s.c2y;
		if (jittered) {
			// 每个弧：控制点绕"弦中点"伸缩 ±12%，再沿弦法线整体平移 ±3 SVG 单位。
			// 端点不参与，所以弧怎么变都还是接在原来的尖角上，不会多出毛刺。
			const float* j = &burstJitter_[i * 2];
			const float mx = (startX + s.x) * 0.5f, my = (startY + s.y) * 0.5f;
			const float k = 1.f + j[0] * 0.12f;
			c1x = mx + (c1x - mx) * k;
			c1y = my + (c1y - my) * k;
			c2x = mx + (c2x - mx) * k;
			c2y = my + (c2y - my) * k;
			const float dx = s.x - startX, dy = s.y - startY;
			const float len = std::hypot(dx, dy);
			if (len > 1e-3f) {
				const float t = j[1] * 3.f;
				const float nx = -dy / len * t, ny = dx / len * t;
				c1x += nx; c1y += ny;
				c2x += nx; c2y += ny;
			}
		}
		// 尖角处的切向覆盖抖动结果：保证每个爆裂的 8 个尖都是 45°，但弧身仍各不相同
		if (hasC1[i]) { c1x = c1Sharp[i].x; c1y = c1Sharp[i].y; }
		if (hasC2[i]) { c2x = c2Sharp[i].x; c2y = c2Sharp[i].y; }
		sink->AddBezier(D2D1::BezierSegment(
			D2D1::Point2F(X(c1x), Y(c1y)),
			D2D1::Point2F(X(c2x), Y(c2y)),
			D2D1::Point2F(X(s.x), Y(s.y))));
	}
	sink->EndFigure(D2D1_FIGURE_END_CLOSED);
	sink->Close();
	return path;
}

ComPtr<ID2D1PathGeometry> ShapeText::buildFrameGeometry() const
{
	if (burst_) return buildBurstGeometry();
	if (bubble_) return buildBubbleGeometry();
	return nullptr;
}

void ShapeText::updateFrameStyle()
{
	frameStyle_.Reset();
	if (!isFrame() || !win || !win->toolSub) return;
	auto factory = Ling::D2D::get()->d2dFactory.Get();
	if (!factory) return;
	// 只在落笔与二次选中修改样式时调用（见 applyStyle）；绘制路径不做逐帧同步。
	const bool dashed = frameDash_;
	const bool roundCap = frameRound_;
	// 圆头开关同时管端点与连接点：开 = 圆头 + 圆角连接；
	// 关 = 平头 + 斜接 —— 气泡的尾巴尖、爆裂的尖角都是「连接点」，
	// 关掉圆头时必须是尖的（以前气泡固定用圆角连接，尾巴看着默认就是圆的）
	const auto cap = roundCap ? D2D1_CAP_STYLE_ROUND : D2D1_CAP_STYLE_FLAT;
	const auto join = roundCap ? D2D1_LINE_JOIN_ROUND : D2D1_LINE_JOIN_MITER;
	const float sw = std::max(bubbleStroke_, 1.f);
	if (dashed) {
		const float gap = 6.f + (roundCap ? sw : 0.f);
		float dashes[] = { 8.f / sw, gap / sw };
		factory->CreateStrokeStyle(
			D2D1::StrokeStyleProperties(cap, cap, cap, join, 4.f,
				D2D1_DASH_STYLE_CUSTOM, 0.f),
			dashes, ARRAYSIZE(dashes), frameStyle_.GetAddressOf());
	}
	else {
		factory->CreateStrokeStyle(
			D2D1::StrokeStyleProperties(cap, cap, cap, join, 4.f),
			nullptr, 0, frameStyle_.GetAddressOf());
	}
}

// 爆裂命中：只算轮廓附近，和矩形一样 —— 内部空白不抢点击，
// 否则会挡住放在它下面的标注，也挡住选区里的拖动
bool ShapeText::hitBurstShape(float x, float y, float band) const
{
	auto geo = buildBurstGeometry();
	if (!geo) return false;
	const D2D1_POINT_2F p{ x, y };
	BOOL inside = FALSE;
	return SUCCEEDED(geo->StrokeContainsPoint(p, band, nullptr, nullptr, &inside)) && inside;
}

// 气泡命中（描边）：点到圆角轮廓附近才算。用"从中心沿该方向到轮廓的距离"比较，
// 圆角和直边都统一由 LinkGeom 算，不会因为圆角大就把命中区算到框内空白里
bool ShapeText::hitBubbleStroke(float x, float y, float band) const
{
	const float w = rect.right - rect.left;
	const float h = rect.bottom - rect.top;
	if (w < 1.f || h < 1.f) return false;
	const float hw = w * 0.5f, hh = h * 0.5f;
	const float cx = (rect.left + rect.right) * 0.5f;
	const float cy = (rect.top + rect.bottom) * 0.5f;
	const float rr = std::min(bubbleRadius_, std::min(hw, hh));
	const float radii[4]{ rr, rr, rr, rr };
	const float dx = x - cx, dy = y - cy;
	const float len = std::hypot(dx, dy);
	if (len < 1e-3f) return false;
	D2D1_POINT_2F p{};
	if (!LinkGeom::edgeOnRect(hw, hh, radii, std::atan2(dy, dx), p)) return false;
	return std::fabs(len - std::hypot(p.x, p.y)) <= band;
}

// 气泡命中（文字）：按文字**实际排版尺寸**判（不是整个气泡框），四周留一点余量
bool ShapeText::hitBubbleText(float x, float y) const
{
	if (!textLayout || text.empty()) return false;
	DWRITE_TEXT_METRICS m{};
	textLayout->GetMetrics(&m);
	if (m.widthIncludingTrailingWhitespace < 1.f || m.height < 1.f) return false;
	const float cx = (rect.left + rect.right) * 0.5f;
	const float cy = (rect.top + rect.bottom) * 0.5f;
	const float hw = m.widthIncludingTrailingWhitespace * 0.5f + 4.f * win->dpi;
	const float hh = m.height * 0.5f + 4.f * win->dpi;
	return std::fabs(x - cx) <= hw && std::fabs(y - cy) <= hh;
}

// 默认尾巴尖：底边偏右、朝下；用户拖过之后保持手动位置
void ShapeText::updateBubbleTail()
{
	if (!bubble_ || tailCustom_) return;
	const float w = rect.right - rect.left;
	const float h = rect.bottom - rect.top;
	const float hw = w * 0.5f, hh = h * 0.5f;
	const float rr = std::min(bubbleRadius_, std::min(hw, hh));
	const float cx = (rect.left + rect.right) * 0.5f;
	// 默认**朝下**：嘴落在底边的直段上（按"直段半长 hw-rr"取位，圆角再大也不会滑到右下角），
	// 尖端就在嘴的下方偏右一点点 —— 方向是往下，不是往右下角
	const float flat = std::max(0.f, hw - rr);
	bubbleTail_ = {
		cx + flat * 0.55f + 4.f * win->dpi,
		rect.bottom + 50.f * win->dpi
	};
}

void ShapeText::paintTextStroke(ID2D1DeviceContext* ctx, float tx, float ty)
{
	if (!strokeEnabled_ || !textOutline || !strokeBrush || strokeWidth_ <= 0.f) return;
	D2D1_MATRIX_3X2_F old{};
	ctx->GetTransform(&old);
	ctx->SetTransform(D2D1::Matrix3x2F::Translation(tx, ty) * old);
	// 字形轮廓是以字形边缘为中线的；填色会盖住内侧一半，所以画两倍宽度，
	// 露在字外的可见描边才等于滑条上的数值。
	ctx->DrawGeometry(textOutline.Get(), strokeBrush.Get(), strokeWidth_ * 2.f,
		textOutlineStyle.Get());
	ctx->SetTransform(old);
}

void ShapeText::paint(ID2D1DeviceContext* ctx)
{
	if (isEditing) {
		// 编辑中的文字和插入符由形状直接绘制，键盘输入由宿主转发
		updateDraggers();
		D2D1_MATRIX_3X2_F old{};
		ctx->GetTransform(&old);
		if (angle != 0.f) {
			const float cx = (rect.left + rect.right) * 0.5f;
			const float cy = (rect.top + rect.bottom) * 0.5f;
			ctx->SetTransform(D2D1::Matrix3x2F::Rotation(angle * 180.f / 3.14159265f, { cx, cy }) * old);
		}
		if (isFrame()) {
			auto geo = buildFrameGeometry();
			if (geo) ctx->DrawGeometry(geo.Get(), textBrush.Get(), bubbleStroke_, frameStyle_.Get());
		}
		if (textLayout) {
			DWRITE_TEXT_METRICS m{};
			textLayout->GetMetrics(&m);
			float tx = rect.left + borderPadding;
			float ty = rect.top + borderPadding;
			if (isFrame()) {
				tx = rect.left + ((rect.right - rect.left) - m.widthIncludingTrailingWhitespace) * 0.5f;
				ty = rect.top + ((rect.bottom - rect.top) - m.height) * 0.5f;
			}
			ID2D1Brush* fgBrush = textBrush.Get();
			ComPtr<ID2D1SolidColorBrush> whiteBrush;
			if (selectAll_ && !text.empty()) {
				ComPtr<ID2D1SolidColorBrush> selBrush;
				ctx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.47f, 0.83f, 1.f), selBrush.GetAddressOf());
				ctx->CreateSolidColorBrush(D2D1::ColorF(1.f, 1.f, 1.f, 1.f), whiteBrush.GetAddressOf());
				if (selBrush) {
					const float pad = 1.f * win->dpi;
					ctx->FillRectangle(
						D2D1::RectF(tx - pad, ty, tx + m.widthIncludingTrailingWhitespace + pad, ty + m.height),
						selBrush.Get());
				}
				if (whiteBrush) fgBrush = whiteBrush.Get();
			}
			if (!text.empty()) {
				paintTextStroke(ctx, tx, ty);
				ctx->DrawTextLayout({ tx, ty }, textLayout.Get(), fgBrush,
					D2D1_DRAW_TEXT_OPTIONS_NONE);
			}
		}
		// 插入符与编辑命中共用 editCaretPos；编辑定时器每 500ms 触发重绘
		if (!selectAll_ && ((GetTickCount64() / 500) & 1) == 0) {
			float lineH = 0.f;
			const auto p = editCaretPos(lineH);
			// 绿色插入符：主题绿与选中控点同色，比文字色显眼；建不出刷子才退回文字色
			ComPtr<ID2D1SolidColorBrush> caretBrush;
			ctx->CreateSolidColorBrush(D2D1::ColorF(kCaretColor), caretBrush.GetAddressOf());
			ctx->DrawLine(D2D1::Point2F(p.x, p.y), D2D1::Point2F(p.x, p.y + lineH),
				caretBrush ? caretBrush.Get() : textBrush.Get(), std::max(1.f, 1.5f * win->dpi));
		}
		ctx->SetTransform(old);
		return;
	}
	if (!textLayout && !isFrame()) return;
	D2D1_MATRIX_3X2_F old{};
	ctx->GetTransform(&old);
	// 普通文字可以自己拖角度（四角外一圈旋转）；线上文字角度恒为 0（一律横排）
	if (angle != 0.f) {
		const float cx = (rect.left + rect.right) * 0.5f;
		const float cy = (rect.top + rect.bottom) * 0.5f;
		ctx->SetTransform(D2D1::Matrix3x2F::Rotation(angle * 180.f / 3.14159265f, { cx, cy }) * old);
	}
	if (isFrame()) {
		// 气泡/爆裂外框 + 文字居中
		auto geo = buildFrameGeometry();
		if (geo) ctx->DrawGeometry(geo.Get(), textBrush.Get(), bubbleStroke_, frameStyle_.Get());
		if (textLayout && !text.empty()) {
			DWRITE_TEXT_METRICS m{};
			textLayout->GetMetrics(&m);
			const float tx = rect.left + ((rect.right - rect.left) - m.widthIncludingTrailingWhitespace) * 0.5f;
			const float ty = rect.top + ((rect.bottom - rect.top) - m.height) * 0.5f;
			paintTextStroke(ctx, tx, ty);
			ctx->DrawTextLayout({ tx, ty }, textLayout.Get(), textBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
		}
		ctx->SetTransform(old);
		return;
	}
	if (!textLayout) { ctx->SetTransform(old); return; }
	paintTextStroke(ctx, rect.left + borderPadding, rect.top + borderPadding);
	ctx->DrawTextLayout({ rect.left + borderPadding, rect.top + borderPadding },
		textLayout.Get(), textBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
	ctx->SetTransform(old);
}

// 挂到箭头/线段上：只把文字**中心**摆在线段中点，**不跟线转**。
// 「线上文字一律横排」是用户定的：不管箭头是左→右、右→左还是垂直，文字方向都一样（永远
// 正着读，不会镜像/倒置）；要竖着排就自己在编辑框里按回车换行（一个字符一行）。
// 所以这里把 angle 归零 —— 不这么做的话，右→左的箭头会把文字转 180° 倒过来、垂直的箭头
// 会转 90° 变成"躺着读"
void ShapeText::setAttachPose(float cx, float cy)
{
	if (!win) return;
	angle = 0.f;
	attachCx = cx;
	attachCy = cy;
	float w = 0.f, h = 0.f;
	if (textLayout) {
		DWRITE_TEXT_METRICS m{};
		textLayout->GetMetrics(&m);
		w = m.widthIncludingTrailingWhitespace + borderPadding * 2.f;
		// 补回行距压缩的余量（最后一行下伸部分在排版高度之外），
		// 否则开洞高度小于字高，线段会穿过最后一行
		h = m.height + attachLineSlack + borderPadding * 2.f;
	}
	if (w < 1.f || h < 1.f) {   // 还没内容：洞 = 一个字 + 两侧间距，高度就是一行
		// （这里曾经借"一个字"跑一次真排版来量尺寸，还带上下限兜底 —— 现在直接按排版
		//  测量结果算洞的尺寸，插入符位置由排版自身决定）
		w = fontSize + borderPadding * 2.f;
		h = fontSize * 1.35f + borderPadding * 2.f;
	}
	rect = D2D1::RectF(cx - w * 0.5f, cy - h * 0.5f, cx + w * 0.5f, cy + h * 0.5f);
	// 统一吸附到整像素：文字与洞在提交前后使用同一套浮点几何，避免亚像素偏移
	rect.left = std::floor(rect.left);
	rect.top = std::floor(rect.top);
	rect.right = std::floor(rect.right);
	rect.bottom = std::floor(rect.bottom);
	updateDraggers();
}

bool ShapeText::punchHole(D2D1_RECT_F& out) const
{
	// 「线段中间打字」：宿主线要在文字这一块断开，正好是尺寸标注那种"文字压在线上但线不穿字"的样子。
	// 洞只由宿主线自己剪（见 AnnotHost::pushPunchMask），这里只报几何 —— 洞内不铺底图，
	// 否则交叉的另一条尺寸线会被这块底图一起盖掉，多个洞也叠不起来。
	// 开洞按文字实际边界计算，不使用 borderPadding（编辑框留白），否则洞宽大于字宽。
	if (!punchBg || !win) return false;
	if (rect.right - rect.left < 1.f || rect.bottom - rect.top < 1.f) return false;
	const float pad = 2.f * win->dpi;
	out = D2D1::RectF(rect.left - pad, rect.top - pad, rect.right + pad, rect.bottom + pad);
	return true;
}

void ShapeText::paintDragger(ID2D1DeviceContext* ctx)
{
	D2D1_MATRIX_3X2_F old{};
	ctx->GetTransform(&old);
	if (angle != 0.f) {
		const float cx = (rect.left + rect.right) * 0.5f;
		const float cy = (rect.top + rect.bottom) * 0.5f;
		ctx->SetTransform(D2D1::Matrix3x2F::Rotation(angle * 180.f / 3.14159265f, { cx, cy }) * old);
	}
	// 所有文字/气泡/爆裂都统一虚线选框（相对本体外扩 2px）
	ctx->DrawRectangle(selectionRect(rect), brushHandleBorder.Get(), win->dpi, selectionStroke());
	for (int i = 0; i < 4; i++) paintHandle(ctx, draggers[i]);
	if (bubble_) {
		// 气泡：和矩形一样 —— 只有四角 4 个控点 + 尾巴尖控点 + 四角内侧的圆角点；
		// 不再画四条边中点的控点（尺寸直接用角拖）
		const float hs = draggerSize * 0.5f;
		paintHandle(ctx, D2D1::RectF(bubbleTail_.x - hs, bubbleTail_.y - hs,
			bubbleTail_.x + hs, bubbleTail_.y + hs));
		// 圆角点：四角内侧各一个（拖动 = 统一调整四角圆角）
		const float inset = 14.f * win->dpi;
		for (int i = 10; i <= 13; i++)
			paintCornerDot(ctx, cornerDotPos(i, rect, inset), false);
	}
	ctx->SetTransform(old);
}

std::vector<float> ShapeText::editSnapshot() const
{
	return { rect.left, rect.top, rect.right, rect.bottom, fontSize, angle,
		bubbleRadius_, bubbleTail_.x, bubbleTail_.y };
}

void ShapeText::applyEditSnapshot(const std::vector<float>& s)
{
	if (s.size() < 9) return;
	rect = D2D1::RectF(s[0], s[1], s[2], s[3]);
	fontSize = s[4];
	angle = s[5];
	bubbleRadius_ = s[6];
	bubbleTail_ = D2D1::Point2F(s[7], s[8]);
	updateDraggers();
}

bool ShapeText::translateBy(float dx, float dy)
{
	// 挂在箭头/线段上的文字跟着线走，不单独平移
	if (attachTo) return false;
	rect = offsetRect(rect, dx, dy);
	if (tailCustom_) {
		bubbleTail_.x += dx;
		bubbleTail_.y += dy;
	}
	else {
		updateBubbleTail();
	}
	updateDraggers();
	return true;
}

D2D1_RECT_F ShapeText::bounds() const
{
	auto r = rotatedBounds(rect, angle);
	// 气泡尾巴伸出框外：把它并进包围盒，框选/组选框才不会漏掉尾巴
	if (bubble_ && !rectEmpty(r)) {
		const float tx = bubbleTail_.x, ty = bubbleTail_.y;
		r = D2D1::RectF((std::min)(r.left, tx), (std::min)(r.top, ty),
			(std::max)(r.right, tx), (std::max)(r.bottom, ty));
	}
	const float pad = 2.f * win->dpi;
	return D2D1::RectF(r.left - pad, r.top - pad, r.right + pad, r.bottom + pad);
}

bool ShapeText::scaleBy(float pivotX, float pivotY, float angleRad, float sx, float sy)
{
	if (attachTo) return false;
	const float cx = (rect.left + rect.right) * 0.5f;
	const float cy = (rect.top + rect.bottom) * 0.5f;
	const auto nc = scalePoint(cx, cy, pivotX, pivotY, angleRad, sx, sy);
	float lsx = 1.f, lsy = 1.f;
	localScaleFor(angle, angleRad, sx, sy, lsx, lsy);
	if (!isFrame()) {
		// 普通文字靠字号缩放；比例取两个轴的均值，非等比时字不会被拉成扁片
		fontSize = std::max(2.f, fontSize * (lsx + lsy) * 0.5f);
		makeTextLayout();
		syncRectFromLayout();
		const float w = rect.right - rect.left;
		const float h = rect.bottom - rect.top;
		rect = D2D1::RectF(nc.x - w * 0.5f, nc.y - h * 0.5f, nc.x + w * 0.5f, nc.y + h * 0.5f);
	}
	else {
		const float w = std::max(2.f, (rect.right - rect.left) * lsx);
		const float h = std::max(2.f, (rect.bottom - rect.top) * lsy);
		rect = D2D1::RectF(nc.x - w * 0.5f, nc.y - h * 0.5f, nc.x + w * 0.5f, nc.y + h * 0.5f);
	}
	if (bubble_) {
		if (tailCustom_) {
			bubbleTail_ = scalePoint(bubbleTail_.x, bubbleTail_.y, pivotX, pivotY, angleRad, sx, sy);
		}
		else {
			updateBubbleTail();
		}
	}
	updateDraggers();
	return true;
}

bool ShapeText::rotateBy(float pivotX, float pivotY, float deltaRad)
{
	// 挂在箭头/线段上的文字跟着宿主走：宿主旋转时会重摆文字，这里不能再单独转
	if (attachTo) return false;
	const float cx = (rect.left + rect.right) * 0.5f;
	const float cy = (rect.top + rect.bottom) * 0.5f;
	const auto nc = rotatePoint(cx, cy, pivotX, pivotY, deltaRad);
	const float hw = (rect.right - rect.left) * 0.5f;
	const float hh = (rect.bottom - rect.top) * 0.5f;
	rect = D2D1::RectF(nc.x - hw, nc.y - hh, nc.x + hw, nc.y + hh);
	angle += deltaRad;
	if (bubble_) {
		if (tailCustom_) {
			const auto nt = rotatePoint(bubbleTail_.x, bubbleTail_.y, pivotX, pivotY, deltaRad);
			bubbleTail_ = nt;
		}
		else {
			updateBubbleTail();
		}
	}
	updateDraggers();
	return true;
}

void ShapeText::mouseDrag(const float x, const float y)
{
	if (bubble_ && hoverDraggerIndex >= 10 && hoverDraggerIndex <= 13) {
		// 圆角点：向内拖 = 加大圆角（四角统一）。位移先转回局部坐标，再投影到对角线方向
		float dx = x - dotPressX_, dy = y - dotPressY_;
		if (std::fabs(angle) > 1e-6f) {
			const float ca = std::cos(-angle), sa = std::sin(-angle);
			const float nx = dx * ca - dy * sa, ny = dx * sa + dy * ca;
			dx = nx;
			dy = ny;
		}
		const int slot = dotSlot(hoverDraggerIndex);
		const float sx = (slot == 0 || slot == 3) ? 1.f : -1.f;
		const float sy = (slot == 0 || slot == 1) ? 1.f : -1.f;
		const float inward = (dx * sx + dy * sy) * 0.70710678f;
		bubbleRadius_ = std::clamp(dotStartRadius_ + inward, 0.f, RoundBox::maxRadius(rect));
		win->refresh();
		return;
	}
	if (isFrame() && hoverDraggerIndex == 9) {
		// 生成中：拖出气泡/爆裂框。Shift = 标准比例（气泡 4:3，爆裂用 Vector 74 的 637:521）
		if (GetKeyState(VK_SHIFT) & 0x8000) {
			// 气泡标准比例横向 4:3（宽:高）；爆裂用 Vector 74 的 637:521
			const float aspect = burst_ ? (637.f / 521.f) : (4.f / 3.f);
			const float dx = x - pressX, dy = y - pressY;
			float w = std::fabs(dx), h = std::fabs(dy);
			if (w / aspect >= h) h = w / aspect;
			else w = h * aspect;
			const float x2 = pressX + (dx >= 0.f ? w : -w);
			const float y2 = pressY + (dy >= 0.f ? h : -h);
			rect = D2D1::RectF(
				std::min(pressX, x2), std::min(pressY, y2),
				std::max(pressX, x2), std::max(pressY, y2));
		}
		else {
			rect = D2D1::RectF(
				std::min(pressX, x), std::min(pressY, y),
				std::max(pressX, x), std::max(pressY, y));
		}
		if (bubble_) updateBubbleTail();
		updateDraggers();
		return;
	}
	if (bubble_ && hoverDraggerIndex == 5) {
		// 尾巴尖：拖到哪尖就到哪，自动贴最近的一条边
		bubbleTail_ = D2D1::Point2F(x, y);
		tailCustom_ = true;
		updateDraggers();
		return;
	}
	if (isFrame() && hoverDraggerIndex >= 0 && hoverDraggerIndex <= 3) {
		// 旋转后按世界坐标的固定对角/固定边缩放，指针投影到形状自身两条轴上；
		// 直接改 rect.left/right 会忽略角度，导致旋转后拖角整体漂移。
		rect = dragScale(x, y, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
		syncRectFromLayout();
		if (bubble_) updateBubbleTail();
		updateDraggers();
		return;
	}
	if (hoverDraggerIndex == 8) {
		const float dx = x - pressX, dy = y - pressY;
		rect.left += dx;
		rect.right += dx;
		rect.top += dy;
		rect.bottom += dy;
		bubbleTail_.x += dx;
		bubbleTail_.y += dy;
		pressX = x;
		pressY = y;
		updateDraggers();
		return;
	}
	if (hoverDraggerIndex >= 0 && hoverDraggerIndex <= 3) {
		// 字号只保底、不设上限：可以继续放大到 333 以上
		const float minPx = 8.f * win->dpi;
		const float cx0 = (resizeStartRect.left + resizeStartRect.right) * 0.5f;
		const float cy0 = (resizeStartRect.top + resizeStartRect.bottom) * 0.5f;
		if (attachTo) {
			// 线上文字钉在线段中点：它的"中心"就是线的中点，缩放围绕中点（不做对角锚定）
			const float dx0 = std::max(1.f, std::hypot(pressX - cx0, pressY - cy0));
			const float dx1 = std::max(1.f, std::hypot(x - cx0, y - cy0));
			fontSize = std::max(minPx, resizeStartFont * (dx1 / dx0));
			makeTextLayout();
			syncRectFromLayout();
			const float w = rect.right - rect.left;
			const float h = rect.bottom - rect.top;
			rect = D2D1::RectF(cx0 - w * 0.5f, cy0 - h * 0.5f, cx0 + w * 0.5f, cy0 + h * 0.5f);
			updateDraggers();
			if (win->toolSub) win->toolSub->setShapeSliderVal(L"text", fontSize);
			return;
		}
		// 普通文字：拖哪个角就钉住它**对角**那个角（和矩形/气泡一致）。
		// 字号只能等比变、盒子尺寸由排版决定，所以缩放系数按"光标到锚点的距离"算；
		// 新尺寸定了之后再反推中心，让锚点在**世界坐标**里原地不动（旋转过的文字同样成立）。
		// 下标：0=左上 1=右上 2=左下 3=右下（见 updateDraggers / mouseMove 的映射）
		const bool dragLeft = (hoverDraggerIndex == 0 || hoverDraggerIndex == 2);
		const bool dragTop = (hoverDraggerIndex == 0 || hoverDraggerIndex == 1);
		const float ca = std::cos(angle), sa = std::sin(angle);
		// 锚点 = 起始矩形的对角，按当前角度转到世界坐标
		const float ax = dragLeft ? resizeStartRect.right : resizeStartRect.left;
		const float ay = dragTop ? resizeStartRect.bottom : resizeStartRect.top;
		const float adx = ax - cx0, ady = ay - cy0;
		const D2D1_POINT_2F anchor{ cx0 + adx * ca - ady * sa, cy0 + adx * sa + ady * ca };
		const float d0 = std::max(1.f, std::hypot(pressX - anchor.x, pressY - anchor.y));
		const float d1 = std::max(1.f, std::hypot(x - anchor.x, y - anchor.y));
		fontSize = std::max(minPx, resizeStartFont * (d1 / d0));
		makeTextLayout();
		syncRectFromLayout();
		const float w = rect.right - rect.left;
		const float h = rect.bottom - rect.top;
		// 光标越过锚点就翻到另一侧（和矩形拖角一致）：拖动方向取"锚点 → 光标"在形状自身
		// 两条轴上的分量，盒子朝光标那一侧展开。文字本身不镜像，只是换个盒子重新排。
		const float du = (x - anchor.x) * ca + (y - anchor.y) * sa;
		const float dv = -(x - anchor.x) * sa + (y - anchor.y) * ca;
		const float ox = (du >= 0.f ? 0.5f : -0.5f) * w;
		const float oy = (dv >= 0.f ? 0.5f : -0.5f) * h;
		const float ncx = anchor.x + ca * ox - sa * oy;
		const float ncy = anchor.y + sa * ox + ca * oy;
		rect = D2D1::RectF(ncx - w * 0.5f, ncy - h * 0.5f, ncx + w * 0.5f, ncy + h * 0.5f);
		updateDraggers();
		// 拖角缩放时实时同步属性条数值
		if (win->toolSub) win->toolSub->setShapeSliderVal(L"text", fontSize);
		return;
	}
	if (hoverDraggerIndex == 4) {
		const float cx = (rect.left + rect.right) * 0.5f;
		const float cy = (rect.top + rect.bottom) * 0.5f;
		float next = rotateStartAngle + (std::atan2(y - cy, x - cx) - rotateStartAtan);
		if (GetKeyState(VK_SHIFT) & 0x8000) next = snapRotation8(next);
		angle = next;
		updateDraggers();
	}
}

void ShapeText::mouseDown(const float x, const float y)
{
	scaling_ = false;
	if (bubble_ && hoverDraggerIndex == 5) {
		// 尾巴尖控点
		pressX = x;
		pressY = y;
		return;
	}
	if (bubble_ && hoverDraggerIndex >= 10 && hoverDraggerIndex <= 13) {
		// 圆角点：记下起始半径/按下点，拖动时按增量算（按下不改变选中态）
		dotPressIndex_ = hoverDraggerIndex;
		dotStartRadius_ = bubbleRadius_;
		dotPressX_ = x;
		dotPressY_ = y;
		return;
	}
	if (hoverDraggerIndex == -1) {
		if (attachTo) {
			// 线上文字：点一下就是编辑（文字已经存在），不能按"落笔新文字"重置 rect
			startEdit();
			return;
		}
		if (isFrame()) {
			// 气泡/爆裂：和矩形一样拖拽生成（按下到松开就是框）
			pressX = x;
			pressY = y;
			rect = D2D1::RectF(x, y, x, y);
			updateDraggers();
			hoverDraggerIndex = 9;
			return;
		}
		rect = D2D1::RectF(x - borderPadding, y - borderPadding, x + borderPadding, y + borderPadding);
		hoverDraggerIndex = 9;
		startEdit();
		return;
	}
	if (hoverDraggerIndex == 9) {
		pressX = x;
		pressY = y;
		return;
	}
	if (hoverDraggerIndex == 8) {
		pressX = x;
		pressY = y;
		if (isEditing) finishEdit();
		return;
	}
	if (hoverDraggerIndex >= 0 && hoverDraggerIndex <= 3) {
		if (isEditing) finishEdit();
		pressX = x;
		pressY = y;
		resizeStartFont = fontSize;
		resizeStartRect = rect;
		if (isFrame()) {
			// 旋转后的缩放必须用世界锚点；scaleHandle_ 是 hitBoxEdgeOrCorner 的原始角序号
			beginScale(rect, angle, scaleHandle_, x, y);
			scaling_ = true;
		}
		return;
	}
	if (hoverDraggerIndex == 4) {
		if (isEditing) finishEdit();
		const float cx = (rect.left + rect.right) * 0.5f;
		const float cy = (rect.top + rect.bottom) * 0.5f;
		rotateStartAngle = angle;
		rotateStartAtan = std::atan2(y - cy, x - cx);
	}
}

void ShapeText::mouseUp(const float x, const float y)
{
	(void)x; (void)y;
	scaling_ = false;
	if (isFrame() && hoverDraggerIndex == 9) {
		// 生成结束：文字装不下时撑到最小尺寸；进入编辑延后到 annotUp 之后，
		// 保证新建形状先完成本帧绘制
		hoverDraggerIndex = -1;
		syncRectFromLayout();
		if (bubble_) updateBubbleTail();
		updateDraggers();
		win->requestEditText(this);
		return;
	}
	dotPressIndex_ = -1;
	updateDraggers();
}

void ShapeText::mouseWheel(const float /*x*/, const float /*y*/, const short delta)
{
	if (!isFrame()) return;
	// 二次选中气泡/爆裂：滚轮改描边粗细，并且同步回标注属性栏的线宽滑条
	auto next = bubbleStroke_ + (delta < 0 ? -win->dpi : win->dpi);
	auto applied = win->toolSub->setShapeSliderVal(L"arrow", next);
	if (applied == bubbleStroke_) return;
	bubbleStroke_ = applied;
	updateFrameStyle();
	win->refresh();
}

void ShapeText::mouseMove(const float x, const float y)
{
	hoverDraggerIndex = -1;
	hoverEdge_ = -1;
	updateDraggers();
	// 气泡尾巴尖：选中时优先命中（它在框外，比角控点更远）
	if (bubble_ && isSelected() && std::hypot(x - bubbleTail_.x, y - bubbleTail_.y) <= 8.f * win->dpi) {
		hoverDraggerIndex = 5;
		return;
	}
	// 四角外侧一圈 = 旋转（角上仍是缩放）；不再有单独旋转柄
	float lx = x, ly = y;
	if (std::fabs(angle) > 1e-6f) {
		const float cx = (rect.left + rect.right) * 0.5f;
		const float cy = (rect.top + rect.bottom) * 0.5f;
		const float dx = x - cx, dy = y - cy;
		const float ca = std::cos(-angle), sa = std::sin(-angle);
		lx = cx + dx * ca - dy * sa;
		ly = cy + dx * sa + dy * ca;
	}
	// 气泡的圆角点最优先（在四角内侧，不能被动角缩放/框内移动抢走）
	if (bubble_ && isSelected()) {
		const int dot = hitCornerDot(lx, ly, rect);
		if (dot >= 0) {
			hoverDraggerIndex = dot;
			return;
		}
	}
	// 四角优先；四边也可调（映射到对应角，缩放逻辑相同）。
	// 气泡只保留四角 4 个控点：边中点不缩放，落到下面的"框内移动"
	const float band = std::max(8.f * win->dpi, borderPadding);
	const int z = hitBoxEdgeOrCorner(lx, ly, rect, band);
	if (z >= 0 && !(isFrame() && (z & 1))) {
		scaleHandle_ = z;
		hoverEdge_ = z;
		// Area 索引 → Text 四角：0=TL 2=TR 4=BR 6=BL → 0,1,3,2
		if (z == 0 || z == 1 || z == 7) hoverDraggerIndex = 0;
		else if (z == 2 || z == 3) hoverDraggerIndex = 1;
		else if (z == 4 || z == 5) hoverDraggerIndex = 3;
		else hoverDraggerIndex = 2;
		return;
	}
	// 控件命中之后再判旋转：角柄外半圈仍算缩放，旋转只在更外圈生效
	const int rotCorner = isSelected() ? hitRotateRing(lx, ly, rect) : -1;
	if (rotCorner >= 0) {
		hoverDraggerIndex = 4;
		rotateCorner = rotCorner;
		return;
	}
	// 气泡：只有描边和文字算命中 —— 中间空白不抢点击（能点到气泡下面的东西）
	if (isFrame()) {
		const float strokeBand = std::max(6.f * win->dpi, bubbleStroke_ * 0.5f + 4.f * win->dpi);
		const bool onFrame = hitBubbleText(lx, ly)
			|| (bubble_ ? hitBubbleStroke(lx, ly, strokeBand) : hitBurstShape(lx, ly, strokeBand));
		// 选中后整块都能拖，和矩形一致：框内空白也给"移动"光标，不再往下落笔。
		// 未选中时仍然只认描边和文字（内部空白不抢点击，可点到下面的标注）
		const bool insideSelected = isSelected() && frameContainsPoint(x, y);
		if (onFrame || insideSelected) {
			hoverDraggerIndex = isEditing ? 9 : 8;
			return;
		}
		if (isEditing) hoverDraggerIndex = 0;
		return;
	}
	const float half = borderPadding / 2.f + win->dpi;
	if (x >= rect.left - half && x <= rect.right + half && y >= rect.top - half && y <= rect.bottom + half) {
		// 内部：编辑中为输入，已选中为平移
		hoverDraggerIndex = isEditing ? 9 : 8;
		return;
	}
	if (isEditing) hoverDraggerIndex = 0;
}

void ShapeText::setCursor()
{
	// 文本工具：**未选中**的文字给工字型（提示"能点进去改"）。
	// 二次选中之后整块是可拖的，光标要跟着走位（移动 / 缩放），否则拖得动却显示工字型，
	// 看着像"这里只能打字"；编辑中由下面的 9 号分支给回工字型
	if (win && win->getCurToolId() == L"text" && !isSelected()) {
		SetCursor(LoadCursor(nullptr, IDC_IBEAM));
		return;
	}
	if (applyUnselectedHoverCursor()) return;
	// 边中点与矩形控件一致：上下边给上下箭头、左右边给左右箭头；只有四角给对角箭头。
	if (hoverEdge_ == 1 || hoverEdge_ == 5)
		SetCursor(LoadCursor(nullptr, IDC_SIZENS));
	else if (hoverEdge_ == 3 || hoverEdge_ == 7)
		SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
	else if (hoverDraggerIndex == 0 || hoverDraggerIndex == 3)
		SetCursor(LoadCursor(nullptr, IDC_SIZENWSE));
	else if (hoverDraggerIndex == 1 || hoverDraggerIndex == 2)
		SetCursor(LoadCursor(nullptr, IDC_SIZENESW));
	else if (hoverDraggerIndex >= 10 && hoverDraggerIndex <= 13) {
		const int slot = dotSlot(hoverDraggerIndex);
		SetCursor(LoadCursor(nullptr, (slot == 0 || slot == 2) ? IDC_SIZENWSE : IDC_SIZENESW));
	}
	else if (hoverDraggerIndex == 4)
		setRotateCursor(rotateCorner, angle);
	else if (hoverDraggerIndex == 8)
		SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
	else if (hoverDraggerIndex == 9)
		SetCursor(LoadCursor(nullptr, IDC_IBEAM));
	else
		SetCursor(LoadCursor(nullptr, IDC_ARROW));
}

bool ShapeText::hitErase(const float x, const float y)
{
	if (isFrame()) {
		// 气泡 / 爆裂：描边和文字（内部空白不参与，和矩形一致）
		float lx = x, ly = y;
		if (std::fabs(angle) > 1e-6f) {
			const float cx = (rect.left + rect.right) * 0.5f;
			const float cy = (rect.top + rect.bottom) * 0.5f;
			const float dx = x - cx, dy = y - cy;
			const float c = std::cos(-angle), s = std::sin(-angle);
			lx = cx + dx * c - dy * s;
			ly = cy + dx * s + dy * c;
		}
		const float band = std::max(6.f * win->dpi, bubbleStroke_ * 0.5f + 4.f * win->dpi);
		return hitBubbleText(lx, ly)
			|| (bubble_ ? hitBubbleStroke(lx, ly, band) : hitBurstShape(lx, ly, band));
	}
	return hitLabelBox(x, y);
}

D2D1_POINT_2F ShapeText::editTextOrigin() const
{
	DWRITE_TEXT_METRICS m{};
	if (textLayout) textLayout->GetMetrics(&m);
	if (isFrame()) {
		// 气泡/爆裂：文字在框内居中（与 paint 里画的位置同一套算式）
		return D2D1::Point2F(
			rect.left + ((rect.right - rect.left) - m.widthIncludingTrailingWhitespace) * 0.5f,
			rect.top + ((rect.bottom - rect.top) - m.height) * 0.5f);
	}
	return D2D1::Point2F(rect.left + borderPadding, rect.top + borderPadding);
}

D2D1_POINT_2F ShapeText::editCaretPos(float& lineH) const
{
	lineH = fontSize * 1.1f;
	float cx = 0.f, cy = 0.f;
	if (textLayout) {
		DWRITE_HIT_TEST_METRICS hm{};
		if (SUCCEEDED(textLayout->HitTestTextPosition(
			(UINT32)std::clamp(caretIndex_, 0, (int)text.size()), FALSE, &cx, &cy, &hm))) {
			if (hm.height > 0.5f) lineH = hm.height;
		}
	}
	const auto origin = editTextOrigin();
	return D2D1::Point2F(origin.x + cx, origin.y + cy);
}

// 输入法组字窗/候选框要贴着的插入符位置。editCaretPos 给的是排版坐标，
// 普通文字可能被用户转过角度（paint 里绕 rect 中心做 Rotation），这里补上同一个旋转变换，
// 否则旋转后的文字一打字，组字窗会落在没转过的位置上。
D2D1_POINT_2F ShapeText::imeCaretPos(float& lineH) const
{
	auto p = editCaretPos(lineH);
	if (std::fabs(angle) > 1e-6f) {
		const float cx = (rect.left + rect.right) * 0.5f;
		const float cy = (rect.top + rect.bottom) * 0.5f;
		const float c = std::cos(angle), s = std::sin(angle);
		const float dx = p.x - cx, dy = p.y - cy;
		p = D2D1::Point2F(cx + dx * c - dy * s, cy + dx * s + dy * c);
	}
	return p;
}

// 编辑中单击文字框：把插入符挪到点击处继续编辑。
// 命中交给 IDWriteTextLayout::HitTestPoint —— 它自己处理换行/行首行尾/字符簇，
// 气泡的文字居中、旋转过的普通文字都只要先把点变换回排版坐标系即可。
// 点在文字排版之外（比如气泡框内的留白）时 DWrite 给最近的位置，手感和文本编辑器一致。
void ShapeText::placeCaretAt(float x, float y)
{
	if (!isEditing || !textLayout) return;
	float lx = x, ly = y;
	if (std::fabs(angle) > 1e-6f) {
		// 屏幕 → 文字自己的坐标系（与 hitLabelBox 同一套逆变换）
		const float cx = (rect.left + rect.right) * 0.5f;
		const float cy = (rect.top + rect.bottom) * 0.5f;
		const float c = std::cos(angle), s = std::sin(angle);
		const float dx = lx - cx, dy = ly - cy;
		lx = cx + dx * c + dy * s;
		ly = cy - dx * s + dy * c;
	}
	const auto origin = editTextOrigin();
	BOOL trailing = FALSE, inside = FALSE;
	DWRITE_HIT_TEST_METRICS hm{};
	if (FAILED(textLayout->HitTestPoint(lx - origin.x, ly - origin.y, &trailing, &inside, &hm)))
		return;
	// 插入符位置 = 命中字符的起点；落在字符后半边（trailing）就挪到它后面
	int idx = (int)hm.textPosition + (trailing ? (int)hm.length : 0);
	caretIndex_ = std::clamp(idx, 0, (int)text.size());
	selectAll_ = false;   // 落了插入符就不再是全选态
	win->refresh();
}

// 命中文字区域（含周围少量边距）。线上文字恒为横排（angle==0），普通文字可能带旋转，
// 需先将点变换到文字自身坐标系再判定，否则命中区域会错位。
// 双击线上文字进入编辑、橡皮擦擦除文字均依赖此函数。
bool ShapeText::hitLabelBox(const float x, const float y) const
{
	const float half = borderPadding / 2.f + (win ? win->dpi : 1.f);
	const float cx = (rect.left + rect.right) * 0.5f;
	const float cy = (rect.top + rect.bottom) * 0.5f;
	float lx = x - cx, ly = y - cy;
	if (std::fabs(angle) > 1e-6f) {
		// 逆变换（屏幕 → 文字自己的坐标系）：D2D 的 Rotation(θ) 是 [c -s; s c]（y 向下、顺时针为正）
		const float c = std::cos(angle), s = std::sin(angle);
		const float u = lx * c + ly * s;
		const float v = -lx * s + ly * c;
		lx = u;
		ly = v;
	}
	const float halfW = (rect.right - rect.left) * 0.5f + half;
	const float halfH = (rect.bottom - rect.top) * 0.5f + half;
	return std::fabs(lx) <= halfW && std::fabs(ly) <= halfH;
}

// 气泡 / 爆裂：框内（含旋转）。只给"已选中时双击进文字编辑"用 —— 单击命中仍然只认描边和文字
bool ShapeText::frameContainsPoint(const float x, const float y) const
{
	if (!isFrame()) return false;
	const float cx = (rect.left + rect.right) * 0.5f;
	const float cy = (rect.top + rect.bottom) * 0.5f;
	float lx = x - cx, ly = y - cy;
	if (std::fabs(angle) > 1e-6f) {
		const float c = std::cos(angle), s = std::sin(angle);
		const float u = lx * c + ly * s;
		const float v = -lx * s + ly * c;
		lx = u;
		ly = v;
	}
	return std::fabs(lx) <= (rect.right - rect.left) * 0.5f
		&& std::fabs(ly) <= (rect.bottom - rect.top) * 0.5f;
}

void ShapeText::initAttachedText(const std::wstring& t, float px)
{
	text = t.empty() ? L"请输入文字" : t;
	autoText_ = text;   // 初始内容就是自动值：没被用户改过时应继续跟随测量
	fontSize = px;
	makeTextLayout();
	syncRectFromLayout();
}

void ShapeText::setAutoText(const std::wstring& t)
{
	if (isEditing || t.empty()) return;
	// 只有"内容已经不是自动值"时才算用户改过：双击进编辑但没改字，仍然继续跟着测量刷新
	if (!autoText_.empty() && text != autoText_) return;
	autoText_ = t;
	if (t == text) return;
	text = t;
	makeTextLayout();
	syncRectFromLayout();
	win->refresh();
}

void ShapeText::startEdit(bool selectAll)
{
	if (isEditing) return;
	isEditing = true;
	selectAll_ = selectAll && !text.empty();
	caretIndex_ = (int)text.size();
	editStartText_ = text;
	editStartGeo_ = editSnapshot();
	// 文字与插入符由形状直接绘制，键盘由宿主 onChar/onKey 转发
	win->setEditingText(this);
	win->beginTextEdit();
	syncEditingPanel();
	win->refresh();
}

// 右栏「文字」输入框跟着这次的编辑内容走（与画布上是同一条文字）
void ShapeText::syncEditingPanel()
{
	if (!isEditing) return;
	win->syncEditingTextPanel(true, text);
}

// 反向：输入框里打字 = 直接改这条文字（整段替换，插入符落到末尾）
void ShapeText::setTextFromPanel(const std::wstring& t)
{
	if (!isEditing || t == text) return;
	text = t;
	selectAll_ = false;
	caretIndex_ = (int)text.size();
	makeTextLayout();
	if (attachTo) setAttachPose(attachCx, attachCy);
	else if (!isFrame()) syncRectFromLayout();
	syncEditingPanel();
	win->refresh();
}

// 编辑中再次双击：全选文字，下一次输入即整体替换
void ShapeText::selectAllText()
{
	if (!isEditing || text.empty()) return;
	selectAll_ = true;
	caretIndex_ = (int)text.size();
	win->refresh();
}

void ShapeText::applyTextFromUndo(const std::wstring& t)
{
	text = t;
	caretIndex_ = (int)text.size();
	selectAll_ = false;
	const bool wasEditing = isEditing;
	isEditing = false;
	// 编辑中撤销 / 重做：必须同步清除宿主的 editingText。否则它会继续指向已退出编辑状态
	// 的形状，导致控点不再绘制（选框消失），样式按钮也会继续修改该形状。
	if (wasEditing) {
		win->setEditingText(nullptr);
		win->endTextEdit();
	}
	editStartText_.clear();
	editStartGeo_.clear();
	makeTextLayout();
	if (attachTo) setAttachPose(attachCx, attachCy);
	else syncRectFromLayout();
	win->refresh();
}

void ShapeText::insertText(const std::wstring& s)
{
	if (!isEditing || s.empty()) return;
	if (selectAll_) {
		text.clear();
		caretIndex_ = 0;
		selectAll_ = false;
	}
	caretIndex_ = std::clamp(caretIndex_, 0, (int)text.size());
	text.insert((size_t)caretIndex_, s);
	caretIndex_ += (int)s.size();
	makeTextLayout();
	if (attachTo) setAttachPose(attachCx, attachCy);
	else if (!isFrame()) syncRectFromLayout();   // 普通文字随内容长；气泡保持拖出的框
	syncEditingPanel();   // 右栏输入框跟着这条文字走
	win->refresh();
}

void ShapeText::backspace()
{
	if (!isEditing || text.empty()) return;
	if (selectAll_) {
		text.clear();
		caretIndex_ = 0;
		selectAll_ = false;
		makeTextLayout();
		if (attachTo) setAttachPose(attachCx, attachCy);
		else if (!isFrame()) syncRectFromLayout();
		syncEditingPanel();
		win->refresh();
		return;
	}
	caretIndex_ = std::clamp(caretIndex_, 0, (int)text.size());
	if (caretIndex_ <= 0) return;
	text.erase((size_t)(caretIndex_ - 1), 1);
	--caretIndex_;
	makeTextLayout();
	if (attachTo) setAttachPose(attachCx, attachCy);
	else if (!isFrame()) syncRectFromLayout();
	syncEditingPanel();
	win->refresh();
}

void ShapeText::deleteForward()
{
	if (!isEditing) return;
	if (selectAll_) {
		text.clear();
		caretIndex_ = 0;
		selectAll_ = false;
		makeTextLayout();
		if (attachTo) setAttachPose(attachCx, attachCy);
		else if (!isFrame()) syncRectFromLayout();
		syncEditingPanel();
		win->refresh();
		return;
	}
	selectAll_ = false;
	caretIndex_ = std::clamp(caretIndex_, 0, (int)text.size());
	if (caretIndex_ >= (int)text.size()) return;
	text.erase((size_t)caretIndex_, 1);
	makeTextLayout();
	if (attachTo) setAttachPose(attachCx, attachCy);
	else if (!isFrame()) syncRectFromLayout();
	syncEditingPanel();
	win->refresh();
}

void ShapeText::moveCaret(int delta)
{
	if (!isEditing) return;
	selectAll_ = false;
	caretIndex_ = std::clamp(caretIndex_ + delta, 0, (int)text.size());
	win->refresh();
}

void ShapeText::moveCaretTo(bool end)
{
	if (!isEditing) return;
	selectAll_ = false;
	caretIndex_ = end ? (int)text.size() : 0;
	win->refresh();
}

std::wstring ShapeText::selectedText() const
{
	if (!isEditing || !selectAll_ || text.empty()) return L"";
	return text;
}

void ShapeText::eraseSelectedText()
{
	if (!isEditing || !selectAll_ || text.empty()) return;
	text.clear();
	caretIndex_ = 0;
	selectAll_ = false;
	makeTextLayout();
	if (attachTo) setAttachPose(attachCx, attachCy);
	else if (!isFrame()) syncRectFromLayout();
	syncEditingPanel();
	win->refresh();
}

void ShapeText::finishEdit(bool suppressNextClick)
{
	if (!isEditing) return;
	isEditing = false;
	selectAll_ = false;
	caretIndex_ = std::clamp(caretIndex_, 0, (int)text.size());
	win->setEditingText(nullptr);
	win->endTextEdit();
	makeTextLayout();
	syncRectFromLayout();
	// 一次编辑会话（无论打了多少字）只记一步撤销；空普通文字会被删掉，不记
	if (win->history && text != editStartText_ && (!text.empty() || isFrame())) {
		win->history->addTextEditStep(this, editStartGeo_, editSnapshot(),
			editStartText_, text);
	}
	// 点空白结束后，吞掉紧随的点击，避免立刻又选中并画出控件；
	// 如果本次点击本来就要继续命中其它标注，则不能吞。
	if (suppressNextClick) win->annotSuppressUntil = GetTickCount64() + 400;
	win->shapeHover = nullptr;
	win->refresh();
	if (text.empty()) {
		if (isFrame()) {
			// 气泡/爆裂允许空文字：保持空框
			win->refresh();
			return;
		}
		Ling::App::get()->dq.TryEnqueue([w = win, self = this]() {
			w->history->removeShape(self);
		});
	}
}

void ShapeText::applyStyle()
{
	setAttr();
	// 气泡字号固定（与文字工具默认字号一致；标注滑条调的是线宽，不能拿来改字号）；线宽跟着标注滑条
	if (isFrame()) {
		fontSize = 24.f * win->dpi;
		// 气泡 / 爆裂属于「标注」组：线宽、虚线、圆头都取标注组自己的状态
		if (win->getCurToolId() == L"line")
			bubbleStroke_ = std::max(1.f, win->toolSub->getSliderVal());
		frameDash_ = win->toolSub->isLineDash;
		frameRound_ = win->toolSub->isLineRound;
		// 右栏输入框改文字：直接写进气泡 / 爆裂内部（下面会按新文字重排）
		if (text != win->toolSub->lineFrameText) text = win->toolSub->lineFrameText;
		updateFrameStyle();
	}
	if (isEditing) {
		// 编辑中：样式变化后重排并重绘
		makeTextLayout();
		if (attachTo) setAttachPose(attachCx, attachCy);
		else if (!isFrame()) syncRectFromLayout();
	}
	else {
		makeTextLayout();
		syncRectFromLayout();
	}
	win->refresh();
}

// 反向同步：把文字 / 气泡的属性写回工具状态，供重新打开该标注的工具时展示。
void ShapeText::syncToolFromShape() const
{
	auto* ts = win->toolSub.get();
	if (!ts) return;
	if (isFrame()) {
		// 气泡/爆裂属于「标注」组：只回写标注组的形态、文字、线型与线宽
		ts->lineKind = burst_ ? ToolSub::LineBurst : ToolSub::LineBubble;
		ts->lineFrameText = text;
		ts->isLineDash = frameDash_;
		ts->isLineRound = frameRound_;
		ts->setShapeSliderVal(L"line", bubbleStroke_);
		return;
	}
	ts->isTextBold = isBold;
	ts->isTextItalic = isItalic;
	ts->isTextUnderline = isUnderline;
	// 颜色条右边的百分比：文字自身的透明度
	ts->rectOpacity = std::clamp((int)std::lround(color.a * 100.f), 10, 100);
	ts->textFontFamily = fontFamily;
	ts->isTextStroke = strokeEnabled_;
	ts->selectStrokeColorByValue(strokeColorValue_);
	// 描边透明度 = 描边色 alpha / 文字色 alpha（两者相乘过，除回去）
	ts->textStrokeOpacity = color.a > 0.001f
		? std::clamp((int)std::lround(strokeColor_.a / color.a * 100.f), 10, 100) : 100;
	ts->setTextStrokeWidthPx(strokeWidth_);
	ts->updateTextStrokeControls();
	ts->setShapeSliderVal(L"text", fontSize);
}

ComPtr<ID2D1PathGeometry> ShapeText::buildTextOutline()
{
	if (!textLayout || text.empty()) return nullptr;
	auto d2d = Ling::D2D::get();
	if (!d2d || !d2d->d2dFactory) return nullptr;
	ComPtr<ID2D1PathGeometry> path;
	if (FAILED(d2d->d2dFactory->CreatePathGeometry(path.GetAddressOf())) || !path) return nullptr;
	ComPtr<ID2D1GeometrySink> sink;
	if (FAILED(path->Open(sink.GetAddressOf())) || !sink) return nullptr;
	sink->SetFillMode(D2D1_FILL_MODE_WINDING);
	TextOutlineRenderer renderer(sink.Get());
	if (FAILED(textLayout->Draw(nullptr, &renderer, 0.f, 0.f))) return nullptr;
	if (FAILED(sink->Close())) return nullptr;
	return path;
}

void ShapeText::makeTextLayout()
{
	textLayout = Ling::D2D::get()->makeTextLayout(text, fontSize);
	if (!textLayout) return;
	// makeTextLayout 建在系统字体集合上，SetFontFamilyName 才能换到任意系统字体；
	// 空族名（历史标注 / 默认）保持 YaHei 不变。
	if (!fontFamily.empty())
		textLayout->SetFontFamilyName(fontFamily.c_str(), { 0, INT_MAX });
	textLayout->SetFontWeight(isBold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL, { 0, INT_MAX });
	textLayout->SetFontStyle(isItalic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, { 0, INT_MAX });
	textLayout->SetUnderline(isUnderline, { 0, INT_MAX });
	// 线上文字：行距压到"一个字" —— 用户是"自己回车换行来竖排"的（一个字符一行），
	// 用字体默认行高（约 1.35 字）会把字与字的上下间距拉得比横排时的左右间距宽。
	// 行距取**字体自己的 baseline（≈ 一个字）**：再小的话第一行的上伸就会顶出行框
	// （被内容区裁剪切掉）；取行度量必须**两段式** —— GetLineMetrics(&lm, 1, &n) 在
	// 多于一行的排版上会直接失败返回全 0，拿 0 当 baseline 传下去字会被顶到行框上方，
	// 导致打字时文字被裁、上下间距不一致
	if (attachTo) {
		attachLineStep = 0.f;
		attachLineSlack = 0.f;
		UINT32 lineCount = 0;
		textLayout->GetLineMetrics(nullptr, 0, &lineCount);
		if (lineCount == 0) lineCount = 1;
		std::vector<DWRITE_LINE_METRICS> lines(lineCount);
		UINT32 got = 0;
		if (SUCCEEDED(textLayout->GetLineMetrics(lines.data(), lineCount, &got)) && got > 0) {
			attachLineStep = lines[0].baseline;
			textLayout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, attachLineStep, lines[0].baseline);
			attachLineSlack = lines[0].height > attachLineStep ? lines[0].height - attachLineStep : 0.f;
		}
	}
	textOutline = strokeEnabled_ ? buildTextOutline() : nullptr;
}

void ShapeText::setAttr()
{
	auto toolSub = win->toolSub.get();
	colorValue = toolSub->getSelectedColorValue();
	color = toolSub->getSelectedColor();
	// 颜色条右边的百分比 = 文字（含气泡/爆裂描边）的不透明度
	const float alpha = std::clamp(toolSub->rectOpacity, 10, 100) / 100.f;
	color.a = alpha;
	fontSize = toolSub->getSliderVal();
	isBold = toolSub->isTextBold;
	isItalic = toolSub->isTextItalic;
	isUnderline = toolSub->isTextUnderline;
	fontFamily = toolSub->textFontFamily;
	strokeEnabled_ = toolSub->isTextStroke;
	strokeColorValue_ = toolSub->getTextStrokeColorValue();
	strokeColor_ = toolSub->getTextStrokeColor();
	// 描边色自己的透明度：在文字透明度之上再乘一次（描边可以比文字更淡）
	strokeColor_.a = alpha * std::clamp(toolSub->textStrokeOpacity, 10, 100) / 100.f;
	strokeWidth_ = toolSub->getTextStrokeWidthPx();
	auto d2d = Ling::D2D::get();
	d2d->deviceContext->CreateSolidColorBrush(color, textBrush.ReleaseAndGetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(strokeColor_, strokeBrush.ReleaseAndGetAddressOf());
	// 文字描边用圆角连接/端点，避免粗描边在笔画转折处出现尖角
	D2D1_STROKE_STYLE_PROPERTIES strokeProps = D2D1::StrokeStyleProperties(
		D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
		D2D1_LINE_JOIN_ROUND, 10.f, D2D1_DASH_STYLE_SOLID, 0.f);
	d2d->d2dFactory->CreateStrokeStyle(strokeProps, nullptr, 0,
		textOutlineStyle.ReleaseAndGetAddressOf());
}
