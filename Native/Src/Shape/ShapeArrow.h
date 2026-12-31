#pragma once
#include <include/Ling.h>
#include "ShapeBase.h"
#include "ArrowPoly.h"

class ShapeArrow : public ShapeBase
{
public:
	static constexpr uint64_t kTag = 1ull << 1;
	virtual uint64_t typeMask() const override { return kTag | ShapeBase::kTag; }
	// headOverride：强制指定箭头头部样式（-1 = 跟随属性栏）。
	// dimension=true：「尺寸」——固定标注箭头样式 + 只有两个端点（不提供中间加折点的控点）
	explicit ShapeArrow(AnnotHost* win, int headOverride = -1, bool dimension = false);
	~ShapeArrow();
	std::unique_ptr<ShapeBase> clone(AnnotHost* host) const override
	{
		auto p = std::make_unique<ShapeArrow>(*this);
		p->win = host;
		p->isUndo = false;
		p->isDraft = false;
		p->creating = false;
		p->twoPointClickActive_ = false;
		p->twoPointClickFinish_ = false;
		return p;
	}
	void remapCloneRefs(const std::function<ShapeBase*(ShapeBase*)>& map) override
	{
		poly.linkStart.shape = map(poly.linkStart.shape);
		poly.linkEnd.shape = map(poly.linkEnd.shape);
	}
	void paint(ID2D1DeviceContext* ctx) override;
	void paintDragger(ID2D1DeviceContext* ctx) override;
	void applyStyle() override;
	void syncToolFromShape() const override;
	UINT32 styleColorValue() const override;
	void mouseDrag(const float x, const float y) override;
	void mouseDown(const float x, const float y) override;
	void mouseUp(const float x, const float y) override;
	void mouseMove(const float x, const float y) override;
	void mouseWheel(const float x, const float y, const short delta) override;
	void setCursor() override;
	// 普通箭头：点按落锚点、自动平滑成曲线（Shift 走直线），右键收笔
	bool penBegin(float x, float y) override;
	void penAddPoint(float x, float y, bool straight) override;
	void penPreviewPoint(float x, float y, bool straight) override;
	void penClearPreview() override;
	void penFinish() override;
	bool penWantsFinish() const override { return twoPointClickFinish_; }
	int penPointCount() const override
	{
		if (twoPointClickActive_) return twoPointClickFinish_ ? 2 : 1;
		return (int)poly.pts.size();
	}
	// 锚点模式：除趣味箭头外的箭头锚点可拖、可框选多个一起移动
	bool anchorEditable() const override { return !isFun(); }
	bool anchorMarqueeBegin(float x, float y) override;
	bool hitErase(const float x, const float y) override;
	bool toggleFreeEndpoint(float x, float y);
	void resetFree();
	// —— 连线（箭头这一侧，逻辑都在 ShapeLink）——
	bool hasLink() const override;
	bool linkStartPoint(D2D1_POINT_2F& out) const override;
	bool linkButtonPos(D2D1_POINT_2F& out) const override;
	bool hitLinkButton(const float x, const float y, const float dpi) const override;
	ShapeBase* linkStartShape() const override;
	void syncLinks() override;
	// 「线段中间打字」：大箭头不参与；折线长度中点（图像坐标）
	// 这条箭头不参与「线上文字」联动：大箭头（头部占满）和趣味箭头（杆身打弯，中点不代表走向）
	bool noShaftLabel() const;
	bool shaftMidPoint(float& mx, float& my) const;
	float shaftLength() const;   // 折线总长（图像像素）——「尺寸」用它换算物理尺寸
	float shaftAngle() const;   // 起点→终点方向（弧度）。线上文字一律横排，现在没人用它
	float stylePrimarySize() const override { return strokeWidth; }
	std::vector<float> editSnapshot() const override;
	void applyEditSnapshot(const std::vector<float>& state) override;
	bool translateBy(float dx, float dy) override;
	D2D1_RECT_F bounds() const override;
	bool rotateBy(float pivotX, float pivotY, float deltaRad) override;
	bool scaleBy(float pivotX, float pivotY, float angleRad, float sx, float sy) override;
	bool isDimension() const { return isDimension_; }
	// 当前箭头形态（普通 / 大 / 双 / 标注 / 趣味）：多选按形态筛目标时用
	int arrowHeadStyle() const { return headStyle; }
	// 趣味箭头按实际描边路径命中（不是按折线中心线 ±8px）
	bool hitFunBody(float x, float y) const;
	bool dashed() const { return isDash; }
	bool roundCap() const { return isRound; }
private:
	// 实际画出来的折线：曲线箭头按两点打弯采样，其余等同 renderPoints / polyline
	std::vector<D2D1_POINT_2F> drawnPoints() const;
	// 线端装饰：平头（端部一道垂直线）/ 圆点
	void paintEnds(ID2D1DeviceContext* ctx, const std::vector<D2D1_POINT_2F>& pts);
private:
	void rebuild();
	void makeBigPath();
	void ensureMinLength();
	float arrowSize() const;
	void ensureStrokeStyle();
	void drawPolyline(ID2D1DeviceContext* ctx, const std::vector<D2D1_POINT_2F>& pts,
		D2D1_POINT_2F* tipFrom = nullptr, float headBack = 0.f);
	void constrainToEightDirections(const float anchorX, const float anchorY, const float mouseX, const float mouseY, float& targetX, float& targetY);
	bool isBig() const;
	bool isFun() const;
	bool hitBody(float x, float y);
	// —— 锚点模式（框选多个锚点一起移动）——
	D2D1_RECT_F marqueeRect() const;
	int anchorIndexAt(float x, float y, float pad) const;
	std::vector<int> selAnchors_;
	bool anchorMarquee_{ false };
	bool draggingAnchors_{ false };
	D2D1_POINT_2F marqueePress_{ 0.f, 0.f };
	D2D1_POINT_2F marqueeCur_{ 0.f, 0.f };
	D2D1_POINT_2F anchorDragPress_{ 0.f, 0.f };
	std::vector<D2D1_POINT_2F> anchorDragOrigin_;
	int hoverFromHit(const ArrowHitInfo& h) const;
private:
	ArrowPolyState poly;
	ArrowHitInfo lastHit{};
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> bigPath;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle> strokeStyle;
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle> headStrokeStyle;
	float strokeWidth{ 0 };
	int headStyle{ 0 };
	// 趣味箭头：每条箭头的圈给一点随机缩放/旋转，避免千篇一律
	float funLoopScale{ 1.f };
	float funLoopRot{ 0.f };
	bool isDash{ false };
	bool isRound{ false };
	bool creating{ false };
	// 趣味箭头/标注（尺寸）箭头点按绘制：固定 A → B 两点、一次成型，
	// 不使用钢笔多点；预览只是把 B 临时放到鼠标处，第二次左键确定 B 并自动收笔。
	bool twoPointClickActive_{ false };
	bool twoPointClickFinish_{ false };
	D2D1_POINT_2F twoPointClickStart_{ 0.f, 0.f };
	bool isDimension_{ false };   // 尺寸：两点控件（不加折点）
	bool curved_{ false };        // 曲线箭头：杆身打弯
	int endKind_{ 0 };            // 线端：0 无 / 1 平头 / 2 圆点
};
