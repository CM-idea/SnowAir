#pragma once
// 鼠标状态图标：黑色半透明圆角底上的鼠标图标。
// 独立的小窗始终是 TOPMOST，但不在每拍里重复抢 z-order——输入法候选等 TOPMOST 弹层
// 出现时窗口不会来回闪。窗口默认 WDA_EXCLUDEFROMCAPTURE：截图像素里没有它；
// 真正录屏时由管理器临时切为可捕获，让系统合成自然录进去，不走采集侧重绘。

#include <include/Ling.h>
#include <d2d1_1.h>
#include <dwrite_3.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include "../App.h"
#include "../Tool/IconCodes.h"
#include "TopMostGuard.h"

class KeySimBadge : public Ling::WinBase
{
public:
	enum class State : int
	{
		Idle = 0,
		Left,
		Right,
		Middle,
		ScrollUp,
		ScrollDown,
	};

	KeySimBadge()
	{
		createNativeWindow(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE
			| WS_EX_LAYERED | WS_EX_TRANSPARENT, WS_POPUP);
		// 与 SelectionChrome 相同：分层 + WS_EX_TRANSPARENT，命中测试整窗交还下层，
		// 不会挡住正在录制的应用或演示画布的操作。
		SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
		disableWinAnimation();
		disableBorderRadius();
		App::excludeFromCapture(hwnd);
		captureAffinitySet_ = true;
		captureExcluded_ = true;
		// 复用项目现有的置顶守护：窗口被第三方/壳层移出 TOPMOST 带时当场纠正，
		// 但不参与 TOPMOST 带内部的相互盖压——不会和输入法候选等置顶弹层抢 z-order。
		TopMostGuard::State guard;
		guard.want = [] { return true; };
		TopMostGuard::attach(hwnd, std::move(guard));
		// WinBase 默认的 dpi 已经是 1.0；这里必须主动给一次初始尺寸，
		// 否则 100% 缩放下 update() 的 dpiChanged 为 false，窗口会一直是 0×0。
		setSize(kWidth, kHeight);
	}

	~KeySimBadge()
	{
		if (hwnd) { close(); hwnd = nullptr; }
	}

	// 截图/录屏对这个小窗的可见性。只切 Win32 的窗口显示亲和性，不改窗口自身可见性与 z-order，
	// 因此屏幕上/录屏中不会出现隐藏再显示的闪动。录屏实际采帧时传 false，自然被录进去；
	// 其余时间传 true，任何截屏/抓屏都拿不到它。
	void setCaptureExcluded(bool excluded)
	{
		if (!hwnd || (captureAffinitySet_ && captureExcluded_ == excluded)) return;
		if (excluded) App::excludeFromCapture(hwnd);
		else App::clearCaptureExclusion(hwnd);
		captureAffinitySet_ = true;
		captureExcluded_ = excluded;
	}

