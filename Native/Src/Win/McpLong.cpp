#include "pch.h"
#include "McpLong.h"
#include "LongMatch.h"
#include "ScreenCapture.h"
#include <UIAutomationClient.h>
#pragma comment(lib, "UIAutomationCore.lib")
#include <algorithm>
#include <chrono>
#include <thread>

using namespace Microsoft::WRL;

namespace
{
	struct CursorGuard
	{
		POINT saved{ 0, 0 };
		CursorGuard() { GetCursorPos(&saved); }
		~CursorGuard() { SetCursorPos(saved.x, saved.y); }
	};

	struct UiaScroll
	{
		ComPtr<IUIAutomation> automation;
		ComPtr<IUIAutomationScrollPattern> pattern;
		double totalPx{ 0.0 };
		double pct{ -1.0 };
		double viewportPx{ 0.0 };
		bool disabled{ false };
	};

	bool InitUia(POINT pt, UiaScroll& u)
	{
		u = UiaScroll{};
		if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(u.automation.GetAddressOf()))) || !u.automation)
			return false;
		ComPtr<IUIAutomation2> automation2;
		if (SUCCEEDED(u.automation.As(&automation2)) && automation2) {
			automation2->put_ConnectionTimeout(200);
			automation2->put_TransactionTimeout(200);
		}
		ComPtr<IUIAutomationElement> el;
		if (FAILED(u.automation->ElementFromPoint(pt, el.GetAddressOf())) || !el)
			return false;
		const ULONGLONG start = GetTickCount64();
		for (int depth = 0; depth < 10 && el; ++depth) {
			if (GetTickCount64() - start > 300) break;
			CONTROLTYPEID type = 0;
			el->get_CurrentControlType(&type);
			const bool scrollableKind = type == UIA_DocumentControlTypeId
				|| type == UIA_PaneControlTypeId || type == UIA_ListControlTypeId
				|| type == UIA_TreeControlTypeId || type == UIA_TableControlTypeId
				|| type == UIA_DataGridControlTypeId || type == UIA_GroupControlTypeId
				|| type == UIA_EditControlTypeId;
			ComPtr<IUIAutomationScrollPattern> pattern;
			if (scrollableKind && SUCCEEDED(el->GetCurrentPatternAs(UIA_ScrollPatternId,
				IID_PPV_ARGS(pattern.GetAddressOf()))) && pattern) {
				BOOL vertical = FALSE;
				double pct = -1.0, view = 0.0;
				RECT bounds{};
				if (SUCCEEDED(pattern->get_CurrentVerticallyScrollable(&vertical)) && vertical
					&& SUCCEEDED(pattern->get_CurrentVerticalScrollPercent(&pct)) && pct >= 0.0
					&& SUCCEEDED(pattern->get_CurrentVerticalViewSize(&view)) && view > 0.0 && view < 100.0
					&& SUCCEEDED(el->get_CurrentBoundingRectangle(&bounds))
					&& bounds.bottom > bounds.top + 32) {
					u.viewportPx = (double)(bounds.bottom - bounds.top);
					u.totalPx = u.viewportPx * 100.0 / view;
					u.pct = pct;
					u.pattern = pattern;
					return true;
				}
			}
			ComPtr<IUIAutomationTreeWalker> walker;
			u.automation->get_ControlViewWalker(walker.GetAddressOf());
			ComPtr<IUIAutomationElement> parent;
			if (!walker || FAILED(walker->GetParentElement(el.Get(), parent.GetAddressOf())) || !parent)
				break;
			el = parent;
		}
		return false;
	}

	// Returns false when UIA should be abandoned for the wheel fallback.
	bool AdvanceUia(UiaScroll& u, int stepPx, bool& atEnd)
	{
		atEnd = false;
		if (!u.pattern || u.disabled || u.totalPx < 100.0) return false;
		const double step = stepPx > 0 ? (double)stepPx : u.viewportPx * 0.65;
		const double next = (std::min)(100.0, u.pct + (std::max)(1.0, step) / u.totalPx * 100.0);
		if (next <= u.pct + 1e-9) {
			atEnd = true;
			return true;
		}
		if (FAILED(u.pattern->SetScrollPercent(-1.0, next))) {
			u.disabled = true;
			return false;
		}
		u.pct = next;
		if (u.pct >= 99.999) atEnd = true;
		return true;
	}

	void SendWheelInput(POINT pt, int notches)
	{
		SetCursorPos(pt.x, pt.y);
		Sleep(20);
		INPUT in{};
		in.type = INPUT_MOUSE;
		in.mi.dwFlags = MOUSEEVENTF_WHEEL;
		in.mi.mouseData = (DWORD)(-(LONG)WHEEL_DELTA * (LONG)std::clamp(notches, 1, 20));
		SendInput(1, &in, sizeof(INPUT));
	}

	void SendWheelMessage(POINT pt, int notches)
	{
		HWND h = WindowFromPoint(pt);
		if (!h) return;
		const short delta = (short)(-(LONG)WHEEL_DELTA * (LONG)std::clamp(notches, 1, 20));
		PostMessageW(h, WM_MOUSEWHEEL, MAKEWPARAM(0, delta), MAKELPARAM(pt.x, pt.y));
	}
}

