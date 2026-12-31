#include "pch.h"
#include "AnnotHost.h"
#include "../Tool/ToolCap.h"
#include "../Tool/ToolSub.h"
#include "../History.h"
#include "../Shape/ShapeBase.h"
#include "../Shape/ShapeText.h"
#include "../Shape/ShapeLink.h"
#include "../Lang.h"
#include "ImeKeys.h"
#include "../Setting.h"
#include "../Shape/ShapeArrow.h"
#include "../Shape/ShapeLine.h"
#include "../Shape/ShapeRect.h"
#include "../Shape/ShapeEllipse.h"

// 「正在编辑文字」的跨线程镜像（见头文件注释）：默认 false，由 setEditingText 维护
std::atomic<bool> AnnotHost::s_textEditing{ false };
namespace { thread_local bool g_headlessToolSub = false; }
void AnnotHost::setHeadlessToolSub(bool on)
{
	g_headlessToolSub = on;
}
#include "../Shape/ShapeNumber.h"
#include "../Shape/ArrowPoly.h"
#include "../Shape/FreehandStroke.h"
#include "../Shape/ShapePen.h"
#include "../Shape/ShapeMosaic.h"
#include "../Shape/ShapePatina.h"
#include "../Shape/ShapeWatermark.h"
#include "../Shape/ShapeHighlight.h"
#include "../Shape/ShapeCustom.h"
#include "../Shape/ShapeMagnifier.h"
#include "../Shape/AnnotCursor.h"
#include "../Tool/SerialEmoji.h"
#include "../Util.h"
#include <imm.h>
#include <d2d1effects.h>
#pragma comment(lib, "dxguid.lib")   // 荧光笔混合用的 CLSID_D2D1Crop / Flood / Blend
#include <cstdio>

using namespace Microsoft::WRL;

// 截图会话默认把输入法从窗口上摘掉；只有进入文字编辑时才接回来。
// 这样 , / . 等单键系统快捷键不会在非文字状态被中文输入法吃掉。
//
// 上下文按宿主（=窗口）各自保管，不放在进程级的全局变量里：WinCap / WinPin / 图片编辑器
// 的标注宿主是不同窗口，共用一份 "上次摘下来的 HIMC" 时，换一个宿主就会把前一个窗口的
// 上下文覆盖掉，接回去的是别人（或新建的）上下文 —— 表现就是文字工具里只能打英文，
// 而且 Shift / Ctrl+空格 也换不回来（议题 #186）。
//
// 另外不再去 Activate/Deactivate 线程级的 ITfThreadMgr：那会把整个 UI 线程的 TSF 关掉，
// 截图窗里所有输入法开关键随之失效。摘/接窗口上下文本身已经足够屏蔽单键快捷键。
namespace {
	// 「中文 / 英文」是用户偏好，跨会话记忆（每次截图会话新建宿主，按宿主存会每次退回英文）。
	// 只有上下文（HIMC）必须每个窗口各管一份 —— 那是窗口级资源，不能共用。
	bool g_imePreferOpen{ true };
}

// 把输入法还回窗口并清掉本宿主记的上下文。窗口销毁前调用：不碰"编辑中"语义，
// 也不写用户偏好；窗口没了之后系统会自己回收那个 HIMC。
void AnnotHost::restoreAnnotTextIme()
{
	if (imeTarget_ && imeDetached_) ImmAssociateContext(imeTarget_, imeContext_);
	imeContext_ = nullptr;
	imeDetached_ = false;
	imeEditing_ = false;
}

void AnnotHost::setAnnotTextImeEnabled(HWND target, bool enabled)
{
	if (!target) return;
	// 换窗口：先把上一个窗口的输入法还回去，别让它一直处于"没有输入法"的状态
	if (imeTarget_ && imeTarget_ != target) restoreAnnotTextIme();
	imeTarget_ = target;

	if (enabled) {
		// 优先用窗口自己的上下文（贴图这类从没摘过输入法的宿主，直接用它，别换成新建的）；
		// 摘过的话把保存的接回去；两者都没有才新建一个（极少数窗口一开始就没有上下文）。
		HIMC ctx = nullptr;
		bool needRelease = false;
		if (imeDetached_) {
			ctx = imeContext_;
			ImmAssociateContext(target, ctx);
			imeDetached_ = false;
		}
		else {
			ctx = ImmGetContext(target);
			needRelease = true;
		}
		if (!ctx) {
			ctx = ImmCreateContext();
			if (ctx) {
				ImmAssociateContext(target, ctx);
				imeContext_ = ctx;
			}
		}
		if (!ctx) return;
		// 进文字编辑就按用户上次的选择打开/关闭输入法（第一次默认开，中文用户进来就能打）
		ImmSetOpenStatus(ctx, g_imePreferOpen ? TRUE : FALSE);
		if (needRelease) ImmReleaseContext(target, ctx);
		imeEditing_ = true;
		return;
	}

	// 退出文字编辑：记下用户这次用中文还是英文，下次进编辑沿用（而不是每次都退回英文）
	if (imeEditing_) {
		if (HIMC ctx = ImmGetContext(target)) {
			g_imePreferOpen = ImmGetOpenStatus(ctx) != FALSE;
			ImmReleaseContext(target, ctx);
		}
		imeEditing_ = false;
	}
	if (!imeDetached_) {
		// 第一次摘：把窗口原有的上下文收好（可能是系统给的默认上下文）
		HIMC prev = ImmAssociateContext(target, nullptr);
		if (prev && prev != imeContext_) imeContext_ = prev;
		imeDetached_ = true;
	}
	else {
		ImmAssociateContext(target, nullptr);
	}
}

// 常驻输入法的宿主（图片编辑器）：右栏输入框拿到焦点时只保证窗口有一个可用上下文，
// 不去动它的开/关状态。之前这里直接走 setAnnotTextImeEnabled(target, true)，每次聚焦都会
// 按"上次文字编辑的记忆"重置中/英 —— 用户在框里刚切到中文，换一次焦点又变回英文。
void AnnotHost::ensureTextInputIme()
{
	if (!keepTextInputIme()) return;
	HWND target = annotInputHwnd();
	if (!target) return;
	if (imeTarget_ && imeTarget_ != target) restoreAnnotTextIme();
	imeTarget_ = target;
	// 之前被摘下来的上下文：接回去即可（里面保留着用户的中/英状态）
	if (imeDetached_) {
		ImmAssociateContext(target, imeContext_);
		imeDetached_ = false;
		imeEditing_ = true;
		return;
	}
	// 窗口已经有上下文：什么都不用做，尤其不能 ImmSetOpenStatus
	if (HIMC ctx = ImmGetContext(target)) {
		ImmReleaseContext(target, ctx);
		imeEditing_ = true;
		return;
	}
	// 极少数窗口一开始就没有上下文：新建一个，并沿用用户偏好打开输入法
	if (HIMC ctx = ImmCreateContext()) {
		ImmSetOpenStatus(ctx, g_imePreferOpen ? TRUE : FALSE);
		ImmAssociateContext(target, ctx);
		imeContext_ = ctx;
	}
	imeEditing_ = true;
}

namespace {
	// 文本工具下，马赛克这类"整块铺满的背景"不参与命中判定：否则点它会先被当成选中/拖动，
	// 文字落不下去。马赛克与普通标注是同一套按创建顺序叠加的模型，后画的盖住先画的，
	// 所以光标停在这儿应当能直接打字（文字创建后就压在它上面）。
	bool textToolIgnoresShape(const std::wstring& tool, ShapeBase* shape)
	{
		return tool == L"text" && shape && castAs<ShapeMosaic>(shape) != nullptr;
	}
}

AnnotHost::AnnotHost()
{
	// 标注文字是画布内自绘的，没有系统插入符；输入法的组字窗/候选框位置只能由宿主
	// 通过 IMM 告知。不订阅这个事件，输入法就按窗口默认原点摆 —— 截图窗口是全屏的，
	// 表现就是「打字时输入法候选框跑到屏幕左上角」。
	onIME.add([this] { positionImeWindow(); });
}

AnnotHost::~AnnotHost()
{
	// WinBase 析构不销毁 HWND：不 close 就析构会留下"幽灵窗"，WndProc 重入已释放对象
	if (hwnd) { close(); hwnd = nullptr; }
}

void AnnotHost::ensureHistory()
{
	if (!history) history = std::make_unique<History>(this);
	if (!toolSub) toolSub = std::make_unique<ToolSub>(this, g_headlessToolSub);
}

void AnnotHost::onHistoryUndoRedo()
{
	// 组框缓存的是变换前的几何：撤销/重做把标注换回去后必须重新包一遍
	if (hasMultiSelection()) syncGroupBoxFromSelection();
	refresh();
}

void AnnotHost::onHistoryChanged()
{
	// 撤销/重做/删除都会改变下层内容：上层滤镜重算一遍
	refreshFiltersAbove(nullptr);
	pruneAnnotSelection();
	if (toolCap) toolCap->updateUndoEnabled();
}

// z 序里排在 changed 后面的形状才是"盖在它上面的"，逐个让滤镜重新采样。
// 注意：绝不能放进 paint 里做 —— createEffectBitmap 会 SetTarget，正在 BeginDraw 的帧会被打断。
void AnnotHost::invalidatePatinaAbove(ShapeBase* changed)
{
	if (!history || !changed) return;
	bool past = false;
	for (auto& s : history->shapes) {
		if (!past) {
			if (s.get() == changed) past = true;
			continue;
		}
		if (auto* p = castAs<ShapePatina>(s.get())) p->rebuildEffect();
	}
}

void AnnotHost::clearPatinaSkip()
{
	ShapeBase* skipped = patinaSkipShape_;
	patinaSkipShape_ = nullptr;
	if (!skipped || !history) return;
	bool found = false;
	for (auto& s : history->shapes) {
		if (s.get() == skipped) { found = true; break; }
	}
	bool past = !found;
	for (auto& s : history->shapes) {
		if (!past) {
			if (s.get() == skipped) past = true;
			continue;
		}
		if (auto* p = castAs<ShapePatina>(s.get())) p->rebuildEffect();
	}
}

void AnnotHost::refreshFiltersAbove(ShapeBase* changed, bool includePatina)
{
	if (!history) return;
	// changed 已不在列表里（被删/被撤销）→ 找不到"它上面"是谁，直接全部重算
	if (changed) {
		bool found = false;
		for (auto& s : history->shapes) {
			if (s.get() == changed) { found = true; break; }
		}
		if (!found) changed = nullptr;
	}
	bool past = (changed == nullptr);
	for (auto& s : history->shapes) {
		auto* cur = s.get();
		if (!past) {
			if (cur == changed) past = true;
			continue;
		}
		if (cur == changed || cur->isUndo) continue;
		// 两种滤镜都在帧外立即重烘：离屏取样会切 D2D target 并回读像素，
		// 不能留到 paint 的 BeginDraw 批次里做（见 invalidatePatinaAbove 上方注释）。
		if (auto* m = castAs<ShapeMosaic>(cur)) m->rebuildEffect();
		else if (includePatina)
			if (auto* p = castAs<ShapePatina>(cur)) p->rebuildEffect();
	}
}

void AnnotHost::setMainBarAnchorId(const std::wstring& id)
{
	if (toolCap) toolCap->setAnchorId(id);
}

bool AnnotHost::queryMainBarAnchor(MainBarAnchor& out) const
{
	if (!toolCap) return false;
	out.x = (float)toolCap->x;
	out.y = (float)toolCap->y;
	out.w = toolCap->w;
	out.h = toolCap->h;
	out.btnCenterX = toolCap->getBtnCenterX();
	out.dpi = toolCap->dpi;
	return true;
}

void AnnotHost::requestFadeTick(){
	// 15ms 与系统时钟节拍对齐，实际约 64Hz
	setTimer(15, 211);
}

std::wstring AnnotHost::getCurToolId() const
{
	// 「标注」在两个宿主里 id 不同：截图/标注栏是 line，图片编辑器是 dimension。
	// 两者是同一个工具组，这里统一归一成 line —— 落笔、三点式角度、气泡文字、
	// 连线等全部共用一套逻辑，不再出现"图片编辑器里行为不一样"。
	if (!forcedToolId.empty()) return forcedToolId == L"dimension" ? L"line" : forcedToolId;
	if (!toolCap || toolCap->curId.empty()) return L"";
	return toolCap->resolveToolId(toolCap->curId);
}

bool AnnotHost::penEraserDown() const
{
	if (!Ling::PenInput::fromPenMessage()) return false;
	const auto sample = Ling::PenInput::latest();
	return sample.valid && sample.inverted;
}

bool AnnotHost::watermarkHasText() const
{
	return toolSub && !toolSub->watermarkText.empty();
}

bool AnnotHost::watermarkActive() const
{
	if (!toolSub) return false;
	return (getCurToolId() == L"watermark" && toolSub->chromeVisible()) || watermarkHasText();
}

void AnnotHost::collapseWatermarkBar()
{
	if (toolSub) toolSub->hideTools();
	layoutTools();
	refresh();
}

std::wstring AnnotHost::styleToolId() const
{
	// getCurToolId 已把「标注」的两个 id（line / dimension）归一成 arrow，
	// 属性栏/选中样式天然落在同一个 arrow 家族里，这里不再需要二次映射
	return getCurToolId();
}

// 线上文字开洞：把宿主线在洞内的部分剪掉（洞内一条线都不画），洞外照常。
// 早先的做法是往洞里铺一张底图，虽然也能把线断开，但会把该区域内后画的/先画的
// 其他标注一起盖住 —— 两个尺寸线交叉时就会互相"吃"掉对方的线，洞也无法叠加。
// 用图层遮罩则只作用于当前这条线，别的标注完全不受影响。
bool AnnotHost::pushPunchMask(ID2D1DeviceContext* ctx, const ShapeBase* host)
{
	if (!ctx || !host || !history) return false;
	D2D1_RECT_F hole{};
	bool found = false;
	for (auto& s : history->shapes) {
		auto* t = castAs<ShapeText>(s.get());
		if (!t || t->attachTo != host || s->isUndo) continue;
		if (t->punchHole(hole)) { found = true; break; }
	}
	if (!found) return false;
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->d2dFactory) return false;
	Microsoft::WRL::ComPtr<ID2D1RectangleGeometry> outer, inner;
	// 遮罩范围 = 宿主形状自己的包围盒 ∪ 洞（再外扩一点余量）。
	// 不能用窗口尺寸当范围：图层的遮罩只作用于"当前这条线"的绘制，
	// 而标注坐标未必等于窗口尺寸 —— 图片编辑器的标注坐标是画板像素，宿主窗口只是一个
	// 1×1 的隐藏窗口，用 w/h 会让遮罩缩成几个像素，整条线连同箭头被剪掉，
	// 只剩洞外的自带文字（表现为"只有数字在变，看不到线"）。
	D2D1_RECT_F area = host->bounds();
	const float pad = 24.f * dpi;
	if (area.right < area.left || area.bottom < area.top) area = hole;
	area.left = (std::min)(area.left, hole.left) - pad;
	area.top = (std::min)(area.top, hole.top) - pad;
	area.right = (std::max)(area.right, hole.right) + pad;
	area.bottom = (std::max)(area.bottom, hole.bottom) + pad;
	if (FAILED(d2d->d2dFactory->CreateRectangleGeometry(area, outer.GetAddressOf())) || !outer)
		return false;
	if (FAILED(d2d->d2dFactory->CreateRectangleGeometry(hole, inner.GetAddressOf())) || !inner)
		return false;
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> mask;
	if (FAILED(d2d->d2dFactory->CreatePathGeometry(mask.GetAddressOf())) || !mask) return false;
	Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
	if (FAILED(mask->Open(sink.GetAddressOf())) || !sink) return false;
	if (FAILED(outer->CombineWithGeometry(inner.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.Get())))
		return false;
	sink->Close();
	Microsoft::WRL::ComPtr<ID2D1Layer> layer;
	if (FAILED(ctx->CreateLayer(nullptr, layer.GetAddressOf())) || !layer) return false;
	ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), mask.Get()), layer.Get());
	return true;
}

// 按住 Alt = 强制落笔：跳过"按下先命中已有标注"，让当前工具直接压在旧标注上作画。
// 只在"手里有工具"时生效 —— 空工具（选择态）下 Alt 不改变"点谁选谁"。
bool AnnotHost::altForceDraw() const
{
	// GetKeyState 读的是本线程消息队列里的键状态：处理这条鼠标消息时，Alt 的状态就是
	// 按下/抬起这一下的真实状态（比 GetAsyncKeyState 更适合配合鼠标事件判断）。
	if (getCurToolId().empty()) return false;
	return (GetKeyState(VK_MENU) & 0x8000) != 0;
}

void AnnotHost::forwardKey(UINT key)
{
	// 浮栏转发过来的键可能已被输入法换成 VK_PROCESSKEY，就地还原（见 ImeKeys.h）
	annotKey(realKeyFromIme(GetFocus(), key));
}


POINT AnnotHost::toImgPos(const POINT& pos) const
{
	// 一律走唯一映射：子类覆写 clientToAnnotPt（钉图取景 / 长图 / 图片编辑器）时这里自动跟随。
	const D2D1_POINT_2F p = clientToAnnotPt(static_cast<float>(pos.x), static_cast<float>(pos.y));
	return POINT{ static_cast<LONG>(std::lround(p.x)), static_cast<LONG>(std::lround(p.y)) };
}

D2D1_POINT_2F AnnotHost::annotToClientPt(float ax, float ay) const
{
	const float s = scale > 0.001f ? scale : 1.f;
	return D2D1::Point2F(ax * s, ay * s);
}

D2D1_POINT_2F AnnotHost::clientToAnnotPt(float cx, float cy) const
{
	const float s = scale > 0.001f ? scale : 1.f;
	return D2D1::Point2F(cx / s, cy / s);
}

D2D1::Matrix3x2F AnnotHost::annotToClientMatrix() const
{
	// 只从 annotToClientPt 采样，宿主覆写后绘制/命中/文字插入符自动保持同一映射。
	const D2D1_POINT_2F o = annotToClientPt(0.f, 0.f);
	const D2D1_POINT_2F ex = annotToClientPt(1.f, 0.f);
	const D2D1_POINT_2F ey = annotToClientPt(0.f, 1.f);
	return D2D1::Matrix3x2F(ex.x - o.x, ex.y - o.y, ey.x - o.x, ey.y - o.y, o.x, o.y);
}

D2D1_RECT_F AnnotHost::annotContentRect() const
{
	// 标注坐标 = 底图像素：整张底图就是内容矩形（WinPin 等用这个口径）。
	if (screenImg) {
		const D2D1_SIZE_U px = screenImg->GetPixelSize();
		if (px.width > 0 && px.height > 0)
			return D2D1::RectF(0.f, 0.f, static_cast<float>(px.width), static_cast<float>(px.height));
	}
	// 没有底图：把客户区按同一映射反算回标注空间，不另写 w/scale。
	const D2D1_POINT_2F a = clientToAnnotPt(0.f, 0.f);
	const D2D1_POINT_2F b = clientToAnnotPt(static_cast<float>(w), static_cast<float>(h));
	return D2D1::RectF((std::min)(a.x, b.x), (std::min)(a.y, b.y), (std::max)(a.x, b.x), (std::max)(a.y, b.y));
}

// 尺寸/角度：给线挂一句自动文字。拖拽过程中就调用，文字会跟着线实时出现；
// 已经挂过（含用户手动改过内容）的直接返回，不重复创建。
// 尺寸挂的是标记箭头（ShapeArrow），角度挂的是 ShapeLine，这里两种都认。
ShapeText* AnnotHost::ensureShaftText(ShapeBase* host, const std::wstring& text, float px)
{
	if (!host || !history) return nullptr;
	for (auto& s : history->shapes) {
		auto* t = castAs<ShapeText>(s.get());
		if (t && t->attachTo == host && !s->isUndo) return t;
	}
	// 先算轴线中点：刚起笔、还没拖出长度时 shaftMidPoint 会失败，
	// 这时**不能**建文字 —— 否则它停在默认位置 (0,0)，屏幕上就是左上角一个 "0.0 cm"。
	auto* arrow = castAs<ShapeArrow>(host);
	auto* ln = arrow ? nullptr : castAs<ShapeLine>(host);
	float mx = 0.f, my = 0.f;
	const bool ok = arrow ? arrow->shaftMidPoint(mx, my)
		: (ln ? ln->shaftMidPoint(mx, my) : false);
	if (!ok) return nullptr;

	auto txt = std::make_unique<ShapeText>(this);
	// 尺寸的文字压在线上，需要挖洞把线断开；角度的数字在角的外侧，不挖洞
	//（否则会把底下的线/标注剪出缺口）
	txt->punchBg = !(ln && ln->isAngle());
	txt->attachTo = host;
	txt->initAttachedText(text, px);
	txt->setAttachPose(mx, my);
	auto* raw = txt.get();
	history->shapes.push_back(std::move(txt));
	return raw;
}

namespace {
	// 显示器物理像素密度（每英寸像素）。系统 DPI 只是逻辑值，与物理密度无关，
	// 不能直接用于厘米换算。
	float physicalDpi()
	{
		static const float cached = [] {
			float dpi = 96.f;
			if (HDC hdc = GetDC(nullptr)) {
				const int px = GetDeviceCaps(hdc, HORZRES);
				const int mm = GetDeviceCaps(hdc, HORZSIZE);
				ReleaseDC(nullptr, hdc);
				if (px > 0 && mm > 0) {
					const float v = (float)px * 25.4f / (float)mm;
					if (v >= 40.f && v <= 1000.f) dpi = v;
				}
			}
			return dpi;
		}();
		return cached;
	}
}

// 尺寸标注文字：线长的物理尺寸。图像像素与屏幕物理像素一致，
// 按显示器物理密度换算厘米。
std::wstring AnnotHost::dimensionTextFor(ShapeBase* host) const
{
	float px = 0.f;
	if (auto* a = castAs<ShapeArrow>(host)) px = a->shaftLength();
	const float cm = px * 2.54f / physicalDpi();
	wchar_t buf[32]{};
	swprintf_s(buf, L"%.1f cm", cm);
	return buf;
}

