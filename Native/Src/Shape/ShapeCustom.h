#pragma once
#include <include/Ling.h>
#include "ShapeBase.h"
#include "ArrowPoly.h"

// 自定义形状：复用箭头/线段的「钢笔式点按」。
// 绘制中：左键逐点落锚点（Shift = 该段走直线），可按住已有锚点拖动、Delete 删一个锚点、
// Ctrl+Z 按操作步骤逐级回退；双击锚点 = 在该锚点重新起笔（前后两段各自求解，再双击恢复）。
// 右键收笔后首尾自动闭合成一条自由路径。
// 选中后：锚点可拖动；双击锚点在「直角 / 弧形」之间切换（不暴露贝塞尔控制柄）。
class ShapeCustom : public ShapeBase
{
public:
	static constexpr uint64_t kTag = 1ull << 12;
	virtual uint64_t typeMask() const override { return kTag | ShapeBase::kTag; }
	explicit ShapeCustom(AnnotHost* win);
	~ShapeCustom();
	std::unique_ptr<ShapeBase> clone(AnnotHost* host) const override;
	void paint(ID2D1DeviceContext* ctx) override;
	void paintDragger(ID2D1DeviceContext* ctx) override;
	void applyStyle() override;
	void syncToolFromShape() const override;
	UINT32 styleColorValue() const override;
	void mouseDown(const float x, const float y) override;
	void mouseDrag(const float x, const float y) override;
	void mouseUp(const float x, const float y) override;
	void mouseMove(const float x, const float y) override;
	void mouseWheel(const float x, const float y, const short delta) override;
	void setCursor() override;
	// —— 钢笔式点按 ——
	bool penBegin(float x, float y) override;
	void penAddPoint(float x, float y, bool straight) override;
	void penPreviewPoint(float x, float y, bool straight) override;
	void penClearPreview() override;
	void penFinish() override;
	// 点按中拖动已落下的锚点（不用先收笔）
	bool penAnchorBegin(float x, float y, float dpi) override;
	void penAnchorDrag(float x, float y) override;
	void penAnchorEnd(float x, float y) override;
	bool penHoverAnchor(float x, float y, float dpi) const override;
	bool penRemoveAnchorAt(float x, float y, float dpi) override;
	bool penRemoveLastAnchor() override;
	// 绘制中的逐级撤销：每落一点 / 删一点 / 拖一次锚点 / 切一次断点各算一步
	bool penUndoStep() override;
	bool penWantsFinish() const override { return closeRequested_; }
	int penPointCount() const override { return (int)poly.pts.size(); }
	int penMinPoints() const override { return 3; }
	// 双击锚点：相邻两段在「直线 / 弧形」之间切换
	bool toggleStraightAt(float x, float y, float dpi);
	// 点按中双击锚点：在该锚点重新起笔 —— 前后两段各自求解、互不牵制，且仍是曲线
	bool toggleBreakAt(float x, float y, float dpi);
	// 锚点模式：锚点可拖、可框选多个一起移动
	bool anchorEditable() const override { return true; }
	bool anchorMarqueeBegin(float x, float y) override;
	// 点按时：落点靠近第一个锚点就吸附上去（精确回到起点，收笔时首尾重合）
	D2D1_POINT_2F snapToStart(float x, float y) const;
	bool hitErase(const float x, const float y) override;
	float stylePrimarySize() const override { return strokeWidth; }
	std::vector<float> editSnapshot() const override;
	void applyEditSnapshot(const std::vector<float>& state) override;
	bool translateBy(float dx, float dy) override;
	D2D1_RECT_F bounds() const override;
	bool rotateBy(float pivotX, float pivotY, float deltaRad) override;
	bool scaleBy(float pivotX, float pivotY, float angleRad, float sx, float sy) override;
private:
	void initBrushes();
	void rebuild();
	void ensureStroke();
	// 锚点包围盒（未旋转）。锚点存的是"未旋转"坐标，显示时整体绕这个盒子的中心转 boxAngle_
	D2D1_RECT_F localBox() const;
	// 控件盒：实际描边的包围盒（未旋转）。曲线可能鼓出锚点盒，描边还有半个线宽，
	// 选框/角柄按它走才贴着看得见的轮廓
	D2D1_RECT_F strokeBox() const { return strokeBox_; }
	void updateStrokeBox();
	// 世界坐标 → 未旋转坐标（命中/拖拽都在这个坐标系里算，和矩形那套一致）
	void toLocal(float x, float y, float& lx, float& ly) const;
	// 把 boxAngle_ 烘进点坐标（分组变换前调用），角度归零
	void bakeRotation();
	int anchorAt(float x, float y, float pad) const;
	bool bodyHit(float x, float y);
	// 画锚点手柄（paint 绘制中 / paintDragger 锚点模式共用）
	void paintPenAnchors(ID2D1DeviceContext* ctx, bool dragging);
	ArrowPolyState poly;
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> path;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushPaint;
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle> strokeStyle;
	float strokeWidth{ 0.f };
	bool isFill{ false };
	bool isDash{ false };
	bool closed_{ false };          // 收笔后是否为闭环（点回起点闭合；右键收笔留缺口）
	bool closeRequested_{ false };  // 点按中吸附回起点：请求收笔时闭合成环
	bool closedSegStraight_{ false }; // 闭环末段（末锚点 → 首锚点）是否走直线
	bool penActive_{ false };       // 正在点按（未收笔）：绘制时显示锚点
	// 点按中拖动已落下的锚点（拖动从按下时的快照重建，避免累计误差）
	int penDragAnchor_{ -1 };
	int penClickAnchor_{ -1 };          // 按下时命中的锚点：松手前还不确定是"点"还是"拖"
	D2D1_POINT_2F penDragPress_{ 0.f, 0.f };
	std::vector<D2D1_POINT_2F> penDragOrigin_;
	bool penDragStepPushed_{ false };   // 本次拖动是否已经记过一步（同一手势只记一步）
	// 绘制中的步骤栈：Ctrl+Z 逐级退回（先恢复刚删的点，再退落点，以此类推）
	struct PenStep {
		std::vector<D2D1_POINT_2F> pts;
		std::vector<bool> straight;
		std::vector<bool> brk;
		bool closeRequested{ false };
	};
	std::vector<PenStep> penUndo_;
	void pushPenStep(const std::vector<D2D1_POINT_2F>* ptsOverride = nullptr);
	float boxAngle_{ 0.f };         // 选中框旋转角（与矩形一致：缩放柄/锚点都跟着转）
	D2D1_RECT_F strokeBox_{ 0.f, 0.f, 0.f, 0.f };   // 实际描边包围盒（rebuild 时更新）
	// 锚点拖动（拖动时整组锚点从按下时的快照重建，避免累计误差）
	int dragAnchor_{ -1 };
	bool dragBody_{ false };
	D2D1_POINT_2F dragPress_{ 0.f, 0.f };
	std::vector<D2D1_POINT_2F> dragOrigin_;
	// 选中框：四角缩放（0/2/4/6）与角外旋转（对应 ShapePen 的同一套手势）
	int dragHandle_{ -1 };
	D2D1_RECT_F dragBox_{ 0.f, 0.f, 0.f, 0.f };
	bool dragRotating_{ false };
	float rotPressAngle_{ 0.f };
	float rotStartAngle_{ 0.f };
	D2D1_POINT_2F rotCenter_{ 0.f, 0.f };
	int rotateCorner_{ -1 };
	// 锚点模式：框选多个锚点一起移动
	std::vector<int> selAnchors_;
	bool anchorMarquee_{ false };
	D2D1_POINT_2F marqueePress_{ 0.f, 0.f };
	D2D1_POINT_2F marqueeCur_{ 0.f, 0.f };
	D2D1_RECT_F marqueeRect() const;
};
