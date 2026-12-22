#include "pch.h"
#include "HotkeyToast.h"
#include "../Lang.h"
#include "../Tool/DpiUtil.h"
#include "../Tool/IconCodes.h"
#include <algorithm>
#include <cmath>
#include <memory>

using Microsoft::WRL::ComPtr;

namespace {
	std::unique_ptr<HotkeyToast> g_toast;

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

void HotkeyToast::showState(bool off)
{
	if (!hwnd) return;
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->dwriteFactory) return;
	const float s = dpi > 0.05f ? dpi : 1.f;
	muted_ = off;
	const std::wstring text = Lang::get(off ? L"shortcut.hotkeysOffToast" : L"shortcut.hotkeysOnToast");
	const wchar_t* icon = off ? Icon::Cancel : Icon::Done;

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

	const RECT work = primaryWorkArea();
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

void HotkeyToast::dispose()
{
	g_toast.reset();
}