void AnnotHost::updateDimensionPenLabel(ShapeBase* shape)
{
	auto* arrow = castAs<ShapeArrow>(shape);
	if (!arrow || !arrow->isDimension()) return;
	const std::wstring label = dimensionTextFor(arrow);
	if (auto* text = ensureShaftText(arrow, label, 24.f * dpi))
		text->setAutoText(label);
}

ShapeBase* AnnotHost::hitShapeAt(float x, float y)
{
	if (!history) return nullptr;
	// 挂在箭头/线段上的文字是"整体的一部分"：命中它要返回它所挂的那条线，
	// 这样选中的永远是"箭头+文字"这个整体，文字不会被单独选中
	auto groupOf = [this](ShapeBase* s) -> ShapeBase* {
		auto* t = castAs<ShapeText>(s);
		if (!t || !t->attachTo) return s;
		for (auto& o : history->shapes) {
			if (o.get() == t->attachTo && !o->isUndo) return t->attachTo;
		}
		return s;
	};
	if (shapeHover && !shapeHover->isUndo && !shapeHover->isViewportFilter()
		&& (!shapeHover->backgroundLayer || boardBackgroundEditing())) {
		shapeHover->mouseMove(x, y);
		if (shapeHover->hoverDraggerIndex >= 0) return groupOf(shapeHover);
	}
	const bool bgEdit = boardBackgroundEditing();
	for (int i = (int)history->shapes.size() - 1; i >= 0; i--) {
		auto* cur = history->shapes[i].get();
		if (cur->isUndo || cur == shapeHover || cur == pendingPen
			|| cur->isViewportFilter() || cur->isEphemeral()) continue;
		// 背景层标注只有在「编辑背景」打开时才可点选；平时它属于背景，不单独选中
		if (cur->backgroundLayer && !bgEdit) continue;
		cur->mouseMove(x, y);
		if (cur->hoverDraggerIndex >= 0) return groupOf(cur);
	}
	return nullptr;
}

bool AnnotHost::nudgeSelectedAnnot(float dx, float dy)
{
	if (!history) return false;
	// 落笔中/拖动中/编辑文字时不存在"选中标注微调"
	if (annotMouseDown || newShape || editingText) return false;
	const auto targets = selectedShapes();
	if (targets.empty()) return false;
	std::vector<std::vector<float>> before;
	before.reserve(targets.size());
	for (auto* s : targets) before.push_back(s->editSnapshot());
	bool moved = false;
	for (auto* s : targets) {
		if (s->translateBy(dx, dy)) moved = true;
	}
	if (!moved) return false;
	// 连线跟着贴回新位置（与鼠标拖动同一口径）
	for (auto& o : history->shapes) {
		if (o && !o->isUndo) o->syncLinks();
	}
	refreshFiltersAbove(nullptr);
	std::vector<std::vector<float>> after;
	after.reserve(targets.size());
	for (auto* s : targets) after.push_back(s->editSnapshot());
	history->addEditSteps(targets, before, after);
	refresh();
	return true;
}

void AnnotHost::clearAnnotSelection(bool keepStylePreview)
{
	if (!shapeHover && extraSelection_.empty()) return;
	if (auto* a = castAs<ShapeArrow>(shapeHover)) a->resetFree();
	else if (auto* l = castAs<ShapeLine>(shapeHover)) l->resetFree();
	shapeHover = nullptr;
	extraSelection_.clear();
	groupBox_ = D2D1::RectF(0.f, 0.f, -1.f, -1.f);
	groupAngle_ = 0.f;
	groupScaleActive_ = false;
	styleLoadCandidate = nullptr;
	marqueeActive_ = false;
	groupMoveActive_ = false;
	groupRotateActive_ = false;
	groupTargets_.clear();
	groupBefore_.clear();
	if (toolSub) {
		toolSub->endMultiStyle();
		toolSub->clearSelectedNumberValue();
	// 取消选中：属性栏还原为工具默认值；开始绘制新标注时传入 true，保留已载入的样式。
		if (!keepStylePreview) {
			toolSub->endShapeStylePreview();
			// 多边形/星形选中时点开的「边数/角数」二级栏跟着一起收，
			// 否则取消选中后那条滑条还留在属性栏上。
			toolSub->closeNestedPopup();
		}
	}
	refresh();
}

bool AnnotHost::isShapeSelected(ShapeBase* s) const
{
	if (!s) return false;
	if (s == shapeHover) return true;
	return std::find(extraSelection_.begin(), extraSelection_.end(), s) != extraSelection_.end();
}

bool AnnotHost::hasAnyAnnotSelection() const
{
	return shapeHover != nullptr || !extraSelection_.empty();
}

void AnnotHost::selectShapesInRect(const D2D1_RECT_F& rect, bool additive)
{
	if (!history) return;
	if (!additive) clearAnnotSelection(true);
	if (ShapeBase::rectEmpty(rect)) { refresh(); return; }
	for (auto& sp : history->shapes) {
		ShapeBase* s = sp.get();
		if (!s || s->isUndo) continue;
		auto b = s->bounds();
		if (ShapeBase::rectEmpty(b)) continue;
		if (b.right < rect.left || b.left > rect.right || b.bottom < rect.top || b.top > rect.bottom) continue;
		if (isShapeSelected(s)) continue;
		if (!shapeHover) shapeHover = s;
		else extraSelection_.push_back(s);
	}
	syncGroupBoxFromSelection();
	if (toolSub && hasMultiSelection()) toolSub->beginMultiStyle(selectedShapes());
	refresh();
}

std::vector<ShapeBase*> AnnotHost::selectedShapes() const
{
	std::vector<ShapeBase*> out;
	if (!history) return out;
	auto alive = [this](ShapeBase* s) {
		if (!s) return false;
		for (auto& o : history->shapes) {
			if (o.get() == s && !o->isUndo) return true;
		}
		return false;
	};
	if (alive(shapeHover)) out.push_back(shapeHover);
	for (auto* s : extraSelection_) {
		if (s == shapeHover || !alive(s)) continue;
		if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
	}
	return out;
}

std::vector<ShapeBase*> AnnotHost::selectedShapesForTool(const std::wstring& toolId) const
{
	std::vector<ShapeBase*> out;
	if (toolId.empty() || !toolSub) return out;
	for (auto* s : selectedShapes()) {
		if (!s || toolIdOfShape(s) != toolId) continue;
		if (toolId == L"line") {
			// 「标注」组：按当前形态只取同一类（气泡/爆裂/尺寸/角度/波浪线/叉/勾）
			const int want = toolSub->lineKind;
			if (auto* t = castAs<ShapeText>(s)) {
				if (!t->isFrame()) continue;
				if (want == ToolSub::LineBubble && !t->isBubble()) continue;
				if (want == ToolSub::LineBurst && !t->isBurst()) continue;
				if (want != ToolSub::LineBubble && want != ToolSub::LineBurst) continue;
			}
			else if (auto* l = castAs<ShapeLine>(s)) {
				if (want == ToolSub::LineWave && l->lineKind() != ShapeLine::Wave) continue;
				if (want == ToolSub::LineAngle && l->lineKind() != ShapeLine::Angle) continue;
				if (want != ToolSub::LineWave && want != ToolSub::LineAngle) continue;
			}
			else if (auto* r = castAs<ShapeRect>(s)) {
				// 错误 / 正确：叉号 / 对勾标记
				const int mk = r->kind();
				if (want == ToolSub::LineCross && mk != ShapeRect::Cross) continue;
				if (want == ToolSub::LineCheck && mk != ShapeRect::Check) continue;
				if (want != ToolSub::LineCross && want != ToolSub::LineCheck) continue;
			}
			else if (auto* a = castAs<ShapeArrow>(s)) {
				if (!a->isDimension() || want != ToolSub::LineDimension) continue;
			}
			else if (castAs<ShapeMagnifier>(s)) {
				if (want != ToolSub::LineMagnifier) continue;
			}
			else continue;
		}
		else if (toolId == L"arrow") {
			if (toolSub->isLine) {
				// 箭头栏的「线段」临时开关：只作用于直线段
				auto* l = castAs<ShapeLine>(s);
				if (!l || l->lineKind() != ShapeLine::Straight) continue;
			}
			else {
				auto* a = castAs<ShapeArrow>(s);
				if (!a || a->isDimension()) continue;
				if (a->arrowHeadStyle() != toolSub->arrowHead) continue;
			}
		}
		else if (toolId == L"rect") {
			if (toolSub->isEllipse) {
				if (!castAs<ShapeEllipse>(s)) continue;
			}
			else {
				auto* r = castAs<ShapeRect>(s);
				if (!r) continue;
				const int want = toolSub->rectKind == ToolSub::PolygonShape ? ShapeRect::Polygon
					: toolSub->rectKind == ToolSub::StarShape ? ShapeRect::Star : ShapeRect::Rect;
				if (r->kind() != want) continue;
			}
		}
		else if (toolId == L"text") {
			auto* t = castAs<ShapeText>(s);
			if (!t || t->isFrame()) continue;
		}
		else if (toolId == L"number") {
			// 数字/字母/Emoji 是不同形态：只改当前形态，避免改样式时把别的形态也拢进来
			auto* n = castAs<ShapeNumber>(s);
			if (!n || n->style() != toolSub->numberStyle) continue;
		}
		out.push_back(s);
	}
	return out;
}

void AnnotHost::pruneAnnotSelection()
{
	if (!history) {
		shapeHover = nullptr;
		pendingPen = nullptr;
		extraSelection_.clear();
		return;
	}
	auto alive = [this](ShapeBase* s) {
		if (!s) return false;
		for (auto& o : history->shapes) {
			if (o.get() == s && !o->isUndo) return true;
		}
		return false;
	};
	bool changed = false;
	if (pendingPen && !alive(pendingPen)) { pendingPen = nullptr; changed = true; }
	if (shapeHover && !alive(shapeHover)) { shapeHover = nullptr; changed = true; }
	std::vector<ShapeBase*> keep;
	for (auto* s : extraSelection_) {
		if (s == shapeHover || !alive(s)) { changed = true; continue; }
		if (std::find(keep.begin(), keep.end(), s) == keep.end()) keep.push_back(s);
	}
	extraSelection_.swap(keep);
	// 主选中没了但还有其它选中：提一个当主选中，属性栏/控点才有落点
	if (!shapeHover && !extraSelection_.empty()) {
		shapeHover = extraSelection_.back();
		extraSelection_.pop_back();
		changed = true;
	}
	if (changed) syncGroupBoxFromSelection();
}

bool AnnotHost::hasSelectableShapes() const
{
	if (!history) return false;
	const bool bg = boardBackgroundEditing();
	for (auto& s : history->shapes) {
		if (!s || s->isUndo || s->isViewportFilter() || s->isEphemeral()) continue;
		if (s->backgroundLayer && !bg) continue;
		if (auto* t = castAs<ShapeText>(s.get()); t && t->attachTo) continue;
		if (!ShapeBase::rectEmpty(s->bounds())) return true;
	}
	return false;
}

D2D1_RECT_F AnnotHost::selectionBounds() const
{
	D2D1_RECT_F out = D2D1::RectF(0.f, 0.f, -1.f, -1.f);
	for (auto* s : selectedShapes()) out = ShapeBase::unionRect(out, s->bounds());
	if (ShapeBase::rectEmpty(out)) return out;
	// 与 ShapeBase::selectionRect 同口径：控件相对本体外扩 2px
	const float pad = 2.f * dpi;
	return D2D1::RectF(out.left - pad, out.top - pad, out.right + pad, out.bottom + pad);
}

void AnnotHost::syncGroupBoxFromSelection()
{
	if (!hasMultiSelection()) {
		groupBox_ = D2D1::RectF(0.f, 0.f, -1.f, -1.f);
		groupAngle_ = 0.f;
		return;
	}
	groupBox_ = selectionBounds();
	groupAngle_ = 0.f;
}

bool AnnotHost::groupBoxContains(float x, float y) const
{
	if (!hasMultiSelection() || ShapeBase::rectEmpty(groupBox_)) return false;
	const auto p = ShapeBase::boxToLocalPoint(groupBox_, groupAngle_, x, y);
	return p.x >= groupBox_.left && p.x <= groupBox_.right
		&& p.y >= groupBox_.top && p.y <= groupBox_.bottom;
}

int AnnotHost::hitGroupHandle(float x, float y) const
{
	if (!hasMultiSelection() || ShapeBase::rectEmpty(groupBox_)) return -1;
	const auto p = ShapeBase::boxToLocalPoint(groupBox_, groupAngle_, x, y);
	const auto& r = groupBox_;
	const float band = 8.f * dpi;
	const float corner = (std::max)(band * 1.2f, 7.f * dpi);
	const bool nearL = p.x >= r.left - band && p.x <= r.left + corner;
	const bool nearR = p.x >= r.right - corner && p.x <= r.right + band;
	const bool nearT = p.y >= r.top - band && p.y <= r.top + corner;
	const bool nearB = p.y >= r.bottom - corner && p.y <= r.bottom + band;
	const bool inX = p.x >= r.left - band && p.x <= r.right + band;
	const bool inY = p.y >= r.top - band && p.y <= r.bottom + band;
	if (nearL && nearT) return 0;
	if (nearR && nearT) return 2;
	if (nearR && nearB) return 4;
	if (nearL && nearB) return 6;
	if (nearT && inX) return 1;
	if (nearB && inX) return 5;
	if (nearL && inY) return 7;
	if (nearR && inY) return 3;
	return -1;
}

int AnnotHost::hitGroupRotateCorner(float x, float y) const
{
	if (!hasMultiSelection() || ShapeBase::rectEmpty(groupBox_)) return -1;
	const auto p = ShapeBase::boxToLocalPoint(groupBox_, groupAngle_, x, y);
	const auto& r = groupBox_;
	if (p.x >= r.left && p.x <= r.right && p.y >= r.top && p.y <= r.bottom) return -1;
	const float inner = 4.f * dpi, outer = 26.f * dpi;
	const D2D1_POINT_2F corners[4]{
		{ r.left, r.top }, { r.right, r.top }, { r.right, r.bottom }, { r.left, r.bottom }
	};
	const int idx[4]{ 0, 2, 4, 6 };
	for (int i = 0; i < 4; ++i) {
		const float d = std::hypot(p.x - corners[i].x, p.y - corners[i].y);
		if (d > inner && d <= outer) return idx[i];
	}
	return -1;
}

void AnnotHost::toggleShapeInSelection(ShapeBase* s)
{
	if (!s) return;
	if (s == shapeHover) {
		if (extraSelection_.empty()) clearAnnotSelection();
		else {
			shapeHover = extraSelection_.back();
			extraSelection_.pop_back();
			syncGroupBoxFromSelection();
			refresh();
		}
		return;
	}
	auto it = std::find(extraSelection_.begin(), extraSelection_.end(), s);
	if (it != extraSelection_.end()) extraSelection_.erase(it);
	else if (!shapeHover) shapeHover = s;
	else extraSelection_.push_back(s);
	syncGroupBoxFromSelection();
	refresh();
}

void AnnotHost::beginMarquee(const POINT& imgPos)
{
	marqueeActive_ = true;
	marqueeStart_ = D2D1::Point2F((float)imgPos.x, (float)imgPos.y);
	marqueeRect_ = D2D1::RectF(marqueeStart_.x, marqueeStart_.y, marqueeStart_.x, marqueeStart_.y);
	hasDragged = false;
	refresh();
}

void AnnotHost::updateMarquee(const POINT& imgPos)
{
	if (!marqueeActive_) return;
	const float x = (float)imgPos.x, y = (float)imgPos.y;
	marqueeRect_ = D2D1::RectF(
		(std::min)(marqueeStart_.x, x), (std::min)(marqueeStart_.y, y),
		(std::max)(marqueeStart_.x, x), (std::max)(marqueeStart_.y, y));
	// 拖动阈值按 DPI 缩放：点击时的手抖（1~2 物理像素）不算拖选，也就不会画出框/绿点
	if (std::abs(x - marqueeStart_.x) > 3.f * dpi || std::abs(y - marqueeStart_.y) > 3.f * dpi)
		hasDragged = true;
}

void AnnotHost::finishMarquee()
{
	const auto r = marqueeRect_;
	marqueeActive_ = false;
	if (ShapeBase::rectEmpty(r) || r.right - r.left < 3.f * dpi || r.bottom - r.top < 3.f * dpi) {
		clearAnnotSelection();
		return;
	}
	std::vector<ShapeBase*> picked;
	const bool bg = boardBackgroundEditing();
	for (auto& s : history->shapes) {
		if (!s || s->isUndo || s->isViewportFilter() || s->isEphemeral()) continue;
		if (s->backgroundLayer && !bg) continue;
		// 线上文字跟着宿主走，不单独进多选（宿主会一起被框进来）
		if (auto* t = castAs<ShapeText>(s.get()); t && t->attachTo) continue;
		const auto b = s->bounds();
		if (ShapeBase::rectEmpty(b)) continue;
		if (b.right < r.left || b.left > r.right || b.bottom < r.top || b.top > r.bottom) continue;
		picked.push_back(s.get());
	}
	clearAnnotSelection();
	if (picked.empty()) {
		refresh();
		return;
	}
	shapeHover = picked.back();   // 最上层那个当主选中
	for (size_t i = 0; i + 1 < picked.size(); ++i) extraSelection_.push_back(picked[i]);
	syncGroupBoxFromSelection();
	refresh();
}

void AnnotHost::beginGroupTransform(bool rotate, const POINT& imgPos)
{
	if (ShapeBase::rectEmpty(groupBox_)) syncGroupBoxFromSelection();
	groupTargets_ = selectedShapes();
	if (groupTargets_.empty()) return;
	groupBefore_.clear();
	for (auto* s : groupTargets_) groupBefore_.push_back(s->editSnapshot());
	hasDragged = false;
	annotDragIndex = -1;
	if (rotate) {
		groupPivot_ = D2D1::Point2F((groupBox_.left + groupBox_.right) * 0.5f,
			(groupBox_.top + groupBox_.bottom) * 0.5f);
		groupRotateStartAngle_ = std::atan2((float)imgPos.y - groupPivot_.y, (float)imgPos.x - groupPivot_.x);
		groupRotateLastDelta_ = 0.f;
		groupRotateActive_ = true;
	}
	else {
		groupTransformStart_ = D2D1::Point2F((float)imgPos.x, (float)imgPos.y);
		groupLastDelta_ = D2D1::Point2F(0.f, 0.f);
		groupMoveActive_ = true;
	}
}

void AnnotHost::updateGroupTransform(const POINT& imgPos, bool rotate)
{
	if (groupTargets_.empty()) return;
	if (rotate && groupRotateActive_) {
		const float a = std::atan2((float)imgPos.y - groupPivot_.y, (float)imgPos.x - groupPivot_.x);
		float delta = a - groupRotateStartAngle_;
		if (GetKeyState(VK_SHIFT) & 0x8000) {
			constexpr float kStep = 3.14159265358979323846f / 4.f;
			delta = std::round(delta / kStep) * kStep;
		}
		const float step = delta - groupRotateLastDelta_;
		if (std::fabs(step) < 1e-5f) return;
		for (auto* s : groupTargets_) s->rotateBy(groupPivot_.x, groupPivot_.y, step);
		groupAngle_ += step;
		groupRotateLastDelta_ = delta;
		hasDragged = true;
		for (auto& s : history->shapes) if (s && !s->isUndo) s->syncLinks();
		refreshFiltersAbove(nullptr);
		refresh();
		return;
	}
	if (groupMoveActive_) {
		const D2D1_POINT_2F delta{ (float)imgPos.x - groupTransformStart_.x,
			(float)imgPos.y - groupTransformStart_.y };
		const D2D1_POINT_2F step{ delta.x - groupLastDelta_.x, delta.y - groupLastDelta_.y };
		if (std::fabs(step.x) < 0.01f && std::fabs(step.y) < 0.01f) return;
		for (auto* s : groupTargets_) s->translateBy(step.x, step.y);
		groupBox_ = D2D1::RectF(groupBox_.left + step.x, groupBox_.top + step.y,
			groupBox_.right + step.x, groupBox_.bottom + step.y);
		groupLastDelta_ = delta;
		if (std::fabs(delta.x) > 2.f || std::fabs(delta.y) > 2.f) hasDragged = true;
		for (auto& s : history->shapes) if (s && !s->isUndo) s->syncLinks();
		refreshFiltersAbove(nullptr);
		refresh();
	}
}

void AnnotHost::beginGroupScale(int handle, const POINT& imgPos)
{
	(void)imgPos;
	if (ShapeBase::rectEmpty(groupBox_)) syncGroupBoxFromSelection();
	groupTargets_ = selectedShapes();
	if (groupTargets_.empty()) return;
	groupBefore_.clear();
	for (auto* s : groupTargets_) groupBefore_.push_back(s->editSnapshot());
	groupScaleStartRect_ = groupBox_;
	groupScaleHandle_ = handle;
	groupScaleStartCenter_ = D2D1::Point2F(
		(groupBox_.left + groupBox_.right) * 0.5f,
		(groupBox_.top + groupBox_.bottom) * 0.5f);
	groupScaleLastCenter_ = groupScaleStartCenter_;
	groupScaleLastSx_ = 1.f;
	groupScaleLastSy_ = 1.f;
	groupScaleActive_ = true;
	hasDragged = false;
	annotDragIndex = -1;
}

