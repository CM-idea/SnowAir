#include "pch.h"
#include <cmath>
#include <vector>
#include "ToolColorPanel.h"
#include "ToolSub.h"
#include "IconCodes.h"
#include "ToolbarChrome.h"
#include "ToolbarTheme.h"
#include "DpiUtil.h"
#include "../Win/ImageEditColorPopup.h"

using namespace Microsoft::WRL;

namespace {
	D2D1_COLOR_F rgbStop(uint32_t rgb)
	{
		return D2D1::ColorF(
			((rgb >> 16) & 0xFF) / 255.f,
			((rgb >> 8) & 0xFF) / 255.f,
			(rgb & 0xFF) / 255.f);
	}

	D2D1_COLOR_F sampleConic(float t)
	{
		struct Stop { float p; uint32_t rgb; };
		static constexpr Stop stops[]{
			{ 0.00f, 0xFF0000 },
			{ 0.20f, 0xFFE900 },
			{ 0.40f, 0x28FF00 },
			{ 0.60f, 0x00FFF5 },
			{ 0.80f, 0x1207FF },
			{ 1.00f, 0xFF00DF },
		};
		t = (std::clamp)(t, 0.f, 1.f);
		for (size_t i = 0; i + 1 < ARRAYSIZE(stops); i++) {
			if (t <= stops[i + 1].p || i + 2 == ARRAYSIZE(stops)) {
				const float span = stops[i + 1].p - stops[i].p;
				const float u = span > 0.f ? (t - stops[i].p) / span : 0.f;
				const auto a = rgbStop(stops[i].rgb);
				const auto b = rgbStop(stops[i + 1].rgb);
				return D2D1::ColorF(
					a.r + (b.r - a.r) * u,
					a.g + (b.g - a.g) * u,
					a.b + (b.b - a.b) * u);
			}
		}
		return rgbStop(stops[ARRAYSIZE(stops) - 1].rgb);
	}
}

ToolColorPanel::ToolColorPanel(ToolSub* owner) : Ling::WinBase(), owner(owner)
{
	dpi = owner->dpi;
	createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP);
}

ToolColorPanel::~ToolColorPanel()
{
	// WinBase 析构不销毁 HWND：本窗由 ToolSub 持有时只被 hide()/closePanel()，从未 DestroyWindow；
	// ToolSub 析构后就会留下一个隐藏的"僵尸窗"。此后系统一旦给它发 WM_DPICHANGED（锁屏唤醒、改缩放时会有），
	// 窗口过程会重入已经释放的 ToolColorPanel → 读到 body 为空 → 崩溃在 Ling::Node::applyDpiChange（xC0000005）。
	owner = nullptr;
	if (hwnd) killTimer(kOutsideClickTimerId);
	destroyPicker();   // 先摘掉挂在窗口事件上的取色板，再销毁窗口
	if (hwnd) { close(); hwnd = nullptr; }
}

void ToolColorPanel::onCreated()
{
	body->setBg(0);
	// 截图里的颜色面板是独立浮窗，点画布/其它窗口的“点外面关闭”由这里轮询左键完成；
	// 面板内部点击不处理，仍交给取色控件。
	onTimer.add([this](UINT id) {
		if (id == kOutsideClickTimerId) pollOutsideClick();
	});
}

void ToolColorPanel::pollOutsideClick()
{
	if (!open_ || !hwnd) return;
	const bool down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
	if (picker_ && picker_->isPicking()) {
		mouseDown_ = down;
		return;
	}
	if (down && !mouseDown_) {
		POINT pt{};
		if (GetCursorPos(&pt)) {
			RECT panelRect{};
			const bool inPanel = GetWindowRect(hwnd, &panelRect) && PtInRect(&panelRect, pt);
			// 属性栏和二级面板自己有点击/开关逻辑（颜色块再点一次=切换），这里不抢。
			const bool inOwnerBars = external_
				? (external_->clickInsideBars && external_->clickInsideBars(pt))
				: (owner && owner->colorPanelClickInsideBars(pt));
			if (!inPanel && !inOwnerBars) {
				if (external_) closePanel();   // closePanel 负责触发外部的 onDismiss 落盘
				else if (owner) owner->dismissColorPanelFromPicker();
				else closePanel();
			}
		}
	}
	mouseDown_ = down;
}

void ToolColorPanel::onMinMaxInfo(MINMAXINFO* mmi)
{
	mmi->ptMinTrackSize.x = 1;
	mmi->ptMinTrackSize.y = 1;
}

void ToolColorPanel::applyTipDirection(bool tipDown)
{
	tipDown_ = tipDown;
}

