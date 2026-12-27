#pragma once
#include <include/Ling.h>
#include "ShapeBase.h"

// 放大镜：来源区域 + 独立的镜片，两者同属一条标注。
// 拖出来源区域（默认 1:1，按住 Shift 可非 1:1）；松开后自动生成同心的 1.5 倍镜片。
// 来源带选框、四边 / 四角缩放柄和圆角控点；镜片只有等比缩放的角柄，圆角跟随来源。
// 拖来源（中心）整体移动，拖镜片露出的边缘只移动镜片；悬停镜片滚轮改倍数（1–10），
// 悬停来源滚轮调描边粗细；来源默认满圆角，镜片遮住来源时只在选中来源后显示虚线示意。
class ShapeMagnifier : public ShapeBase
{
public:
	// 注意：1<<13 被 History 的 ShapeEditGroupStep 占用，形状类型不能复用那个位
	static constexpr uint64_t kTag = 1ull << 14;
	virtual uint64_t typeMask() const override { return kTag | ShapeBase::kTag; }
	explicit ShapeMagnifier(AnnotHost* win);
	std::unique_ptr<ShapeBase> clone(AnnotHost* host) const override
	{
		auto p = std::make_unique<ShapeMagnifier>(*this);
		p->win = host;
		p->isUndo = false;
		return p;
	}
	void paint(ID2D1DeviceContext* ctx) override;
	void paintDragger(ID2D1DeviceContext* ctx) override;
	void mouseDown(const float x, const float y) override;
	void mouseDrag(const float x, const float y) override;
	void mouseUp(const float x, const float y) override;
	void mouseMove(const float x, const float y) override;
	void mouseWheel(const float x, const float y, const short delta) override;
	void setCursor() override;
	bool hitErase(const float x, const float y) override;
	bool translateBy(float dx, float dy) override;
	D2D1_RECT_F bounds() const override;
	bool scaleBy(float pivotX, float pivotY, float angleRad, float sx, float sy) override;
	void applyStyle() override;
	void syncToolFromShape() const override;
	UINT32 styleColorValue() const override;
	float stylePrimarySize() const override { return strokeWidth; }
	std::vector<float> editSnapshot() const override;
	void applyEditSnapshot(const std::vector<float>& state) override;
	float zoomTimes() const;
	// 镜片从来源区域拖出约一半后，双击镜片在「渐变连接 / 两条直线切线 / 一条边缘直线」间循环切换；
	// 同心或基本重叠时不响应，避免误触。返回 true 表示本次双击由放大镜接管。
	bool toggleLinkMode(float x, float y);

private:
	enum class DragMode { None, Create, MoveZoom, MoveBoth, ResizeOrigin, ResizeZoom, DragCornerDot };
	enum class LinkMode { Gradient, Tangents, EdgeLine };
	bool hasOrigin() const { return originRect.right > originRect.left && originRect.bottom > originRect.top; }
	bool hasZoom() const { return zoomRect.right > zoomRect.left && zoomRect.bottom > zoomRect.top; }
	bool zoomCoversOrigin() const;
	bool zoomPulledOut() const;   // 镜片已从来源区域拖出约一半（两者重叠不超过来源面积的一半）
	bool hitRounded(const D2D1_RECT_F& r, float x, float y, float pad) const;
	bool hitOrigin(const float x, const float y, const float pad) const;
	void effectiveRadii(const D2D1_RECT_F& r, float out[4]) const;
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> roundedGeo(const D2D1_RECT_F& r, float pad = 0.f,
		bool useCornerRadii = false, bool followOriginRadii = false) const;
	void paintGradientLink(ID2D1DeviceContext* ctx, const D2D1_COLOR_F& color,
		ID2D1PathGeometry* originGeo, ID2D1PathGeometry* zoomGeo,
		const float oRadii[4], const float zRadii[4]);
	void paintTangentLines(ID2D1DeviceContext* ctx,
		const float oRadii[4], const float zRadii[4]);
	void paintEdgeLine(ID2D1DeviceContext* ctx,
		const float oRadii[4], const float zRadii[4]);
	void initZoomFromOrigin();
	void resetDrag() { dragMode_ = DragMode::None; }

	D2D1_RECT_F originRect{ 0.f, 0.f, 0.f, 0.f };   // 来源区域
	D2D1_RECT_F zoomRect{ 0.f, 0.f, 0.f, 0.f };     // 放大镜片
	DragMode dragMode_{ DragMode::None };
	D2D1_POINT_2F pressPt_{ 0.f, 0.f };
	float moveOffsetX_{ 0.f }, moveOffsetY_{ 0.f };
	int activePart_{ 0 };   // 0 = 来源区域，1 = 镜片；控件只画当前选中的那个
	float dragZoom_{ 2.f };
	float dragZoomCx_{ 0.f }, dragZoomCy_{ 0.f };
	float strokeWidth{ 1.f };
	bool isDash{ false };
	// 来源区域的圆角：默认 100% = 满圆角矩形（1:1 时就是圆）；四角控点可单独调小
	float radius_[4]{ 0.f, 0.f, 0.f, 0.f };
	float radiusPct_{ 100.f };
	bool uniformPct_{ true };
	int dotSlot_{ 0 };
	float dotPressX_{ 0.f }, dotPressY_{ 0.f };
	float dotStart_[4]{ 0.f, 0.f, 0.f, 0.f };
	LinkMode linkMode_{ LinkMode::Gradient };
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushPaint;
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle> strokeStyle;
};
