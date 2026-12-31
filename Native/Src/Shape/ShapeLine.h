#pragma once
#include <include/Ling.h>
#include "ShapeBase.h"
#include "ArrowPoly.h"

// 线段：与箭头共用折线控点。highlighter=true 时作为荧光笔：
// 同样的两点交互，但更宽、半透明、平头（透明度跟画笔的荧光笔设置）
class ShapeLine : public ShapeBase
{
public:
	static constexpr uint64_t kTag = 1ull << 3;
	virtual uint64_t typeMask() const override { return kTag | ShapeBase::kTag; }
	// 形态：直线 / 波浪线 / 角度（角度 = 三条点折线：腿-顶点-腿）
	// 尺寸不在这里：它就是「标记箭头 + 中间自带文字」，外观与标记箭头完全一致
	enum Kind { Straight = 0, Wave = 1, Angle = 2 };
	explicit ShapeLine(AnnotHost* win, bool highlighter = false, int kind = Straight);
	bool isAngle() const { return kind_ == Angle; }
	bool angleComplete() const { return kind_ == Angle && poly.pts.size() >= 3; }
	int anglePointCount() const { return (int)poly.pts.size(); }
	// 角度是三点式：第一下点/拖出基线，第二下点/拖出第三点后完成
	bool isValidWithoutDrag() override { return kind_ == Angle; }
	// 自动测量的角度文字（"45°"，取两条边的**较小夹角** 0~180°），供挂在线上的文字同步
	float measuredAngleDeg() const;
	std::wstring angleLabelText() const;
	void updateAngleLabel();
	// 当前测量区间：起始边角度 + 扫角（视觉逆时针口径，0~2π）
	float angleSweep(float& start) const;
	// 角度数字的字号（逻辑像素）：比普通线上文字大一点，读数更清楚
	static constexpr float AngleLabelFontSize{ 18.f };
	float angleLabelFontPx() const { return AngleLabelFontSize * win->dpi; }
	// 荧光笔宽度 = 画笔滑条值 × 该倍数（滑条显示 4 时实际 28）
	static constexpr float HighlighterWidthScale{ 7.f };
	bool isHighlighter() const { return highlighter; }
	~ShapeLine();
	std::unique_ptr<ShapeBase> clone(AnnotHost* host) const override
	{
		auto p = std::make_unique<ShapeLine>(*this);
		p->win = host;
		p->isUndo = false;
		p->creating = false;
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
	// 直线段：点按落锚点、自动平滑成曲线（Shift 走直线），右键收笔
	bool penBegin(float x, float y) override;
	void penAddPoint(float x, float y, bool straight) override;
	void penPreviewPoint(float x, float y, bool straight) override;
	void penClearPreview() override;
	int penPointCount() const override { return (int)poly.pts.size(); }
	bool hitErase(const float x, const float y) override;
	bool toggleFreeEndpoint(float x, float y);
	void resetFree();
	// —— 连线（线段这一侧，逻辑都在 ShapeLink）——
	bool hasLink() const override;
	bool linkStartPoint(D2D1_POINT_2F& out) const override;
	bool linkButtonPos(D2D1_POINT_2F& out) const override;
	bool hitLinkButton(const float x, const float y, const float dpi) const override;
	ShapeBase* linkStartShape() const override;
	void syncLinks() override;
	// 「线段中间打字」：线段没有大箭头/趣味形态，始终参与联动
	bool noShaftLabel() const { return false; }
	// 折线长度中点（图像坐标）：文字就落在这儿
	bool shaftMidPoint(float& mx, float& my) const;
	float shaftAngle() const;   // 起点→终点方向（弧度）。线上文字一律横排，现在没人用它
	float stylePrimarySize() const override { return strokeWidth; }
	std::vector<float> editSnapshot() const override;
	void applyEditSnapshot(const std::vector<float>& state) override;
	bool translateBy(float dx, float dy) override;
	D2D1_RECT_F bounds() const override;
	bool rotateBy(float pivotX, float pivotY, float deltaRad) override;
	bool scaleBy(float pivotX, float pivotY, float angleRad, float sx, float sy) override;
	int lineKind() const { return kind_; }
	bool dashed() const { return isDash; }
	bool roundCap() const { return isRound; }
	// 波浪线 / 角度属于「标注」组（线型读标注组的设置）；线段属于箭头组
	bool annotKind() const { return !highlighter && (kind_ == Wave || kind_ == Angle); }
private:
	void ensureStrokeStyle();
	void ensureMinLength();
	void constrainToEightDirections(const float anchorX, const float anchorY, const float mouseX, const float mouseY, float& targetX, float& targetY);
	bool hitBody(float x, float y);
	int hoverFromHit(const ArrowHitInfo& h) const;
	// 波浪线：沿首尾两点生成一条两端收幅的正弦波
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> buildWavePath();
	// 角度：顶点处画一小段弧提示张角
	void paintAngleArc(ID2D1DeviceContext* ctx);
private:
	ArrowPolyState poly;
	ArrowHitInfo lastHit{};
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle> strokeStyle;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
	float strokeWidth{ 1.f };
	bool isDash{ false };
	bool isRound{ false };
	bool highlighter{ false };   // 荧光笔：更宽半透明平头，最小长度按笔宽算
	int kind_{ Straight };       // 直线 / 波浪线 / 角度
	bool angleFirstSet_{ false };      // 角度：第一点已落
	bool angleBaselineDone_{ false };  // 角度：基线（两点）已成形，等第三点
	// 测量方向：第三点落下时定下"从较小夹角那一侧开始"，之后沿这个方向连续累计，
	// 允许 0~360°，不会在 180° 处翻到另一侧重来
	bool angleCcw_{ true };
	bool angleDirSet_{ false };
	bool creating{ false };   // 本次按下是不是"新画一条"（决定连线端点离开形状时脱不脱开）
};