	// cursor：系统光标热点（屏幕坐标）。scale：光标所在显示器的 DPI 倍数。
	// avoid：当前不可重叠的屏幕矩形（截图取景放大镜的外壳）；nullptr 表示本次无需避让。
	// 返回这次是否真正触发了一次重绘（位置移动不算）。
	bool update(POINT cursor, float scale, State state, const RECT* avoid = nullptr)
	{
		if (!hwnd) return false;
		const float s = (scale > 0.01f) ? scale : 1.f;
		const bool avoidValid = avoid && avoid->right > avoid->left && avoid->bottom > avoid->top;
		const RECT wantAvoid = avoidValid ? *avoid : RECT{ 0, 0, 0, 0 };
		const bool avoidSame = lastAvoidValid_ == avoidValid && (!avoidValid
			|| (lastAvoid_.left == wantAvoid.left && lastAvoid_.top == wantAvoid.top
				&& lastAvoid_.right == wantAvoid.right && lastAvoid_.bottom == wantAvoid.bottom));
		if (visible_ && state_ == state && lastCursor_.x == cursor.x && lastCursor_.y == cursor.y
			&& std::fabs(dpi - s) < 0.001f && avoidSame) {
			return false;
		}

		const bool dpiChanged = std::fabs(dpi - s) >= 0.001f;
		const bool sizeChanged = (int)std::lround(w) != (int)std::lround(kWidth * s)
			|| (int)std::lround(h) != (int)std::lround(kHeight * s);
		if (dpiChanged || sizeChanged) {
			dpi = s;
			setSize(kWidth, kHeight);
		}
		const int pw = (int)w;
		const int ph = (int)h;
		if (pw <= 0 || ph <= 0) return false;

		RECT mon{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
		if (HMONITOR hm = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST)) {
			MONITORINFO mi{ sizeof(mi) };
			if (GetMonitorInfoW(hm, &mi)) mon = mi.rcMonitor;
		}

		// 默认右下；右/下放不下或会挡到截图放大镜时，依次尝试左下、右上、左上。
		// 偏移取光标热点右下，避开常见箭头光标本身的身体。
		const int gapX = (int)std::lround(kOffsetX * s);
		const int gapY = (int)std::lround(kOffsetY * s);
		const int candX[4]{
			cursor.x + gapX, cursor.x - gapX - pw,
			cursor.x + gapX, cursor.x - gapX - pw };
		const int candY[4]{
			cursor.y + gapY, cursor.y + gapY,
			cursor.y - gapY - ph, cursor.y - gapY - ph };
		auto fitsAt = [&](int x, int y) {
			return x >= (int)mon.left && y >= (int)mon.top
				&& x + pw <= (int)mon.right && y + ph <= (int)mon.bottom;
		};
		auto coversAvoidAt = [&](int x, int y) {
			if (!avoidValid) return false;
			return x < wantAvoid.right && x + pw > wantAvoid.left
				&& y < wantAvoid.bottom && y + ph > wantAvoid.top;
		};
		int x = INT_MIN, y = INT_MIN;
		for (int i = 0; i < 4 && x == INT_MIN; ++i)
			if (fitsAt(candX[i], candY[i]) && !coversAvoidAt(candX[i], candY[i])) {
				x = candX[i];
				y = candY[i];
			}
		// 光标贴着右下角时，放大镜自己也会翻到左上，四个常规象限可能全被避开或被屏幕边界挡掉。
		// 此时沿放大镜四条外侧边各找一个最近且不出屏的位置（例如贴到镜头的右侧或上方），
		// 而不是放弃避让、直接压回镜头上。
		if (x == INT_MIN && avoidValid) {
			const int maxX = (std::max)((int)mon.left, (int)mon.right - pw);
			const int maxY = (std::max)((int)mon.top, (int)mon.bottom - ph);
			const int midX = std::clamp((int)cursor.x - pw / 2, (int)mon.left, maxX);
			const int midY = std::clamp((int)cursor.y - ph / 2, (int)mon.top, maxY);
			const int nx[4]{
				(int)wantAvoid.left - gapX - pw, (int)wantAvoid.right + gapX,
				midX, midX };
			const int ny[4]{
				midY, midY,
				(int)wantAvoid.top - gapY - ph, (int)wantAvoid.bottom + gapY };
			long long bestDist = -1;
			for (int i = 0; i < 4; ++i) {
				const int tx = nx[i], ty = ny[i];
				if (!fitsAt(tx, ty) || coversAvoidAt(tx, ty)) continue;
				const long long dx = (long long)tx - cursor.x;
				const long long dy = (long long)ty - cursor.y;
				const long long dist = dx * dx + dy * dy;
				if (bestDist < 0 || dist < bestDist) {
					bestDist = dist;
					x = tx;
					y = ty;
				}
			}
		}
		if (x == INT_MIN) {   // 实在放不下（显示器比图标还小）：先保证不出屏，再优先默认右下
			for (int i = 0; i < 4 && x == INT_MIN; ++i)
				if (fitsAt(candX[i], candY[i])) {
					x = candX[i];
					y = candY[i];
				}
		}
		if (x == INT_MIN) {
			const int maxX = (std::max)((int)mon.left, (int)mon.right - pw);
			const int maxY = (std::max)((int)mon.top, (int)mon.bottom - ph);
			x = std::clamp(candX[0], (int)mon.left, maxX);
			y = std::clamp(candY[0], (int)mon.top, maxY);
		}
		if (x != this->x || y != this->y) setPosition(x, y);

		const bool wasVisible = visible_;
		const State oldState = state_;
		lastCursor_ = cursor;
		state_ = state;
		lastAvoid_ = wantAvoid;
		lastAvoidValid_ = avoidValid;
		if (!visible_) {
			visible_ = true;
			ShowWindow(hwnd, SW_SHOWNOACTIVATE);
			// 成为常驻 TOPMOST 窗口时抬到最上层一次。之后只移动/重绘，不做定时 SetWindowPos；
			// 否则和输入法候选框这类 TOPMOST 弹层互相盖来盖去，会持续闪烁。
			SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		}
		const bool repaint = !wasVisible || dpiChanged || sizeChanged || oldState != state || !avoidSame;
		if (repaint) refresh();
		return repaint;
	}

