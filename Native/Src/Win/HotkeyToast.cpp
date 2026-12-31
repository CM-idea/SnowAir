#include "pch.h"
#include "HotkeyToast.h"
#include "../Lang.h"
#include "../App.h"
#include <timeapi.h>
#include "../Tool/DpiUtil.h"
#include "../Tool/IconCodes.h"
#include <algorithm>
#include <cmath>
#include <memory>

using Microsoft::WRL::ComPtr;

namespace {
	std::unique_ptr<HotkeyToast> g_toast;
	std::unique_ptr<RecordSaveToast> g_saveToast;

	// 前台是不是其他程序的全屏窗口（与全屏停用热键使用同一判定口径）。
	bool foregroundFullscreen()
	{
		HWND fg = GetForegroundWindow();
		if (!fg || !IsWindowVisible(fg) || IsIconic(fg)) return false;
		DWORD pid{ 0 };
		GetWindowThreadProcessId(fg, &pid);
		if (pid == GetCurrentProcessId()) return false;
		wchar_t cls[64]{};
		GetClassNameW(fg, cls, _countof(cls));
		if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0
			|| wcscmp(cls, L"Shell_TrayWnd") == 0) return false;
		if (IsZoomed(fg) && (GetWindowLongW(fg, GWL_STYLE) & WS_CAPTION)) return false;
		RECT rc{};
		if (!GetWindowRect(fg, &rc)) return false;
		MONITORINFO mi{ sizeof(MONITORINFO) };
		if (!GetMonitorInfoW(MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST), &mi)) return false;
		const RECT& m = mi.rcMonitor;
		return rc.left <= m.left + 1 && rc.top <= m.top + 1
			&& rc.right >= m.right - 1 && rc.bottom >= m.bottom - 1;
	}

	RECT primaryWorkArea()
	{
		RECT work{};
		if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
			work.left = 0;
			work.top = 0;
			work.right = GetSystemMetrics(SM_CXSCREEN);
			work.bottom = GetSystemMetrics(SM_CYSCREEN);
		}
		return work;
	}
}

HotkeyToast::HotkeyToast()
{
	// 提示固定落在主屏右下角，按主屏的 DPI 缩放。
	const RECT work = primaryWorkArea();
	const POINT probe{ work.right - 1, work.bottom - 1 };
	dpi = DpiUtil::dpiForPoint(probe);
	createNativeWindow(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT, WS_POPUP);
	disableWinAnimation();
	disableBorderRadius();
}

HotkeyToast::~HotkeyToast()
{
	if (hwnd) { close(); hwnd = nullptr; }
}

void HotkeyToast::onCreated()
{
	body->setBg(0);
	canvas_ = body->makeChild<Ling::Canvas>();
	canvas_->setPositionType(Ling::Position::Absolute);
	canvas_->setPosition(Ling::Edge::Left, 0.f);
	canvas_->setPosition(Ling::Edge::Top, 0.f);
	canvas_->setSizePercent(100.f, 100.f);
	onTimer.add([this](UINT id) {
		if (id == kHideTimerId) hideNow();
	});
}

void HotkeyToast::layout()
{
	Ling::WinBase::layout();
	if (showing_) paintToast();
}