void PaintCustomColorSwatch(Ling::Canvas* canvas, float dpi)
{
	(void)dpi;   // 尺寸/圆角都由 Canvas 自身与像素尺寸决定，这里不再需要
	if (!canvas) return;
	auto ctx = canvas->startPaint();
	if (!ctx) return;
	const float wPx = canvas->w;
	const float hPx = canvas->h;
	ctx->Clear(D2D1::ColorF(0, 0.f));
	if (wPx <= 0.f || hPx <= 0.f) {
		canvas->finishPaint();
		return;
	}
	// 逐像素按角度取锥形渐变的饱和色，不再画几十个抗锯齿片：扇形片边缘互相叠加会混出深色接缝；
	const UINT W = (UINT)std::lround(wPx);
	const UINT H = (UINT)std::lround(hPx);
	constexpr float pi = 3.14159265358979f;
	const float cx = W * 0.5f;
	const float cy = H * 0.5f;
	std::vector<uint32_t> pixels(size_t(W) * H);
	for (UINT y = 0; y < H; ++y) {
		const float dy = (float)y + 0.5f - cy;
		for (UINT x = 0; x < W; ++x) {
			const float dx = (float)x + 0.5f - cx;
			const float t = (std::atan2(dy, dx) + pi) / (2.f * pi);
			const auto c = sampleConic(t);
			const uint32_t r = (uint32_t)std::lround((std::clamp)(c.r, 0.f, 1.f) * 255.f);
			const uint32_t g = (uint32_t)std::lround((std::clamp)(c.g, 0.f, 1.f) * 255.f);
			const uint32_t b = (uint32_t)std::lround((std::clamp)(c.b, 0.f, 1.f) * 255.f);
			pixels[size_t(y) * W + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
		}
	}
	ComPtr<ID2D1Bitmap> bmp;
	ctx->CreateBitmap(D2D1::SizeU(W, H), pixels.data(), W * sizeof(uint32_t),
		D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
			D2D1_ALPHA_MODE_IGNORE)), bmp.GetAddressOf());
	if (bmp)
		ctx->DrawBitmap(bmp.Get(), D2D1::RectF(0.f, 0.f, wPx, hPx), 1.f,
			D2D1_INTERPOLATION_MODE_LINEAR);
	canvas->finishPaint();
}

void ToolColorPanel::refreshSize()
{
	// 浮窗模式取色板自带 +caret 的气泡高度（箭头在气泡外）。
	const float logicW = ImageEditColorPicker::kLogicalW + ToolbarTheme::shadowPad * 2.f;
	const float logicH = ImageEditColorPicker::kLogicalH + marginTop + ToolbarTheme::shadowPad * 2.f;
	setSize(logicW, logicH);
}

void ToolColorPanel::applyOwnerDpi()
{
	float target = owner ? owner->dpi : dpi;
	if (hwnd) {
		if (HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST))
			target = DpiUtil::dpiForMonitor(mon);
	}
	if (std::fabs(target - dpi) < 0.01f) return;
	dpi = target;
	body->applyDpiChange();
	if (hwnd) refreshSize();
}

void ToolColorPanel::destroyPicker()
{
	if (!picker_) return;
	ImageEditColorPicker* old = picker_;
	picker_ = nullptr;
	if (old->parent) old->parent->removeChild(old);
}

void ToolColorPanel::buildPicker()
{
	if (!owner) return;
	picker_ = body->makeChild<ImageEditColorPicker>();
	if (external_) {
		const auto ext = *external_;
		picker_->startFloating(ext.rgba, ext.percent, ext.minPercent, ext.maxPercent,
			[this](uint32_t color, int percent) {
				if (!external_) return;
				external_->rgba = color;
				external_->percent = percent;
				applying_ = true;
				if (external_->onApply) external_->onApply(color, percent);
				applying_ = false;
			},
			[this]() { closePanel(); },
			false);
		picker_->setCloseOnPreset(true);
		picker_->setFloatingBubble(arrowX, tipDown_, borderless_);
		picker_->setPickingChanged([this](bool on) {
			if (owner) owner->setEyedropperActive(on);
		});
		picker_->setFrozenSnapshotProvider([this](POINT& origin, int& width, int& height,
			std::vector<BYTE>& bgra) {
			return owner && owner->copyFrozenSnapshot(origin, width, height, bgra);
		});
		picker_->attachInput();
		return;
	}
	const bool stroke = owner->colorPanelIsForStroke();
	const size_t idx = owner->selectedColorIdx();
	const auto& pal = owner->colorPalette();
	const uint32_t rgba = idx < pal.size() ? pal[idx] : 0xFFFFFFFFu;
	int pct = stroke ? std::clamp(owner->textStrokeOpacity, 10, 100) : owner->embedColorOpacity();
	int mn = 10, mx = 100;
	if (!stroke) owner->embedColorOpacityRange(mn, mx);
	picker_->startFloating(rgba, pct, mn, mx,
		[this, stroke](uint32_t color, int percent) {
			applying_ = true;
			if (owner) owner->applyEmbedColor(stroke, color, percent);
			applying_ = false;
		},
		[this]() {
			if (owner) owner->dismissColorPanelFromPicker();
		},
		false);
	// 截图场景：点底部预设色 = 选完即走，顺手收起取色板，不再挡在画布上
	picker_->setCloseOnPreset(true);
	picker_->setFloatingBubble(arrowX, tipDown_, borderless_);
	picker_->setPickingChanged([this](bool on) {
		if (owner) owner->setEyedropperActive(on);
	});
	picker_->setFrozenSnapshotProvider([this](POINT& origin, int& width, int& height,
		std::vector<BYTE>& bgra) {
		return owner && owner->copyFrozenSnapshot(origin, width, height, bgra);
	});
	picker_->attachInput();
}

