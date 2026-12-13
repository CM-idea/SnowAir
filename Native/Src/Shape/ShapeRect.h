#pragma once
#include <include/Ling.h>
#include <functional>
#include "ShapeBase.h"
class ShapeRect : public ShapeBase
{
public:
	static constexpr uint64_t kTag = 1ull << 6;
	virtual uint64_t typeMask() const override { return kTag | ShapeBase::kTag; }
	// 形态：矩形 / 多边形 / 星形 / 菱形 / 自定义花形（椭圆走 ShapeEllipse）；
	// 叉号 / 对勾是「框内两条线」，共用这套框选/旋转交互。
	enum Kind { Rect = 0, Polygon = 1, Star = 2, Diamond = 3, Custom = 4, Cross = 5, Check = 6 };
	ShapeRect(AnnotHost* win, int kind = Rect, int sides = 0);
	~ShapeRect();
	std::unique_ptr<ShapeBase> clone(AnnotHost* host) const override
	{
		auto p = std::make_unique<ShapeRect>(*this);
		p->win = host;
		p->isUndo = false;
		return p;
	}
	int kind() const { return kind_; }
	int sides() const { return sides_; }
	// 叉 / 勾：单击就落一个默认大小的标记（与序号同一套交互）
	bool isValidWithoutDrag() override { return isMarkKind(kind_); }
	// 多边形边数 / 星形角数（3–20）：属性栏滑条实时改选中的形状
	void setSides(int n);
	// 圆角（物理像素）：属性栏滑条实时改选中的形状（矩形四角统一 / 多边形·星形顶点倒圆）
	void setCornerRadius(float pct);
	void applyStyle() override;
	void syncToolFromShape() const override;
	UINT32 styleColorValue() const override;
	void paint(ID2D1DeviceContext* ctx) override;
	void paintDragger(ID2D1DeviceContext* ctx) override;
	void mouseDrag(const float x, const float y) override;
	void mouseDown(const float x, const float y) override;
	void mouseUp(const float x, const float y) override;
	void mouseMove(const float x, const float y) override;
	void mouseWheel(const float x, const float y, const short delta) override;
	void setCursor() override;
	bool hitErase(const float x, const float y) override;
	// —— 连线：矩形可以当连线目标（见 ShapeLink）；叉 / 勾是独立标记，不参与连线 ——
	bool isLinkTarget() const override { return !isMarkKind(kind_); }
	bool hitLinkBody(const float x, const float y) const override;
	D2D1_POINT_2F linkCenter() const override;
	float linkRotation() const override { return angle; }
	bool linkEdgePoint(const float localAngle, D2D1_POINT_2F& out) const override;
	float stylePrimarySize() const override { return strokeWidth; }
	std::vector<float> editSnapshot() const override;
	void applyEditSnapshot(const std::vector<float>& state) override;
	bool translateBy(float dx, float dy) override;
	D2D1_RECT_F bounds() const override;
	bool rotateBy(float pivotX, float pivotY, float deltaRad) override;
	bool scaleBy(float pivotX, float pivotY, float angleRad, float sx, float sy) override;
private:
	void updateDraggers();
	void toLocal(float x, float y, float& lx, float& ly) const;
	D2D1_POINT_2F center() const;
	void withRotation(ID2D1DeviceContext* ctx, const std::function<void()>& draw);
	// 圆角：四角独立（可拖动的圆角控点）
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> buildShape() const;
	// 多边形/星形：在内接椭圆上均匀取点（星形外顶点 + 内顶点交替）
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> buildPolyPath() const;
	// 叉号 / 对勾：外接矩形里的两条线 / 三点折线
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> buildMarkPath() const;
	// 命中"实际画出来的形状"（多边形/星形）：描边附近一定算，includeInterior 时内部也算
	bool hitShapeLocal(float lx, float ly, bool includeInterior) const;
	bool hasCornerDots() const { return kind_ == Rect; }
	// 多边形 / 星形 / 菱形 / 花形画在 rect 里但不铺满 rect：
	// 控件（选框 / 角柄 / 旋转圈）改用「实际描边包围盒」，选框才贴着看得见的轮廓
	bool tightChrome() const
	{
		return kind_ == Polygon || kind_ == Star || kind_ == Diamond || kind_ == Custom;
	}
	D2D1_RECT_F chromeBox() const;   // 未旋转；带描边宽度的真实包围盒（按几何缓存）
	// 实际几何（带缓存）：旋转/拖动时每帧都要重画，反复 CreatePathGeometry 会明显掉帧
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> shapeGeo() const;
	// 叉号 / 对勾：只描边、不能填充，几何按外接矩形推算
	static bool isMarkKind(int kind) { return kind == Cross || kind == Check; }
	// 叉 / 勾的天然宽高比：勾的两臂各 45°，外接框必然"比高宽"；叉是 1:1。
	// 选框按这个比例走 —— 勾铺满选框（选框紧贴笔画），且 90° 角不会被拉伸变形。
	static float markAspect(int kind) { return kind == Check ? kCheckMarkAspect : 1.f; }
	static constexpr float kCheckMarkAspect{ 1.442f };   // (0.42 + 0.95) / 0.95
	// 圆角百分比（0–100，100 = 该形状的最大圆角）→ 矩形的像素半径
	float pctRadiusPx() const;
	// 当前生效的四角半径（统一百分比或四角独立），命中与绘制共用
	void effectiveRadii(float out[4]) const;
public:
	// 多边形/星形路径（属性栏预览也用它，保证预览和真正创建出来的形状一致）
	static Microsoft::WRL::ComPtr<ID2D1PathGeometry> buildPolyGeometry(
		const D2D1_RECT_F& r, int kind, int sides, float radiusPct);
	// 虚线样式（预览/形状共用）
	static Microsoft::WRL::ComPtr<ID2D1StrokeStyle> makeDashStroke(float strokeWidth);
	// 叉 / 勾用的描边样式：端点 / 连接点跟随「圆头」开关（关 = 平头 + 斜接直角）
	static Microsoft::WRL::ComPtr<ID2D1StrokeStyle> makeMarkStroke(bool dashed, float strokeWidth, bool roundCap);
private:
	std::vector<D2D1_RECT_F> draggers;
	// chromeBox 缓存：几何/尺寸不变时直接复用（悬停每帧都要问）
	mutable D2D1_RECT_F chromeCache_{ 0.f, 0.f, 0.f, 0.f };
	mutable unsigned long long chromeKey_{ 0 };
	// 形状几何缓存（绘制/命中/包围盒共用，避免每帧重建路径）
	mutable Microsoft::WRL::ComPtr<ID2D1PathGeometry> geoCache_;
	mutable unsigned long long geoKey_{ 0 };
	mutable bool geoKeyValid_{ false };
	// 缩放的参照：按下时的视觉盒 + 逻辑矩形（多边形按视觉盒的比例映射回 rect）
	D2D1_RECT_F scaleRefBox_{ 0.f, 0.f, 0.f, 0.f };
	D2D1_RECT_F scaleRefRect_{ 0.f, 0.f, 0.f, 0.f };
	D2D1_RECT_F rect{ 0,0,0,0 };
	int kind_{ Rect };
	int sides_{ 3 };   // 多边形边数 / 星形角数（3–20）
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
	// 套用整体不透明度后的绘制刷：颜色不变，只压 alpha，避免污染 brush 的原色
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushPaint;
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle> strokeStyle;
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle> markStrokeStyle;   // 叉 / 勾专用（圆头圆角）
	float strokeWidth{ 1.f }, pressX{ 0.f }, pressY{ 0.f };
	// 叉 / 勾：单击固定大小，拖选自定义大小
	bool markPress_{ false }, markSized_{ false };
	float markPressX_{ 0.f }, markPressY_{ 0.f };
	float angle{ 0.f }; // 弧度，顶部为 0
	// 角外一圈旋转：光标按角挑字形，拖动按增量转
	int rotateCorner{ 0 };
	float rotateStartAngle{ 0.f }, rotateStartAtan{ 0.f };
	// 四角圆角半径 TL/TR/BR/BL（物理像素）——圆角点拖过之后用这套；
	// 没拖过时按 radiusPct_（0–100）统一换算
	float radius[4]{ 0.f, 0.f, 0.f, 0.f };
	float radiusPct_{ 0.f };      // 0–100，100 = 最大圆角
	bool uniformPct_{ true };     // true：按百分比统一；false：用上面的像素值
	// 圆角点：dotCorner = 已被"单击选中"的角（0/2/4/6），-1 = 无
	int dotCorner{ -1 };
	int dotPressIndex{ -1 }; // 本次按下的圆角点（10..13），mouseUp 判定"单击 or 拖动"
	bool dotDragAll{ true };
	float dotStart[4]{ 0.f, 0.f, 0.f, 0.f };
	float dotPressX{ 0.f }, dotPressY{ 0.f };
	bool isFill{ false };
	bool isDash{ false };
	// 叉 / 勾的「圆头」：端点与连接点的形态（与标注组的圆头开关同步）
	bool isRound{ false };
};