void AnnotHost::updateGroupScale(const POINT& imgPos)
{
	if (!groupScaleActive_ || groupTargets_.empty()) return;
	const auto start = groupScaleStartRect_;
	if (ShapeBase::rectEmpty(start)) return;
	const auto p = ShapeBase::boxToLocalPoint(start, groupAngle_, (float)imgPos.x, (float)imgPos.y);
	auto r = start;
	const float minSize = 10.f * dpi;
	switch (groupScaleHandle_) {
	case 0: r.left = (std::min)(p.x, r.right - minSize); r.top = (std::min)(p.y, r.bottom - minSize); break;
	case 1: r.top = (std::min)(p.y, r.bottom - minSize); break;
	case 2: r.right = (std::max)(p.x, r.left + minSize); r.top = (std::min)(p.y, r.bottom - minSize); break;
	case 3: r.right = (std::max)(p.x, r.left + minSize); break;
	case 4: r.right = (std::max)(p.x, r.left + minSize); r.bottom = (std::max)(p.y, r.top + minSize); break;
	case 5: r.bottom = (std::max)(p.y, r.top + minSize); break;
	case 6: r.left = (std::min)(p.x, r.right - minSize); r.bottom = (std::max)(p.y, r.top + minSize); break;
	case 7: r.left = (std::min)(p.x, r.right - minSize); break;
	default: return;
	}
	const float oldW = start.right - start.left, oldH = start.bottom - start.top;
	const float newW = r.right - r.left, newH = r.bottom - r.top;
	if (oldW < 1.f || oldH < 1.f) return;
	const float sx = std::max(0.01f, newW / oldW);
	const float sy = std::max(0.01f, newH / oldH);
	// 新组框中心：局部偏移绕 groupAngle 转回世界坐标
	const float scx = (start.left + start.right) * 0.5f, scy = (start.top + start.bottom) * 0.5f;
	const float mcx = (r.left + r.right) * 0.5f, mcy = (r.top + r.bottom) * 0.5f;
	const float ca = std::cos(groupAngle_), sa = std::sin(groupAngle_);
	const float offx = mcx - scx, offy = mcy - scy;
	const D2D1_POINT_2F newCenter{
		groupScaleStartCenter_.x + offx * ca - offy * sa,
		groupScaleStartCenter_.y + offx * sa + offy * ca };
	// 每次从按下前的几何重算：先按累计倍率以起始中心缩放，再整体平移到新中心。
	// 避免"围绕已移动过的中心做增量缩放"在非等比时产生漂移。
	for (size_t i = 0; i < groupTargets_.size() && i < groupBefore_.size(); ++i) {
		if (!groupBefore_[i].empty()) groupTargets_[i]->applyEditSnapshot(groupBefore_[i]);
	}
	for (auto* s : groupTargets_) {
		s->scaleBy(groupScaleStartCenter_.x, groupScaleStartCenter_.y, groupAngle_, sx, sy);
	}
	const D2D1_POINT_2F move{ newCenter.x - groupScaleStartCenter_.x,
		newCenter.y - groupScaleStartCenter_.y };
	for (auto* s : groupTargets_) s->translateBy(move.x, move.y);
	groupBox_ = D2D1::RectF(newCenter.x - newW * 0.5f, newCenter.y - newH * 0.5f,
		newCenter.x + newW * 0.5f, newCenter.y + newH * 0.5f);
	groupScaleLastCenter_ = newCenter;
	groupScaleLastSx_ = sx;
	groupScaleLastSy_ = sy;
	hasDragged = true;
	for (auto& s : history->shapes) if (s && !s->isUndo) s->syncLinks();
	refreshFiltersAbove(nullptr);
	refresh();
}

void AnnotHost::finishGroupScale()
{
	finishGroupTransform();
}

void AnnotHost::finishGroupTransform()
{
	if (!groupMoveActive_ && !groupRotateActive_ && !groupScaleActive_) return;
	std::vector<std::vector<float>> after;
	after.reserve(groupTargets_.size());
	for (auto* s : groupTargets_) after.push_back(s->editSnapshot());
	if (history) history->addEditSteps(groupTargets_, groupBefore_, after);
	for (auto* s : groupTargets_) s->transformSettled();
	groupTargets_.clear();
	groupBefore_.clear();
	groupMoveActive_ = false;
	groupRotateActive_ = false;
	groupScaleActive_ = false;
	groupScaleHandle_ = -1;
	annotDragIndex = -1;
	refreshFiltersAbove(nullptr);
	refresh();
}

// 清空标注列表的唯一入口：裸指针先归零再释放 shape，避免留下悬垂的 shapeHover。
// （工具条按钮的 onClick 里会读 shapeHover，一旦悬垂就是「点一下工具栏就闪退」）
// 清空 / 重置前的公共动作：把这些裸指针与交互状态统统断开（不清数据本身）
void AnnotHost::resetInteractionForClear()
{
	if (editingText) editingText->finishEdit(); // 内部会置空 editingText / shapeHover
	annotMouseDown = false;
	penErasing_ = false;
	annotDragIndex = -1;
	hasDragged = false;
	newShape = nullptr;
	pendingEditText = nullptr;
	pendingAngle = nullptr;
	pendingPen = nullptr;
	shapeHover = nullptr;
	extraSelection_.clear();
	groupBox_ = D2D1::RectF(0.f, 0.f, -1.f, -1.f);
	groupAngle_ = 0.f;
	groupScaleActive_ = false;
	marqueeActive_ = false;
	groupMoveActive_ = false;
	groupRotateActive_ = false;
	groupTargets_.clear();
	groupBefore_.clear();
	if (toolSub) toolSub->endMultiStyle();
	lastCreatedShape_ = nullptr;
	styleLoadCandidate = nullptr;
	linkBtn = nullptr;
	linkHoverTarget = nullptr;
	linkSelectArrow = nullptr;
	linkPressTarget = nullptr;
	pendingLinkSource = nullptr;
}

void AnnotHost::clearAllShapes(bool keepBackground)
{
	resetInteractionForClear();
	if (history) {
		if (keepBackground) {
			auto& v = history->shapes;
			v.erase(std::remove_if(v.begin(), v.end(),
				[](const std::unique_ptr<ShapeBase>& s) {
					return !s || !s->backgroundLayer;
				}), v.end());
		}
		else {
			history->shapes.clear();
		}
		onHistoryChanged();
	}
	refresh();
}

// 「清空画板」：只清标注，不动底图/拼图内容；整体作为一步历史，Ctrl+Z 能全部恢复
void AnnotHost::clearCanvasUndoable()
{
	resetInteractionForClear();
	if (history && history->clearAllCanvas()) {
		onHistoryChanged();
		refresh();
	}
}

bool AnnotHost::hasSelectedAnnot() const
{
	return shapeHover && !shapeHover->isUndo && !shapeHover->isViewportFilter();
}

ShapeBase* AnnotHost::liveStyleShape()
{
	if (shapeHover && !shapeHover->isUndo && !shapeHover->isViewportFilter())
		return shapeHover;
	if (!lastCreatedShape_ || !history) {
		lastCreatedShape_ = nullptr;
		return nullptr;
	}
	// 刚画完的形状可能已被撤销/删除：先在历史里确认指针仍有效，再判断是否仍属于当前工具
	bool alive = false;
	for (auto& s : history->shapes) {
		if (s.get() == lastCreatedShape_) { alive = true; break; }
	}
	if (!alive || lastCreatedShape_->isUndo
		|| toolIdOfShape(lastCreatedShape_) != styleToolId()) {
		lastCreatedShape_ = nullptr;
		return nullptr;
	}
	return lastCreatedShape_;
}

std::wstring AnnotHost::toolIdOfShape(ShapeBase* s)
{
	if (!s || s->isUndo || s->isViewportFilter()) return {};
	if (auto* r = castAs<ShapeRect>(s)) {
		const int rk = r->kind();
		// 叉号 / 对勾属于「标注」组（不是箭头），其余矩形形态归形状工具
		if (rk == ShapeRect::Cross || rk == ShapeRect::Check) return L"line";
		return L"rect";
	}
	if (castAs<ShapeEllipse>(s)) return L"rect";
	// 自定义形状是「形状」工具的一种形态：属性栏、二次选中下发样式都归 rect 组
	if (castAs<ShapeCustom>(s)) return L"rect";
	if (auto* line = castAs<ShapeLine>(s)) {
		if (line->isHighlighter()) return L"pen";   // 荧光笔是画笔形态：走画笔属性栏改透明度
		// 波浪线 / 角度属于「标注」；线段是箭头栏的形态
		return line->annotKind() ? L"line" : L"arrow";
	}
	if (auto* a = castAs<ShapeArrow>(s)) return a->isDimension() ? L"line" : L"arrow";
	if (castAs<ShapePen>(s)) return L"pen";
	if (castAs<ShapeMagnifier>(s)) return L"line";
	if (auto* t = castAs<ShapeText>(s))
		return t->isFrame() ? L"line" : L"text";   // 气泡/爆裂属于「标注」组
	if (castAs<ShapeNumber>(s)) return L"number";
	if (auto* m = castAs<ShapeMosaic>(s)) return m->isInvert() ? L"invert" : L"mosaic";
	if (castAs<ShapeHighlight>(s)) return L"highlight";
	if (castAs<ShapePatina>(s)) return L"patina";
	if (castAs<ShapeWatermark>(s)) return L"watermark";
	return {};
}

// 工具 id → 属性栏。这是唯一一份映射：截图的「点工具栏」、录屏/长图的「系统按键」、
// 白板/快照之外的每一次工具切换都走它。以前截图栏（ToolCap）和录屏/长图（WinCap）各有一份，
// 录屏那份漏了包浆/水印/高亮，也漏了箭头的「记忆工具样式」——两份一分叉，
// 界面上就会出现"按钮点亮的是箭头、属性栏却是标注"。
void AnnotHost::showToolPanel(const std::wstring& toolId)
{
	if (!toolSub || toolId.empty()) return;
	// 切到别的工具：先收掉画布上正在编辑的文字（只落了插入符、没打字的空文字一并删掉）
	if (toolId != L"text") finishTextEditOnToolSwitch();
	if (toolId == L"rect") toolSub->showRectTools();
	else if (toolId == L"arrow") {
		// 记忆工具样式：还原上次用的箭头样式（大箭头 / 双箭头 …）
		auto* s = Setting::get();
		if (s && s->getRememberToolStyle()) toolSub->arrowHead = s->getLastArrowHead();
		toolSub->isLine = false;   // 默认画箭头；线段是属性栏里的临时开关
		toolSub->showArrowTools();
	}
	else if (toolId == L"line") toolSub->showLineTools();
	else if (toolId == L"pen") toolSub->showPenTools();
	else if (toolId == L"number") toolSub->showNumberTools();
	else if (toolId == L"text") toolSub->showTextTools();
	else if (toolId == L"mosaic") toolSub->showMosaicTools();
	else if (toolId == L"patina") toolSub->showPatinaTools();
	else if (toolId == L"watermark") toolSub->showWatermarkTools();
	else if (toolId == L"invert") toolSub->showInvertTools();
	else if (toolId == L"highlight") toolSub->showHighlightTools();
	else if (toolId == L"eraser") toolSub->showEraserTools();
	else if (toolId == L"opacity") toolSub->showOpacityTools();
	else toolSub->hideTools();
}

void AnnotHost::presentSelectedAnnotStyle()
{
	if (!toolSub) return;
	if (!hasSelectedAnnot() || !shapeHover) {
		toolSub->clearSelectedNumberValue();
		toolSub->endMultiStyle();
		toolSub->endShapeStylePreview();
		return;
	}
	const auto cur = styleToolId();
	const auto sid = toolIdOfShape(shapeHover);
	// 多选：属性栏按"当前工具 + 形态"筛出目标集合，逐项比较后统一展示/置灰。
	if (hasMultiSelection()) {
		if (cur.empty() || !toolSub->chromeVisible()) {
			toolSub->clearSelectedNumberValue();
			toolSub->endMultiStyle();
			toolSub->endShapeStylePreview();
			return;
		}
		const auto targets = selectedShapesForTool(cur);
		if (targets.empty()) {
			toolSub->clearSelectedNumberValue();
			toolSub->endMultiStyle();
			toolSub->endShapeStylePreview();
			return;
		}
		toolSub->beginShapeStylePreview();
		toolSub->beginMultiStyle(targets);
		toolSub->clearSelectedNumberValue();
		return;
	}
	toolSub->endMultiStyle();
	// 属性栏未打开，或当前工具与该标注不匹配：不展示，也不修改工具状态。
	if (sid.empty() || cur.empty() || cur != sid || !toolSub->chromeVisible()) {
		toolSub->clearSelectedNumberValue();
		toolSub->endShapeStylePreview();
		return;
	}
	// 展示的是该标注的属性：先快照工具状态，取消选中时整体还原，
	// 确保标注自身的属性不会写入下一次落笔的默认值。
	toolSub->beginShapeStylePreview();
	shapeHover->syncToolFromShape();
	toolSub->refreshStyleToggles();
	toolSub->selectColorByValue(shapeHover->styleColorValue());
	// 到这一步工具状态才完全等于选中标注的样式：把它记成「载入时的基准」，
	// 之后用户改了哪一项，取消选中时就只保留那一项（记忆工具样式）。
	toolSub->markShapeStyleSynced();
	// 序号：属性栏输入框显示选中标注的实际文字，编辑时回写它
	if (auto* num = castAs<ShapeNumber>(shapeHover))
		toolSub->showSelectedNumberValue(num->displayLabel());
	else
		toolSub->clearSelectedNumberValue();
}

// 二次选中：将该标注的属性载入工具（下一个标注沿用这些属性），属性栏打开时同步展示。
// 仅由定时器 214 调用，避免在鼠标按下过程中重建属性栏。
void AnnotHost::applySelectedAnnotStyleToTool()
{
	if (!toolSub || !shapeHover) return;
	// 多选由 presentSelectedAnnotStyle 统一处理，不把某一个标注的样式载入工具默认值
	if (hasMultiSelection()) return;
	const auto sid = toolIdOfShape(shapeHover);
	if (sid.empty() || getCurToolId() != sid) {
		toolSub->endShapeStylePreview();
		return;
	}
	toolSub->beginShapeStylePreview();   // 取消选中时还原成载入前的默认值
	shapeHover->syncToolFromShape();
	if (!toolSub->chromeVisible()) return;
	toolSub->refreshStyleToggles();
	toolSub->selectColorByValue(shapeHover->styleColorValue());
	toolSub->markShapeStyleSynced();
	if (auto* num = castAs<ShapeNumber>(shapeHover))
		toolSub->showSelectedNumberValue(num->displayLabel());
	else
		toolSub->clearSelectedNumberValue();
}

bool AnnotHost::shouldPaintAnnotHandles() const
{
	if (!shapeHover || shapeHover->isUndo || shapeHover->isViewportFilter()) return false;
	if (shapeHover == newShape) return false; // 落笔中
	// 编辑文字时也照常画控点：用户要求"选中即带控件"，编辑和选中是同一个视觉状态
	return true;
}

// editingText 是裸指针：撤销 / 重做等路径可能让它停留在已退出编辑状态的形状上。
// 该残留会持续抑制控点绘制（选框消失），并导致样式按钮继续修改该形状。
void AnnotHost::dropStaleEditingText()
{
	if (!editingText || editingText->isEditingNow()) return;
	editingText = nullptr;
	s_textEditing.store(false, std::memory_order_relaxed);
	endTextEdit();
	syncEditingTextPanel(false, L"");
}

// 切工具：把正在编辑的文字按"一次编辑会话"正常收尾。
// 只落了插入符还没打字时，finishEdit 会把这条空的普通文字删掉并断开 editingText，
// 插入符/输入框/输入法都跟着收起来 —— 之前切工具什么都不做，光标就一直留在画布上。
void AnnotHost::finishTextEditOnToolSwitch()
{
	if (!editingText) return;
	editingText->finishEdit(false);
}

void AnnotHost::discardDraft()
{
	clearPatinaSkip();
	if (newShape && history) history->removeShape(newShape);
	newShape = nullptr;
	shapeHover = nullptr;
	extraSelection_.clear();
	groupBox_ = D2D1::RectF(0.f, 0.f, -1.f, -1.f);
	groupAngle_ = 0.f;
	groupScaleActive_ = false;
	marqueeActive_ = false;
	groupMoveActive_ = false;
	groupRotateActive_ = false;
	groupTargets_.clear();
	groupBefore_.clear();
	if (toolSub) toolSub->endMultiStyle();
	annotMouseDown = false;
	annotDragIndex = -1;
	ReleaseCapture();
	refresh();
}

void AnnotHost::lockAnnotDragFromHover()
{
	annotDragIndex = (shapeHover && shapeHover->hoverDraggerIndex >= 0)
		? shapeHover->hoverDraggerIndex : -1;
}

void AnnotHost::applyLockedAnnotDrag()
{
	if (shapeHover && annotDragIndex >= 0)
		shapeHover->hoverDraggerIndex = annotDragIndex;
}

void AnnotHost::paintShapes(ID2D1DeviceContext* ctx)
{
	paintShapes(ctx, true);
}

void AnnotHost::paintShapes(ID2D1DeviceContext* ctx, bool withChrome)
{
	paintShapes(ctx, withChrome, false);
}

// skipEphemeral：离屏导出（截图/长图）时丢掉渐隐画笔这类临时笔迹，
// 只画已提交的 ops（laser 是纯屏上特效）
void AnnotHost::paintShapes(ID2D1DeviceContext* ctx, bool withChrome, bool skipEphemeral)
{
	if (!history) return;
	// 每次重新绘制都重建混合效果：画布 ctx 可能来自每帧新建的离屏上下文，
	// 缓存跨帧会留下已销毁上下文的效果对象
	hiBlendCrop_.Reset();
	hiBlendFlood_.Reset();
	hiBlendFloodCrop_.Reset();
	hiBlendEffect_.Reset();
	hiBlendCtx_ = nullptr;
	dropStaleEditingText();
	pruneAnnotSelection();
	std::vector<ShapeHighlight*> highlights;
	// 正在拖动已有标注：把它从正常 z 序里拿出来，最后单独画在所有滤镜之上。
	// 压着它的包浆会在 rebuild 时跳过它，避免旧位图盖住跟手位置；松手后再重烘回去。
	// 新建草稿不受影响（新标注本来就在包浆之后）。
	const bool dragExisting = annotMouseDown && shapeHover && !newShape;
	bool deferredDragShape = false;
	for (auto& shape : history->shapes) {
		if (shape->isUndo) continue;
		if (skipEphemeral && shape->isEphemeral()) continue;
		if (dragExisting && shape.get() == shapeHover) {
			deferredDragShape = true;
			continue;
		}
		if (auto* h = castAs<ShapeHighlight>(shape.get())) {
			highlights.push_back(h);
			continue;
		}
		// 「箭头上的文字」：先按所属箭头/线段当前的中点摆一遍 —— 拖箭头、拖端点、
		// 撤销/擦除之后，文字都跟着走或自动脱钩（对象可能已经不在列表里，先验证）。
		// 方向不跟：线上文字一律横排（见 ShapeText::setAttachPose）
		if (auto* t = castAs<ShapeText>(shape.get())) {
			auto* host = t->attachTo;
			bool alive = false;
			if (host) {
				for (auto& s : history->shapes) {
					if (s.get() == host && !s->isUndo) { alive = true; break; }
				}
			}
			if (!alive) {
				t->attachTo = nullptr;
			}
			else {
				float mx = 0.f, my = 0.f;
				bool ok = false;
				if (auto* a = castAs<ShapeArrow>(host)) { ok = a->shaftMidPoint(mx, my); }
				else if (auto* l = castAs<ShapeLine>(host)) { ok = l->shaftMidPoint(mx, my); }
				if (ok) t->setAttachPose(mx, my);
			}
		}
		shape->paint(ctx);
	}
	if (deferredDragShape && shapeHover) shapeHover->paint(ctx);
	ShapeHighlight::paintMerged(ctx, this, highlights);
	if (!withChrome) return;
	// 临时范围提示属于控件层：画在标注之上，导出（withChrome=false）时不带
	if (shapeHover) shapeHover->paintHint(ctx);
	// 共用：仅「已选中且非落笔、非文字编辑」时画控点。
	// 多选时不再画单个标注的缩放控点，改画每个标注的虚线框 + 一个组选框/旋转柄。
	if (extraSelection_.empty()) {
		if (shouldPaintAnnotHandles())
			shapeHover->paintDragger(ctx);
	}
	else {
		paintSelectionChrome(ctx);
	}
	if (marqueeActive_) paintMarquee(ctx);
	paintSerialCursor(ctx);
	paintTextMidHint(ctx);
	paintLinkHints(ctx);
}