	void hideNow()
	{
		visible_ = false;
		lastCursor_ = POINT{ INT_MIN, INT_MIN };
		if (hwnd) ShowWindow(hwnd, SW_HIDE);
	}

protected:
	void onCreated() override
	{
		body->setBg(0);
		canvas_ = body->makeChild<Ling::Canvas>();
		canvas_->enableSwapChain();
		canvas_->setPositionType(Ling::Position::Absolute);
		canvas_->setPosition(Ling::Edge::Left, 0.f);
		canvas_->setPosition(Ling::Edge::Top, 0.f);
		canvas_->setSizePercent(100.f, 100.f);
	}

	void layout() override
	{
		Ling::WinBase::layout();
		if (visible_) paintBadge();
	}

	LRESULT onHitTest(const POINT) override { return HTTRANSPARENT; }

private:
	static constexpr float kWidth{ 46.f };
	static constexpr float kHeight{ 50.f };
	static constexpr float kRadius{ 20.f };
	// 恢复原来的图标大小；轮廓细，清晰度由下面的 2× 超采样 + 灰度抗锯齿保证。
	static constexpr float kGlyphFont{ 34.f };
	static constexpr UINT kSuperSample{ 2 };
	static constexpr float kOffsetX{ 24.f };
	static constexpr float kOffsetY{ 16.f };

	static const wchar_t* glyphOf(int i)
	{
		static const wchar_t* const glyphs[6]{
			Icon::Mouse1, Icon::Mouse2, Icon::Mouse3, Icon::Mouse4, Icon::Mouse5, Icon::Mouse6
		};
		return glyphs[std::clamp(i, 0, 5)];
	}

	bool ensureLayouts()
	{
		const int pw = (int)w;
		const int ph = (int)h;
		if (layoutsReady_ && layoutW_ == pw && layoutH_ == ph) return true;
		auto* d2d = Ling::D2D::get();
		if (!d2d || !d2d->dwriteFactory) return false;
		auto* format = d2d->getTextFormat(Icon::Family);
		if (!format) return false;
		const float fontPx = kGlyphFont * ((float)pw / kWidth);
		for (int i = 0; i < 6; ++i) {
			Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
			if (FAILED(d2d->dwriteFactory->CreateTextLayout(glyphOf(i), 1, format,
				(float)pw, (float)ph, layout.GetAddressOf())) || !layout)
				return false;
			layout->SetFontSize(fontPx, DWRITE_TEXT_RANGE{ 0, 1 });
			layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
			layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
			layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
			layouts_[i] = layout;
		}
		layoutW_ = pw;
		layoutH_ = ph;
		layoutsReady_ = true;
		return true;
	}

