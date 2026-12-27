#include "pch.h"
#include "Win/AnnotHost.h"
#include "Tool/ToolSub.h"
#include "Tool/DpiUtil.h"
#include "Tool/IconCodes.h"
#include "History.h"
#include "ShapeMosaic.h"
#include "App.h"
#include "Util.h"
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace {
	// 固定哈希代替随机数发生器：同一块坐标每次重建得到相同的抖动，
	// 但块级亮度偏移本身随机，AI 无法靠“每块颜色 = 原图均值”反推原图。
	uint32_t mosaicHash(uint32_t x, uint32_t y, uint32_t seed)
	{
		uint32_t h = x * 374761393u + y * 668265263u + seed * 2246822519u;
		h = (h ^ (h >> 13)) * 1274126177u;
		return h ^ (h >> 16);
	}
}

ShapeMosaic::ShapeMosaic(AnnotHost* win, bool invertMode) : ShapeArea(win)
{
	auto toolSub = win->toolSub.get();
	auto d2d = Ling::D2D::get();
	// 主题绿半透明占位（拖拽/旋转过程中效果位图尚未生成）
	auto c = Ling::Color(Icon::ColorActive).getD2DColor();
	c.a = 0.35f;
	d2d->deviceContext->CreateSolidColorBrush(c, brush.GetAddressOf());
	strokeWidth = toolSub->getSliderVal();
	invert = invertMode;
	isBlur = !invert && toolSub->isMosaicBlur;
	effectSeed_ = static_cast<uint32_t>(GetTickCount64()) ^ static_cast<uint32_t>(reinterpret_cast<uintptr_t>(this));
	if (!effectSeed_) effectSeed_ = 0x9E3779B9u;

	// 演示画布（实时桌面）没有会话底图，先拍一张当取样源。
	// 必须在此刻截图：构造函数在鼠标按下时执行，此时**本图形尚未绘制**，屏幕上仍是原始桌面。
	//   拖动结束后再截图会包含自身的全屏覆盖窗（绿色占位），占位块被一并烘焙进
	//   马赛克位图，导致临时范围提示残留。
	if (!win->annotSampleBitmap() && win->w > 0 && win->h > 0) {
		auto pixels = Util::captureScreen(win->x, win->y, (int)win->w, (int)win->h);
		if (!pixels.empty())
			App::createBitmapFromBGRA((int)win->w, (int)win->h, pixels, liveSource.GetAddressOf());
	}
}

void ShapeMosaic::applyStyle()
{
	if (!win->toolSub) return;
	if (!invert) {
		strokeWidth = win->toolSub->getSliderVal();
		isBlur = win->toolSub->isMosaicBlur;
	}
	buildEffectBitmap();
}

D2D1_RECT_F ShapeMosaic::sampleAabb() const
{
	if (std::fabs(angle) < 1e-6f) return rect;
	const float cx = (rect.left + rect.right) * 0.5f;
	const float cy = (rect.top + rect.bottom) * 0.5f;
	const float ca = std::cos(angle), sa = std::sin(angle);
	const float xs[4] = { rect.left, rect.right, rect.right, rect.left };
	const float ys[4] = { rect.top, rect.top, rect.bottom, rect.bottom };
	float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
	for (int i = 0; i < 4; ++i) {
		const float dx = xs[i] - cx, dy = ys[i] - cy;
		const float x = cx + dx * ca - dy * sa;
		const float y = cy + dx * sa + dy * ca;
		minX = std::min(minX, x); minY = std::min(minY, y);
		maxX = std::max(maxX, x); maxY = std::max(maxY, y);
	}
	return D2D1::RectF(minX, minY, maxX, maxY);
}

void ShapeMosaic::paint(ID2D1DeviceContext* ctx)
{
	auto geo = makeAreaGeometry(false);
	if (!geo) return;

	if (!mosaicBrush) return;   // 效果还没生成：临时提示由控件层 paintHint 画，不算标注内容

	// 只旋转滤镜窗口（裁剪），贴图像素保持轴对齐，不跟着拧
	ComPtr<ID2D1Layer> layer;
	ctx->CreateLayer(nullptr, layer.GetAddressOf());
	if (layer) {
		ctx->PushLayer(
			D2D1::LayerParameters(D2D1::InfiniteRect(), geo.Get(),
				D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix()),
			layer.Get());
	}
	const auto fill = (mosaicSample.right > mosaicSample.left) ? mosaicSample : rect;
	ctx->FillRectangle(fill, mosaicBrush.Get());
	if (layer) ctx->PopLayer();
}