void AnnotHost::paintSelectionChrome(ID2D1DeviceContext* ctx)
{
	if (!ctx || !hasMultiSelection()) return;
	if (ShapeBase::rectEmpty(groupBox_)) syncGroupBoxFromSelection();
	if (ShapeBase::rectEmpty(groupBox_)) return;
	if (!brushGroupStroke) {
		ctx->CreateSolidColorBrush(D2D1::ColorF(annotSelectionAccent() >> 8), brushGroupStroke.GetAddressOf());
	}
	if (!brushGroupHandleFill) {
		ctx->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFFFFu), brushGroupHandleFill.GetAddressOf());
	}
	if (!brushGroupHandleShadow) {
		ctx->CreateSolidColorBrush(D2D1::ColorF(0.f, 0.f, 0.f, 64.f / 255.f),
			brushGroupHandleShadow.GetAddressOf());
	}
	if (!groupDashStyle) {
		float dashes[] = { 4.f, 3.f };
		auto factory = Ling::D2D::get()->d2dFactory;
		if (factory) {
			factory->CreateStrokeStyle(
				D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
					D2D1_LINE_JOIN_MITER, 10.f, D2D1_DASH_STYLE_CUSTOM, 0.f),
				dashes, ARRAYSIZE(dashes), groupDashStyle.GetAddressOf());
		}
	}
	if (!brushGroupStroke) return;
	brushGroupStroke->SetColor(D2D1::ColorF(annotSelectionAccent() >> 8));
	const float cx = (groupBox_.left + groupBox_.right) * 0.5f;
	const float cy = (groupBox_.top + groupBox_.bottom) * 0.5f;
	D2D1_MATRIX_3X2_F old{};
	ctx->GetTransform(&old);
	if (std::fabs(groupAngle_) > 1e-6f)
		ctx->SetTransform(D2D1::Matrix3x2F::Rotation(groupAngle_ * 180.f / 3.14159265f, { cx, cy }) * old);
	ctx->DrawRectangle(groupBox_, brushGroupStroke.Get(), 1.f * dpi, groupDashStyle.Get());
	ctx->SetTransform(old);

	// 严格跟随矩形控件：只画 4 个角柄（四边中点不画、但仍可拖），
	// 样式用和 ShapeBase::paintHandle 完全相同的"黑阴影 + 绿底 + 白描边"。
	const float l = groupBox_.left, t = groupBox_.top, r = groupBox_.right, b = groupBox_.bottom;
	const D2D1_POINT_2F corners[4]{ { l, t }, { r, t }, { r, b }, { l, b } };
	const float rOuter = 5.f * dpi;
	const float rInner = 4.f * dpi;
	for (const auto& lp : corners) {
		const auto p = ShapeBase::rotatePoint(lp.x, lp.y, cx, cy, groupAngle_);
		if (brushGroupHandleShadow)
			ctx->FillEllipse(D2D1::Ellipse(p, rOuter, rOuter), brushGroupHandleShadow.Get());
		ctx->FillEllipse(D2D1::Ellipse(p, rInner, rInner), brushGroupStroke.Get());
		if (brushGroupHandleFill)
			ctx->DrawEllipse(D2D1::Ellipse(p, rInner, rInner), brushGroupHandleFill.Get(), 1.5f * dpi);
	}
}

void AnnotHost::paintMarquee(ID2D1DeviceContext* ctx)
{
	// 只有真的拖起来了才画框：按下瞬间（以及点击时那 1~2px 的手抖）框是 0×0，
	// 画出来就是一个绿点，看起来像“单击空白也画了个点”。
	if (!ctx || !marqueeActive_ || !hasDragged || ShapeBase::rectEmpty(marqueeRect_)) return;
	if (!brushGroupStroke) {
		ctx->CreateSolidColorBrush(D2D1::ColorF(annotSelectionAccent() >> 8), brushGroupStroke.GetAddressOf());
	}
	if (!groupDashStyle) {
		float dashes[] = { 4.f, 3.f };
		auto factory = Ling::D2D::get()->d2dFactory;
		if (factory) {
			factory->CreateStrokeStyle(
				D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
					D2D1_LINE_JOIN_MITER, 10.f, D2D1_DASH_STYLE_CUSTOM, 0.f),
				dashes, ARRAYSIZE(dashes), groupDashStyle.GetAddressOf());
		}
	}
	if (!brushGroupStroke) return;
	// 批量拖选框与标注选中框统一：1px 主题绿虚线，不加蓝色底/蓝边
	brushGroupStroke->SetColor(D2D1::ColorF(annotSelectionAccent() >> 8));
	ctx->DrawRectangle(marqueeRect_, brushGroupStroke.Get(), 1.f * dpi, groupDashStyle.Get());
}

// 文本工具悬停在线段/箭头中间：在那儿开一块空白（底图抠回来），示意"可以在这儿打字"。
// 大箭头不参与（它是整体填充形状，中间没"线段"可言）。
void AnnotHost::updateTextMidHint(const POINT& imgPos, const std::wstring& tool)
{
	D2D1_RECT_F next{};
	bool on = false;
	bool hasLabel = false;
	if (tool == L"text" && history) {
		// 不需要先选中、也不依赖"悬停命中"（未选中的箭头命不中时，整条链路就断了）：
		// 自己扫一遍标注，取中点离光标最近、且在热区内的那条箭头/线段
		ShapeBase* host = nullptr;
		float bestMx = 0.f, bestMy = 0.f, bestDist = 1e9f;
		for (auto& s : history->shapes) {
			if (!s || s->isUndo || s.get() == newShape) continue;
			float mx = 0.f, my = 0.f;
			bool ok = false, big = false;
			if (auto* a = castAs<ShapeArrow>(s.get())) { ok = a->shaftMidPoint(mx, my); big = a->noShaftLabel(); }
			else if (auto* l = castAs<ShapeLine>(s.get())) { ok = l->shaftMidPoint(mx, my); }
			if (!ok || big) continue;
			const float tol = 18.f * dpi;          // 光标离中点多近才算"停在中间"
			const float dx = std::abs((float)imgPos.x - mx), dy = std::abs((float)imgPos.y - my);
			if (dx <= tol && dy <= tol && dx + dy < bestDist) {
				bestDist = dx + dy;
				host = s.get();
				bestMx = mx;
				bestMy = my;
			}
		}
		if (host) {
			float fh = toolSub ? toolSub->getSliderVal() : 20.f;
			if (fh < 10.f) fh = 10.f;
			// 和"空标签"用同一套尺寸：一个字宽 + 两侧间距（之前是 2.2 个字宽，太胖）。
			// pad 要和 ShapeText::borderPadding（6*dpi）一致，否则停悬的洞和落笔后的洞大小不一
			const float pad = 6.f * dpi;
			const float h = fh * 1.35f + pad * 2.f;
			const float wBox = fh + pad * 2.f;
			next = D2D1::RectF(bestMx - wBox * 0.5f, bestMy - h * 0.5f, bestMx + wBox * 0.5f, bestMy + h * 0.5f);
			on = true;
			// 线上已经有字：不用再挖空（用户要求），但仍然保持"这儿能打字"的提示状态 → 工字型
			for (auto& s : history->shapes) {
				auto* t = castAs<ShapeText>(s.get());
				if (t && t->attachTo == host) { hasLabel = true; break; }
			}
		}
	}
	const bool same = (on == textMidHintActive) && (hasLabel == textMidHasLabel)
		&& std::abs(textMidHint.left - next.left) < 0.5f && std::abs(textMidHint.top - next.top) < 0.5f
		&& std::abs(textMidHint.right - next.right) < 0.5f && std::abs(textMidHint.bottom - next.bottom) < 0.5f;
	if (same) return;
	textMidHintActive = on;
	textMidHasLabel = hasLabel;
	textMidHint = next;
	refresh();
}

void AnnotHost::paintTextMidHint(ID2D1DeviceContext* ctx)
{
	// 按"当前工具"校验一次：右键层级退出、切到别的工具这两条路径只 refresh、不重算提示，
	// 状态会一直挂着（表现为工具都取消了，挖空那块提示还留在画面上）
	if (textMidHintActive && getCurToolId() != L"text") {
		textMidHintActive = false;
		textMidHasLabel = false;
	}
	if (!textMidHintActive || textMidHasLabel || !ctx || !screenImg) return;
	// 就是"空白"本身：底图原地抠回来 → 底下的线在这一段等于不存在
	ctx->PushAxisAlignedClip(textMidHint, D2D1_ANTIALIAS_MODE_ALIASED);
	ctx->DrawBitmap(screenImg.Get(), D2D1::RectF(0.f, 0.f, w, h));
	ctx->PopAxisAlignedClip();
}

ShapeBase* AnnotHost::selectedLinkTarget() const
{
	if (!shapeHover || hasMultiSelection() || shapeHover->isUndo || shapeHover->isEphemeral()
		|| shapeHover->isViewportFilter())
		return nullptr;
	if (!shapeHover->isSelected()) return nullptr;
	if (shapeHover->backgroundLayer && !boardBackgroundEditing()) return nullptr;
	// 所有可连形状工具（矩形/椭圆/多边形/星形/菱形/自定义形状）都支持；
	// 叉号/对勾这类标记工具 isLinkTarget() 为 false，不参与
	return shapeHover->isLinkTarget() ? shapeHover : nullptr;
}

bool AnnotHost::beginLinkArrowFromShape(ShapeBase* target, const D2D1_POINT_2F& dot)
{
	if (!history || !target) return false;
	history->purgeUndone();
	auto arrow = std::make_unique<ShapeArrow>(this);
	auto* a = arrow.get();
	a->isDraft = true;
	history->shapes.push_back(std::move(arrow));
	// 只有这次从形状控点起笔的新箭头才绑定起点；普通画箭头不再自动吸附形状
	pendingLinkSource = target;
	a->mouseDown(dot.x, dot.y);
	pendingLinkSource = nullptr;
	newShape = a;
	shapeHover = a;
	linkPressTarget = target;   // 单击不放（不是拖拽）时：删掉空箭头并保持该形状选中
	hasDragged = false;
	lockAnnotDragFromHover();
	onHistoryChanged();
	refresh();
	applyAnnotCursor();
	return true;
}

// 连线控点：
//   · 单个可连形状被二次选中后，鼠标位于形状内或靠近其边缘时，在"朝鼠标方向"的边缘点
//     出现一个控点；按住控点拖拽即可拉出一条绑定到该形状的箭头（控点就是新箭头的起点）；
//   · 已经连出的箭头起点控点在鼠标靠近时同样显示；点击它（而不是拖）会选中那条箭头，
//     随后按 Delete 即可删除；
//   · 拖动连线中：控点一直待在起点（贴着矩形边缘随另一端方向滑动）。
void AnnotHost::updateLinkHints(const POINT& imgPos, const std::wstring& tool)
{
	(void)tool;
	const D2D1_POINT_2F cursor{ (float)imgPos.x, (float)imgPos.y };
	ShapeBase* target = nullptr;
	D2D1_POINT_2F dot{ 0.f, 0.f };
	bool showDot = false;
	ShapeBase* selectArrow = nullptr;

	if (annotMouseDown) {
		// 拖动新建的连线时：控点一直待在箭头起点（吸附在矩形边缘上）
		if (newShape && newShape->linkStartPoint(dot)) {
			target = newShape;
			showDot = true;
		}
	}
	else if (history) {
		if (ShapeBase* selTarget = selectedLinkTarget()) {
			// 先更新形状自身的缩放/旋转控点命中；鼠标压在那些控点上时不抢这一下
			selTarget->mouseMove(cursor.x, cursor.y);
			const int hdi = selTarget->hoverDraggerIndex;
			if (!(hdi >= 0 && hdi != 8)) {
				// ① 已连接到该形状的箭头起点控点：鼠标靠近时显示（用于选中箭头后 Delete）
				float best = 12.f * dpi;
				for (auto& s : history->shapes) {
					if (!s || s->isUndo || s->isEphemeral()) continue;
					if (s->linkStartShape() != selTarget) continue;
					D2D1_POINT_2F p{};
					if (!s->linkStartPoint(p)) continue;
					const float d = std::hypot(cursor.x - p.x, cursor.y - p.y);
					if (d <= best) {
						best = d;
						target = selTarget;
						dot = p;
						showDot = true;
						selectArrow = s.get();
					}
				}
				// ② 新连线控点：只在鼠标靠近描边时出现，控点本身落在形状轮廓上
				if (!showDot) {
					const D2D1_RECT_F b = selTarget->bounds();
					const float slop = 40.f * dpi;
					const bool nearBounds = cursor.x >= b.left - slop && cursor.x <= b.right + slop
						&& cursor.y >= b.top - slop && cursor.y <= b.bottom + slop;
					if (nearBounds && ShapeLink::edgePointToward(selTarget, cursor.x, cursor.y, dot)
						&& std::hypot(cursor.x - dot.x, cursor.y - dot.y) <= 33.f * dpi) {
						target = selTarget;
						showDot = true;
					}
				}
			}
		}
	}

	const bool same = (target == linkHoverTarget) && (showDot == linkShowDot)
		&& (selectArrow == linkSelectArrow) && !linkBtn
		&& (!showDot || (std::abs(linkAnchorDot.x - dot.x) < 0.5f && std::abs(linkAnchorDot.y - dot.y) < 0.5f));
	if (same) return;
	linkBtn = nullptr;
	linkHoverTarget = target;
	linkShowDot = showDot;
	linkAnchorDot = dot;
	linkSelectArrow = selectArrow;
	refresh();
}

void AnnotHost::paintLinkHints(ID2D1DeviceContext* ctx)
{
	if (!ctx) return;
	auto d2d = Ling::D2D::get();
	if (!brushLinkBtnFill) {
		d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), brushLinkBtnFill.GetAddressOf());
		d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(annotSelectionAccent() >> 8), brushLinkBtnBorder.GetAddressOf());
		d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0.f, 0.f, 0.f, 64.f / 255.f), brushLinkBtnShadow.GetAddressOf());
	}

	// 起点小圆点：和四周控点同款（同一套半径/配色）。
	if (linkShowDot && history) {
		bool targetAlive = false;
		for (auto& s : history->shapes) {
			if (s.get() == linkHoverTarget && !s->isUndo) { targetAlive = true; break; }
		}
		if (!targetAlive) linkHoverTarget = nullptr;
	}
	if (linkShowDot && linkHoverTarget) {
		const float rOuter = 5.f * dpi;
		const float rInner = 4.f * dpi;
		ctx->FillEllipse(D2D1::Ellipse(linkAnchorDot, rOuter, rOuter), brushLinkBtnShadow.Get());
		ctx->FillEllipse(D2D1::Ellipse(linkAnchorDot, rInner, rInner), brushLinkBtnBorder.Get());
		ctx->DrawEllipse(D2D1::Ellipse(linkAnchorDot, rInner, rInner), brushLinkBtnFill.Get(), 1.5f * dpi);
	}
}

void AnnotHost::paintSerialCursor(ID2D1DeviceContext* ctx)
{
	if (!numberCursorFollow || !toolSub || !ctx) return;
	if (annotMouseDown) return; // 落笔中由 shape 自身绘制
	if (getCurToolId() != L"number") return;

	POINT screen{};
	GetCursorPos(&screen);
	POINT client = screen;
	ScreenToClient(annotInputHwnd(), &client);
	// 用宿主窗口的客户区判断，不能用 w/h：
	// 图片编辑器的 w/h 是画板像素、客户区还包含左右栏和缩放偏移；空画板时 w/h 甚至为 0，
	// 会把跟手预览整个裁掉，而系统光标已经被隐藏 → 看起来就是"鼠标不见了"。
	RECT clientRect{};
	if (!GetClientRect(annotInputHwnd(), &clientRect)) return;
	if (client.x < 0 || client.y < 0 || client.x >= clientRect.right || client.y >= clientRect.bottom) return;

	const auto img = toImgPos(client);
	const float mx = (float)img.x;
	const float my = (float)img.y;
	float size = toolSub->getSliderVal();
	if (size < 10.f) size = 10.f;

	if (toolSub->numberStyle == ToolSub::NumberEmoji) {
		// 与 ShapeNumber::paint 一致：字号=r，布局盒=r*1.2
		const float draw = std::max(10.f, size);
		const float box = draw * 1.2f;
		auto emoji = toolSub->serialEmoji.empty() ? SerialEmoji::Default : toolSub->serialEmoji;
		ComPtr<IDWriteTextLayout> layout;
		auto d2d = Ling::D2D::get();
		d2d->dwriteFactory->CreateTextLayout(emoji.data(), (UINT32)emoji.size(),
			d2d->baseTextFormat.Get(), box * 2.f, box * 2.f, layout.GetAddressOf());
		if (!layout) return;
		layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
		layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
		layout->SetFontFamilyName(L"Segoe UI Emoji", { 0, (UINT32)emoji.size() });
		layout->SetFontSize(draw, { 0, (UINT32)emoji.size() });
		ComPtr<ID2D1SolidColorBrush> brush;
		ctx->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.9f), brush.GetAddressOf());
		ctx->DrawTextLayout({ mx - box, my - box }, layout.Get(), brush.Get(),
			D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
		return;
	}

	// 数字/字母：半透明空心圆；半径=滑条值，与 ShapeNumber::r 一致
	auto color = toolSub->getSelectedColor();
	ComPtr<ID2D1SolidColorBrush> fill;
	ComPtr<ID2D1SolidColorBrush> border;
	auto fillC = color; fillC.a = 0.28f;
	auto borderC = color; borderC.a = 0.55f;
	ctx->CreateSolidColorBrush(fillC, fill.GetAddressOf());
	ctx->CreateSolidColorBrush(borderC, border.GetAddressOf());
	const float rad = size;
	const D2D1_ELLIPSE el{ { mx, my }, rad, rad };
	ctx->FillEllipse(el, fill.Get());
	ctx->DrawEllipse(el, border.Get(), 1.5f);
}

Ling::TextBox* AnnotHost::getTextBox()
{
	if (textBox) return textBox;
	textBox = body->makeChild<Ling::TextBox>();
	textBox->setPositionType(Ling::Position::Absolute);
	textBox->setAutoSize(true);
	textBox->hide();
	return textBox;
}

void AnnotHost::setEditingText(ShapeText* shape)
{
	editingText = shape;
	s_textEditing.store(shape != nullptr, std::memory_order_relaxed);
	// 空白化：退出编辑（含撤销把形状退掉）时输入框回到只读空框
	if (!shape) syncEditingTextPanel(false, L"");
}

// 右栏「文字」输入框 = 画布上这条文字的输入框：编辑开始/每次内容变化都把文字推过去
void AnnotHost::syncEditingTextPanel(bool editing, const std::wstring& text)
{
	if (toolSub) toolSub->bindEditingText(editing, text);
}

// 在输入框里打字：整段替换正在编辑的那条文字（插入符由形状自己落到末尾）
void AnnotHost::applyEditingTextFromPanel(const std::wstring& text)
{
	if (editingText && editingText->isEditingNow()) editingText->setTextFromPanel(text);
}

void AnnotHost::requestEditText(ShapeText* shape)
{
	pendingEditText = shape;
	// 1ms：排在当前 mouseUp/annotUp 消息之后，让新建形状先按普通标注完成这一帧的绘制
	setTimer(1, 213);
}

void AnnotHost::beginTextEdit()
{
	setAnnotTextImeEnabled(annotInputHwnd(), true);
	// TSF 输入法（Win11 微软拼音）不一定会发 WM_IME_STARTCOMPOSITION：
	// 进编辑时先把组字/候选框摆到插入符，别等组字开始才摆。
	positionImeWindow();
	// 插入符闪烁：定时刷新画布
	setTimer(500, 212);
}

void AnnotHost::endTextEdit()
{
	// 图片编辑器这种常驻输入框的窗口不摘输入法：摘了右栏输入框就打不了中文
	if (!keepTextInputIme()) setAnnotTextImeEnabled(annotInputHwnd(), false);
	killTimer(212);
}

void AnnotHost::annotChar(UINT ch)
{
	if (!editingText) return;
	// WM_CHAR 已经过键盘布局/IME 转换；控制字符由 annotKey 处理
	if (ch >= 32 && ch != 0x7F) {
		const wchar_t buf[2]{ (wchar_t)ch, 0 };
		editingText->insertText(buf);
		positionImeWindow();
	}
}

// 文字编辑中粘贴：读系统剪贴板的纯文本，过滤掉会把布局撑坏的控制字符再整段插进去。
// 走 insertText 而不是逐字 insert，空行/连续文字的重排与矩形同步都沿用同一条路径。
void AnnotHost::pasteTextFromClipboard()
{
	if (!editingText || !editingText->isEditingNow()) return;
	const std::wstring src = Ling::Util::getTextFromClipboard();
	if (src.empty()) return;
	std::wstring clean;
	clean.reserve(src.size());
	for (wchar_t c : src) {
		if (c == L'\r') continue;                    // CRLF 归一，只要 LF
		if (c == L'\t') { clean.push_back(L' '); continue; }
		if (c == L'\n' || c >= 32) clean.push_back(c);
	}
	if (clean.empty()) return;
	editingText->insertText(clean);
	if (editingText && editingText->isEditingNow()) positionImeWindow();
}

void AnnotHost::copySelectedTextToClipboard(bool cut)
{
	if (!editingText || !editingText->isEditingNow()) return;
	const std::wstring sel = editingText->selectedText();
	if (sel.empty()) return;   // 没有选中内容：和一般输入框一样，Ctrl+C/X 不动剪贴板
	// 内部文字用 \n 分行，落到 CF_UNICODETEXT 要按 Windows 约定换成 \r\n，
	// 否则粘到外部程序会挤成一行；粘回来时 pasteTextFromClipboard 会再把 \r 去掉。
	std::wstring crlf;
	crlf.reserve(sel.size() + 8);
	for (wchar_t c : sel) {
		if (c == L'\n') crlf.push_back(L'\r');
		crlf.push_back(c);
	}
	Ling::Util::setTextToClipboard(crlf);
	if (cut) editingText->eraseSelectedText();
	if (editingText && editingText->isEditingNow()) positionImeWindow();
}