void HotkeyToast::showMessage(const std::wstring& text, bool success)
{
	if (!hwnd) return;
	const RECT work = primaryWorkArea();
	dpi = DpiUtil::normalized(DpiUtil::dpiForPoint(POINT{ work.right - 1, work.bottom - 1 }));
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->dwriteFactory) return;
	const float s = dpi > 0.05f ? dpi : 1.f;
	muted_ = !success;
	const wchar_t* icon = success ? Icon::Done : Icon::Cancel;

	textLayout_ = Ling::D2D::makeTextLayout(text, 17.f * s);
	iconLayout_.Reset();
	auto* format = d2d->getTextFormat(Icon::Family);
	if (!textLayout_ || !format) return;
	if (FAILED(d2d->dwriteFactory->CreateTextLayout(icon, 1, format, 96.f * s, 96.f * s,
		iconLayout_.GetAddressOf())) || !iconLayout_) return;
	iconLayout_->SetFontSize(20.f * s, DWRITE_TEXT_RANGE{ 0, 1 });

	DWRITE_TEXT_METRICS tm{}, im{};
	if (FAILED(textLayout_->GetMetrics(&tm)) || FAILED(iconLayout_->GetMetrics(&im))) return;
	const float padX = 14.f * s, padY = 9.f * s, gap = 7.f * s;
	const float boxW = im.width + gap + tm.width + padX * 2.f;
	const float boxH = std::max(im.height, tm.height) + padY * 2.f;
	if (boxW <= 1.f || boxH <= 1.f) return;

	const bool wasShowing = showing_;
	if (wasShowing) killTimer(kHideTimerId);
	showing_ = true;
	setSize(boxW / s, boxH / s);

	const int margin = (int)std::lround(20.f * s);
	int x = work.right - (int)std::lround(boxW) - margin;
	int y = work.bottom - (int)std::lround(boxH) - margin;
	if (x < work.left) x = work.left;
	if (y < work.top) y = work.top;
	setPosition(x, y);
	ShowWindow(hwnd, SW_SHOWNOACTIVATE);
	SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
	refresh();
	setTimer(kShowMs, kHideTimerId);
}

void HotkeyToast::showState(bool off)
{
	showMessage(Lang::get(off ? L"shortcut.hotkeysOffToast" : L"shortcut.hotkeysOnToast"), !off);
}

void HotkeyToast::hideNow()
{
	killTimer(kHideTimerId);
	if (!showing_) return;
	showing_ = false;
	if (hwnd) ShowWindow(hwnd, SW_HIDE);
}

void HotkeyToast::paintToast()
{
	if (!canvas_ || !hwnd || !showing_ || !textLayout_ || !iconLayout_) return;
	ID2D1DeviceContext* ctx = canvas_->startPaint();
	if (!ctx) return;
	ctx->Clear(D2D1::ColorF(0, 0.f, 0.f, 0.f));
	const float s = dpi > 0.05f ? dpi : 1.f;
	const float W = w, H = h;
	DWRITE_TEXT_METRICS tm{}, im{};
	textLayout_->GetMetrics(&tm);
	iconLayout_->GetMetrics(&im);
	const float padX = 14.f * s, gap = 7.f * s;

	ComPtr<ID2D1SolidColorBrush> bg, fg, accent;
	ctx->CreateSolidColorBrush(D2D1::ColorF(0x1E1E1F, 0.94f), bg.GetAddressOf());
	ctx->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), fg.GetAddressOf());
	ctx->CreateSolidColorBrush(Ling::Color(muted_ ? Icon::ColorCancel : Icon::ColorDone).getD2DColor(),
		accent.GetAddressOf());
	if (bg) {
		const float radius = 8.f * s;
		ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.f, 0.f, W, H), radius, radius), bg.Get());
	}
	if (accent) ctx->DrawTextLayout(D2D1::Point2F(padX, (H - im.height) * 0.5f), iconLayout_.Get(), accent.Get());
	if (fg) ctx->DrawTextLayout(D2D1::Point2F(padX + im.width + gap, (H - tm.height) * 0.5f), textLayout_.Get(), fg.Get());
	canvas_->finishPaint();
}

void HotkeyToast::notify(bool off)
{
	// 全屏应用只播放系统默认提示音（“咚”），不弹提示；非全屏只弹提示，不发声。
	if (foregroundFullscreen()) { MessageBeep(MB_OK); return; }
	if (!g_toast) g_toast = std::make_unique<HotkeyToast>();
	g_toast->showState(off);
}

void HotkeyToast::notifyText(const std::wstring& text, bool success)
{
	if (text.empty()) return;
	if (foregroundFullscreen()) { MessageBeep(MB_OK); return; }
	if (!g_toast) g_toast = std::make_unique<HotkeyToast>();
	g_toast->showMessage(text, success);
}

void HotkeyToast::dispose()
{
	g_toast.reset();
	g_saveToast.reset();
}

// ========================================================================
//  录屏保存提示
// ========================================================================