void ToolColorPanel::refreshSelection()
{
	if (!open_ || !picker_ || applying_ || !owner) return;
	if (external_) {
		picker_->setFloatingColor(external_->rgba, external_->percent);
		return;
	}
	const bool stroke = owner->colorPanelIsForStroke();
	const size_t idx = owner->selectedColorIdx();
	const auto& pal = owner->colorPalette();
	const uint32_t rgba = idx < pal.size() ? pal[idx] : 0xFFFFFFFFu;
	const int pct = stroke ? std::clamp(owner->textStrokeOpacity, 10, 100) : owner->embedColorOpacity();
	picker_->setFloatingColor(rgba, pct);
}

void ToolColorPanel::updatePosition(const RECT& workArea)
{
	if (!open_) return;
	applyOwnerDpi();
	float triggerCX = 0.f, triggerBottom = 0.f;
	float refTop = 0.f, refBottom = 0.f;
	bool preferBelow = false;
	if (external_) {
		triggerCX = external_->anchorCenterX;
		triggerBottom = external_->refBottom;
		refTop = external_->refTop;
		refBottom = external_->refBottom;
		preferBelow = external_->preferBelow;
	}
	else {
		owner->getColorTriggerAnchor(triggerCX, triggerBottom);
		const float subPad = ToolbarTheme::shadowPad * dpi;
		const RECT parent = owner->colorPanelParentBodyRect();
		refTop = static_cast<float>(parent.top) + subPad;
		refBottom = static_cast<float>(parent.bottom) - subPad;
		preferBelow = owner->colorPanelPreferBelow();
	}
	const float gap = ToolbarTheme::propBubbleGap;
	const auto place = ToolbarChrome::placeBubble(
		workArea, refTop, refBottom, w, h, gap,
		triggerCX - w / 2.f, triggerCX, preferBelow, tipDown_, arrowX, x, y);
	applyTipDirection(place.tipDown);
	arrowX = place.arrowX;
	if (picker_) picker_->setFloatingBubble(arrowX, tipDown_, borderless_);
	if (place.moved) setPosition(place.x, place.y);
	if (hwnd && owner->hwnd) {
		SetWindowLongPtr(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(owner->hwnd));
	}
	if (place.needPaint) refresh();
}

bool ToolColorPanel::openExternal(ExternalRequest request, const RECT& workArea)
{
	if (!hwnd || !owner) return false;
	if (open_) {
		if (external_) closePanel();
		else owner->dismissColorPanelFromPicker();   // 收起普通标注色板，复用同一浮窗
	}
	external_ = std::move(request);
	ToolbarChrome::settleDpiAt(this, (int)external_->anchorCenterX, (int)external_->refBottom);
	applyOwnerDpi();
	refreshSize();
	destroyPicker();
	buildPicker();
	open_ = true;
	updatePosition(workArea);
	show();
	mouseDown_ = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
	setTimer(25, kOutsideClickTimerId);
	if (hwnd) {
		SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
	refresh();
	return true;
}

void ToolColorPanel::open(const RECT& workArea)
{
	if (!open_ && hwnd && owner && owner->hwnd) {
		float triggerCX = 0.f, triggerBottom = 0.f;
		owner->getColorTriggerAnchor(triggerCX, triggerBottom);
		ToolbarChrome::settleDpiAt(this, (int)triggerCX, (int)triggerBottom);
	}
	applyOwnerDpi();
	refreshSize();
	destroyPicker();
	buildPicker();
	open_ = true;
	updatePosition(workArea);
	show();
	mouseDown_ = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
	setTimer(25, kOutsideClickTimerId);
	if (hwnd) {
		SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
	// 取色窗子节点是绝对定位的，可能在窗口首次显示前就自己画出来了；
	// 外框气泡画在取色窗自己的底板上，再标一次脏，保证首帧一定重排并画出描边/箭头。
	refresh();
}

void ToolColorPanel::closePanel()
{
	if (!open_) {
		external_.reset();
		return;
	}
	if (picker_) picker_->cancelPicking();   // 吸色中关面板：立即恢复主窗口的抓屏资格
	open_ = false;
	if (hwnd) killTimer(kOutsideClickTimerId);
	hide();
	auto done = std::move(external_);
	external_.reset();
	if (done && done->onDismiss) done->onDismiss();
}

void ToolColorPanel::raiseTopmost()
{
	if (!open_ || !hwnd) return;
	SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void ToolColorPanel::setBorderless(bool on)
{
	borderless_ = on;
	if (picker_) picker_->setFloatingBubble(arrowX, tipDown_, borderless_);
	if (open_) refresh();
}