void AnnotHost::positionImeWindow()
{
	if (!editingText || !hwnd || !editingText->isEditingNow()) return;
	HIMC himc = ImmGetContext(annotInputHwnd());
	if (!himc) return;
	float lineH = 0.f;
	const auto p = editingText->imeCaretPos(lineH);
	const auto c = annotToClientPt(p.x, p.y);
	// 行高要按「标注坐标 → 客户区」实测换算：图片编辑器的画板有自己的缩放，
	// 宿主的 scale 与它无关，直接用 scale 会让插入符矩形高度不对
	const auto c2 = annotToClientPt(p.x, p.y + lineH);
	const float caretH = (std::max)(1.f, std::fabs(c2.y - c.y));
	const float caretW = (std::max)(1.f, 2.f * dpi);
	// 边界必须取「真正持有输入法上下文的窗口」的客户区：图片编辑器的宿主是一个 1×1
	// 隐藏窗，用它的 w/h 会把组字窗和候选框夹到窗口左上角
	float maxX = (std::max)(0.f, w - 1.f);
	float maxY = (std::max)(0.f, h - 1.f);
	if (HWND target = annotInputHwnd()) {
		RECT rc{};
		if (GetClientRect(target, &rc)) {
			maxX = (float)(std::max)(0L, rc.right - rc.left - 1);
			maxY = (float)(std::max)(0L, rc.bottom - rc.top - 1);
		}
	}
	// 微软拼音的组字窗内部自带约 8~10px 左内边距：向左让出这段，组字文字才和插入符对齐。
	// 自绘文字没有"行内组字"能力，组字窗只能作为一个悬浮框：放在**整行下面**，
	// 不能盖住正在编辑的标注文字（用户要的是"候选栏在文字下面"）。
	const LONG compX = (LONG)std::lround(std::clamp(c.x - 2.f * dpi, 0.f, maxX));
	const LONG compY = (LONG)std::lround(std::clamp(c.y + caretH - 12.f * dpi, 0.f, maxY));
	COMPOSITIONFORM comp{};
	comp.dwStyle = CFS_FORCE_POSITION;
	comp.ptCurrentPos = { compX, compY };
	ImmSetCompositionWindow(himc, &comp);
	CANDIDATEFORM cand{};
	cand.dwStyle = CFS_EXCLUDE;
	cand.ptCurrentPos = { compX, compY };
	cand.rcArea = { compX, compY, compX + (LONG)std::lround(caretW), compY + (LONG)std::lround(caretH) };
	ImmSetCandidateWindow(himc, &cand);
	ImmReleaseContext(annotInputHwnd(), himc);
}

void AnnotHost::syncViewportFilters()
{
	ensureHistory();
	history->syncViewportFilters(getCurToolId());
}

void AnnotHost::onToolStyleChanged()
{
	// 形态（箭头头型/线段、矩形形态等）切换时立刻收掉上一形态留下的待收笔箭头，
	// 不等下一次鼠标移动；颜色/粗细等不改变形态指纹，不会误收正在画的箭头。
	if (pendingPen && toolSub && pendingPenFormKey_ != toolSub->multiFormKey())
		finalizePendingPen();
	onToolChanged();
	dropStaleEditingText();
	// 多选：按"一致属性才下发"的规则批量应用，混合属性保留各标注自己的值
	if (!editingText && toolSub && toolSub->multiStyleActive()) {
		toolSub->applyMultiStyle();
		refreshFiltersAbove(nullptr);
		refresh();
		return;
	}
	// 二次选中或编辑中的标注：只有「选中的标注与当前工具同类」时才把属性栏样式下发。
	// 否则会串台：例如选中序号时点矩形工具的虚线，矩形线宽会被当成序号字号写进去。
	const auto curTool = getCurToolId();
	if (editingText) {
		if (toolIdOfShape(editingText) == curTool) editingText->applyStyle();
	}
	else if (shapeHover && !shapeHover->isViewportFilter() && !curTool.empty()
		&& toolIdOfShape(shapeHover) == curTool) {
		shapeHover->applyStyle();
	}
	// 视口滤镜（包浆/水印）没有选中态：样式一变就整体重刷
	if (history) {
		for (auto& s : history->shapes) {
			if (s->isUndo) continue;
			if (auto* p = castAs<ShapePatina>(s.get())) p->applyStyle();
			else if (auto* w = castAs<ShapeWatermark>(s.get())) w->applyStyle();
		}
	}
	// 改属性的若是下层标注，上层的模糊/马赛克也要重采样
	if (shapeHover) refreshFiltersAbove(shapeHover);
	refresh();
}

void AnnotHost::applyEmptyToolCursor()
{
	SetCursor(LoadCursor(nullptr, IDC_ARROW));
}

void AnnotHost::applyToolDrawCursor()
{
	const auto tool = getCurToolId();
	if (tool.empty()) {
		applyEmptyToolCursor();
		return;
	}
	if (tool == L"text") SetCursor(LoadCursor(nullptr, IDC_IBEAM));
	else if (tool == L"eraser") SetCursor(LoadCursor(nullptr, IDC_HAND)); // 橡皮用抓手光标
	else if (tool == L"watermark" || tool == L"patina" || tool == L"opacity") SetCursor(LoadCursor(nullptr, IDC_ARROW));
	else if (tool == L"number") {
		numberCursorFollow = true;
		SetCursor(nullptr); // 跟手圆/表情即光标
	}
	else SetCursor(LoadCursor(nullptr, IDC_CROSS));
}

ShapeBase* AnnotHost::probeShapeUnder(float x, float y, ShapeBase* preferFirst)
{
	if (!history) return nullptr;
	const bool bgEdit = boardBackgroundEditing();
	if (preferFirst && !preferFirst->isUndo && !preferFirst->isViewportFilter()
		&& !preferFirst->isEphemeral()
		&& (!preferFirst->backgroundLayer || bgEdit)) {
		preferFirst->mouseMove(x, y);
		if (preferFirst->hoverDraggerIndex >= 0) return preferFirst;
	}
	for (int i = (int)history->shapes.size() - 1; i >= 0; i--) {
		auto* cur = history->shapes[i].get();
		if (cur->isUndo || cur->isViewportFilter() || cur->isEphemeral() || cur == preferFirst
			|| cur == pendingPen) continue;
		// 背景层标注在关闭「编辑背景」时不可编辑：不参与悬停命中，也就不会变成手型
		if (cur->backgroundLayer && !bgEdit) continue;
		cur->mouseMove(x, y);
		if (cur->hoverDraggerIndex >= 0) return cur;
	}
	return nullptr;
}

ShapeBase* AnnotHost::annotWheelTargetAt(float x, float y)
{
	// 已有选中：滚轮始终作用于选中的标注（哪怕鼠标暂时离开它的轮廓），这是原有交互。
	if (shapeHover && !shapeHover->isUndo && !shapeHover->isViewportFilter()) return shapeHover;
	if (annotMouseDown || newShape || editingText) return nullptr;
	// 这些模式下悬停本来就不点选旧标注（录屏落笔 / 按住 Alt 强制绘制），滚轮也不应改它。
	if (annotSkipHitSelect() || altForceDraw()) return nullptr;
	// 未选中时只取刚画完、仍属于当前工具的那一枚；不探测其它旧标注，保持「旧的先点选再滚」。
	ShapeBase* fresh = liveStyleShape();
	if (!fresh || fresh->isUndo || fresh->isViewportFilter() || fresh->isEphemeral()) return nullptr;
	if (fresh->backgroundLayer && !boardBackgroundEditing()) return nullptr;
	// 普通文字目前没有可用的滚轮属性（气泡/爆裂有描边粗细）；不要吞掉它上面原有的默认字号滚轮。
	if (auto* t = castAs<ShapeText>(fresh); t && !t->isFrame()) return nullptr;
	const std::wstring tool = getCurToolId();
	if (textToolIgnoresShape(tool, fresh)) return nullptr;
	if (dimensionToolActive() && castAs<ShapeRect>(fresh)) return nullptr;
	// 必须真的悬停在新标注上；指针在别处时继续走原来的默认粗细预览。
	fresh->mouseMove(x, y);
	return fresh->hoverDraggerIndex >= 0 ? fresh : nullptr;
}

void AnnotHost::applyAnnotCursor()
{
	numberCursorFollow = false;
	auto groupHandleCursor = [this](int h) {
		// 与矩形控件统一：上下边给上下箭头、左右边给左右箭头，只有四角给对角箭头。
		switch (h) {
		case 0: case 4: SetCursor(LoadCursor(nullptr, IDC_SIZENWSE)); break;
		case 2: case 6: SetCursor(LoadCursor(nullptr, IDC_SIZENESW)); break;
		case 1: case 5: SetCursor(LoadCursor(nullptr, IDC_SIZENS)); break;
		case 3: case 7: SetCursor(LoadCursor(nullptr, IDC_SIZEWE)); break;
		default: SetCursor(LoadCursor(nullptr, IDC_ARROW)); break;
		}
	};
	if (groupRotateActive_) {
		if (HCURSOR c = AnnotCursor::rotate(0, groupAngle_)) SetCursor(c);
		else SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
		return;
	}
	if (groupScaleActive_) { groupHandleCursor(groupScaleHandle_); return; }
	if (groupMoveActive_) { SetCursor(LoadCursor(nullptr, IDC_SIZEALL)); return; }
	if (marqueeActive_) { SetCursor(LoadCursor(nullptr, IDC_CROSS)); return; }
	// 文本工具停在线段中间那块"空白"里：一律工字型（比"悬停到已有图形"的移动/缩放光标优先，
	// 不然在箭头上悬停时会被箭头自己的光标盖掉，看着就不像能打字）
	if (textMidHintActive && !annotMouseDown) {
		SetCursor(LoadCursor(nullptr, IDC_IBEAM));
		return;
	}
	// 光标必须在这里统一给出（而不是只在 annotMove 末尾压一次）：光标有 WM_SETCURSOR 与
	// WM_MOUSEMOVE 两条设置路径，两处给的不一致时就会轮流 SetCursor，光标来回闪 ——
	// 箭头工具在**空心矩形内部**移动时闪，就是这个原因。
	if (!annotMouseDown) {
		// 矩形连线控点：已有连线的起点控点 → 手型（点击选中那条箭头）；新建控点 → 十字（按住拖出箭头）
		if (linkShowDot && linkHoverTarget) {
			SetCursor(LoadCursor(nullptr, linkSelectArrow ? IDC_HAND : IDC_CROSS));
			return;
		}
	}
	if (editingText) {
		bool handled{ false };
		onCursor(&handled);
		if (handled) return;
	}
	// 正在落笔：保持工具光标
	if (annotMouseDown && newShape) {
		applyToolDrawCursor();
		return;
	}
	// 钢笔式点按（含自定义形状）进行中：整段绘制都保持工具光标（十字）。
	// 否则指针扫过已经落下的笔迹时会被探成"可点选的标注"而给出手型，
	// 一离开又退回十字，看上去就是光标疯狂来回跳。
	if (pendingPen) {
		// 绘制中：指针停在已落下的锚点上给手型（提示可以拖它），其余位置保持工具光标（十字）
		if (!annotMouseDown) {
			POINT p{};
			GetCursorPos(&p);
			ScreenToClient(annotInputHwnd(), &p);
			const auto img = toImgPos(p);
			if (pendingPen->penHoverAnchor((float)img.x, (float)img.y, dpi)) {
				SetCursor(LoadCursor(nullptr, IDC_HAND));
				return;
			}
		}
		applyToolDrawCursor();
		return;
	}
	// 拖动中锁定按下时的操作模式，禁止重探命中（否则旋转时指针离开柄会变成移动）
	if (annotMouseDown && shapeHover && shapeHover != newShape) {
		shapeHover->setCursor();
		return;
	}

	POINT pos{};
	GetCursorPos(&pos);
	ScreenToClient(annotInputHwnd(), &pos);
	const auto img = toImgPos(pos);
	const float ix = (float)img.x, iy = (float)img.y;

	// 多选：和普通矩形控件一样 —— 8 个柄给缩放光标、角外圈给旋转、框内给移动
	if (!annotMouseDown && hasMultiSelection()) {
		if (ShapeBase::rectEmpty(groupBox_)) syncGroupBoxFromSelection();
		const int handle = hitGroupHandle(ix, iy);
		if (handle >= 0) { groupHandleCursor(handle); return; }
		const int rot = hitGroupRotateCorner(ix, iy);
		if (rot >= 0) {
			if (HCURSOR c = AnnotCursor::rotate(rot, groupAngle_)) SetCursor(c);
			else SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
			return;
		}
		// 框内整组拖动是空工具专属（选了工具时框内还要能画），光标也别给"可拖动"
		if (groupBoxContains(ix, iy) && getCurToolId().empty()) {
			SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
			return;
		}
	}

	// 已选中：边缘缩放 / 区内移动（按住 Alt 时让位给落笔，见 altForceDraw）
	if (!altForceDraw() && shapeHover && !shapeHover->isUndo && shapeHover != newShape
		&& !shapeHover->isViewportFilter()) {
		shapeHover->mouseMove(ix, iy);
		if (shapeHover->hoverDraggerIndex >= 0) {
			shapeHover->setCursor();
			return;
		}
	}

	// 未选中标注上：手型，提示可点选（录屏工具启用时跳过，只显示画笔光标）。
	// 空工具时也**保留手型** —— 用户确认过：悬停在标注上给手型是对的（提示"能点它"）；
	// "没选工具 = 普通箭头"说的是**选框里的空白处**（那条走 applyEmptyToolCursor）
	if (!annotSkipHitSelect() && !altForceDraw()) {
		if (auto* under = probeShapeUnder(ix, iy, nullptr)) {
			// 尺寸工具：矩形仅作为底图，不参与悬停与点选交互。
			const bool rectIgnored = dimensionToolActive() && castAs<ShapeRect>(under);
			if (under != shapeHover && !textToolIgnoresShape(getCurToolId(), under) && !rectIgnored) {
				under->setCursor();
				return;
			}
		}
	}

	applyToolDrawCursor();
}

void AnnotHost::setSizePreviewHold(bool hold, bool shapePreview)
{
	if (hold) {
		const bool kindChanged = (sizePreviewShape != shapePreview);
		sizePreviewShape = shapePreview;
		if (sizePreviewHold && kindChanged) refresh(); // 两个属性栏之间移动时预览类型要当场切换
	}
	if (sizePreviewHold == hold) return;
	sizePreviewHold = hold;
	refresh();
}

// 二次选中"当前工具"的标注时，滑条/滚轮改的就是本体（粗细分、边数、圆角、字号…），
// 画布上再画一个独立预览是多余的 —— 统一在这里判定，主栏与二级栏共用
bool AnnotHost::sizePreviewSuppressed() const
{
	// 气泡/爆裂正在编辑文字时，滚轮/滑条改的是它自己的描边，直接看本体即可
	if (editingText && editingText->isFrame()) return true;
	return hasSelectedAnnot() && toolIdOfShape(shapeHover) == styleToolId();
}

void AnnotHost::pulseSizePreview(bool shapePreview)
{
	sizePreviewShape = shapePreview;
	sizePreviewPulseUntil = GetTickCount64() + 700;
	setTimer(700, 210);
	refresh();
}

void AnnotHost::annotTimer(UINT id)
{
	if (id == 214) {
		killTimer(214);
		applySelectedAnnotStyleToTool();
		return;
	}
	if (id == 212) {
		if (editingText) {
			refresh();
			setTimer(500, 212);
		}
		else killTimer(212);
		return;
	}
	if (id == 213) {
		killTimer(213);
		ShapeText* s = pendingEditText;
		pendingEditText = nullptr;
		if (!s || !history) return;
		bool alive = false;
		for (auto& sp : history->shapes) {
			if (sp.get() == s && !sp->isUndo) { alive = true; break; }
		}
		if (alive) s->startEdit();
		return;
	}
	if (id == 210) {
		killTimer(210);
		sizePreviewPulseUntil = 0;
		refresh();
		return;
	}
	if (id == 211) {
		// 渐隐画笔：按点寿命重绘，整段过期后移除；绘制中同样需要刷新
		if (!history) {
			killTimer(211);
			return;
		}
		bool still = false;
		std::vector<ShapeBase*> gone;
		for (auto& s : history->shapes) {
			auto* pen = castAs<ShapePen>(s.get());
			if (!pen || !pen->needsFadeTick()) continue;
			if (pen->tickFade()) gone.push_back(pen);
			else still = true;
		}
		for (auto* p : gone) history->removeShape(p);
		refresh();
		if (still) setTimer(15, 211);
		else killTimer(211);
		return;
	}
	if (id != 100) return;
	if (!shapeHover) {
		refresh();
		killTimer(100);
	}
}

namespace {
	constexpr float kPiPrev = 3.14159265358979323846f;
}

bool AnnotHost::paintHighlighterBlend(ID2D1DeviceContext* ctx, const D2D1_POINT_2F& a,
	const D2D1_POINT_2F& b, float width, const D2D1_COLOR_F& color, bool roundCap)
{
	if (!ctx) return false;
	if (!annotBlendBackdropAvailable()) return false;
	ID2D1Bitmap* bg = annotSampleBitmap();
	if (!bg) return false;
	// 效果输出按位图的 DPI 换算成 DIP：这里只支持 96 DPI 的 1:1 位图（截图/贴图/图片编辑都是），
	// 其它 DPI 会整体缩放错位，宁可回退普通半透明笔迹。
	float bgDpiX = 96.f, bgDpiY = 96.f;
	bg->GetDpi(&bgDpiX, &bgDpiY);
	if (std::fabs(bgDpiX - 96.f) > 0.5f || std::fabs(bgDpiY - 96.f) > 0.5f) return false;
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->deviceContext || !d2d->d2dFactory) return false;

	const float dx = b.x - a.x, dy = b.y - a.y;
	const float len = std::hypot(dx, dy);
	if (!(len > 0.5f)) return false;
	const float half = std::max(0.5f, width * 0.5f);
	const float ux = dx / len, uy = dy / len;
	const float nx = -uy * half, ny = ux * half;
	const D2D1_POINT_2F quad[4]{
		{ a.x + nx, a.y + ny },
		{ b.x + nx, b.y + ny },
		{ b.x - nx, b.y - ny },
		{ a.x - nx, a.y - ny },
	};
	float l = quad[0].x, t = quad[0].y, r = quad[0].x, btm = quad[0].y;
	for (int i = 1; i < 4; ++i) {
		l = std::min(l, quad[i].x);
		t = std::min(t, quad[i].y);
		r = std::max(r, quad[i].x);
		btm = std::max(btm, quad[i].y);
	}
	// 圆头：两端的半圆会伸出四边形，取样区相应放大（后面再按位图边界夹紧）
	if (roundCap) {
		l -= half; t -= half; r += half; btm += half;
	}
	const D2D1_SIZE_U bgSize = bg->GetPixelSize();
	const float cl = std::floor(std::max(0.f, l));
	const float ct = std::floor(std::max(0.f, t));
	const float cr = std::ceil(std::min((float)bgSize.width, r));
	const float cb = std::ceil(std::min((float)bgSize.height, btm));
	if (cr - cl < 1.f || cb - ct < 1.f) return false;

	// 效果是设备级资源，用全局设备上下文创建一次（本次 paintShapes 内复用）；
	// 画布 ctx 可能是每帧新建的离屏 target，绘制时仍用调用方的 ctx。
	if (!hiBlendCrop_ || !hiBlendFlood_ || !hiBlendFloodCrop_ || !hiBlendEffect_
		|| hiBlendCtx_ != ctx) {
		hiBlendCrop_.Reset();
		hiBlendFlood_.Reset();
		hiBlendFloodCrop_.Reset();
		hiBlendEffect_.Reset();
		hiBlendCtx_ = nullptr;
		if (FAILED(d2d->deviceContext->CreateEffect(CLSID_D2D1Crop, hiBlendCrop_.GetAddressOf()))
			|| !hiBlendCrop_) return false;
		if (FAILED(d2d->deviceContext->CreateEffect(CLSID_D2D1Flood, hiBlendFlood_.GetAddressOf()))
			|| !hiBlendFlood_) return false;
		if (FAILED(d2d->deviceContext->CreateEffect(CLSID_D2D1Crop, hiBlendFloodCrop_.GetAddressOf()))
			|| !hiBlendFloodCrop_) return false;
		if (FAILED(d2d->deviceContext->CreateEffect(CLSID_D2D1Blend, hiBlendEffect_.GetAddressOf()))
			|| !hiBlendEffect_) return false;
		hiBlendFloodCrop_->SetInputEffect(0, hiBlendFlood_.Get());
		hiBlendEffect_->SetInputEffect(0, hiBlendCrop_.Get());
		hiBlendEffect_->SetInputEffect(1, hiBlendFloodCrop_.Get());
		hiBlendEffect_->SetValue(D2D1_BLEND_PROP_MODE,
			(UINT32)D2D1_BLEND_MODE_HARD_LIGHT);
		hiBlendCtx_ = ctx;
	}
	hiBlendCrop_->SetInput(0, bg);
	if (FAILED(hiBlendCrop_->SetValue(D2D1_CROP_PROP_RECT, D2D1::Vector4F(cl, ct, cr, cb)))) return false;
	if (FAILED(hiBlendFloodCrop_->SetValue(D2D1_CROP_PROP_RECT, D2D1::Vector4F(cl, ct, cr, cb)))) return false;
	const D2D1_COLOR_F fill = D2D1::ColorF(
		std::clamp(color.r, 0.f, 1.f),
		std::clamp(color.g, 0.f, 1.f),
		std::clamp(color.b, 0.f, 1.f), 1.f);
	if (FAILED(hiBlendFlood_->SetValue(D2D1_FLOOD_PROP_COLOR, fill))) return false;

	// 笔迹形状做遮罩：荧光笔永远是两点直线 —— 平头就是四边形（原来的矩形覆盖范围），
	// 圆头时两端各补一个半圆（半径 = 半个笔宽），跟画笔的「圆头」开关一致
	Microsoft::WRL::ComPtr<ID2D1PathGeometry> mask;
	if (FAILED(d2d->d2dFactory->CreatePathGeometry(mask.GetAddressOf())) || !mask) return false;
	Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
	if (FAILED(mask->Open(sink.GetAddressOf())) || !sink) return false;
	sink->BeginFigure(quad[0], D2D1_FIGURE_BEGIN_FILLED);
	sink->AddLine(quad[1]);
	if (roundCap) {
		// b 端半圆：从 +n 绕过 b 的正前方转到 -n
		for (int i = 1; i < 16; ++i) {
			const float th = 3.14159265f * (float)i / 16.f;
			sink->AddLine(D2D1::Point2F(
				b.x + nx * std::cos(th) + ux * half * std::sin(th),
				b.y + ny * std::cos(th) + uy * half * std::sin(th)));
		}
	}
	sink->AddLine(quad[2]);
	sink->AddLine(quad[3]);
	if (roundCap) {
		// a 端半圆：从 -n 绕过 a 的背面转到 +n
		for (int i = 1; i < 16; ++i) {
			const float th = 3.14159265f * (float)i / 16.f;
			sink->AddLine(D2D1::Point2F(
				a.x - nx * std::cos(th) - ux * half * std::sin(th),
				a.y - ny * std::cos(th) - uy * half * std::sin(th)));
		}
	}
	sink->EndFigure(D2D1_FIGURE_END_CLOSED);
	if (FAILED(sink->Close())) return false;

	const float opacity = std::clamp(color.a, 0.05f, 1.f);
	D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(
		D2D1::InfiniteRect(), mask.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
		D2D1::IdentityMatrix(), opacity);
	ctx->PushLayer(lp, nullptr);
	// Crop 效果保留源图的坐标原点（裁剪区在哪，输出就在哪），直接在当前变换下画即可；
	// 不要再用 targetOffset 平移，否则会叠成两次偏移。
	ctx->DrawImage(hiBlendEffect_.Get());
	ctx->PopLayer();
	return true;
}