void ShapeMosaic::paintHint(ID2D1DeviceContext* ctx)
{
	// 效果还没生成（新建 / 拖动中）才画临时范围提示：属于控件层，不是标注内容。
	// 只画半透明绿；它画在标注之上，所以不会被下面的模糊/马赛克处理到。
	if (!ctx || mosaicBrush) return;
	auto geo = makeAreaGeometry(false);
	if (!geo) return;
	ctx->FillGeometry(geo.Get(), brush.Get());
}

void ShapeMosaic::syncToolFromShape() const
{
	auto* ts = win->toolSub.get();
	if (!ts || invert) return;
	ts->isMosaicBlur = isBlur;
	ts->setShapeSliderVal(L"mosaic", strokeWidth);
}

void ShapeMosaic::onGeometryChanged()
{
	resetMosaic();
}

void ShapeMosaic::onGeometrySettled()
{
	buildEffectBitmap();
}

void ShapeMosaic::resetMosaic()
{
	mosaicBitmap.Reset();
	mosaicBrush.Reset();
	mosaicOrigin = { 0.f, 0.f };
	mosaicSample = {};
}

void ShapeMosaic::buildEffectBitmap()
{
	if (rect.right <= rect.left || rect.bottom <= rect.top) return;
	mosaicBitmap = createEffectBitmap();
	mosaicBrush.Reset();
	if (!mosaicBitmap) return;
	auto bitmapBrushProps = D2D1::BitmapBrushProperties(
		D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP,
		D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
	auto brushProps = D2D1::BrushProperties();
	Ling::D2D::get()->deviceContext->CreateBitmapBrush(
		mosaicBitmap.Get(), &bitmapBrushProps, &brushProps, mosaicBrush.GetAddressOf());
	if (mosaicBrush)
		mosaicBrush->SetTransform(D2D1::Matrix3x2F::Translation(mosaicOrigin.x, mosaicOrigin.y));
}

ComPtr<ID2D1Bitmap> ShapeMosaic::createEffectBitmap()
{
	ComPtr<ID2D1Bitmap> result;
	if (win->w <= 0 || win->h <= 0) return result;

	// 取样源：会话底图 / 演示画布选中快照时的冻结画面；都没有则用构造时拍的那张桌面快照
	ID2D1Bitmap* src = win->annotSampleBitmap();
	if (!src) src = liveSource.Get();
	if (!src) return result;
	// 取样/绘制按底图自然尺寸：贴图缩放后窗口尺寸 ≠ 图像尺寸，用窗口尺寸会取样错位、效果被裁
	const auto srcSize = src->GetSize();
	const int imgW = (int)std::lround(srcSize.width);
	const int imgH = (int)std::lround(srcSize.height);
	if (imgW <= 0 || imgH <= 0) return result;

	auto d2d = Ling::D2D::get();
	auto ctx = d2d->deviceContext.Get();
	// strokeWidth 是创建/回填该标注时由属性栏给出的物理像素；反算必须用同一 DPI 源。
	const float styleDpi = win->toolSub ? win->toolSub->dpi : win->dpi;
	const float logical = std::max(1.f, DpiUtil::fromPx(strokeWidth, styleDpi));
	const float t = std::clamp(logical, 0.f, 100.f);
	// 马赛克 30 保持原来的块大小；模糊默认给足半径并用随机半径抗固定卷积核反推，
	// 两趟前缀和实现保证拖动强度滑条时仍然跟手。
	const int blockSize = std::max(4, (int)std::round((t / 100.f) * 28.f));
	const int blurRadius = std::max(1, std::min(64, (int)std::lround(t * 0.40f)));
	const int pad = invert ? 0 : (isBlur ? blurRadius * 2 : blockSize);

	// 旋转时按旋转矩形的 AABB 取样（内容仍轴对齐）
	const auto aabb = sampleAabb();
	int left = std::max(0, std::min((int)std::floor(aabb.left) - pad, imgW));
	int top = std::max(0, std::min((int)std::floor(aabb.top) - pad, imgH));
	int right = std::max(0, std::min((int)std::ceil(aabb.right) + pad + 1, imgW));
	int bottom = std::max(0, std::min((int)std::ceil(aabb.bottom) + pad + 1, imgH));
	if (left >= right || top >= bottom) return result;

	mosaicOrigin = { (float)left, (float)top };
	mosaicSample = D2D1::RectF((float)left, (float)top, (float)right, (float)bottom);
	auto localSize = D2D1::SizeU((UINT32)(right - left), (UINT32)(bottom - top));

	D2D1_BITMAP_PROPERTIES1 targetProps{
		.pixelFormat{ D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED) },
		.dpiX{ 96.0f }, .dpiY{ 96.0f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_TARGET }
	};
	ComPtr<ID2D1Bitmap1> targetBitmap;
	if (FAILED(ctx->CreateBitmap(localSize, nullptr, 0, &targetProps, targetBitmap.GetAddressOf())))
		return result;

	// 同 ShapePatina：离屏取样用全局共享的 deviceContext，切目标前后必须恢复
	// 调用方的 target / transform，别把同批次后续绘制留到空目标上。
	ComPtr<ID2D1Image> prevTarget;
	D2D1_MATRIX_3X2_F prevXform{};
	ctx->GetTarget(prevTarget.GetAddressOf());
	ctx->GetTransform(&prevXform);
	ctx->SetTarget(targetBitmap.Get());
	ctx->SetTransform(D2D1::Matrix3x2F::Translation(-mosaicOrigin.x, -mosaicOrigin.y));
	ctx->BeginDraw();
	ctx->Clear(D2D1::ColorF(0, 0.0f));
	ctx->DrawBitmap(src, D2D1::RectF(0.f, 0.f, (float)imgW, (float)imgH));
	for (auto& shape : win->history->shapes) {
		auto cur = shape.get();
		if (cur == this) break;
		if (!cur->isUndo) cur->paint(ctx);
	}
	HRESULT hr = ctx->EndDraw();
	ctx->SetTransform(prevXform);
	ctx->SetTarget(prevTarget.Get());
	if (FAILED(hr)) return result;

	D2D1_BITMAP_PROPERTIES1 cpuProps{
		.pixelFormat{ targetBitmap->GetPixelFormat() },
		.dpiX{ 96.0f }, .dpiY{ 96.0f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW }
	};
	ComPtr<ID2D1Bitmap1> cpuBitmap;
	if (FAILED(ctx->CreateBitmap(localSize, nullptr, 0, &cpuProps, cpuBitmap.GetAddressOf())))
		return result;
	if (FAILED(cpuBitmap->CopyFromBitmap(nullptr, targetBitmap.Get(), nullptr)))
		return result;

	D2D1_MAPPED_RECT mapped{};
	if (FAILED(cpuBitmap->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return result;
	std::vector<BYTE> pixels((size_t)mapped.pitch * localSize.height);
	CopyMemory(pixels.data(), mapped.bits, pixels.size());
	cpuBitmap->Unmap();

	if (invert) invertPixels(pixels.data(), mapped.pitch, localSize.width, localSize.height);
	else if (isBlur) blurPixels(pixels.data(), mapped.pitch, localSize.width, localSize.height, blurRadius);
	else mosaicPixels(pixels.data(), mapped.pitch, localSize.width, localSize.height, blockSize);

	auto bitmapProps = D2D1::BitmapProperties(
		D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
	ctx->CreateBitmap(localSize, pixels.data(), mapped.pitch, &bitmapProps, result.GetAddressOf());
	return result;
}

void ShapeMosaic::invertPixels(BYTE* bits, UINT32 pitch, UINT32 width, UINT32 height)
{
	if (!bits || width == 0 || height == 0) return;
	for (UINT32 y = 0; y < height; ++y) {
		BYTE* row = bits + y * pitch;
		for (UINT32 x = 0; x < width; ++x) {
			BYTE* p = row + x * 4;
			const BYTE a = p[3];
			// 预乘 alpha 下反色的正确换算：a - c，透明区域保持不变。
			p[0] = (BYTE)(a - (std::min)(p[0], a));
			p[1] = (BYTE)(a - (std::min)(p[1], a));
			p[2] = (BYTE)(a - (std::min)(p[2], a));
		}
	}
}

void ShapeMosaic::mosaicPixels(BYTE* bits, UINT32 pitch, UINT32 width, UINT32 height, int blockSize)
{
	if (!bits || blockSize <= 0 || width == 0 || height == 0) return;
	for (UINT32 y = 0; y < height; y += blockSize) {
		UINT32 yEnd = std::min(y + (UINT32)blockSize, height);
		const uint32_t rowIdx = y / (uint32_t)blockSize;
		// 每行砖块水平随机错位 + 单块宽度随机：砖墙式排布但没有全图统一网格，
		// 也不会形成朝某个方向倾斜的连续错缝；平均尺寸仍按原来的 blockSize。
		const int rowShift = (int)(mosaicHash(0xA5A5u, rowIdx, effectSeed_ ^ 0x1234567u)
			% (uint32_t)blockSize);
		int blockIdx = 0;
		int bx = -rowShift;
		while (bx < (int)width) {
			const uint32_t wh = mosaicHash((uint32_t)blockIdx + 1u, rowIdx,
				effectSeed_ ^ 0x6A09E667u);
			const int bw = (std::max)(2, (int)std::lround((float)blockSize
				* (0.75f + ((float)(wh & 0xFFFFu) / 65535.f) * 0.50f)));
			const int nextX = bx + bw;
			const int x0 = (std::max)(0, bx);
			const int xEnd = (std::min)((int)width, nextX);
			bx = nextX;
			++blockIdx;
			if (x0 >= xEnd) continue;
			unsigned long long bSum{ 0 }, gSum{ 0 }, rSum{ 0 }, aSum{ 0 }, count{ 0 };
			int bMin{ 255 }, gMin{ 255 }, rMin{ 255 }, aMin{ 255 };
			int bMax{ 0 }, gMax{ 0 }, rMax{ 0 }, aMax{ 0 };
			for (UINT32 yy = y; yy < yEnd; ++yy) {
				auto row = bits + yy * pitch;
				for (int xx = x0; xx < xEnd; ++xx) {
					auto pixel = row + xx * 4;
					bSum += pixel[0]; gSum += pixel[1]; rSum += pixel[2]; aSum += pixel[3];
					bMin = (std::min)(bMin, (int)pixel[0]); bMax = (std::max)(bMax, (int)pixel[0]);
					gMin = (std::min)(gMin, (int)pixel[1]); gMax = (std::max)(gMax, (int)pixel[1]);
					rMin = (std::min)(rMin, (int)pixel[2]); rMax = (std::max)(rMax, (int)pixel[2]);
					aMin = (std::min)(aMin, (int)pixel[3]); aMax = (std::max)(aMax, (int)pixel[3]);
					++count;
				}
			}
			if (count == 0) continue;
			const int alpha = (int)(aSum / count);
			// 同色系随机偏移：对整块做随机亮度缩放（保持色相），
			// 让块的均值不再等于原图真实均值，破坏 AI 反推马赛克的基础。
			// 纯色块不加偏移，避免大面积纯色背景出现花屏噪点。
			const int range = (std::max)((std::max)(bMax - bMin, gMax - gMin),
				(std::max)((std::max)(rMax - rMin, aMax - aMin), 0));
			float factor = 1.f;
			if (range > 8) {
				const uint32_t h = mosaicHash((uint32_t)blockIdx + 1u, rowIdx, effectSeed_);
				factor = 0.80f + ((float)(h & 0xFFFFu) / 65535.f) * 0.40f;
			}
			const int b = std::clamp((int)std::lround((double)(bSum / count) * factor), 0, alpha);
			const int g = std::clamp((int)std::lround((double)(gSum / count) * factor), 0, alpha);
			const int r = std::clamp((int)std::lround((double)(rSum / count) * factor), 0, alpha);
			const int a = alpha;
			for (UINT32 yy = y; yy < yEnd; ++yy) {
				auto row = bits + yy * pitch;
				for (int xx = x0; xx < xEnd; ++xx) {
					auto pixel = row + xx * 4;
					pixel[0] = (BYTE)b; pixel[1] = (BYTE)g; pixel[2] = (BYTE)r; pixel[3] = (BYTE)a;
				}
			}
		}
	}
}

void ShapeMosaic::blurPixels(BYTE* bits, UINT32 pitch, UINT32 width, UINT32 height, int radius)
{
	if (!bits || radius < 1 || width == 0 || height == 0) return;
	const int r = std::min(radius, 64);
	if (r <= 0) return;
	// 快速可分离盒式模糊：前缀和求窗口均值，每个像素 O(1)；
	// 两趟（横+竖）就够，拖动强度滑条时不再重建十几份随机采样。
	// 每个像素的模糊半径随机浮动，避免被当成固定卷积核反推；纯色区域仍保持纯色。
	struct Sum { uint32_t b, g, r, a; };
	std::vector<BYTE> tmp((size_t)pitch * height);
	std::vector<Sum> prefix((size_t)(std::max)(width, height) + 1);
	auto blurH = [&](const BYTE* src, BYTE* dst) {
		for (UINT32 y = 0; y < height; ++y) {
			const BYTE* row = src + y * pitch;
			prefix[0] = {};
			for (UINT32 x = 0; x < width; ++x) {
				const BYTE* p = row + x * 4;
				prefix[x + 1] = { prefix[x].b + p[0], prefix[x].g + p[1],
					prefix[x].r + p[2], prefix[x].a + p[3] };
			}
			BYTE* out = dst + y * pitch;
			for (UINT32 x = 0; x < width; ++x) {
				// 每个像素的模糊半径随机浮动，AI 无法假设全图是同一个卷积核再反卷积。
				const uint32_t jh = mosaicHash(x, y, effectSeed_ ^ 0x3C6EF372u);
				const int delta = (std::max)(1, r / 5);
				const int rj = (std::max)(1, r + (int)(jh % (uint32_t)(delta * 2 + 1)) - delta);
				const UINT32 l = x > (UINT32)rj ? x - (UINT32)rj : 0;
				const UINT32 rr = (std::min)(width, x + (UINT32)rj + 1);
				const UINT32 n = rr - l;
				const Sum s{ prefix[rr].b - prefix[l].b, prefix[rr].g - prefix[l].g,
					prefix[rr].r - prefix[l].r, prefix[rr].a - prefix[l].a };
				BYTE* o = out + x * 4;
				o[0] = (BYTE)(s.b / n); o[1] = (BYTE)(s.g / n);
				o[2] = (BYTE)(s.r / n); o[3] = (BYTE)(s.a / n);
			}
		}
	};
	auto blurV = [&](const BYTE* src, BYTE* dst) {
		for (UINT32 x = 0; x < width; ++x) {
			prefix[0] = {};
			for (UINT32 y = 0; y < height; ++y) {
				const BYTE* p = src + y * pitch + x * 4;
				prefix[y + 1] = { prefix[y].b + p[0], prefix[y].g + p[1],
					prefix[y].r + p[2], prefix[y].a + p[3] };
			}
			for (UINT32 y = 0; y < height; ++y) {
				// 与横向使用同一个随机半径：一个像素就是统一的一次随机模糊，
				// 不是横竖各随机一次再叠出两层不同的模糊。
				const uint32_t h = mosaicHash(x, y, effectSeed_ ^ 0x3C6EF372u);
				const int delta = (std::max)(1, r / 5);
				const int rj = (std::max)(1, r + (int)(h % (uint32_t)(delta * 2 + 1)) - delta);
				const UINT32 t = y > (UINT32)rj ? y - (UINT32)rj : 0;
				const UINT32 bb = (std::min)(height, y + (UINT32)rj + 1);
				const UINT32 n = bb - t;
				const Sum s{ prefix[bb].b - prefix[t].b, prefix[bb].g - prefix[t].g,
					prefix[bb].r - prefix[t].r, prefix[bb].a - prefix[t].a };
				const int alpha = (int)(s.a / n);
				BYTE* o = dst + y * pitch + x * 4;
				o[0] = (BYTE)(s.b / n);
				o[1] = (BYTE)(s.g / n);
				o[2] = (BYTE)(s.r / n);
				o[3] = (BYTE)alpha;
			}
		}
	};
	blurH(bits, tmp.data());
	blurV(tmp.data(), bits);
}
