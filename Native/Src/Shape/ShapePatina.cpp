#include "pch.h"
#include "Win/AnnotHost.h"
#include "Tool/ToolSub.h"
#include "History.h"
#include "PatinaEffect.h"
#include "ShapePatina.h"
#include "../Setting.h"

using Microsoft::WRL::ComPtr;

ShapePatina::ShapePatina(AnnotHost* win) : ShapeArea(win)
{
	// 以前固定用 "SnowAir-patina" 当种子，随机序列每次都一样，第一行戳记
	// 永远是同一个名字（用户看到的总在最上面）。每次新建换一个盐值，
	// 同一张包浆在调强度 / 位置时仍复用这个种子，不会一改参数就换名字。
	static uint64_t seedSeq = 0;
	seedSalt_ = GetTickCount64() * 1000003ull + (++seedSeq);
	Ling::D2D::get()->deviceContext->CreateSolidColorBrush(
		D2D1::ColorF(0.2f, 0.2f, 0.2f, 0.25f), brushBusy.GetAddressOf());
	applyStyle();
}

void ShapePatina::setViewport(const D2D1_RECT_F& vp)
{
	if (rect.left != vp.left || rect.top != vp.top || rect.right != vp.right || rect.bottom != vp.bottom)
		dirty = true;
	rect = vp;
	updateDraggers();
	if (dirty) rebuild();
}

void ShapePatina::applyStyle()
{
	if (!win->toolSub) return;
	// 强度就是滑条逻辑值本身；不再先乘工具栏 DPI、再除宿主 DPI。
	const int ns = (int)std::lround(win->toolSub->getSliderLogicalVal());
	const bool ng = win->toolSub->isPatinaGreen;
	const bool nw = win->toolSub->isPatinaWatermark;
	const int np = win->toolSub->patinaPlan;
	const int nws = win->toolSub->patinaWmSize;
	if (ns != strength || ng != useGreen || nw != showWm || np != wmPlan || nws != wmSize)
		dirty = true;
	strength = ns;
	useGreen = ng;
	showWm = nw;
	wmPlan = np;
	wmSize = nws;
	if (dirty) rebuild();
}

