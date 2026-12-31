#pragma once
#include <cstdint>
#include <include/Ling.h>
#include <algorithm>
#include <functional>
#include <memory>
#include <vector>
#include <cmath>
class AnnotHost;
class ShapeBase
{
public:
	static constexpr uint64_t kTag = 0;
	virtual uint64_t typeMask() const { return 0; }
	ShapeBase(AnnotHost* win);
	virtual ~ShapeBase();
	virtual void paint(ID2D1DeviceContext* ctx) = 0;
	// 深拷贝一份独立标注（宿主换成 host）；不支持克隆的形状（撤销辅助项等）返回 nullptr。
	// 演示画布「快照」用它把当前标注固化进快照，原件继续留在实时画布上。
	virtual std::unique_ptr<ShapeBase> clone(AnnotHost* host) const { (void)host; return nullptr; }
	// 克隆后重绑内部引用（线上文字宿主、连线目标）；map：旧指针 → 新指针
	virtual void remapCloneRefs(const std::function<ShapeBase*(ShapeBase*)>& map) { (void)map; }
	// 二次选中后工具条样式变化：把当前工具状态重新套到本形状（默认无动作）。
	// 所有标注共用这一条路径，不再按类型各写一套分支。
	virtual void applyStyle() {}
	// 反向同步：把本形状的属性写回工具属性栏，供重新打开该标注的工具时展示。
	virtual void syncToolFromShape() const {}
	// 当前颜色（0xRRGGBBAA），用于把色板指到该标注的颜色
	virtual UINT32 styleColorValue() const { return 0; }
	static UINT32 packColor(const D2D1_COLOR_F& c)
	{
		auto ch = [](float v) {
			return static_cast<UINT32>(std::lround(std::clamp(v, 0.f, 1.f) * 255.f));
		};
		return (ch(c.r) << 24) | (ch(c.g) << 16) | (ch(c.b) << 8) | ch(c.a);
	}
	virtual void paintDragger(ID2D1DeviceContext* ctx) {};
	// 临时范围提示（控件层）：画在标注之上、只出现在屏幕上，导出不带（withChrome=false）
	virtual void paintHint(ID2D1DeviceContext* ctx) {};
	virtual void mouseMove(const float x, const float y) { };
	virtual void mouseDrag(const float x, const float y) {};
	virtual void mouseDown(const float x, const float y) { };
	virtual void mouseUp(const float x, const float y) { };
	virtual void mouseWheel(const float x, const float y, const short delta) {};
	virtual void setCursor() {};
	virtual bool isValidWithoutDrag() { return false; };
	// —— 钢笔式点按（箭头/线段）：落在锚点上，右键收笔 ——
	// 返回 true 表示该形状支持这种交互，随后由宿主继续收集锚点
	virtual bool penBegin(float x, float y) { (void)x; (void)y; return false; }
	virtual void penAddPoint(float x, float y, bool straight) { (void)x; (void)y; (void)straight; }
	virtual void penPreviewPoint(float x, float y, bool straight) { (void)x; (void)y; (void)straight; }
	virtual void penClearPreview() {}
	// 点按中指针是否停在已落下的锚点上（宿主据此给手型，提示可拖动）
	virtual bool penHoverAnchor(float x, float y, float dpi) const { (void)x; (void)y; (void)dpi; return false; }
	// 点按中删除一个锚点：优先删指针下的那个，指针不在锚点上时删最后落的一个
	virtual bool penRemoveAnchorAt(float x, float y, float dpi) { (void)x; (void)y; (void)dpi; return false; }
	// 点按中撤销最近一个落点（只退一个锚点，不收笔、不删整条形状）
	virtual bool penRemoveLastAnchor() { return false; }
	// 点按中按"步骤"撤销：落点、删点、拖锚点、断点切换都能逐级退回
	virtual bool penUndoStep() { return false; }
	// 点按中按住已落下的锚点拖动（还没收笔时）：返回 true 表示这次按下被锚点拖动接管
	virtual bool penAnchorBegin(float x, float y, float dpi) { (void)x; (void)y; (void)dpi; return false; }
	virtual void penAnchorDrag(float x, float y) { (void)x; (void)y; }
	virtual void penAnchorEnd(float x, float y) { (void)x; (void)y; }
	// 收笔（右键/切工具）：闭合类形状在这里把路径收拢（箭头等开口形状无动作）
	virtual void penFinish() {}
	// 刚落的这个点是否已经让路径自然结束（例如吸附回起点 = 闭合），宿主据此自动收笔
	virtual bool penWantsFinish() const { return false; }
	virtual int penPointCount() const { return 0; }
	// 收笔时至少要几个锚点才算成立（闭合形状需要 3 个）
	virtual int penMinPoints() const { return 2; }
	// 锚点模式能不能作用在这个形状上（自定义形状 / 箭头）：可拖锚点、可框选多个锚点
	virtual bool anchorEditable() const { return false; }
	// 锚点模式下从空白处起手：开始框选锚点（返回 true 表示已接管这次按下）
	virtual bool anchorMarqueeBegin(float x, float y) { (void)x; (void)y; return false; }
	// 水印/包浆：视口滤镜，不可点选，选工具即生效
	virtual bool isViewportFilter() { return false; };
	// 渐隐画笔等：不可点选，淡出后自动移除
	virtual bool isEphemeral() { return false; };
	virtual bool hitErase(const float x, const float y) { return false; };
	// 气泡 / 爆裂这类"框"：点是否落在框内（含旋转）。只给"已选中时双击进文字编辑"用，
	// 不参与单击命中 —— 单击仍然只认描边和文字，内部空白留给下面的标注
	virtual bool frameContainsPoint(const float x, const float y) const { (void)x; (void)y; return false; }
	// 撤销/重做切换后回调（默认无动作）。白板背景尺寸这类"非绘制操作"靠它回滚。
	virtual void onUndoChanged(bool undone) {}
	// 几何快照：拖动、缩放、旋转要能单独作为一步撤销。
	// 返回空表示该形状不支持（视口滤镜等）。
	virtual std::vector<float> editSnapshot() const { return {}; }
	virtual void applyEditSnapshot(const std::vector<float>& state) { (void)state; }
	// 整体平移（方向键微调）：返回 false 表示这个形状不支持单独移动
	virtual bool translateBy(float dx, float dy) { (void)dx; (void)dy; return false; }
	// 轴对齐包围盒（标注坐标）：框选命中、组选框、组旋转中心都用它。
	// 返回空矩形（left > right）表示这个标注不参与框选/分组。
	virtual D2D1_RECT_F bounds() const { return D2D1::RectF(0.f, 0.f, -1.f, -1.f); }
	// 绕标注坐标里的 pivot 旋转 delta 弧度（正 = 屏幕上顺时针）。
	// 返回 false 表示该形状不支持旋转（视口滤镜等）。
	virtual bool rotateBy(float pivotX, float pivotY, float deltaRad)
	{
		(void)pivotX; (void)pivotY; (void)deltaRad;
		return false;
	}
	// 分组缩放：以 pivot 为锚，在 angleRad 的局部轴上分别缩放 sx/sy。
	// 返回 false 表示该形状不支持（视口滤镜等）。
	virtual bool scaleBy(float pivotX, float pivotY, float angleRad, float sx, float sy)
	{
		(void)pivotX; (void)pivotY; (void)angleRad; (void)sx; (void)sy;
		return false;
	}
	// 非等比缩放沿形状自身轴线的等效倍率（忽略剪切，仅用于有自身角度的矩形系）
	static void localScaleFor(float shapeAngle, float groupAngle, float sx, float sy,
		float& outSx, float& outSy);
	static D2D1_POINT_2F scalePoint(float x, float y, float pivotX, float pivotY,
		float angleRad, float sx, float sy)
	{
		const float c = std::cos(angleRad), s = std::sin(angleRad);
		const float dx = x - pivotX, dy = y - pivotY;
		const float lx = dx * c + dy * s;
		const float ly = -dx * s + dy * c;
		const float nx = lx * sx, ny = ly * sy;
		return D2D1::Point2F(pivotX + nx * c - ny * s, pivotY + nx * s + ny * c);
	}
	// 序号：尾巴被动过时，Delete/Backspace 先把尾巴复位到初始位置与长度而不是删标注。
	// 返回 true 表示这次按键已被消费。
	virtual bool retractTail() { return false; }
	// 分组变换结束（抬手）：马赛克/模糊这类需要重采样的形状在这里收尾
	virtual void transformSettled() {}
	static D2D1_POINT_2F rotatePoint(float x, float y, float cx, float cy, float rad)
	{
		const float c = std::cos(rad), s = std::sin(rad);
		const float dx = x - cx, dy = y - cy;
		return D2D1::Point2F(cx + dx * c - dy * s, cy + dx * s + dy * c);
	}
	// 旋转后的轴对齐包围盒（以矩形中心为旋转中心，与各形状的 angle 语义一致）
	static D2D1_RECT_F rotatedBounds(const D2D1_RECT_F& r, float angleRad);
	static D2D1_RECT_F unionRect(const D2D1_RECT_F& a, const D2D1_RECT_F& b);
	static D2D1_POINT_2F boxToLocalPoint(const D2D1_RECT_F& r, float angleRad, float x, float y);
	static bool rectEmpty(const D2D1_RECT_F& r) { return r.right < r.left || r.bottom < r.top; }
	// —— 连线：能被吸附的一侧（矩形/椭圆） ——
	// 能不能当连线目标
	virtual bool isLinkTarget() const { return false; }
	// 点是否落在形状里（画线时端点落进来就吸附）
	virtual bool hitLinkBody(const float x, const float y) const { return false; }
	// 形状中心（连线端点朝哪个方向）
	virtual D2D1_POINT_2F linkCenter() const { return D2D1_POINT_2F{ 0.f, 0.f }; }
	// 形状自身旋转（世界方向角 → 局部方向角要减掉它）
	virtual float linkRotation() const { return 0.f; }
	// 按局部方向角求边缘交点：连线端点就落在这上面
	virtual bool linkEdgePoint(const float localAngle, D2D1_POINT_2F& out) const { return false; }
	// —— 连线：线的一侧（箭头/线段） ——
	// 有没有连线端（决定线中点那个"删掉这条线"的叉显不显示）
	virtual bool hasLink() const { return false; }
	// 连线端的**起点**（起点这一端吸附着形状时给出）：拖动连线时提示点一直跟着它 ——
	// 拖进目标形状时点不能跟着终点跑过去（用户要的：目标上不需要点提示）
	virtual bool linkStartPoint(D2D1_POINT_2F& out) const { return false; }
	// 叉（线中点）的位置 / 命中
	virtual bool linkButtonPos(D2D1_POINT_2F& out) const { return false; }
	virtual bool hitLinkButton(const float x, const float y, const float dpi) const { return false; }
	// 连线起点吸附的形状（只有箭头/线段这一侧有）；未连接返回 nullptr
	virtual ShapeBase* linkStartShape() const { return nullptr; }
	// 把绑定的端点重新贴回形状边缘（形状移动/缩放/旋转、或形状没了）
	virtual void syncLinks() {}
	void paintHandle(ID2D1DeviceContext* ctx, const D2D1_RECT_F& rect);
	bool isSelected() const;
	// 未选中时悬停：点选手型；已选中时由子类设缩放/移动光标
	bool applyUnselectedHoverCursor();
	// 属性栏主滑条对应尺寸（线宽 / 字号 / 序号半径）；无则 -1
	virtual float stylePrimarySize() const { return -1.f; }
public:
	AnnotHost* win;
	bool isUndo;
	// 新标注刚按下、尚未完成第一次落笔：只是屏幕上的草稿，不算可撤销历史。
	// 松手时仍然有效才提交；空点按、非法拖拽会被删除。
	bool isDraft{ false };
	// 矩形/椭圆/多边形/星形：整体不透明度（0–1），由属性栏「透明度」控制
	float opacity{ 1.f };
	// 白板「编辑背景」时画的标注属于背景层：关掉编辑背景后不参与点选/擦除，
	// 「重置画布」也不会清掉它（编辑背景打开时才一起清）
	bool backgroundLayer{ false };
	int hoverDraggerIndex{ -1 };
protected:
	// 矩形整体平移（各形状的 translateBy 共用）
	static D2D1_RECT_F offsetRect(const D2D1_RECT_F& r, float dx, float dy)
	{
		return D2D1::RectF(r.left + dx, r.top + dy, r.right + dx, r.bottom + dy);
	}
	// —— 矩形容器几何：矩形/椭圆/多边形/星形/画笔/序号共用同一套 ——
	static D2D1_POINT_2F boxCenter(const D2D1_RECT_F& r);
	// 世界坐标 → 以 rect 中心为轴反旋转 angleRad 后的局部坐标
	static void boxToLocal(const D2D1_RECT_F& r, float angleRad, float x, float y,
		float& lx, float& ly);
	// 在 rect 中心按 angleRad 旋转坐标系后执行 draw，结束后恢复原变换
	static void withBoxRotation(ID2D1DeviceContext* ctx, const D2D1_RECT_F& r, float angleRad,
		const std::function<void()>& draw);
	// 8 个缩放柄（四角 + 四边中点）；selection 已按 dpi 与外扩量调整，half = draggerSize / 2
	static void layoutBoxDraggers(std::vector<D2D1_RECT_F>& out, const D2D1_RECT_F& selection, float half);
	// 四角优先、四边次之（不必精确点到控点）；返回 0–7，未命中 -1
	int hitBoxEdgeOrCorner(float x, float y, const D2D1_RECT_F& r, float band) const;
	// —— 选中框：所有控件统一虚线，并相对本体四周外扩 2px ——
	static ID2D1StrokeStyle* selectionStroke();
	D2D1_RECT_F selectionRect(const D2D1_RECT_F& r) const;
	// 本体描边有宽度时，选中框还要让开这半个描边，才能和"看得见的轮廓"留出 2px
	virtual float selectionExtra() const { return 0.f; }
	// —— Shift 旋转吸附：8 个朝向 = 45° 的整数倍 ——
	static float snapRotation8(float angleRad)
	{
		constexpr float kStep = 0.78539816339744830962f; // π/4
		return std::round(angleRad / kStep) * kStep;
	}
	// —— 缩放（矩形/椭圆/蒙版共用）——
	// 按下缩放柄时记录"固定对边/对角"的屏幕锚点与起始 rect；
	// 拖动时按锚点重建 rect —— 固定边在屏幕上不动，旋转过的形状也不会漂。
	// handle 用 hoverDraggerIndex 的 0..7；传 <0 表示新建（锚点 = 按下点）
	void beginScale(const D2D1_RECT_F& r, float angleRad, int handle, float pressX, float pressY);
	// keepAspect = Shift：等比缩放，固定对边（角=对角，边=对边中点）
	D2D1_RECT_F dragScale(float x, float y, bool keepAspect) const;
	D2D1_RECT_F scaleStartRect{};
	D2D1_POINT_2F scaleAnchor{ 0.f, 0.f };
	float scaleStartAngle{ 0.f };
	int scaleHandle{ -1 };
	bool scaleCreating{ false };
	// —— 四角外侧旋转 ——
	// 角上（≤6px）仍是缩放柄；角外 6–26px 那一圈才是旋转区，
	// 于是不再需要单独画一个旋转柄。传入局部坐标（已按 angle 反旋转）与轴对齐 rect。
	// 返回角序号 0=左上 2=右上 4=右下 6=左下，未命中 -1
	int hitRotateRing(float lx, float ly, const D2D1_RECT_F& r) const;
	// 设置旋转光标（图标字体四角旋转字形，随标注角度一起转）
	void setRotateCursor(int corner, float angleRad);
	void setIconCursor(wchar_t code, float angleRad = 0.f);
	// —— 圆角点 ——
	// 四角内侧各一个圆点：未选中该点时向内拖 = 四角一起调；单击选中后再拖 = 只调这一个角。
	// 返回 10..13（左上/右上/右下/左下），未命中 -1
	int hitCornerDot(float lx, float ly, const D2D1_RECT_F& r) const;
	static D2D1_POINT_2F cornerDotPos(int dotIndex, const D2D1_RECT_F& r, float inset);
	void paintCornerDot(ID2D1DeviceContext* ctx, D2D1_POINT_2F p, bool active);
	// dotIndex(10..13) → 半径数组下标 0..3（TL/TR/BR/BL）
	static int dotSlot(int dotIndex) { return dotIndex - 10; }
	static int dotIndexFromCorner(int corner);
	// 半径下标 0..3 → 角序号 0/2/4/6
	static int cornerFromDotSlot(int slot) { return slot == 0 ? 0 : slot == 1 ? 2 : slot == 2 ? 4 : 6; }
	float draggerSize;
	float hitPad;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushDragger;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushHandleFill;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushHandleBorder;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushHandleShadow;
};

// 克隆一组可见标注：跳过撤销项/渐隐笔迹，克隆后重绑内部引用（线上文字、连线目标）。
// host 是克隆标注的新宿主；传 nullptr 时由调用方之后接管 host。
std::vector<std::unique_ptr<ShapeBase>> cloneShapesForHost(
	AnnotHost* host, const std::vector<std::unique_ptr<ShapeBase>>& src);
// 同上。给"手上只有裸指针"的场景（选中集合）用，两种写法共用一套克隆与重绑逻辑。
std::vector<std::unique_ptr<ShapeBase>> cloneShapesForHost(
	AnnotHost* host, const std::vector<ShapeBase*>& src);