RecordSaveToast::RecordSaveToast()
{
	const RECT work = primaryWorkArea();
	dpi = DpiUtil::dpiForPoint(POINT{ work.right - 1, work.bottom - 1 });
	createNativeWindow(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT, WS_POPUP);
	disableWinAnimation();
	disableBorderRadius();
}

RecordSaveToast::~RecordSaveToast()
{
	if (highResTimer_) {
		timeEndPeriod(1);
		highResTimer_ = false;
	}
	if (hwnd) { close(); hwnd = nullptr; }
}

void RecordSaveToast::onCreated()
{
	body->setBg(0);
	canvas_ = body->makeChild<Ling::Canvas>();
	canvas_->enableSwapChain();
	canvas_->setPositionType(Ling::Position::Absolute);
	canvas_->setPosition(Ling::Edge::Left, 0.f);
	canvas_->setPosition(Ling::Edge::Top, 0.f);
	canvas_->setSizePercent(100.f, 100.f);
	onTimer.add([this](UINT id) {
		if (id != kTickTimerId) return;
		const ULONGLONG now = GetTickCount64();
		if (success_) {
			const float elapsed = (float)(now - successStartedMs_);
			if (elapsed >= kSuccessMs) {
				hideSaving();
				return;
			}
			// 深灰到成功绿的平滑过渡。
			const float mt = std::clamp(elapsed / kSuccessTintMs, 0.f, 1.f);
			successMix_ = mt * mt * (3.f - 2.f * mt);
			const int nextPercent = (int)std::lround((float)successPercentFrom_
				+ (100 - successPercentFrom_) * successMix_);
			if (nextPercent != percent_) {
				percent_ = nextPercent;
				const float s = dpi > 0.05f ? dpi : 1.f;
				percentLayout_ = Ling::D2D::makeTextLayout(std::to_wstring(percent_) + L"%", 16.f * s);
			}
			float alpha = 1.f;
			const float fadeStart = kSuccessMs - kSuccessFadeOutMs;
			if (elapsed > fadeStart) {
				const float t = std::clamp((elapsed - fadeStart) / kSuccessFadeOutMs, 0.f, 1.f);
				alpha *= 1.f - t * t * (3.f - 2.f * t);
			}
			opacity_ = std::clamp(alpha, 0.f, 1.f);
			refresh();
			return;
		}
		const int oldPercent = percent_;
		updateProgress();
		if (percent_ != oldPercent) refresh();
	});
}

void RecordSaveToast::layout()
{
	Ling::WinBase::layout();
	if (showing_) paintToast();
}

void RecordSaveToast::updateProgress()
{
	// SinkWriter::Finalize 没有实际百分比回调。按收尾阶段平滑推进一个只增不减的估算值：
	// 前几秒快速到 50%，之后放缓，真实完成前最多显示 99%，完成回调回来后直接收起。
	const float sec = (float)(GetTickCount64() - startedMs_) / 1000.f;
	int next = (int)std::lround(99.f * (1.f - std::exp(-sec / 6.f)));
	if (sec > 0.f && next < 1) next = 1;
	next = std::clamp(next, 0, 99);
	if (next == percent_) return;
	percent_ = next;
	const float s = dpi > 0.05f ? dpi : 1.f;
	percentLayout_ = Ling::D2D::makeTextLayout(std::to_wstring(percent_) + L"%", 16.f * s);
}

void RecordSaveToast::showSaving(bool likelyLong)
{
	if (!g_saveToast) g_saveToast = std::unique_ptr<RecordSaveToast>(new RecordSaveToast());
	auto* self = g_saveToast.get();
	if (!self || !self->hwnd) return;
	self->killTimer(kTickTimerId);
	if (self->highResTimer_) {
		timeEndPeriod(1);
		self->highResTimer_ = false;
	}
	if (self->showing_) {
		self->showing_ = false;
		ShowWindow(self->hwnd, SW_HIDE);
	}
	// 只给预计会明显等待的导出看：未达到慢收尾时长的快收尾完全不显示提示。
	if (!likelyLong) return;
	self->pendingSinceMs_ = GetTickCount64();
	self->showNow();
}