void ShapePatina::rebuild()
{
	const int left = (int)std::floor(rect.left);
	const int top = (int)std::floor(rect.top);
	const int right = (int)std::ceil(rect.right);
	const int bottom = (int)std::ceil(rect.bottom);
	// 取样源：会话底图；演示画布选中快照时是快照的冻结画面
	ID2D1Bitmap* src = win->annotSampleBitmap();
	// 条件还没齐（视口空 / 底图未就绪）就保留脏标记，等下一次帧外事件再烘；
	// 不能先清脏，否则重烘会被永久跳过。
	if (right - left < 2 || bottom - top < 2 || !src) return;
	dirty = false;
	bitmap.Reset();

	const UINT32 bw = (UINT32)(right - left);
	const UINT32 bh = (UINT32)(bottom - top);
	auto d2d = Ling::D2D::get();
	auto ctx = d2d->deviceContext.Get();

	D2D1_BITMAP_PROPERTIES1 targetProps{
		.pixelFormat{ D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED) },
		.dpiX{ 96.f }, .dpiY{ 96.f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_TARGET }
	};
	ComPtr<ID2D1Bitmap1> target;
	if (FAILED(ctx->CreateBitmap(D2D1::SizeU(bw, bh), nullptr, 0, &targetProps, target.GetAddressOf())))
		return;
	// 用的是全局共享的 deviceContext（同时也是各窗口的画刷/位图资源工厂）：
	// 切 target 前先记下它的目标/变换，结束恢复成原值，不能一律 SetTarget(nullptr)。
	// 这样即使调用方当时正挂着某个目标，也不会被这次离屏烘焙改掉。
	ComPtr<ID2D1Image> prevTarget;
	D2D1_MATRIX_3X2_F prevXform{};
	ctx->GetTarget(prevTarget.GetAddressOf());
	ctx->GetTransform(&prevXform);
	ctx->SetTarget(target.Get());
	ctx->SetTransform(D2D1::Matrix3x2F::Translation(-(float)left, -(float)top));
	ctx->BeginDraw();
	ctx->Clear(D2D1::ColorF(1.f, 1.f, 1.f, 1.f));
	// 底图按自身像素尺寸铺进离屏位图：贴图缩放时客户区尺寸 ≠ 图像尺寸，
	// 用 w/h 会把原图拉伸，取样出来的压暗内容就错位了。
	// 只在底图尺寸与视口一致时采用，避免白板/演示这类"底图与窗口不同源"的场景被改坏
	const D2D1_SIZE_U srcPx = src->GetPixelSize();
	const bool sameSpace = std::fabs((float)srcPx.width - (right - left)) <= 2.f
		&& std::fabs((float)srcPx.height - (bottom - top)) <= 2.f;
	ctx->DrawBitmap(src, sameSpace
		? D2D1::RectF(0.f, 0.f, (float)srcPx.width, (float)srcPx.height)
		: D2D1::RectF(0.f, 0.f, (float)win->w, (float)win->h));
	for (auto& shape : win->history->shapes) {
		auto* cur = shape.get();
		if (cur == this) break;
		// 拖动中的标注先不烘进位图：它由 paintShapes 画在包浆之上跟手，
		// 松手后 clearPatinaSkip() 会让这里按最终位置重烘。
		if (cur == win->patinaSkipShape()) continue;
		if (!cur->isUndo && !cur->isViewportFilter()) cur->paint(ctx);
	}
	ctx->EndDraw();
	ctx->SetTransform(prevXform);
	ctx->SetTarget(prevTarget.Get());

	D2D1_BITMAP_PROPERTIES1 cpuProps{
		.pixelFormat{ target->GetPixelFormat() },
		.dpiX{ 96.f }, .dpiY{ 96.f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW }
	};
	ComPtr<ID2D1Bitmap1> cpu;
	if (FAILED(ctx->CreateBitmap(D2D1::SizeU(bw, bh), nullptr, 0, &cpuProps, cpu.GetAddressOf())))
		return;
	if (FAILED(cpu->CopyFromBitmap(nullptr, target.Get(), nullptr))) return;
	D2D1_MAPPED_RECT mapped{};
	if (FAILED(cpu->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return;
	std::vector<BYTE> pixels((size_t)mapped.pitch * bh);
	CopyMemory(pixels.data(), mapped.bits, pixels.size());
	cpu->Unmap();

	PatinaEffect::Style st;
	st.strength = strength;
	st.green = useGreen;
	st.watermark = showWm;
	st.plan = wmPlan;
	st.wmSize = wmSize;
	st.seed = std::to_wstring(seedSalt_);
	// 中文界面保持「@用户名」的包浆味道；英文 / 其它语言去掉 @，换英文 / 拼音名字
	const std::wstring lang = Setting::get() ? Setting::get()->getLang() : L"zh-CN";
	st.latinNames = lang.rfind(L"zh", 0) != 0;
	PatinaEffect::apply(pixels, bw, bh, mapped.pitch, st);

	auto props = D2D1::BitmapProperties(
		D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
	ctx->CreateBitmap(D2D1::SizeU(bw, bh), pixels.data(), mapped.pitch, &props, bitmap.GetAddressOf());
}

void ShapePatina::paint(ID2D1DeviceContext* ctx)
{
	// 不在这里重烘：paint 处于帧的 BeginDraw 批次内，rebuild 要切 target + 回读像素，
	// 会打断同一批次后续绘制（信息栏 blitSoft）。重烘统一由帧外的 rebuildEffect() 触发。
	if (bitmap) {
		ctx->DrawBitmap(bitmap.Get(), rect);
		return;
	}
	if (brushBusy) ctx->FillRectangle(rect, brushBusy.Get());
}