void AnnotHost::paintSizePreview(ID2D1DeviceContext* ctx)
{
	if (!toolSub || !ctx) return;
	if (!sizePreviewHold && GetTickCount64() >= sizePreviewPulseUntil) return;
	auto id = getCurToolId();
	if (id.empty() || id == L"eraser" || id == L"mosaic" || id == L"invert" || id == L"patina"
		|| id == L"watermark" || id == L"highlight" || id == L"number"
		|| id == L"opacity") return;
	// 二次选中本工具的标注：变化直接出现在本体上，不再叠预览
	if (sizePreviewSuppressed()) return;

	float cx = 0.f, cy = 0.f, half = 40.f;
	if (!sizePreviewOrigin(cx, cy, half)) return;
	const float x1 = cx - half;
	const float x2 = cx + half;

	// 整段预览用层透明度，避免杆身与箭头交接处叠色发暗
	ComPtr<ID2D1Layer> layer;
	ctx->CreateLayer(nullptr, layer.GetAddressOf());
	if (layer) {
		ctx->PushLayer(D2D1::LayerParameters(
			D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
			D2D1::IdentityMatrix(), 0.55f), layer.Get());
	}
	auto color = toolSub->getSelectedColor();
	// 荧光笔预览要跟真实笔迹一样半透明：否则拖动「颜色透明度」时画面没有任何变化
	const bool markerPreview = id == L"pen" && toolSub->isPenMarker;
	color.a = markerPreview
		? std::clamp(toolSub->penMarkerOpacity / 100.f, 0.05f, 1.f)
		: 1.f;
	ComPtr<ID2D1SolidColorBrush> brush;
	Ling::D2D::get()->deviceContext->CreateSolidColorBrush(color, brush.GetAddressOf());

	auto pop = [&] {
		if (layer) ctx->PopLayer();
	};

	if (id == L"text") {
		const float px = std::max(8.f, toolSub->getSliderVal());
		const std::wstring sample = L"SnowAir 轻雪";
		// 用 makeTextLayout（左对齐定宽），避免 CENTER+超宽 layout 把字画飞到屏外
		auto layout = Ling::D2D::get()->makeTextLayout(sample, px);
		if (!layout) { pop(); return; }
		layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
		if (!toolSub->textFontFamily.empty())
			layout->SetFontFamilyName(toolSub->textFontFamily.c_str(), { 0, (UINT32)sample.size() });
		if (toolSub->isTextBold) layout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, { 0, (UINT32)sample.size() });
		if (toolSub->isTextItalic) layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, { 0, (UINT32)sample.size() });
		DWRITE_TEXT_METRICS tm{};
		layout->GetMetrics(&tm);
		ctx->DrawTextLayout(
			{ cx - tm.width * 0.5f, cy - tm.height * 0.5f },
			layout.Get(), brush.Get());
		pop();
		return;
	}

	// 矩形系：调整边数、角数、圆角时画形状本身；调粗细仍用统一的笔迹预览
	if (id == L"rect" && sizePreviewShape) {
		// 刚画完的星形/多边形也在实时跟着滑条变，画布上不再叠一个重复预览
		if (auto* live = castAs<ShapeRect>(liveStyleShape())) {
			const int want = toolSub->rectKind == ToolSub::StarShape ? ShapeRect::Star
				: toolSub->rectKind == ToolSub::PolygonShape ? ShapeRect::Polygon
				: ShapeRect::Rect;
			if (live->kind() == want) { pop(); return; }
		}
		const float polyStroke = toolSub->getSliderVal();
		const D2D1_RECT_F pr{ cx - half * 0.86f, cy - half * 0.86f, cx + half * 0.86f, cy + half * 0.86f };
		if (toolSub->rectKind == ToolSub::RectShape) {
			const float rr = toolSub->cornerRadius / 100.f
				* std::min(pr.right - pr.left, pr.bottom - pr.top) * 0.5f;
			const auto rounded = D2D1::RoundedRect(pr, rr, rr);
			if (toolSub->isRectFill) {
				ctx->FillRoundedRectangle(rounded, brush.Get());
			}
			else {
				auto dash = toolSub->isRectDash ? ShapeRect::makeDashStroke(polyStroke) : nullptr;
				ctx->DrawRoundedRectangle(rounded, brush.Get(), polyStroke, dash.Get());
			}
		}
		else {
			const bool star = toolSub->rectKind == ToolSub::StarShape;
			const int sides = star ? toolSub->starPoints : toolSub->polygonSides;
			auto geo = ShapeRect::buildPolyGeometry(pr,
				star ? ShapeRect::Star : ShapeRect::Polygon, sides, toolSub->cornerRadius);
			if (geo) {
				if (toolSub->isRectFill) {
					ctx->FillGeometry(geo.Get(), brush.Get());
				}
				else {
					auto dash = toolSub->isRectDash ? ShapeRect::makeDashStroke(polyStroke) : nullptr;
					ctx->DrawGeometry(geo.Get(), brush.Get(), polyStroke, dash.Get());
				}
			}
		}
		pop();
		return;
	}

	// 所有工具的粗细预览统一成一条手绘风格的 S 形曲线：
	// 比直线更容易看出笔迹的粗细、平滑与端头形态
	float stroke = std::max(1.f, toolSub->getSliderVal());
	bool dash = false;
	bool soft = false;
	if (id == L"pen") {
		if (toolSub->isPenMarker) stroke *= ShapeLine::HighlighterWidthScale;
		// 荧光笔与软笔/虚线互斥：预览也按荧光笔的平头实线画
		soft = toolSub->isPenSoft && !toolSub->isPenFade && !toolSub->isPenMarker;
		dash = toolSub->isPenDash && !toolSub->isPenMarker;
	}
	else if (id == L"arrow") {
		dash = toolSub->isArrowDash;
	}
	else if (id == L"line") {
		dash = toolSub->isLineDash;
	}
	else if (id == L"rect") {
		dash = toolSub->isRectDash;
	}
	// 端头跟随实际工具：画笔本身是圆头（荧光笔是平头），箭头/标注看各自的「圆头」开关，闭合形状按平头
	const bool roundCap = (id == L"pen" && !toolSub->isPenMarker)
		|| (id == L"arrow" && toolSub->isArrowRound)
		|| (id == L"line" && toolSub->isLineRound);

	// 幅度控制得小一些：跨度够长、起伏平缓，接近手写的一笔
	const float amp = std::clamp(std::max(half * 0.18f, stroke * 0.6f), 6.f, half * 0.55f);
	std::vector<D2D1_POINT_2F> pts;
	std::vector<int64_t> times;
	constexpr int kSamples = 32;
	pts.reserve(kSamples + 1);
	times.reserve(kSamples + 1);
	for (int i = 0; i <= kSamples; ++i) {
		const float t = (float)i / (float)kSamples;
		pts.push_back({ x1 + (x2 - x1) * t, cy - std::sin(t * kPiPrev * 2.f) * amp });
		// 假时间：两端慢、中间快，软笔预览能看出粗细变化
		const float speed = 0.25f + 1.2f * std::sin(t * kPiPrev);
		times.push_back(times.empty() ? 0 : times.back() + (int64_t)std::max(4.f, 18.f / speed));
	}

	ComPtr<ID2D1Factory> factory = Ling::D2D::get()->d2dFactory;
	ComPtr<ID2D1StrokeStyle> style;
	const float sw = std::max(stroke, 1.f);
	const auto cap = roundCap ? D2D1_CAP_STYLE_ROUND : D2D1_CAP_STYLE_FLAT;
	if (dash) {
		float dashes[] = { 8.f / sw, 6.f / sw };
		factory->CreateStrokeStyle(
			D2D1::StrokeStyleProperties(cap, cap, cap,
				D2D1_LINE_JOIN_ROUND, 10.f, D2D1_DASH_STYLE_CUSTOM, 0.f),
			dashes, ARRAYSIZE(dashes), style.GetAddressOf());
	}
	else {
		factory->CreateStrokeStyle(
			D2D1::StrokeStyleProperties(cap, cap, cap, D2D1_LINE_JOIN_ROUND),
			nullptr, 0, style.GetAddressOf());
	}

	if (!dash && soft && roundCap) {
		// 软笔：只有填充轮廓能体现速度造成的粗细变化
		auto geo = FreehandStroke::outline(factory.Get(), pts, stroke, true, times);
		if (geo) ctx->FillGeometry(geo.Get(), brush.Get());
	}
	else {
		ComPtr<ID2D1PathGeometry> path;
		factory->CreatePathGeometry(path.GetAddressOf());
		ComPtr<ID2D1GeometrySink> sink;
		path->Open(sink.GetAddressOf());
		sink->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_HOLLOW);
		for (size_t i = 1; i < pts.size(); ++i) sink->AddLine(pts[i]);
		sink->EndFigure(D2D1_FIGURE_END_OPEN);
		sink->Close();
		ctx->DrawGeometry(path.Get(), brush.Get(), stroke, style.Get());
	}
	pop();
}

bool AnnotHost::dimensionToolActive() const
{
	if (!toolSub) return false;
	// 「标注」的尺寸形态：两个宿主同一个判据（line 工具组 + 线型 = 尺寸）
	return getCurToolId() == L"line" && toolSub->lineKind == ToolSub::LineDimension;
}

bool AnnotHost::penPendingAlive() const
{
	if (!pendingPen || !history) return false;
	for (auto& s : history->shapes) {
		if (s.get() == pendingPen && !s->isUndo) return true;
	}
	return false;
}

bool AnnotHost::penToolActive() const
{
	if (!pendingPen || !toolSub) return false;
	// 待收笔形状只能由“启动它的那个工具形态”继续落点。
	// 换形态后在这里返回 false，调用处会先收掉旧箭头，再让新形态正常落笔。
	if (pendingPenFormKey_ != toolSub->multiFormKey()) return false;
	const auto t = getCurToolId();
	if (t == L"arrow") return true;
	// 「标注」组的尺寸标注：固定两点一次成型，也属于可继续点按落笔的形态
	if (t == L"line" && toolSub->lineKind == ToolSub::LineDimension) return true;
	// 形状工具的「自定义形状」复用同一套钢笔点按
	return t == L"rect" && toolSub && toolSub->rectKind == ToolSub::CustomShape;
}

void AnnotHost::finalizePendingPen()
{
	if (!pendingPen) return;
	ShapeBase* shape = pendingPen;
	pendingPen = nullptr;
	shape->penClearPreview();
	// 点数不够（箭头 2 点 / 闭合形状 3 点）时不保留退化形状
	if (shape->penPointCount() < shape->penMinPoints() && history) history->removeShapeGroup(shape);
	else {
		shape->penFinish();
		updateDimensionPenLabel(shape);
	}
	refresh();
}

// 绘制中按删除键：只删一个锚点。指针停在某个锚点上就删它，否则删最后落的一个。
bool AnnotHost::penPendingDeleteAnchor()
{
	if (!penPendingActive()) return false;
	POINT p{};
	GetCursorPos(&p);
	ScreenToClient(annotInputHwnd(), &p);
	const auto img = toImgPos(p);
	if (!pendingPen->penRemoveAnchorAt((float)img.x, (float)img.y, dpi)) return false;
	refresh();
	applyAnnotCursor();
	return true;
}

// 绘制中按撤销：按操作步骤逐级退回（先恢复刚删的锚点，再退上一个落点、上一次拖动…）。
// 整条形状的撤销会把还没画完的形状一起撤掉，不是这里的语义。
bool AnnotHost::penPendingUndoAnchor()
{
	if (!penPendingActive()) return false;
	if (!pendingPen->penUndoStep()) return false;
	refresh();
	applyAnnotCursor();
	return true;
}

// 右键收笔：不追加锚点，直接以最后一次单击落下的锚点结束。
// 若按右键位置落点，末段方向会跟着右键位置随机改变，收笔处容易多出一段弯钩。
bool AnnotHost::finishPenStroke(const POINT& pos)
{
	(void)pos;
	if (!pendingPen) return false;
	if (!penPendingAlive()) {
		pendingPen = nullptr;
		return false;
	}
	ShapeBase* shape = pendingPen;
	pendingPen = nullptr;
	shape->penClearPreview();
	if (shape->penPointCount() < shape->penMinPoints() && history) history->removeShapeGroup(shape);
	else {
		shape->penFinish();   // 闭合类形状在这里首尾相连
		updateDimensionPenLabel(shape);
	}
	refresh();
	applyAnnotCursor();
	return true;
}

