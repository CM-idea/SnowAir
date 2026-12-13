#pragma once
#include <include/Ling.h>
#include <wrl/client.h>
#include <vector>

// 线/箭头共用折线几何与命中
struct ArrowHitInfo {
	enum Kind { None, Start, End, Move, Break } kind{ None };
	int pointIndex{ -1 };
	int insertAfter{ -1 };
};

class ShapeBase;

// 端点绑到某个形状上（矩形/椭圆）当"连线"。
// 不持有所有权：每次绘制/命中前会和 history 里的列表核对，形状被删/撤销就自动脱钩。
// localAngle 是"形状局部坐标系里的方向角"——端点因此永远落在形状边缘、朝这个方向。
// 默认（pinned=false）这个角**跟着另一端走**：连线永远朝对面贴边，形状挪到哪边都不会
// 挂在过期的那一侧；用户手动拖过端点才 pinned=true（保持他挑的方向）。
// 拖端点不会脱钩（用户要的"拖不断"），断开得点线中点上的叉
struct ArrowLink {
	ShapeBase* shape{ nullptr };
	float localAngle{ 0.f };
	bool pinned{ false };
};

struct ArrowPolyState {
	std::vector<D2D1_POINT_2F> pts;
	bool freeStart{ false };
	bool freeEnd{ false };
	int breakHoverKey{ -1 };
	// 钢笔式点按：pts 是锚点；penStraight 与相邻段一一对应（pts.size()-1）。
	// penPreview 是鼠标当前的预览落点，只在绘制/命中时临时并入锚点。
	bool pen{ false };
	std::vector<bool> penStraight;
	// 断点锚点（与 pts 一一对应）：标记的锚点两侧各自求解、切线互不牵制，
	// 相当于在该锚点重新起笔 —— 前后两段仍是曲线，只是互不影响
	std::vector<bool> penBreak;
	bool penPreview{ false };
	D2D1_POINT_2F penPreviewPt{ 0.f, 0.f };
	bool penPreviewStraight{ false };
	// 钢笔曲线段：一段三次贝塞尔；line 为真时 c1/c2 无意义
	struct PenSeg {
		D2D1_POINT_2F p0{}, c1{}, c2{}, p1{};
		bool line{ false };
	};
	std::vector<PenSeg> penSegments() const;
	// 闭环求解（自由形状收口）：段数 = 锚点数，起点同时是首尾锚点。
	// 首尾切线取"起点作为内部点"时的求解方向，收口处切线连续（不是直角）。
	std::vector<PenSeg> penSegmentsRing() const;
	// 曲线结果缓存：锚点与预览点未变时直接复用上一帧结果。
	// 内容只由锚点几何决定，锚点一变就按当前锚点重算，不会和真实几何脱节。
	mutable std::vector<PenSeg> penCache;
	mutable unsigned long long penCacheKey{ 0 };
	mutable bool penCacheValid{ false };
	// 预览/落点共用的坐标过滤：相对当前预览点位移小于死区时视为手抖、保持上一帧预览；
	// 超过死区才把预览点对齐到指针。返回值即实际用于求解的落点坐标。
	D2D1_POINT_2F penUpdatePreview(float x, float y, bool straight, float dpi);
	// 实际绘制/命中用的点：普通形状原样返回 pts，钢笔形状按锚点生成平滑曲线
	std::vector<D2D1_POINT_2F> renderPoints() const;
	// 连线：两端各自可以绑一个形状（见 ShapeLink）
	ArrowLink linkStart, linkEnd;

	enum class DragKind { None, Start, End, Break, Move };
	DragKind drag{ DragKind::None };
	int dragPointIndex{ -1 };
	bool dragFree{ false };
	D2D1_POINT_2F press{};
	std::vector<D2D1_POINT_2F> dragOrigin;

	void setTwo(float x0, float y0, float x1, float y1);
	void syncFromEnds(float sx, float sy, float ex, float ey);
	D2D1_POINT_2F front() const;
	D2D1_POINT_2F back() const;
	void translate(float dx, float dy);

	ArrowHitInfo hit(float x, float y, float dpi, bool dragging, bool allowVirtualBreak = true) const;
	void beginDrag(const ArrowHitInfo& h, float x, float y);
	void dragTo(float x, float y);
	void endDrag();
	bool toggleFreeAt(float x, float y, float dpi);

	static float pointToSegDist(float px, float py, D2D1_POINT_2F a, D2D1_POINT_2F b);
	// 绕 pivot 做相似变换，把 from 转到 to 的方向。keepScale=true 时只旋转不缩放
	// （端点拖动默认用这个：等比缩放会把多锚点箭头/曲线整体放大，看着像"炸开"）
	static std::vector<D2D1_POINT_2F> transformAroundPivot(
		const std::vector<D2D1_POINT_2F>& src, int pivotIdx,
		D2D1_POINT_2F from, D2D1_POINT_2F to, bool keepScale = false);
	// 大箭头实心多边形（支持折线）
	static std::vector<D2D1_POINT_2F> buildBigArrowPolygon(
		const std::vector<D2D1_POINT_2F>& pts, float strokeWidth);
};

void paintArrowPolyHandles(
	ID2D1DeviceContext* ctx,
	const ArrowPolyState& poly,
	float dpi,
	ID2D1SolidColorBrush* fill,
	ID2D1SolidColorBrush* border,
	ID2D1SolidColorBrush* shadow,
	bool dragging,
	bool showVirtualBreaks = true);

// 箭头/线段的描边部件：轮廓生成时把「轴线」与「箭头头部」分开，
// 于是两条规则可以各自落地：
//   · 圆头作用于整体 —— 轴线与头部共用同一套 cap/join；
//   · 虚线只作用于轴线 —— 头部永远实线。
namespace ArrowParts
{
	// 轴线（杆身）折线路径：虚线只挂这条
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> shaftPath(
		ID2D1Factory* factory, const std::vector<D2D1_POINT_2F>& pts);
	// 钢笔形状的轴线：按锚点解出的三次贝塞尔，渲染结果与命中采样一致
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> penPath(
		ID2D1Factory* factory, const ArrowPolyState& poly);
	// 趣味箭头轴线：整条杆身（含起笔侧的圈）按起笔段方向/长度整体映射，
	// 圈始终落在杆身下方；loopScale/loopRot 给每条箭头一点手绘差异；
	// tipFrom 回传头部方向参考点（沿杆身往回 headBack 距离）
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> funShaftPath(
		ID2D1Factory* factory, const std::vector<D2D1_POINT_2F>& pts,
		float loopScale = 1.f, float loopRot = 0.f,
		D2D1_POINT_2F* tipFrom = nullptr, float headBack = 0.f);
	// 开口箭头 V（左翼 → 尖端 → 右翼）：圆头时尖端走圆角，平头时是尖角
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> openHeadPath(
		ID2D1Factory* factory, D2D1_POINT_2F from, D2D1_POINT_2F to, float strokeWidth,
		float headScale = 1.f);
	// 标注箭头：两端各一条垂直于端段的短竖线
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> annotBarsPath(
		ID2D1Factory* factory, const std::vector<D2D1_POINT_2F>& pts, float strokeWidth);
	float annotBarHalf(float strokeWidth);
	// 轴线样式：cap/join 跟「圆头」，dashed 只在这里生效
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle> makeShaftStyle(
		ID2D1Factory* factory, float strokeWidth, bool roundCap, bool dashed);
	// 头部样式：cap/join 同样跟「圆头」，永远实线
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle> makeHeadStyle(
		ID2D1Factory* factory, bool roundCap);
}