bool McpLong::Capture(const CaptureOptions& options, Result& result, std::wstring& error)
{
	const RECT& r = options.rect;
	const int w = (int)(r.right - r.left);
	const int h = (int)(r.bottom - r.top);
	if (w < 8 || h < 24) {
		error = L"The capture rect is too small: width must be at least 8 and height at least 24.";
		return false;
	}
	const int maxSteps = std::clamp(options.maxSteps, 1, 50);
	const int intervalMs = std::clamp(options.intervalMs, 50, 3000);
	const int maxHeight = std::clamp(options.maxHeight, h, 100000);
	// The stitcher sees the capture rect, not the whole UIA viewport. Keep the
	// scroll step a fraction of the captured height so consecutive frames overlap.
	const double uiaStep = options.stepPx > 0 ? (double)options.stepPx : (double)h * 0.65;
	std::vector<BYTE> first = ScreenCapture::captureOrGdi(r.left, r.top, w, h);
	if (first.size() < (size_t)w * (size_t)h * 4u) {
		error = L"Screen capture failed for the long-screenshot region.";
		return false;
	}
	LongStitch::Stitcher stitcher;
	if (!stitcher.begin(first.data(), w, h, w * 4, maxHeight, 384ull << 20)) {
		error = L"Could not initialize the long-screenshot stitcher.";
		return false;
	}
	CursorGuard cursorGuard;
	UiaScroll uia;
	const bool uiaFound = InitUia(options.scrollPoint, uia);
	const HWND previousForeground = GetForegroundWindow();
	bool activatedTarget = false;
	auto activateScrollTarget = [&]() {
		if (activatedTarget) return;
		activatedTarget = true;
		HWND target = WindowFromPoint(options.scrollPoint);
		if (target) target = GetAncestor(target, GA_ROOT);
		if (!target || target == GetForegroundWindow()) return;
		const DWORD myThread = GetCurrentThreadId();
		const DWORD foregroundThread = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
		if (foregroundThread && foregroundThread != myThread)
			AttachThreadInput(myThread, foregroundThread, TRUE);
		SetForegroundWindow(target);
		if (foregroundThread && foregroundThread != myThread)
			AttachThreadInput(myThread, foregroundThread, FALSE);
	};
	int accepted = 0;
	int noMotion = 0;
	bool atEnd = false;
	bool tooLong = false;
	int steps = 0;
	int wheelDriver = 0; // 0 = WM_MOUSEWHEEL, 1 = SendInput
	for (int i = 0; i < maxSteps; ++i) {
		bool uiaAtEnd = false;
		bool scrolled = false;
		bool usedUia = false;
		bool wheelSent = false;
		if (uiaFound && !uia.disabled) {
			if (AdvanceUia(uia, (int)std::lround(uiaStep), uiaAtEnd)) {
				scrolled = true;
				usedUia = true;
			}
		}
		if (!scrolled) {
			activateScrollTarget();
			if (wheelDriver == 0) SendWheelMessage(options.scrollPoint, options.wheelNotches);
			else SendWheelInput(options.scrollPoint, options.wheelNotches);
			wheelSent = true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(intervalMs));
		std::vector<BYTE> frame = ScreenCapture::captureOrGdi(r.left, r.top, w, h);
		if (frame.size() < (size_t)w * (size_t)h * 4u) {
			error = L"Screen capture failed during the long screenshot.";
			return false;
		}
		const LongStitch::Stitched st = stitcher.push(frame.data(), w * 4);
		++steps;
		if (usedUia && !st.accepted && !st.sawMotion) {
			// Some controls expose ScrollPattern but ignore SetScrollPercent.
			// Stop trusting UIA and retry with the wheel driver on the next step.
			uia.disabled = true;
			noMotion = 0;
		}
		else if (wheelSent && wheelDriver == 0 && !st.accepted && !st.sawMotion) {
			// Targeted wheel messages are ignored by some controls; retry with real input.
			wheelDriver = 1;
			noMotion = 0;
		}
		else if (st.accepted) {
			++accepted;
			noMotion = 0;
		}
		else if (!st.sawMotion) {
			++noMotion;
		}
		else {
			noMotion = 0;
		}
		if (st.tooLong) {
			tooLong = true;
			break;
		}
		if (uiaAtEnd) {
			atEnd = true;
			break;
		}
		if (uiaFound && !uia.disabled && uia.pct >= 99.999) {
			atEnd = true;
			break;
		}
		if (noMotion >= 2) {
			atEnd = true;
			break;
		}
	}
	result = Result{};
	result.width = w;
	result.height = stitcher.height();
	if (!stitcher.data() || result.height <= 0) {
		error = L"The long-screenshot stitcher produced no image.";
		return false;
	}
	const size_t bytes = (size_t)w * (size_t)result.height * 4u;
	result.pixels.assign(stitcher.data(), stitcher.data() + bytes);
	result.steps = steps;
	result.reachedEnd = atEnd;
	result.tooLong = tooLong;
	if (tooLong) result.note = L"Reached the maximum stitched height.";
	else if (accepted == 0) result.note = L"No scrolling movement was stitched; the first frame is returned.";
	else if (atEnd) result.note = L"Reached the end of the scrollable content.";
	else result.note = L"Stopped after the requested number of scroll steps.";
	(void)uiaFound;
	if (activatedTarget && previousForeground && IsWindow(previousForeground))
		SetForegroundWindow(previousForeground);
	return true;
}