bool AnnotHost::annotDown(POINT pos, BOOL isRight)
{
	ensureHistory();
	dropStaleEditingText();
	// 画布落笔即收颜色面板：截图/贴图/图片编辑器的画布点击都走这里。
	if (toolSub) toolSub->closeColorPanelForDrawing();
	// 手写笔笔尾橡皮：按下即临时擦除，不改变当前工具与样式；抬笔自动回到原画笔。
	// 放在文字编辑 / 双击 / 钢笔点按之前，橡皮端不会被当成普通点击或触发右键退出。
	if (penEraserDown()) {
		if (editingText) editingText->finishEdit(false);
		if (pendingPen) finalizePendingPen();
		editStepTarget = nullptr;
		editStepBefore.clear();
		clearAnnotSelection();
		newShape = nullptr;
		shapeHover = nullptr;
		lastCreatedShape_ = nullptr;
		penErasing_ = true;
		annotPressPos = pos;
		hasDragged = false;
		annotMouseDown = true;
		annotDragIndex = -1;
		SetCapture(annotInputHwnd());
		const auto imgPos = toImgPos(pos);
		history->eraseAt((float)imgPos.x, (float)imgPos.y);
		refresh();
		applyAnnotCursor();
		return true;
	}
	// 序号 / 水印输入框的常态编辑：点画布就退出。左键不吞（照常落笔/选中），右键只收编辑
	if (toolSub && (toolSub->numberEditActive() || toolSub->watermarkEditActive())) {
		toolSub->endNumberEdit();
		toolSub->endWatermarkEdit();
		if (isRight) return true;
	}
	if (toolSub) toolSub->blurInputs();
	editStepTarget = nullptr;
	editStepBefore.clear();
	// 双击判定提前算：编辑文字时"再次双击 = 全选"也要用它（见下面的 editingText 分支）。
	// 时间戳只给左键记 —— 右键是"逐层退出"，不该打断双击序列
	POINT screenPos{};
	GetCursorPos(&screenPos);
	const auto now = GetTickCount64();
	const bool isDblClick = (now - annotLastDownTime <= GetDoubleClickTime())
		&& std::abs(screenPos.x - annotLastDownPos.x) <= GetSystemMetrics(SM_CXDOUBLECLK)
		&& std::abs(screenPos.y - annotLastDownPos.y) <= GetSystemMetrics(SM_CYDOUBLECLK);
	// 编辑中点到文字框内：仍然在编辑 —— 单击把插入符挪到点击处，双击（未全选时）全选。
	// 以前只有"插入符那一小条"不退出，点别处一律提交退出：想改一段话中间的一个字，
	// 只能把整段重打，用起来是割裂的（文本编辑器的公认手感是点哪插哪）。
	if (editingText) {
		const auto ip = toImgPos(pos);
		if (editingText->hitLabelBox((float)ip.x, (float)ip.y)) {
			// 已经全选时不再按双击处理：双击进编辑后紧跟的那一下单击要落插入符，
			// 否则这一下等于什么都没发生（用户看到的就是"点了没反应"）
			if (isDblClick && !editingText->selectAll_) editingText->selectAllText();
			else editingText->placeCaretAt((float)ip.x, (float)ip.y);
			positionImeWindow();
			// 这一下也记进双击序列：编辑中连点两下（双击）要能被识别成全选
			annotLastDownTime = now;
			annotLastDownPos = screenPos;
			return true;
		}
		editingText->finishEdit(false);
	}
	// finishEdit 可能因失焦先于本事件完成；吞掉紧随其后的点选/新建
	if (GetTickCount64() < annotSuppressUntil) {
		annotSuppressUntil = 0;
		clearAnnotSelection();
		return true;
	}
	if (isRight) {
		// 钢笔式笔画还没收笔：右键先把它收掉，不进入"逐层退出"
		if (finishPenStroke(pos)) return true;
		return annotRightClick();
	}
	annotLastDownTime = now;
	annotLastDownPos = screenPos;

	// 钢笔式点按：后续左键继续落锚点（Shift = 最近一段直线），不进入拖拽/点选
	if (pendingPen) {
		if (penPendingAlive() && penToolActive()) {
			const auto penImg = toImgPos(pos);
			// 绘制中双击锚点：在该锚点重新起笔 —— 前后两段各自求解、互不牵制（仍都是曲线）
			if (isDblClick) {
				if (auto* custom = castAs<ShapeCustom>(pendingPen)) {
					if (custom->toggleBreakAt((float)penImg.x, (float)penImg.y, dpi)) {
						annotLastDownTime = 0;   // 这一下不进双击序列，避免三连点又切回去
						annotMouseDown = false;
						refresh();
						applyAnnotCursor();
						return true;
					}
				}
			}
			// 绘制中按住已有锚点：拖这个锚点，不追加新点。
			// 这里在 annotDown 的通用 "annotMouseDown = true / SetCapture" 之前就返回了，
			// 必须自己把按下状态和捕获补上 —— 否则后续 move 走的是"预览"分支（拖动锚点无效），
			// 抬手也进不了锚点拖动的收尾分支。
			if (pendingPen->penAnchorBegin((float)penImg.x, (float)penImg.y, dpi)) {
				annotPressPos = pos;
				hasDragged = false;
				annotMouseDown = true;
				annotDragIndex = -1;
				SetCapture(annotInputHwnd());
				refresh();
				applyAnnotCursor();
				return true;
			}
			pendingPen->penAddPoint((float)penImg.x, (float)penImg.y,
				(GetKeyState(VK_SHIFT) & 0x8000) != 0);
			// 点回起点：锚点已接成闭环（起点只算一个锚点），直接自动收笔
			if (pendingPen && pendingPen->penWantsFinish()) {
				finishPenStroke(pos);
				return true;
			}
			annotMouseDown = false;
			refresh();
			applyAnnotCursor();
			return true;
		}
		finalizePendingPen();
	}

	// 双击落在线段"中间热区"（提示挖空那块）时，语义是"在这条线上打字"，不能走下面的
	// "双击切端点 free" —— 它会把这个双击吃掉（日志里 shaft=1 shaftDist=3.5 dbl=1 却
	// 插不进光标就是这个）。用悬停提示标志判断，它在按下前已经算好了；跳过这里之后，
	// 下面通用路径会自己处理"已有文字就编辑、没有就落笔"
	if (isDblClick && !editingText && !textMidHintActive) {
		// 双击是"针对某一个标注"的动作：多选先收成单选
		extraSelection_.clear();
		// 先判断"这一下双击是不是落在线上文字上"再决定撤不撤上一次落笔 ——
		// 顺序反了的话，双击箭头里的文字会先把箭头（或文字）undo 掉，表现就是
		// "重复编辑箭头里的文字，箭头整个不见了，只剩文字"
		const auto imgDbl = toImgPos(pos);
		const float dx = (float)imgDbl.x, dy = (float)imgDbl.y;
		// 找"双击点所在的线上文字"：命中线的（文字是整体的一部分）和正好选中文字的
		// 两种都要认 —— 尺寸/角度自带的文字都靠这条路进编辑，绝不能被 undo 吃掉
		auto labelUnder = [&](ShapeBase* host) -> ShapeText* {
			if (!host || !history) return nullptr;
			// 命中的直接就是文字/气泡：双击就是进编辑（不能先被 undo 掉）
			if (auto* t = castAs<ShapeText>(host))
				return t->hitLabelBox(dx, dy) ? t : nullptr;
			for (auto& s : history->shapes) {
				auto* t = castAs<ShapeText>(s.get());
				if (!t || s->isUndo || t->attachTo != host) continue;
				// 文字框是转过角度的（竖排/斜排），命中要按文字自己的朝向判
				if (t->hitLabelBox(dx, dy)) return t;
			}
			return nullptr;
		};
		ShapeText* dblText = labelUnder(shapeHover);
		if (!dblText) dblText = labelUnder(hitShapeAt(dx, dy));
		const bool dblLabel = (dblText != nullptr);
		if (prevPressCreatedShape && history && !dblLabel) history->undo();
		// 双击线段上的文字（文字是线段的一部分）：直接进文字编辑，
		// 不用先单独选中文字；线（以及尺寸/角度）必须原样留着
		if (dblText) {
			shapeHover = dblText;
			setEditingText(dblText);
			// 文字：双击即全选；气泡/爆裂：先落插入符（它们双击后一般还要补字）
			dblText->startEdit(!dblText->isFrame());
			annotMouseDown = false;
			return true;
		}
		// 双击箭头/线段端点切换 free（绕对端旋转 ↔ 自由拖点）；
		// 自定义形状：双击锚点在「直角 / 弧形」之间切换
		if (shapeHover) {
			if (auto* a = castAs<ShapeArrow>(shapeHover)) {
				if (a->toggleFreeEndpoint(dx, dy)) return true;
			}
			else if (auto* l = castAs<ShapeLine>(shapeHover)) {
				if (l->toggleFreeEndpoint(dx, dy)) return true;
			}
			else if (auto* c = castAs<ShapeCustom>(shapeHover)) {
				if (c->toggleStraightAt(dx, dy, dpi)) return true;
			}
			else if (auto* m = castAs<ShapeMagnifier>(shapeHover)) {
				if (m->toggleLinkMode(dx, dy)) return true;
			}
		}
		if (auto* hit = hitShapeAt(dx, dy)) {
			if (auto* txt = castAs<ShapeText>(hit)) {
				shapeHover = txt;
				// 同一条规则：文字双击即全选，气泡/爆裂先落插入符
				txt->startEdit(!txt->isFrame());
				annotMouseDown = false;
				return true;
			}
			if (auto* a = castAs<ShapeArrow>(hit)) {
				shapeHover = a;
				if (a->toggleFreeEndpoint(dx, dy)) return true;
			}
			else if (auto* l = castAs<ShapeLine>(hit)) {
				shapeHover = l;
				if (l->toggleFreeEndpoint(dx, dy)) return true;
			}
			else if (auto* c = castAs<ShapeCustom>(hit)) {
				shapeHover = c;
				if (c->toggleStraightAt(dx, dy, dpi)) return true;
			}
			else if (auto* m = castAs<ShapeMagnifier>(hit)) {
				shapeHover = m;
				if (m->toggleLinkMode(dx, dy)) return true;
			}
		}
		if (annotDoubleClick()) return true;
	}

	annotPressPos = pos;
	annotMouseDown = true;
	hasDragged = false;
	annotDragIndex = -1;
	SetCapture(annotInputHwnd());

	const auto tool = getCurToolId();
	auto imgPos = toImgPos(pos);
	const bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
	const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

	// 多选：组柄 / 角外旋转圈优先，且与光标判定用同一条规则（不要求空工具）——
	// 否则会出现"悬停给了旋转光标，按下去却当成点空白把整组选中取消了"。
	// 框内整组拖动仍是空工具专属：选了工具时框内要能继续画。
	if (hasMultiSelection()) {
		if (ShapeBase::rectEmpty(groupBox_)) syncGroupBoxFromSelection();
		const float ix = (float)imgPos.x, iy = (float)imgPos.y;
		// 和普通矩形控件同一套：先命中 8 个缩放柄，再判角外旋转圈，最后框内移动
		const int handle = hitGroupHandle(ix, iy);
		if (handle >= 0) {
			beginGroupScale(handle, imgPos);
			return true;
		}
		if (hitGroupRotateCorner(ix, iy) >= 0) {
			beginGroupTransform(true, imgPos);
			return true;
		}
		if (tool.empty()) {
			if (auto* hit = hitShapeAt(ix, iy); hit && isShapeSelected(hit)) {
				// 多选下 Ctrl/Shift+点已选标注：从选择里去掉，不进入整组拖动
				if (ctrlDown || shiftDown) {
					toggleShapeInSelection(hit);
					annotMouseDown = false;
					ReleaseCapture();
					return true;
				}
				beginGroupTransform(false, imgPos);
				return true;
			}
			else if (hit && (ctrlDown || shiftDown)) {
				// 组框内部压着的未选标注：Ctrl/Shift+点仍可加选
				toggleShapeInSelection(hit);
				annotMouseDown = false;
				ReleaseCapture();
				return true;
			}
			if (groupBoxContains(ix, iy)) {
				beginGroupTransform(false, imgPos);
				return true;
			}
		}
	}

	// 角度三点式：上一笔没画完时，下一次点击/拖拽继续给这条角度（点、拖都行）
	if (pendingAngle) {
		bool alive = false;
		if (history) {
			for (auto& s : history->shapes)
				if (s.get() == pendingAngle && !s->isUndo) { alive = true; break; }
		}
		if (!alive) pendingAngle = nullptr;
		else if (tool != L"line" || !toolSub || toolSub->lineKind != ToolSub::LineAngle) {
			// 换工具了：放弃衔接；只落了一个点的退化形状直接删掉
			if (pendingAngle->anglePointCount() < 2) history->removeShape(pendingAngle);
			pendingAngle = nullptr;
		}
		else {
			newShape = pendingAngle;
			shapeHover = pendingAngle;
			shapeHover->mouseDown((float)imgPos.x, (float)imgPos.y);
			// 第三点一落就显示角度：文字先挂上，拖动中由 updateAngleLabel 实时改写
			if (pendingAngle->angleComplete())
				ensureShaftText(pendingAngle, pendingAngle->angleLabelText(), pendingAngle->angleLabelFontPx());
			lockAnnotDragFromHover();
			refresh();
			return true;
		}
	}

	if (tool == L"eraser") {
		clearAnnotSelection();
		newShape = nullptr;
		history->eraseAt((float)imgPos.x, (float)imgPos.y);
		return true;
	}

	// 水印/包浆：选工具已 sync，画布点击不新建
	if (tool == L"watermark" || tool == L"patina") {
		if (auto* hit = hitShapeAt((float)imgPos.x, (float)imgPos.y)) {
			newShape = nullptr;
			shapeHover = hit;
			shapeHover->mouseDown((float)imgPos.x, (float)imgPos.y);
			lockAnnotDragFromHover();
			refresh();
			return true;
		}
		clearAnnotSelection();
		newShape = nullptr;
		annotMouseDown = false;
		ReleaseCapture();
		// 水印：输入文字后点空白处只收起属性栏、水印保留；
		// **工具保持选中**（图标不灭）——水印还在画面上生效，显示成"没在用"是错的。
		// 没输入文字则单击直接关掉水印（连图标一起复位）。
		if (tool == L"watermark" && toolCap && !toolCap->curId.empty()) {
			if (!watermarkHasText()) {
				toolCap->cancelSelect(true);
			}
			else {
				collapseWatermarkBar();
			}
		}
		return true;
	}

	// 文本工具按下点是否落在某条箭头/线段的中间？这里**现场算**，不看悬停提示的标志位 ——
	// 换到文本工具后第一下点击往往没经过一次 mousemove，标志位还是 false，于是那一下就漏了
	// （既没跳过"命中已有标注"，也没把文字挂到线上，看着就像这功能根本没做）
	ShapeBase* shaftHost = nullptr;
	float shaftMx = 0.f, shaftMy = 0.f;   // 命中线段的中点（文字就用它当落笔点）
	float shaftBest = 1e9f;
	if (tool == L"text" && history) {
		for (auto& s : history->shapes) {
			if (!s || s->isUndo) continue;
			float mx = 0.f, my = 0.f;
			bool ok = false, big = false;
			if (auto* a = castAs<ShapeArrow>(s.get())) { ok = a->shaftMidPoint(mx, my); big = a->noShaftLabel(); }
			else if (auto* l = castAs<ShapeLine>(s.get())) { ok = l->shaftMidPoint(mx, my); }
			if (!ok || big) continue;
			const float tol = 18.f * dpi;
			const float dx = std::abs((float)imgPos.x - mx), dy = std::abs((float)imgPos.y - my);
			// 取"最近"的一条，不能 break：多条箭头时先命中的那条会把后面那条的点击吃掉
			// （表现就是"第二个箭头点了没用、插不进光标"）
			if (dx <= tol && dy <= tol && dx + dy < shaftBest) {
				shaftBest = dx + dy;
				shaftHost = s.get();
				shaftMx = mx;
				shaftMy = my;
			}
		}
	}

	// 这条线上已经有字了：点一下直接进编辑（不再造第二条文字）
	if (shaftHost && history) {
		for (auto& s : history->shapes) {
			auto* t = castAs<ShapeText>(s.get());
			if (t && t->attachTo == shaftHost) {
				// 不要动 shapeHover：它得继续是那条线（线条的 hoverDraggerIndex 才不会失配，
				// 否则下一次点它会被当成"新箭头落笔"→ 线被 setTwo(点,点) 缩成一团）
				annotMouseDown = false;
				ReleaseCapture();
				setEditingText(t);
				t->startEdit();
				return true;
			}
		}
	}

	// 按下时先命中已有标注（空工具也能点选），未命中才落笔
	// 录屏工具启用时跳过点选，直接落笔，避免标注过程中拖到旧图形
	// 文本工具落在线段中间时要例外：那儿就是要打字，不能被"命中已有箭头"抢走
	const bool textOnShaft = (shaftHost != nullptr);
	// 可连形状二次选中后的连线控点：已有连线的起点控点被点中 → 选中那条箭头（Delete 删除）；
	// 否则鼠标压在形状边缘的新建控点上 → 按住拖出一条绑定箭头。
	ShapeBase* linkHitArrow = nullptr;
	if (ShapeBase* selTarget = selectedLinkTarget(); selTarget && !annotSkipHitSelect() && !altForceDraw()) {
		selTarget->mouseMove((float)imgPos.x, (float)imgPos.y);
		const int hdi = selTarget->hoverDraggerIndex;
		if (!(hdi >= 0 && hdi != 8)) {
			D2D1_POINT_2F dot{};
			float best = 12.f * dpi;
			for (auto& s : history->shapes) {
				if (!s || s->isUndo || s->isEphemeral()) continue;
				if (s->linkStartShape() != selTarget) continue;
				if (!s->linkStartPoint(dot)) continue;
				const float d = std::hypot((float)imgPos.x - dot.x, (float)imgPos.y - dot.y);
				if (d <= best) {
					best = d;
					linkHitArrow = s.get();
				}
			}
			if (!linkHitArrow && ShapeLink::edgePointToward(selTarget, (float)imgPos.x, (float)imgPos.y, dot)
				&& std::hypot((float)imgPos.x - dot.x, (float)imgPos.y - dot.y) <= 33.f * dpi) {
				beginLinkArrowFromShape(selTarget, dot);
				return true;
			}
		}
	}
	linkPressTarget = nullptr;
	if (!annotSkipHitSelect() && !textOnShaft && !altForceDraw()) {
		if (auto* hit = linkHitArrow ? linkHitArrow : hitShapeAt((float)imgPos.x, (float)imgPos.y)) {
			// 文本工具：马赛克这类"整块铺满的背景"不抢这一下，直接往下走"落笔造文字"，
			// 于是"先马赛克、后文字"能正常叠起来（文字压在马赛克上）。
			// 尺寸工具：矩形仅作为底图，不抢占此次操作，直接落笔画尺寸线。
			const bool rectIgnored = dimensionToolActive() && castAs<ShapeRect>(hit);
			if (!textToolIgnoresShape(tool, hit) && !rectIgnored) {
				newShape = nullptr;
				const bool wasSelected = isShapeSelected(hit);
				if (!wasSelected) {
					// 空工具 + Ctrl/Shift：加选/减选，不进入拖动
					if (tool.empty() && (ctrlDown || shiftDown)) {
						toggleShapeInSelection(hit);
						annotMouseDown = false;
						ReleaseCapture();
						return true;
					}
					extraSelection_.clear();
					if (auto* a = castAs<ShapeArrow>(shapeHover)) a->resetFree();
					else if (auto* l = castAs<ShapeLine>(shapeHover)) l->resetFree();
					shapeHover = hit;
					refresh();
				}
				// 记录候选：抬手且确认是点选而非拖动后，再载入属性。
				// 已选中的形状再点一下也照常载入（保证属性栏始终跟着当前选中的标注走）。
				styleLoadCandidate = hit;
				// 记录编辑前几何：本次若拖动/缩放/旋转，抬手时作为独立一步进撤销栈
				editStepTarget = hit;
				editStepBefore = hit->editSnapshot();
				if (wasSelected) {
					shapeHover->mouseDown((float)imgPos.x, (float)imgPos.y);
					lockAnnotDragFromHover();
				}
				else {
					// 首次点选：无论按下位置，均按整体移动处理；
					// 拖边与缩放需在松开后重新将指针停在边缘（此时标注已选中）再次按下。
					hit->hoverDraggerIndex = 8;
					hit->mouseDown((float)imgPos.x, (float)imgPos.y);
					lockAnnotDragFromHover();
				}
				return true;
			}
		}
	}

	// 锚点模式：在画布空白处拖也框选「当前选中形状」的锚点（自定义形状 / 箭头）。
	// 不先按到形状上也能框；也不要求先收起工具 —— 锚点模式下画布拖拽就是框选锚点，
	// 否则工具还开着时这一下会被当成"继续落笔/画新形状"。
	if (anchorModeActive() && !hasMultiSelection()) {
		if (shapeHover && shapeHover->anchorEditable()) {
			const auto ip = toImgPos(pos);
			// 只在形状周围一圈接管：离得远的按下照常走画布/落笔，别把整张画布都变成框选
			const auto b = shapeHover->bounds();
			const float pad = 24.f * dpi;
			const bool inReach = b.right > b.left && b.bottom > b.top
				&& (float)ip.x >= b.left - pad && (float)ip.x <= b.right + pad
				&& (float)ip.y >= b.top - pad && (float)ip.y <= b.bottom + pad;
			if (inReach && shapeHover->anchorMarqueeBegin((float)ip.x, (float)ip.y)) {
				annotPressPos = pos;
				hasDragged = false;
				annotMouseDown = true;
				annotDragIndex = -1;
				SetCapture(annotInputHwnd());
				return true;
			}
		}
	}

	// 有工具时保留二次选中载入的样式供新标注使用；无工具时还原默认值。
	clearAnnotSelection(!tool.empty());
	newShape = nullptr;

	if (tool.empty()) {
		// 贴图挪窗 / 长图平移等宿主手势优先；没人接管且有标注可框时才开始框选。
		// 画布上没有任何标注 → 保持原行为（不起框）。
		if (annotEmptyToolDrag(pos)) return true;
		if (hasSelectableShapes()) {
			beginMarquee(imgPos);
			return true;
		}
		annotMouseDown = false;
		ReleaseCapture();
		return true;
	}

	// 文本工具落在线段中间：把文字挂到这条箭头/线段上（之后跟着它移动，见 paintShapes）
	// 落笔点使用鼠标位置，保持所见即所得
	shapeHover = history->createShape(tool, imgPos.x, imgPos.y);
	newShape = shapeHover;
	if (toolSub) {
		// 样式已实际应用于新标注：采纳该样式，不再回退；未创建成功则还原。
		if (shapeHover) toolSub->commitShapeStylePreview();
		else toolSub->endShapeStylePreview();
	}
	// 落笔位置正好在线段中间：给文字开洞（线断在字两边）+ 挂到线上（始终中心对齐、一律横排）
	if (shapeHover && shaftHost) {
		if (auto* t = castAs<ShapeText>(shapeHover)) {
			t->punchBg = true;
			t->attachTo = shaftHost;
			float mx = shaftMx, my = shaftMy;   // 用扫描时记下的中点（不再重算）
			if (auto* a = castAs<ShapeArrow>(shaftHost)) { a->shaftMidPoint(mx, my); }
			else if (auto* l = castAs<ShapeLine>(shaftHost)) { l->shaftMidPoint(mx, my); }
			t->setAttachPose(mx, my);   // 立刻摆正，别等下一帧
		}
		textMidHintActive = false;
		refresh();
	}

	if (!shapeHover) {
		annotMouseDown = false;
		ReleaseCapture();
	}
	else {
		lockAnnotDragFromHover();
	}
	return true;
}

void AnnotHost::annotMove(POINT pos)
{
	if (!history) return;
	// Ling 的 mouseLeave 用 INT_MAX 哨兵表示“光标已离开窗口”。不能把它当真实坐标：
	// 钢笔点按/箭头预览会把最后一段拉到无穷远（贴图编辑时尤其明显）。
	if (pos.x == INT_MAX || pos.y == INT_MAX) return;
	if (penErasing_) {
		// 接触已结束（或后续变成鼠标/触摸消息）：必须先退出擦除，不能把悬停移动也当成擦除。
		// 正常情况下 mouse-up 会走 annotUp 收尾；这里兜底捕获丢失 / 抬笔消息缺失。
		const auto penSample = Ling::PenInput::latest();
		if (!Ling::PenInput::fromPenMessage() || (penSample.valid && !penSample.inContact)) {
			penErasing_ = false;
			annotMouseDown = false;
			annotDragIndex = -1;
			hasDragged = false;
			ReleaseCapture();
			applyAnnotCursor();
			return;
		}
		if (pos.x != annotPressPos.x || pos.y != annotPressPos.y) hasDragged = true;
		const auto img = toImgPos(pos);
		history->eraseAt((float)img.x, (float)img.y);
		return;
	}
	if (toolSub) toolSub->blurInputs();
	if (editingText && textBox && textBox->isPosIn(pos)) return;
	auto imgPos = toImgPos(pos);
	const auto tool = getCurToolId();

	// 钢笔式笔画：未收笔前，鼠标位置只作为预览落点（Shift = 预览为直线）
	if (pendingPen) {
		if (!penPendingAlive() || !penToolActive()) {
			finalizePendingPen();
		}
		else if (annotMouseDown) {
			// 绘制中拖动已落下的锚点
			pendingPen->penAnchorDrag((float)imgPos.x, (float)imgPos.y);
		}
		else {
			pendingPen->penPreviewPoint((float)imgPos.x, (float)imgPos.y,
				(GetKeyState(VK_SHIFT) & 0x8000) != 0);
			updateDimensionPenLabel(pendingPen);
			refresh();
		}
	}

	if (marqueeActive_) {
		updateMarquee(imgPos);
		refresh();
		return;
	}
	if (groupScaleActive_) {
		updateGroupScale(imgPos);
		applyAnnotCursor();
		return;
	}
	if (groupMoveActive_ || groupRotateActive_) {
		updateGroupTransform(imgPos, groupRotateActive_);
		applyAnnotCursor();
		return;
	}

	if (annotMouseDown) {
		if (tool.empty() && !shapeHover) {
			annotEmptyToolDrag(pos);
			return;
		}
		if (tool == L"eraser") {
			if (pos.x != annotPressPos.x || pos.y != annotPressPos.y) hasDragged = true;
			history->eraseAt((float)imgPos.x, (float)imgPos.y);
			return;
		}
		if (shapeHover) {
			if (pos.x != annotPressPos.x || pos.y != annotPressPos.y) hasDragged = true;
			applyLockedAnnotDrag();
			// 第一次拖动：把压着它的包浆帧外重烘一次，并让 rebuild 暂时跳过这个标注，
			// 之后每帧由 paintShapes 把它画到包浆之上（位置实时跟手）。
			// 只在第一次重烘：位图里已经排除了这个标注，后续移动不需要重烘。
			if (patinaSkipShape_ != shapeHover) {
				patinaSkipShape_ = shapeHover;
				invalidatePatinaAbove(shapeHover);
			}
			shapeHover->mouseDrag((float)imgPos.x, (float)imgPos.y);
			// 尺寸：自带文字跟着线长实时刷新 —— 创建中和之后的二次编辑拖动都要刷新。
			// 以形状自身是否为尺寸为准（不依赖当前工具），用户改过的文字由 setAutoText 拦住。
			if (auto* ar = castAs<ShapeArrow>(shapeHover); ar && ar->isDimension()) {
				const std::wstring label = dimensionTextFor(ar);
				if (auto* t = ensureShaftText(ar, label, 24.f * dpi))
					t->setAutoText(label);
			}
			// 角度：ShapeLine::mouseDrag 里已经调 updateAngleLabel()
			// 拖动中也要刷起点提示点（连线时它跟着箭头起点沿边缘滑）
			updateLinkHints(imgPos, tool);
			// 拖动中不重算上层的模糊/马赛克：每次重算都要回读像素 + 模糊，层数一多会明显卡顿。
			// 抬手时（mouseUp）会有一次精确重算，拖动期间上层保持上一帧即可。
			refresh();
			applyAnnotCursor();
		}
		return;
	}

	// 未按下：刷新命中以驱动光标（选中态控点 + 未选中悬停手型）
	updateTextMidHint(imgPos, tool);
	updateLinkHints(imgPos, tool);
	if (shapeHover && !shapeHover->isUndo) {
		const int prev = shapeHover->hoverDraggerIndex;
		shapeHover->mouseMove((float)imgPos.x, (float)imgPos.y);
		if (prev != shapeHover->hoverDraggerIndex) setTimer(800, 100);
	}
	applyAnnotCursor();
	// 序号跟手预览需每帧重绘
	if (numberCursorFollow || getCurToolId() == L"number") refresh();
}