void RecordSaveToast::showNow()
{
	auto* self = this;
	const RECT work = primaryWorkArea();
	self->dpi = DpiUtil::normalized(DpiUtil::dpiForPoint(POINT{ work.right - 1, work.bottom - 1 }));
	// 系统缩放可能在上次显示后改过；每次显示按当前主屏 DPI 重建字宽与度量缓存。
	self->titleLayout_.Reset();
	self->percentLayout_.Reset();
	self->percentSlotWidth_ = 0.f;
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->dwriteFactory) return;
	const float s = self->dpi > 0.05f ? self->dpi : 1.f;
	if (!self->titleLayout_) {
		self->titleLayout_ = Ling::D2D::makeTextLayout(Lang::get(L"video.saving"), 16.f * s);
		if (!self->titleLayout_) return;
	}
	if (self->percentSlotWidth_ <= 0.f) {
		// 百分比从 1% 到 100% 宽度会变；预留「100%」的固定宽度，进度条不会跟着数字抖动。
		auto slotLayout = Ling::D2D::makeTextLayout(L"100%", 16.f * s);
		DWRITE_TEXT_METRICS sm{};
		if (slotLayout && SUCCEEDED(slotLayout->GetMetrics(&sm))) self->percentSlotWidth_ = sm.width;
	}
	self->showing_ = true;
	self->success_ = false;
	self->opacity_ = 1.f;
	self->successMix_ = 0.f;
	self->startedMs_ = self->pendingSinceMs_ ? self->pendingSinceMs_ : GetTickCount64();
	self->percent_ = -1;
	self->updateProgress();
	// 高度与「开关热键」提示共用同一套度量：17px 文案、20px 图标、上下各 9px 内边距。
	const float logicalW = 300.f;
	float logicalH = 44.f;
	if (auto* format = d2d->getTextFormat(Icon::Family)) {
		ComPtr<IDWriteTextLayout> measureText, measureIcon;
		measureText = Ling::D2D::makeTextLayout(Lang::get(L"shortcut.hotkeysOnToast"), 17.f * s);
		if (measureText && SUCCEEDED(d2d->dwriteFactory->CreateTextLayout(Icon::Done, 1, format,
			96.f * s, 96.f * s, measureIcon.GetAddressOf())) && measureIcon) {
			measureIcon->SetFontSize(20.f * s, DWRITE_TEXT_RANGE{ 0, 1 });
			DWRITE_TEXT_METRICS tm{}, im{};
			if (SUCCEEDED(measureText->GetMetrics(&tm)) && SUCCEEDED(measureIcon->GetMetrics(&im)))
				logicalH = ((std::max)(im.height, tm.height) + 18.f * s) / s;
		}
	}
	self->setSize(logicalW, logicalH);
	const int wpx = (int)std::lround(logicalW * s);
	const int hpx = (int)std::lround(logicalH * s);
	const int margin = (int)std::lround(20.f * s);
	self->setPosition((std::max)(work.left, work.right - wpx - margin),
		(std::max)(work.top, work.bottom - hpx - margin));
	// 保存提示绝不能出现在用户刚录下的最后一帧里。
	App::excludeFromCapture(self->hwnd);
	ShowWindow(self->hwnd, SW_SHOWNOACTIVATE);
	SetWindowPos(self->hwnd, HWND_TOPMOST, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
	if (!self->highResTimer_) {
		timeBeginPeriod(1);   // 8ms 定时器才会真正按帧触发，避免 16ms 定时器与合成错拍造成跳帧
		self->highResTimer_ = true;
	}
	self->setTimer(8, kTickTimerId);
	self->refresh();
}

void RecordSaveToast::completeSaving()
{
	auto* self = g_saveToast.get();
	if (!self) return;
	if (!self->showing_) return;
	self->success_ = true;
	self->successStartedMs_ = GetTickCount64();   // 与复制色值的绿色反馈同长（700ms，含淡出）
	self->successMix_ = 0.f;
	// 数字跟着染色过渡一起平滑走到 100%，不在完成瞬间硬跳到 100%。
	self->successPercentFrom_ = std::clamp(self->percent_, 0, 100);
	self->refresh();
}