	bool ensureSupersampleTarget(int pw, int ph)
	{
		const UINT sw = (UINT)pw * kSuperSample;
		const UINT sh = (UINT)ph * kSuperSample;
		if (ssCtx_ && ssBitmap_ && ssW_ == sw && ssH_ == sh) return true;
		ssBitmap_.Reset();
		ssCtx_.Reset();
		ssW_ = 0;
		ssH_ = 0;
		auto* d2d = Ling::D2D::get();
		if (!d2d || !d2d->d2dDevice) return false;
		if (FAILED(d2d->d2dDevice->CreateDeviceContext(
			D2D1_DEVICE_CONTEXT_OPTIONS_NONE, ssCtx_.GetAddressOf())) || !ssCtx_)
			return false;
		const D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
			D2D1_BITMAP_OPTIONS_TARGET,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
			96.f, 96.f);
		if (FAILED(ssCtx_->CreateBitmap(D2D1::SizeU(sw, sh), nullptr, 0,
			&bp, ssBitmap_.GetAddressOf())) || !ssBitmap_) {
			ssCtx_.Reset();
			return false;
		}
		ssCtx_->SetTarget(ssBitmap_.Get());
		ssW_ = sw;
		ssH_ = sh;
		return true;
	}

	bool drawContent(ID2D1DeviceContext* g, const D2D1_MATRIX_3X2_F& base, float cw, float ch)
	{
		if (!g) return false;
		using Microsoft::WRL::ComPtr;
		ComPtr<ID2D1SolidColorBrush> bg, white, green, red;
		g->CreateSolidColorBrush(D2D1::ColorF(0.f, 0.f, 0.f, 0.50f), bg.GetAddressOf());
		g->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFF, 1.f), white.GetAddressOf());
		g->CreateSolidColorBrush(D2D1::ColorF(0x34C759, 1.f), green.GetAddressOf());
		g->CreateSolidColorBrush(D2D1::ColorF(0xFF383C, 1.f), red.GetAddressOf());
		if (!bg || !white || !green || !red) return false;

		// 窗口是带透明像素的交换链表面：灰度抗锯齿的边缘更干净，
		// 不会像 ClearType 子像素抗锯齿那样在透明底上出现彩边、显糊。
		g->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
		g->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
		g->SetTransform(base);
		const float s = cw / kWidth;
		g->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.f, 0.f, cw, ch), kRadius * s, kRadius * s),
			bg.Get());
		auto draw = [&](int index, ID2D1Brush* brush) {
			g->DrawTextLayout(D2D1::Point2F(0.f, 0.f), layouts_[index].Get(), brush,
				D2D1_DRAW_TEXT_OPTIONS_NONE);
		};

		// 层序按用户确认的效果：
		//  · 左/右键色块在下，外轮廓与滚轮在上（滚轮不被色块盖掉）；
		//  · 中键实心胶囊盖住空心滚轮，只保留上方的白色中轴；
		//  · 上下滚动时不画滚轮，直接画绿色箭头。
		switch (state_) {
		case State::Left:
			draw(2, green.Get());
			draw(0, white.Get());
			draw(1, white.Get());
			break;
		case State::Right: {
			const auto mirror = D2D1::Matrix3x2F::Scale(-1.f, 1.f, D2D1::Point2F(cw * 0.5f, 0.f));
			g->SetTransform(mirror * base);
			draw(2, red.Get());
			g->SetTransform(base);
			draw(0, white.Get());
			draw(1, white.Get());
			break;
		}
		case State::Middle:
			draw(0, white.Get());
			draw(1, white.Get());
			draw(3, green.Get());
			break;
		case State::ScrollUp:
			draw(0, white.Get());
			draw(4, green.Get());
			break;
		case State::ScrollDown:
			draw(0, white.Get());
			draw(5, green.Get());
			break;
		case State::Idle:
		default:
			draw(0, white.Get());
			draw(1, white.Get());
			break;
		}
		g->SetTransform(D2D1::Matrix3x2F::Identity());
		return true;
	}

	void paintBadge()
	{
		if (!canvas_) return;
		if (!ensureLayouts()) return;
		const int pw = (int)w;
		const int ph = (int)h;
		if (pw <= 0 || ph <= 0) return;
		const float cw = (float)pw, ch = (float)ph;

		// 图标较小，先按 2× 分辨率画到离屏位图，再用线性缩放平均回窗口像素。
		// 这样细白描边、滚轮内孔和箭头尖端的边缘会更平顺；4× 对这么小的单色图标收益很低。
		if (ensureSupersampleTarget(pw, ph)) {
			ssCtx_->BeginDraw();
			ssCtx_->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
			const auto base = D2D1::Matrix3x2F::Scale((float)ssW_ / cw, (float)ssH_ / ch);
			const bool drew = drawContent(ssCtx_.Get(), base, cw, ch);
			const HRESULT hr = ssCtx_->EndDraw();
			if (drew && SUCCEEDED(hr)) {
				if (ID2D1DeviceContext* dst = canvas_->startPaint()) {
					dst->SetTransform(D2D1::Matrix3x2F::Identity());
					dst->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
					dst->DrawBitmap(ssBitmap_.Get(), D2D1::RectF(0.f, 0.f, cw, ch), 1.f,
						D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
					canvas_->finishPaint();
					return;
				}
			}
		}
		// 离屏资源创建失败时退回直接绘制，保证图标仍可显示。
		if (ID2D1DeviceContext* ctx = canvas_->startPaint()) {
			ctx->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
			drawContent(ctx, D2D1::Matrix3x2F::Identity(), cw, ch);
			canvas_->finishPaint();
		}
	}

private:
	Ling::Canvas* canvas_{ nullptr };
	Microsoft::WRL::ComPtr<IDWriteTextLayout> layouts_[6];
	bool layoutsReady_{ false };
	int layoutW_{ 0 };
	int layoutH_{ 0 };
	Microsoft::WRL::ComPtr<ID2D1DeviceContext> ssCtx_;
	Microsoft::WRL::ComPtr<ID2D1Bitmap1> ssBitmap_;
	UINT ssW_{ 0 };
	UINT ssH_{ 0 };
	bool visible_{ false };
	State state_{ State::Idle };
	POINT lastCursor_{ INT_MIN, INT_MIN };
	RECT lastAvoid_{ 0, 0, 0, 0 };
	bool lastAvoidValid_{ false };
	bool captureAffinitySet_{ false };
	bool captureExcluded_{ false };
};