void AnnotHost::annotUp(POINT pos, BOOL isRight)
{
	if (penErasing_) {
		penErasing_ = false;
		annotMouseDown = false;
		annotDragIndex = -1;
		hasDragged = false;
		ReleaseCapture();
		applyAnnotCursor();
		refresh();
		return;
	}
	// 拖拽时被包浆跳过的标注，松手后要按最终几何重新烘进去。放到函数退出时统一做：
	// 本函数有不少早退分支，手工在每个 return 前重烘既易漏又会和
	// refreshFiltersAbove 重复。refreshFiltersAbove 这里只处理马赛克，包浆交给 guard。
	struct PatinaResetGuard {
		AnnotHost* self;
		~PatinaResetGuard() { if (self && self->patinaSkipShape_) self->clearPatinaSkip(); }
	} patinaResetGuard{ this };
	if (isRight) return;
	// 绘制中按在锚点上：抬手时可能是一次单击（在起点上 = 收笔闭合），也可能是刚拖完
	if (pendingPen && annotMouseDown) {
		const auto img = toImgPos(pos);
		pendingPen->penAnchorEnd((float)img.x, (float)img.y);
		annotMouseDown = false;
		annotDragIndex = -1;
		ReleaseCapture();
		if (pendingPen && pendingPen->penWantsFinish()) {
			finishPenStroke(pos);   // 单击起点：已经接成闭环，直接收笔
			return;
		}
		// 按下/拖动期间隐藏的预览段立刻按当前指针位置接回来（不用等下一次移动）
		pendingPen->penPreviewPoint((float)img.x, (float)img.y,
			(GetKeyState(VK_SHIFT) & 0x8000) != 0);
		refresh();
		applyAnnotCursor();
		return;
	}
	if (marqueeActive_) {
		finishMarquee();
		annotMouseDown = false;
		annotDragIndex = -1;
		ReleaseCapture();
		applyAnnotCursor();
		return;
	}
	if (groupMoveActive_ || groupRotateActive_ || groupScaleActive_) {
		finishGroupTransform();
		annotMouseDown = false;
		annotDragIndex = -1;
		ReleaseCapture();
		applyAnnotCursor();
		return;
	}
	// 取走本次按下的编辑快照：早退路径也不会留下陈旧状态
	ShapeBase* editTarget = editStepTarget;
	std::vector<float> editBefore = std::move(editStepBefore);
	editStepTarget = nullptr;
	editStepBefore.clear();
	annotMouseDown = false;
	annotDragIndex = -1;
	ReleaseCapture();
	if (!history) return;
	auto justCreated = newShape;
	newShape = nullptr;
	prevPressCreatedShape = false;
	// 松手即"停悬"：拖动中提示点跟着起点，松手后要立刻按"鼠标底下是谁"重算 ——
	// 从 A 连到 B、在 B 上松手，这时 B 就该显示起点了（不用等鼠标再动一下）
	updateLinkHints(toImgPos(pos), getCurToolId());

	if (getCurToolId().empty() && !shapeHover) {
		annotAfterEmptyToolUp();
		return;
	}
	if (!shapeHover) return;
	// "没拖"的判定给一点手抖余量：1~2px 的抖动不该被当成"画了一条"（否则箭头会被撑到最短长度，
	// 而"点一下选中形状"也就失灵了）
	const float jitter = 3.f * dpi;
	const bool tinyMove = std::abs((float)(pos.x - annotPressPos.x)) <= jitter
		&& std::abs((float)(pos.y - annotPressPos.y)) <= jitter;
	if (shapeHover == justCreated && (tinyMove || !hasDragged) && !shapeHover->isValidWithoutDrag()) {
		// 左键点按（没拖）：箭头/线段进入钢笔式点按，等后续锚点与右键收笔
		if (!linkPressTarget) {
			const auto penPos = toImgPos(annotPressPos);
			if (shapeHover->penBegin((float)penPos.x, (float)penPos.y)) {
				pendingPen = shapeHover;
				pendingPenFormKey_ = toolSub ? toolSub->multiFormKey() : 0;
				if (justCreated) justCreated->isDraft = false;
				lastCreatedShape_ = shapeHover;
				shapeHover = nullptr;
				newShape = nullptr;
				onHistoryChanged();
				refresh();
				applyAnnotCursor();
				return;
			}
		}
		// 整体删：拖拽中可能已经挂了自带文字（尺寸），空线不能把文字孤零零留下
		history->removeShapeGroup(shapeHover);
		// 这一下本来是"从形状里起笔连线"但没拖（就是单击）：那条空线删掉，改成**选中那个形状**。
		// 于是箭头工具下"点一下=选中、按住拖=连线"，选中之后再按住拖就是移动它
		if (linkPressTarget && history) {
			shapeHover = linkPressTarget;
			refresh();
			applyAnnotCursor();
		}
		linkPressTarget = nullptr;
		return;
	}
	linkPressTarget = nullptr;
	prevPressCreatedShape = (shapeHover == justCreated);
	auto imgPos = toImgPos(pos);
	shapeHover->mouseUp((float)imgPos.x, (float)imgPos.y);
	// 自定义形状：按住拖动再松手 = 首个锚点落在松手处，直接接入点按流程。
	// 之前拖拽松手会把空形状删掉，等于只能"单击"起笔。
	if (justCreated && castAs<ShapeCustom>(shapeHover) && shapeHover->penPointCount() == 0) {
		const auto penPos = toImgPos(pos);
		if (shapeHover->penBegin((float)penPos.x, (float)penPos.y)) {
			pendingPen = shapeHover;
			pendingPenFormKey_ = toolSub ? toolSub->multiFormKey() : 0;
			justCreated->isDraft = false;
			lastCreatedShape_ = shapeHover;
			prevPressCreatedShape = false;   // 形状已经进入点按流程，不再算"刚建好待撤销"
			shapeHover = nullptr;
			onHistoryChanged();
			refresh();
			applyAnnotCursor();
			return;
		}
		history->removeShapeGroup(shapeHover);
		shapeHover = nullptr;
		refresh();
		return;
	}
	// 拖动/缩放/旋转已有标注 = 一步编辑：几何真的变了才进撤销栈
	if (!justCreated && editTarget && editTarget == shapeHover) {
		const auto after = editTarget->editSnapshot();
		if (hasDragged && !after.empty() && after != editBefore)
			history->addEditStep(editTarget, editBefore, after);
	}
	// 抬手后按最终几何再采样一次（拖拽中已经跟手重算，这里收个尾更稳）
	refreshFiltersAbove(shapeHover, false);

	// 尺寸：自带文字（拖拽中已经挂上，这里只兜底刷新；用户改过的文字不会被覆盖）
	if (justCreated) {
		if (auto* ar = castAs<ShapeArrow>(shapeHover); ar && ar->isDimension()) {
			const std::wstring label = dimensionTextFor(ar);
			if (auto* t = ensureShaftText(ar, label, 24.f * dpi))
				t->setAutoText(label);
		}
	}

	// 角度三点式：没画完就挂起等第三点；画完则确保自动测量的角度文字已挂上
	if (justCreated) {
		if (auto* ln = castAs<ShapeLine>(shapeHover); ln && ln->isAngle()) {
			if (!ln->angleComplete()) {
				pendingAngle = ln;
			}
			else {
				pendingAngle = nullptr;
				ensureShaftText(ln, ln->angleLabelText(), ln->angleLabelFontPx());
				ln->updateAngleLabel();
			}
		}
	}

	// 共用：画完一律不立刻出控点；再次点击才选中（文字编辑靠 editingText，不靠选中态）
	if (justCreated) {
		lastCreatedShape_ = justCreated;
		shapeHover = nullptr;
		justCreated->isDraft = false;
		onHistoryChanged();
	}
	// 仅纯点选（无拖动）才载入标注样式；拖动 / 缩放 / 旋转只修改几何，不影响工具默认值。
	// 交由定时器延后一拍执行，避免在鼠标抬起消息中重排属性栏。
	if (styleLoadCandidate && styleLoadCandidate == shapeHover
		&& std::abs(pos.x - annotPressPos.x) <= 3
		&& std::abs(pos.y - annotPressPos.y) <= 3) {
		setTimer(1, 214);
	}
	styleLoadCandidate = nullptr;
	refresh();
	applyAnnotCursor();
}

void AnnotHost::annotKey(UINT key)
{
	dropStaleEditingText();
	if (editingText) {
		// 与双击全选同一套状态（selectAll_ 蓝底白字）；编辑态所有键都先到这里，
		// 不会落到命令表里被当成"截图工具"的 Ctrl+A。
		const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
		if (ctrl && key == 'A') editingText->selectAllText();
		// 编辑态的剪贴板快捷键要和一般输入框一致：Ctrl+C 复制 / Ctrl+X 剪切 / Ctrl+V 粘贴，
		// 且都优先于命令表，不会被当成「复制标注 / 粘贴形状」。
		else if (ctrl && key == 'C') copySelectedTextToClipboard(false);
		else if (ctrl && key == 'X') copySelectedTextToClipboard(true);
		// 编辑文字时 Ctrl+V = 粘贴文字（不是粘贴标注）；没有编辑框时 Ctrl+V 仍走粘贴形状
		else if (ctrl && key == 'V') pasteTextFromClipboard();
		else if (key == VK_ESCAPE) editingText->finishEdit();
		else if (key == VK_BACK) editingText->backspace();
		else if (key == VK_DELETE) editingText->deleteForward();
		else if (key == VK_LEFT) editingText->moveCaret(-1);
		else if (key == VK_RIGHT) editingText->moveCaret(1);
		else if (key == VK_HOME) editingText->moveCaretTo(false);
		else if (key == VK_END) editingText->moveCaretTo(true);
		else if (key == VK_RETURN) editingText->insertText(L"\n");
		if (editingText && editingText->isEditingNow()) positionImeWindow();
		return;
	}
	if (!history) return;
	bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
	const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
	if (ctrl && key == 'Z') {
		// 与「系统按键」约定一致：Ctrl+Z 撤销、Ctrl+Shift+Z 重做。
		// 绘制中（钢笔未收笔）只退/进"落点"这一级：不能把还没画完的形状整条撤掉。
		if (penPendingActive()) {
			if (!shift) penPendingUndoAnchor();
			return;
		}
		if (shift) history->redo();
		else history->undo();
	}
	else if (key == VK_DELETE || key == VK_BACK) {
		// 绘制中：只删一个锚点（指针下的，没有就删最后落的），不删整条形状
		if (penPendingDeleteAnchor()) return;
		// 序号尾巴被动过：先把尾巴复位到初始位置与长度，这一次按键不当"删除"
		if (!hasMultiSelection() && shapeHover && shapeHover->retractTail()) return;
		if (!hasMultiSelection()) {
			history->removeHoverShape();
		}
		else {
			const auto targets = selectedShapes();
			clearAnnotSelection();
			for (auto* t : targets) {
				// 前一个目标可能把线上文字/宿主一起带走了：先确认还在列表里，避免对已释放对象做虚调用
				bool alive = false;
				for (auto& s : history->shapes) {
					if (s.get() == t && !s->isUndo) { alive = true; break; }
				}
				if (alive) history->removeShapeGroup(t);
			}
			pruneAnnotSelection();
			refresh();
		}
	}
	else if (key == VK_ESCAPE) clearAnnotSelection();
}

namespace {
	// 标注复制缓冲：应用内共享，不写系统剪贴板 —— 因此不会进剪贴板历史。
	// 故意用 new 且不释放：进程退出时静态析构与 D2D 设备的销毁顺序不可控，
	// 缓冲里的形状可能还挂着设备资源，交给进程退出统一回收。
	std::vector<std::unique_ptr<ShapeBase>>* shapeClipboard()
	{
		static auto* v = new std::vector<std::unique_ptr<ShapeBase>>();
		return v;
	}
	// 复制发生在哪个画布：同一个画布连续粘贴依次错开，跨画布则落到视口中央
	AnnotHost* shapeClipboardOwner{ nullptr };
	int shapeClipboardPastes{ 0 };
}

void AnnotHost::clearShapeClipboard()
{
	shapeClipboard()->clear();
	shapeClipboardOwner = nullptr;
	shapeClipboardPastes = 0;
}

bool AnnotHost::copySelectedShapes()
{
	if (!history) return false;
	const auto targets = selectedShapes();
	if (targets.empty()) return false;
	auto* buf = shapeClipboard();
	buf->clear();
	for (auto& c : cloneShapesForHost(nullptr, targets)) {
		// 视口滤镜（水印 / 包浆）铺满整张底图，不属于"某几条标注"，不跟着复制
		if (c->isViewportFilter()) continue;
		buf->push_back(std::move(c));
	}
	if (buf->empty()) return false;
	shapeClipboardOwner = this;
	shapeClipboardPastes = 0;
	return true;
}

bool AnnotHost::pasteShapes()
{
	auto* buf = shapeClipboard();
	if (!history || buf->empty()) return false;
	auto clones = cloneShapesForHost(this, *buf);
	if (clones.empty()) return false;

	// 落点：同一个画布上粘贴 → 每次往右下错开 24，像"复制了一份"；
	// 跨画布粘贴 → 放到当前视口中央，保证一定看得见
	D2D1_RECT_F box{};
	bool hasBox = false;
	for (auto& c : clones) {
		const auto b = c->bounds();
		if (ShapeBase::rectEmpty(b)) continue;
		box = hasBox ? ShapeBase::unionRect(box, b) : b;
		hasBox = true;
	}
	if (hasBox) {
		float dx = 0.f, dy = 0.f;
		if (shapeClipboardOwner == this) {
			++shapeClipboardPastes;
			dx = dy = 24.f * (float)shapeClipboardPastes;
		}
		else {
			D2D1_RECT_F view = annotContentRect();
			if (ShapeBase::rectEmpty(view)) {
				const float s = scale > 0.f ? scale : 1.f;
				view = D2D1::RectF(0.f, 0.f, (float)w / s, (float)h / s);
			}
			dx = (view.left + view.right) * 0.5f - (box.left + box.right) * 0.5f;
			dy = (view.top + view.bottom) * 0.5f - (box.top + box.bottom) * 0.5f;
		}
		if (dx != 0.f || dy != 0.f) {
			for (auto& c : clones) c->translateBy(dx, dy);
		}
	}

	clearAnnotSelection();
	std::vector<ShapeBase*> added;
	added.reserve(clones.size());
	for (auto& c : clones) {
		auto* raw = c.get();
		history->shapes.push_back(std::move(c));
		added.push_back(raw);
	}
	// 粘完直接选中整组，可以马上拖动 / 改样式
	shapeHover = added.front();
	for (size_t i = 1; i < added.size(); ++i) extraSelection_.push_back(added[i]);
	syncGroupBoxFromSelection();
	onHistoryChanged();
	refresh();
	return true;
}

bool AnnotHost::getAnnotPixels(std::vector<BYTE>& pixels, D2D1_SIZE_U& size,
	const D2D1_RECT_F* crop, bool includeShapes)
{
	if (!screenImg) return false;
	if (editingText) editingText->finishEdit();
	auto imgSize = screenImg->GetPixelSize();
	UINT32 outW = imgSize.width, outH = imgSize.height;
	UINT32 srcX = 0, srcY = 0;
	if (crop) {
		srcX = (UINT32)std::max(0.f, std::floor(crop->left));
		srcY = (UINT32)std::max(0.f, std::floor(crop->top));
		outW = (UINT32)std::max(1.f, std::floor(crop->right - crop->left));
		outH = (UINT32)std::max(1.f, std::floor(crop->bottom - crop->top));
		if (srcX + outW > imgSize.width) outW = imgSize.width - srcX;
		if (srcY + outH > imgSize.height) outH = imgSize.height - srcY;
	}
	if (outW == 0 || outH == 0) return false;

	auto d2d = Ling::D2D::get();
	D2D1_BITMAP_PROPERTIES1 props{
		.pixelFormat{ DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED },
		.dpiX{ 96.f }, .dpiY{ 96.f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_TARGET }
	};
	ComPtr<ID2D1Bitmap1> target;
	if (FAILED(d2d->deviceContext->CreateBitmap(D2D1::SizeU(outW, outH), nullptr, 0, &props, target.GetAddressOf())))
		return false;
	d2d->deviceContext->SetTarget(target.Get());
	d2d->deviceContext->BeginDraw();
	d2d->deviceContext->Clear(D2D1::ColorF(0, 0.f));
	const float ox = -(float)srcX, oy = -(float)srcY;
	d2d->deviceContext->SetTransform(D2D1::Matrix3x2F::Translation(ox, oy));
	d2d->deviceContext->DrawBitmap(screenImg.Get(),
		D2D1::RectF(0, 0, (float)imgSize.width, (float)imgSize.height));
	// 贴图等带透明留白的宿主：离屏导出的标注也限制在真实内容区内；
	// 裁剪层在单位变换下按目标图像坐标推入，导出完立即弹出。
	bool exportClipRound = false;
	bool exportClipAxis = false;
	Microsoft::WRL::ComPtr<ID2D1Layer> exportClipLayer;
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> exportClipGeo;
	D2D1_RECT_F exportClip{};
	float exportClipRadius = 0.f;
	if (includeShapes && annotShapeClip(exportClip, exportClipRadius)) {
		exportClip = D2D1::RectF(exportClip.left - (float)srcX, exportClip.top - (float)srcY,
			exportClip.right - (float)srcX, exportClip.bottom - (float)srcY);
		const float half = (std::min)(exportClip.right - exportClip.left,
			exportClip.bottom - exportClip.top) * 0.5f;
		const float rad = std::clamp(exportClipRadius, 0.f, half);
		d2d->deviceContext->SetTransform(D2D1::Matrix3x2F::Identity());
		if (rad > 0.5f && d2d->d2dFactory
			&& SUCCEEDED(d2d->d2dFactory->CreateRoundedRectangleGeometry(
				D2D1::RoundedRect(exportClip, rad, rad), exportClipGeo.GetAddressOf()))
			&& SUCCEEDED(d2d->deviceContext->CreateLayer(nullptr, exportClipLayer.GetAddressOf()))) {
			D2D1_LAYER_PARAMETERS clp = D2D1::LayerParameters();
			clp.contentBounds = D2D1::InfiniteRect();
			clp.geometricMask = exportClipGeo.Get();
			clp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
			d2d->deviceContext->PushLayer(clp, exportClipLayer.Get());
			exportClipRound = true;
		}
		else {
			d2d->deviceContext->PushAxisAlignedClip(exportClip, D2D1_ANTIALIAS_MODE_ALIASED);
			exportClipAxis = true;
		}
		d2d->deviceContext->SetTransform(D2D1::Matrix3x2F::Translation(ox, oy));
	}
	if (includeShapes) paintShapes(d2d->deviceContext.Get(), false, true);
	if (exportClipRound) d2d->deviceContext->PopLayer();
	if (exportClipAxis) d2d->deviceContext->PopAxisAlignedClip();
	d2d->deviceContext->SetTransform(D2D1::Matrix3x2F::Identity());
	if (FAILED(d2d->deviceContext->EndDraw())) {
		d2d->deviceContext->SetTarget(nullptr);
		return false;
	}
	d2d->deviceContext->SetTarget(nullptr);

	D2D1_BITMAP_PROPERTIES1 cpuProp{
		.pixelFormat{ target->GetPixelFormat() },
		.dpiX{ 96.f }, .dpiY{ 96.f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW }
	};
	ComPtr<ID2D1Bitmap1> cpuBmp;
	if (FAILED(d2d->deviceContext->CreateBitmap(D2D1::SizeU(outW, outH), nullptr, 0, &cpuProp, cpuBmp.GetAddressOf())))
		return false;
	if (FAILED(cpuBmp->CopyFromBitmap(nullptr, target.Get(), nullptr))) return false;
	D2D1_MAPPED_RECT mapped{};
	if (FAILED(cpuBmp->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return false;
	const UINT32 rowBytes = outW * 4;
	pixels.resize((size_t)rowBytes * outH);
	for (UINT32 row = 0; row < outH; row++)
		CopyMemory(pixels.data() + (size_t)row * rowBytes, mapped.bits + (size_t)row * mapped.pitch, rowBytes);
	cpuBmp->Unmap();
	size = D2D1::SizeU(outW, outH);
	return true;
}

bool AnnotHost::composeAnnotOnImage(const BYTE* bgra, int imgW, int imgH, std::vector<BYTE>& out)
{
	if (!bgra || imgW <= 0 || imgH <= 0) return false;
	if (!history) {
		out.assign(bgra, bgra + (size_t)imgW * imgH * 4);
		return true;
	}
	bool any = false;
	for (auto& s : history->shapes) {
		if (s && !s->isUndo) { any = true; break; }
	}
	if (!any) {
		out.assign(bgra, bgra + (size_t)imgW * imgH * 4);
		return true;
	}
	if (editingText) editingText->finishEdit();
	auto d2d = Ling::D2D::get();
	D2D1_BITMAP_PROPERTIES1 props{
		.pixelFormat{ DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED },
		.dpiX{ 96.f }, .dpiY{ 96.f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_TARGET }
	};
	ComPtr<ID2D1Bitmap1> target;
	if (FAILED(d2d->deviceContext->CreateBitmap(D2D1::SizeU(imgW, imgH), nullptr, 0, &props, target.GetAddressOf())))
		return false;
	ComPtr<ID2D1Bitmap1> srcBmp;
	D2D1_BITMAP_PROPERTIES1 srcProps{
		.pixelFormat{ DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED },
		.dpiX{ 96.f }, .dpiY{ 96.f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_NONE }
	};
	if (FAILED(d2d->deviceContext->CreateBitmap(D2D1::SizeU(imgW, imgH), bgra, imgW * 4, &srcProps, srcBmp.GetAddressOf())))
		return false;
	d2d->deviceContext->SetTarget(target.Get());
	d2d->deviceContext->BeginDraw();
	d2d->deviceContext->Clear(D2D1::ColorF(0, 0.f));
	d2d->deviceContext->SetTransform(D2D1::Matrix3x2F::Identity());
	d2d->deviceContext->DrawBitmap(srcBmp.Get(), D2D1::RectF(0, 0, (float)imgW, (float)imgH));
	// 离屏合成：洞由图层遮罩挖，底图（透明）原样透出
	paintShapes(d2d->deviceContext.Get(), false, true);
	if (FAILED(d2d->deviceContext->EndDraw())) {
		d2d->deviceContext->SetTarget(nullptr);
		return false;
	}
	d2d->deviceContext->SetTarget(nullptr);

	D2D1_BITMAP_PROPERTIES1 cpuProp{
		.pixelFormat{ target->GetPixelFormat() },
		.dpiX{ 96.f }, .dpiY{ 96.f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW }
	};
	ComPtr<ID2D1Bitmap1> cpuBmp;
	if (FAILED(d2d->deviceContext->CreateBitmap(D2D1::SizeU(imgW, imgH), nullptr, 0, &cpuProp, cpuBmp.GetAddressOf())))
		return false;
	if (FAILED(cpuBmp->CopyFromBitmap(nullptr, target.Get(), nullptr))) return false;
	D2D1_MAPPED_RECT mapped{};
	if (FAILED(cpuBmp->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return false;
	const UINT32 rowBytes = (UINT32)imgW * 4;
	out.resize((size_t)rowBytes * imgH);
	for (int row = 0; row < imgH; row++)
		CopyMemory(out.data() + (size_t)row * rowBytes, mapped.bits + (size_t)row * mapped.pitch, rowBytes);
	cpuBmp->Unmap();
	return true;
}