void RecordSaveToast::hideSaving()
{
	auto* self = g_saveToast.get();
	if (!self) return;
	self->killTimer(kTickTimerId);
	if (self->highResTimer_) {
		timeEndPeriod(1);
		self->highResTimer_ = false;
	}
	if (!self->showing_) return;
	self->showing_ = false;
	self->success_ = false;
	self->opacity_ = 1.f;
	self->successMix_ = 0.f;
	if (self->hwnd) ShowWindow(self->hwnd, SW_HIDE);
}

void RecordSaveToast::dispose()
{
	g_saveToast.reset();
}

void RecordSaveToast::paintToast()
{
	if (!canvas_ || !hwnd || !showing_ || !titleLayout_) return;
	ID2D1DeviceContext* ctx = canvas_->startPaint();
	if (!ctx) return;
	ctx->Clear(D2D1::ColorF(0, 0.f, 0.f, 0.f));
	const float s = dpi > 0.05f ? dpi : 1.f;
	const float W = w, H = h;
	const float padX = 14.f * s;
	const float mix = success_ ? std::clamp(successMix_, 0.f, 1.f) : 0.f;
	const auto lerp = [mix](float a, float b) { return a + (b - a) * mix; };
	const float bgR = lerp(0x1E / 255.f, 0x34 / 255.f);
	const float bgG = lerp(0x1E / 255.f, 0xC7 / 255.f);
	const float bgB = lerp(0x1F / 255.f, 0x59 / 255.f);
	const float accentR = lerp(0x34 / 255.f, 1.f);
	const float accentG = lerp(0xC7 / 255.f, 1.f);
	const float accentB = lerp(0x59 / 255.f, 1.f);
	ComPtr<ID2D1SolidColorBrush> bg, fg, track, accent;
	ctx->CreateSolidColorBrush(D2D1::ColorF(bgR, bgG, bgB, lerp(0.96f, 1.f)), bg.GetAddressOf());
	ctx->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), fg.GetAddressOf());
	ctx->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White, lerp(0.16f, 0.32f)), track.GetAddressOf());
	ctx->CreateSolidColorBrush(D2D1::ColorF(accentR, accentG, accentB), accent.GetAddressOf());
	if (bg) bg->SetOpacity(opacity_);
	if (fg) fg->SetOpacity(opacity_);
	if (track) track->SetOpacity(opacity_);
	if (accent) accent->SetOpacity(opacity_);
	if (bg) {
		const float radius = 8.f * s;
		ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.f, 0.f, W, H), radius, radius), bg.Get());
	}
	DWRITE_TEXT_METRICS tm{}, pm{};
	titleLayout_->GetMetrics(&tm);
	if (fg) ctx->DrawTextLayout(D2D1::Point2F(padX, (H - tm.height) * 0.5f), titleLayout_.Get(), fg.Get());
	float percentX = W - padX;
	if (percentLayout_) {
		percentLayout_->GetMetrics(&pm);
		const float slotW = percentSlotWidth_ > 0.f ? percentSlotWidth_ : pm.width;
		percentX = W - padX - slotW;
		const float drawX = W - padX - pm.width;
		if (accent)
			ctx->DrawTextLayout(D2D1::Point2F(drawX, (H - pm.height) * 0.5f), percentLayout_.Get(), accent.Get());
	}
	else {
		percentX = W - padX - percentSlotWidth_;
	}
	const float gap = 12.f * s;
	const float barL = padX + tm.width + gap;
	const float barR = percentX - gap;
	const float barT = (H - 5.f * s) * 0.5f, barH = 5.f * s;
	const float barW = (std::max)(0.f, barR - barL);
	if (track && accent) {
		const float r = barH * 0.5f;
		ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barL, barT, barR, barT + barH), r, r), track.Get());
		const float fillW = barW * std::clamp(percent_, 0, 100) / 100.f;
		if (fillW > 0.5f) {
			ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barL, barT, barL + fillW, barT + barH), r, r), accent.Get());
		}
	}
	canvas_->finishPaint();
}