bool McpLong::Concat(const std::vector<ImagePixels>& images, int maxHeight, Result& result, std::wstring& error)
{
	if (images.size() < 2) {
		error = L"stitch requires at least two images.";
		return false;
	}
	const int w = images.front().width;
	if (w < 1) {
		error = L"Invalid image width.";
		return false;
	}
	const int limit = std::clamp(maxHeight, 1, 100000);
	long long total = 0;
	for (const auto& img : images) {
		if (img.width != w) {
			error = L"All images must have the same width for a vertical stitch.";
			return false;
		}
		if (img.height < 1 || img.pixels.size() < (size_t)img.width * (size_t)img.height * 4u) {
			error = L"Invalid image pixels for the vertical stitch.";
			return false;
		}
		total += img.height;
		if (total > limit) {
			error = L"The combined image would exceed maxHeight (" + std::to_wstring(limit) + L").";
			return false;
		}
	}
	result = Result{};
	result.width = w;
	result.height = (int)total;
	result.pixels.resize((size_t)w * (size_t)result.height * 4u);
	size_t dst = 0;
	for (const auto& img : images) {
		const size_t bytes = (size_t)img.width * (size_t)img.height * 4u;
		memcpy(result.pixels.data() + dst, img.pixels.data(), bytes);
		dst += bytes;
	}
	result.steps = 0;
	result.reachedEnd = true;
	result.note = L"Vertically concatenated " + std::to_wstring(images.size()) + L" images.";
	return true;
}
