#include "pch.h"
#include <include/Ling.h>
#include "McpAnnotate.h"
#include "McpPin.h"
#include "AnnotHost.h"
#include "WinPin.h"
#include "ClipPin.h"
#include "../Setting.h"
#include "../History.h"
#include "../Tool/ToolSub.h"
#include "../Shape/ShapeBase.h"
#include "../Shape/ShapeText.h"
#include "../Shape/ShapeLine.h"
#include <algorithm>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace
{
	std::mutex g_mu;
	std::condition_variable g_cv;
	std::thread g_thread;
	HWND g_wnd{ nullptr };
	bool g_started{ false };
	bool g_ready{ false };
	bool g_ok{ false };

	constexpr UINT kRunTask = WM_APP + 1;
	constexpr UINT kQuitWorker = WM_APP + 2;

	LRESULT CALLBACK WorkerProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
	{
		if (msg == kRunTask) {
			auto* fn = reinterpret_cast<std::function<void()>*>(lParam);
			if (fn) (*fn)();
			return 0;
		}
		if (msg == kQuitWorker) {
			PostQuitMessage(0);
			return 0;
		}
		return DefWindowProcW(hwnd, msg, wParam, lParam);
	}

	bool EnsureWorker(std::wstring& error)
	{
		std::unique_lock<std::mutex> lock(g_mu);
		if (!g_started) {
			g_started = true;
			g_ready = false;
			g_ok = false;
			try {
				g_thread = std::thread([] {
					bool ok = Ling::init();
					if (ok) Ling::D2D::addFonts({ L"icon.ttf" });
					if (!ok) {
						std::lock_guard<std::mutex> lock(g_mu);
						g_ready = true;
						g_ok = false;
						g_cv.notify_all();
						return;
					}
					WNDCLASSEXW wc{ sizeof(wc) };
					wc.lpfnWndProc = WorkerProc;
					wc.hInstance = GetModuleHandleW(nullptr);
					wc.lpszClassName = L"SnowAirMcpAnnotWnd";
					RegisterClassExW(&wc);
					HWND w = CreateWindowExW(0, wc.lpszClassName, L"SnowAirMCP Annotation", 0, 0, 0, 0, 0,
						nullptr, nullptr, wc.hInstance, nullptr);
					if (!w) {
						Ling::dispose();
						std::lock_guard<std::mutex> lock(g_mu);
						g_ready = true;
						g_ok = false;
						g_cv.notify_all();
						return;
					}
					{
						std::lock_guard<std::mutex> lock(g_mu);
						g_wnd = w;
						g_ready = true;
						g_ok = true;
						g_cv.notify_all();
					}
					MSG msg{};
					while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
						TranslateMessage(&msg);
						DispatchMessageW(&msg);
					}
					{
						std::lock_guard<std::mutex> lock(g_mu);
						g_wnd = nullptr;
						g_ok = false;
					}
					DestroyWindow(w);
					Ling::dispose();
				});
			}
			catch (...) {
				g_started = false;
				error = L"Could not start the annotation worker thread.";
				return false;
			}
		}
		g_cv.wait(lock, [] { return g_ready; });
		if (!g_ok) {
			error = L"Could not initialize the annotation renderer (Direct2D/annotation host).";
			return false;
		}
		return true;
	}

	template <typename Fn>
	bool RunOnWorker(Fn&& fn, std::wstring& error)
	{
		if (!EnsureWorker(error)) return false;
		bool ok = false;
		std::wstring local;
		std::function<void()> task = [&]() {
			try { ok = fn(local); }
			catch (...) { ok = false; local = L"Annotation rendering failed."; }
		};
		SendMessageW(g_wnd, kRunTask, 0, reinterpret_cast<LPARAM>(&task));
		if (!ok) error = local.empty() ? L"Annotation rendering failed." : local;
		return ok;
	}

	class HeadlessHost : public AnnotHost
	{
	public:
		HeadlessHost()
		{
			dpi = 1.f;
			scale = 1.f;
		}
		void layoutTools() override {}
		bool InitImage(const std::vector<BYTE>& straight, int width, int height, std::wstring& error)
		{
			this->w = (float)width;
			this->h = (float)height;
			auto d2d = Ling::D2D::get();
			if (!d2d || !d2d->deviceContext) {
				error = L"Direct2D is unavailable.";
				return false;
			}
			std::vector<BYTE> premul(straight);
			const size_t n = premul.size() & ~(size_t)3;
			for (size_t i = 0; i < n; i += 4) {
				const unsigned a = premul[i + 3];
				if (a == 0) {
					premul[i] = premul[i + 1] = premul[i + 2] = 0;
				}
				else if (a < 255) {
					premul[i] = (BYTE)((premul[i] * a + 127) / 255);
					premul[i + 1] = (BYTE)((premul[i + 1] * a + 127) / 255);
					premul[i + 2] = (BYTE)((premul[i + 2] * a + 127) / 255);
				}
			}
			const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
				D2D1_BITMAP_OPTIONS_NONE,
				D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
				96.f, 96.f);
			const HRESULT hr = d2d->deviceContext->CreateBitmap(
				D2D1::SizeU((UINT32)width, (UINT32)height), premul.data(),
				(UINT32)((size_t)width * 4u), &props, screenImg.GetAddressOf());
			if (FAILED(hr) || !screenImg) {
				error = L"Could not create the annotation bitmap.";
				return false;
			}
			return true;
		}
		bool Prepare(std::wstring& error)
		{
			history = std::make_unique<History>(this);
			toolSub = std::make_unique<ToolSub>(this, true);
			if (!history || !toolSub) {
				error = L"Could not create the annotation host.";
				return false;
			}
			return true;
		}
		void LabelDimension(ShapeBase* shape)
		{
			if (!shape) return;
			const std::wstring label = dimensionTextFor(shape);
			if (label.empty()) return;
			if (auto* t = ensureShaftText(shape, label, 24.f * dpi)) t->setAutoText(label);
		}
		void LabelAngle(ShapeBase* shape)
		{
			auto* line = castAs<ShapeLine>(shape);
			if (!line) return;
			const std::wstring label = line->angleLabelText();
			if (label.empty()) return;
			if (auto* t = ensureShaftText(shape, label, line->angleLabelFontPx())) t->setAutoText(label);
		}
	};

	void ResetToolSub(ToolSub& ts)
	{
		ts.isEllipse = false;
		ts.isRectFill = false;
		ts.isRectDash = false;
		ts.isLineDash = false;
		ts.isLineRound = false;
		ts.isArrowDash = false;
		ts.isArrowRound = false;
		ts.isArrowCurve = false;
		ts.isArrowFill = true;
		ts.isLine = false;
		ts.isPenDash = false;
		ts.isPenSoft = false;
		ts.isPenFade = false;
		ts.isPenRound = false;
		ts.isPenMarker = false;
		ts.isNumberFill = true;
		ts.isNumberNoTail = false;
		ts.isTextBold = false;
		ts.isTextItalic = false;
		ts.isTextUnderline = false;
		ts.isTextStroke = false;
		ts.isMosaicBlur = false;
		ts.isHighlightEllipse = false;
		ts.isHighlightBorder = false;
		ts.isPatinaGreen = true;
		ts.isPatinaWatermark = true;
		ts.isLineTransparent = false;
		ts.rectKind = ToolSub::RectShape;
		ts.polygonSides = 3;
		ts.starPoints = 5;
		ts.cornerRadius = 0.f;
		ts.lineKind = ToolSub::LineStraight;
		ts.arrowHead = ToolSub::ArrowDefault;
		ts.arrowEnd = 0;
		ts.rectOpacity = 100;
		ts.watermarkOpacity = 10;
		ts.watermarkAngle = 45.f;
		ts.watermarkText.clear();
		ts.lineFrameText.clear();
		ts.numberStyle = ToolSub::NumberDigit;
		ts.patinaPlan = 0;
		ts.patinaWmSize = 20;
		ts.setHeadlessSliderPx(2.f);
		ts.selectColorByValue(0xFF272CFFu);
	}

	bool ApplyShape(HeadlessHost& host, const McpAnnotate::ShapeSpec& s, std::wstring& error)
	{
		ToolSub& ts = *host.toolSub;
		ResetToolSub(ts);
		const std::wstring& tool = s.tool;

		if (tool == L"watermark" || tool == L"patina") {
			if (tool == L"watermark") {
				if (s.text.empty()) {
					error = L"watermark requires text.";
					return false;
				}
				ts.watermarkText = s.text;
				ts.watermarkAngle = s.hasAngle ? s.angle : 45.f;
				ts.watermarkOpacity = s.opacity >= 0 ? std::clamp(s.opacity, 10, 100) : 10;
				if (s.hasColor) ts.selectColorByValue(s.color);
				ts.setHeadlessSliderPx(s.hasWidth ? std::clamp(s.width, 1.f, 200.f) : 2.f);
				host.clearForcedToolId();
				host.history->syncViewportFilters(L"watermark");
			}
			else {
				host.clearForcedToolId();
				host.history->syncViewportFilters(L"patina");
			}
			return true;
		}

		if (s.hasColor) ts.selectColorByValue(s.color);
		if (s.opacity >= 0) ts.rectOpacity = std::clamp(s.opacity, 10, 100);
		if (s.hasFill) {
			ts.isRectFill = s.fill;
			ts.isNumberFill = s.fill;
		}
		if (s.hasDash) {
			ts.isRectDash = s.dash;
			ts.isLineDash = s.dash;
			ts.isArrowDash = s.dash;
			ts.isPenDash = s.dash;
		}
		if (s.hasRound) {
			ts.isLineRound = s.round;
			ts.isArrowRound = s.round;
			ts.isPenRound = s.round;
		}
		if (s.hasCurve) ts.isArrowCurve = s.curve;
		if (s.arrowHead >= 0) ts.arrowHead = std::clamp(s.arrowHead, 0, 4);
		if (s.arrowEnd >= 0) ts.arrowEnd = std::clamp(s.arrowEnd, 0, 2);
		if (s.hasCornerRadius) ts.cornerRadius = std::clamp(s.cornerRadius, 0.f, 100.f);
		if (s.hasSides) {
			ts.polygonSides = std::clamp(s.sides, 3, 20);
			ts.starPoints = std::clamp(s.sides, 3, 20);
		}
		if (s.hasBold) ts.isTextBold = s.bold;
		if (s.hasItalic) ts.isTextItalic = s.italic;
		if (s.hasUnderline) ts.isTextUnderline = s.underline;
		if (s.hasNoTail) ts.isNumberNoTail = s.noTail;
		if (s.numberStyle >= 0) ts.numberStyle = std::clamp(s.numberStyle, 0, 2);
		if (s.hasHighlightEllipse) ts.isHighlightEllipse = s.highlightEllipse;
		if (s.hasHighlightBorder) ts.isHighlightBorder = s.highlightBorder;

		float sliderPx = 2.f;
		if (tool == L"text" || tool == L"number") {
			// schema 约定 width 也可作为 text/number 的字号；fontSize 显式给出时优先
			if (s.hasFontSize) sliderPx = std::clamp(s.fontSize, 1.f, 400.f);
			else if (s.hasWidth) sliderPx = std::clamp(s.width, 1.f, 400.f);
			else sliderPx = 24.f;
		}
		else if (s.hasWidth) sliderPx = std::clamp(s.width, 1.f, 200.f);
		else if (s.hasFontSize) sliderPx = std::clamp(s.fontSize, 1.f, 400.f);
		ts.setHeadlessSliderPx(sliderPx);

		std::wstring toolId;
		if (tool == L"rect") toolId = L"rect";
		else if (tool == L"ellipse") { ts.isEllipse = true; toolId = L"rect"; }
		else if (tool == L"polygon") { ts.rectKind = ToolSub::PolygonShape; toolId = L"rect"; }
		else if (tool == L"star") { ts.rectKind = ToolSub::StarShape; toolId = L"rect"; }
		else if (tool == L"diamond") { ts.rectKind = ToolSub::DiamondShape; toolId = L"rect"; }
		else if (tool == L"arrow") toolId = L"arrow";
		else if (tool == L"line") { ts.isLine = true; toolId = L"arrow"; }
		else if (tool == L"wave") { ts.lineKind = ToolSub::LineWave; toolId = L"line"; }
		else if (tool == L"dimension") { ts.lineKind = ToolSub::LineDimension; toolId = L"line"; }
		else if (tool == L"angle") { ts.lineKind = ToolSub::LineAngle; toolId = L"line"; }
		else if (tool == L"magnifier") { ts.lineKind = ToolSub::LineMagnifier; toolId = L"line"; }
		else if (tool == L"custom") { ts.rectKind = ToolSub::CustomShape; toolId = L"rect"; }
		else if (tool == L"bubble") { ts.lineKind = ToolSub::LineBubble; ts.lineFrameText = s.text; toolId = L"line"; }
		else if (tool == L"burst") { ts.lineKind = ToolSub::LineBurst; ts.lineFrameText = s.text; toolId = L"line"; }
		else if (tool == L"cross") { ts.lineKind = ToolSub::LineCross; toolId = L"line"; }
		else if (tool == L"check") { ts.lineKind = ToolSub::LineCheck; toolId = L"line"; }
		else if (tool == L"pen") toolId = L"pen";
		else if (tool == L"text") toolId = L"text";
		else if (tool == L"number") toolId = L"number";
		else if (tool == L"mosaic" || tool == L"blur") { ts.isMosaicBlur = (tool == L"blur"); toolId = L"mosaic"; }
		else if (tool == L"invert") toolId = L"invert";
		else if (tool == L"highlight") toolId = L"highlight";
		else {
			error = L"Unsupported annotation tool: " + tool;
			return false;
		}

		const float maxX = (std::max)(0.f, host.w - 1.f);
		const float maxY = (std::max)(0.f, host.h - 1.f);
		auto clampPoint = [&](float& x, float& y) {
			x = std::clamp(x, 0.f, maxX);
			y = std::clamp(y, 0.f, maxY);
		};
		auto needsDrag = [&]() -> bool {
			return tool == L"rect" || tool == L"ellipse" || tool == L"polygon" || tool == L"star" ||
				tool == L"diamond" || tool == L"arrow" || tool == L"line" || tool == L"wave" ||
				tool == L"dimension" || tool == L"magnifier" || tool == L"bubble" || tool == L"burst" || tool == L"mosaic" ||
				tool == L"blur" || tool == L"invert" || tool == L"highlight";
		};

		if (tool == L"angle") {
			if (s.points.size() < 3) {
				error = L"angle requires three points (vertex, baseline end, third point).";
				return false;
			}
			std::vector<std::pair<float, float>> pts = s.points;
			for (auto& pt : pts) clampPoint(pt.first, pt.second);
			host.setForcedToolId(toolId);
			ShapeBase* shape = host.history->createShape(L"", (int)std::lround(pts[0].first),
				(int)std::lround(pts[0].second));
			if (!shape) { error = L"Could not create the angle annotation."; return false; }
			shape->mouseDrag(pts[1].first, pts[1].second);
			shape->mouseUp(pts[1].first, pts[1].second);
			shape->mouseDown(pts[2].first, pts[2].second);
			shape->mouseUp(pts[2].first, pts[2].second);
			host.LabelAngle(shape);
			return true;
		}

		if (tool == L"custom") {
			if (s.points.size() < 3) {
				error = L"custom requires at least three points.";
				return false;
			}
			std::vector<std::pair<float, float>> pts = s.points;
			for (auto& pt : pts) clampPoint(pt.first, pt.second);
			host.setForcedToolId(toolId);
			ShapeBase* shape = host.history->createShape(L"", (int)std::lround(pts[0].first),
				(int)std::lround(pts[0].second));
			if (!shape) { error = L"Could not create the custom shape."; return false; }
			shape->penBegin(pts[0].first, pts[0].second);
			for (size_t i = 1; i < pts.size(); ++i)
				shape->penAddPoint(pts[i].first, pts[i].second, false);
			shape->penFinish();
			return true;
		}

		if (tool == L"pen") {
			if (s.points.size() < 2) {
				error = L"pen requires at least two points.";
				return false;
			}
			std::vector<std::pair<float, float>> pts = s.points;
			for (auto& pt : pts) clampPoint(pt.first, pt.second);
			host.setForcedToolId(toolId);
			ShapeBase* shape = host.history->createShape(L"", (int)std::lround(pts.front().first),
				(int)std::lround(pts.front().second));
			if (!shape) { error = L"Could not create the pen stroke."; return false; }
			for (size_t i = 1; i < pts.size(); ++i) shape->mouseDrag(pts[i].first, pts[i].second);
			shape->mouseUp(pts.back().first, pts.back().second);
			return true;
		}

		if (tool == L"text") {
			if (!s.hasFrom || s.text.empty()) {
				error = L"text requires from and non-empty text.";
				return false;
			}
			float x = s.x1, y = s.y1;
			clampPoint(x, y);
			host.setForcedToolId(toolId);
			ShapeBase* shape = host.history->createShape(L"", (int)std::lround(x), (int)std::lround(y));
			auto* t = castAs<ShapeText>(shape);
			if (!t) { error = L"Could not create the text annotation."; return false; }
			t->setTextFromPanel(s.text);
			t->finishEdit(false);
			return true;
		}

		if (!s.hasFrom) {
			error = L"from is required for " + tool + L".";
			return false;
		}
		float x1 = s.x1, y1 = s.y1, x2 = s.x2, y2 = s.y2;
		clampPoint(x1, y1);
		clampPoint(x2, y2);

		if (needsDrag() && (!s.hasTo || (x2 == x1 && y2 == y1))) {
			error = L"to (or box) with a non-zero size is required for " + tool + L".";
			return false;
		}

		host.setForcedToolId(toolId);
		ShapeBase* shape = host.history->createShape(L"", (int)std::lround(x1), (int)std::lround(y1));
		if (!shape) { error = L"Could not create annotation: " + tool; return false; }

		if (tool == L"bubble" || tool == L"burst") {
			shape->mouseDrag(x2, y2);
			shape->mouseUp(x2, y2);
			auto* t = castAs<ShapeText>(shape);
			if (t) {
				if (!s.text.empty()) t->applyTextFromUndo(s.text);
				else {
					// keep the empty frame; it is valid for bubble/burst
				}
			}
			return true;
		}
		if (tool == L"number") {
			shape->mouseUp(x1, y1);
			return true;
		}
		if (needsDrag()) {
			shape->mouseDrag(x2, y2);
			shape->mouseUp(x2, y2);
		}
		else {
			shape->mouseUp(x1, y1);
		}
		if (tool == L"dimension") host.LabelDimension(shape);
		return true;
	}

	bool RenderOnWorker(const McpAnnotate::Request& req, std::vector<BYTE>& outPixels, int& outW, int& outH, std::wstring& error)
	{
		if (req.width <= 0 || req.height <= 0 || !req.pixels) {
			error = L"Invalid source image.";
			return false;
		}
		const size_t bytes = (size_t)req.width * (size_t)req.height * 4u;
		std::vector<BYTE> source(req.pixels, req.pixels + bytes);
		auto host = std::make_unique<HeadlessHost>();
		if (!host->InitImage(source, req.width, req.height, error)) return false;
		if (!host->Prepare(error)) return false;
		for (size_t i = 0; i < req.shapes.size(); ++i) {
			std::wstring local;
			if (!ApplyShape(*host, req.shapes[i], local)) {
				error = L"shape " + std::to_wstring(i + 1) + L": " + (local.empty() ? L"failed" : local);
				return false;
			}
		}
		D2D1_SIZE_U size{};
		if (!host->getAnnotPixels(outPixels, size)) {
			error = L"Annotation export failed.";
			return false;
		}
		outW = (int)size.width;
		outH = (int)size.height;
		// D2D outputs premultiplied alpha; MCP/PNG callers expect straight BGRA.
		for (size_t i = 0; i + 3 < outPixels.size(); i += 4) {
			const unsigned a = outPixels[i + 3];
			if (a > 0 && a < 255) {
				outPixels[i] = (BYTE)(std::min(255u, (outPixels[i] * 255u + a / 2) / a));
				outPixels[i + 1] = (BYTE)(std::min(255u, (outPixels[i + 1] * 255u + a / 2) / a));
				outPixels[i + 2] = (BYTE)(std::min(255u, (outPixels[i + 2] * 255u + a / 2) / a));
			}
		}
		return true;
	}
}

bool McpAnnotate::Render(const Request& request, std::vector<BYTE>& outPixels, int& outW, int& outH, std::wstring& error)
{
	return RunOnWorker([&](std::wstring& local) {
		return RenderOnWorker(request, outPixels, outW, outH, local);
	}, error);
}

void McpAnnotate::Shutdown()
{
	HWND w = nullptr;
	std::thread th;
	{
		std::lock_guard<std::mutex> lock(g_mu);
		if (!g_started) return;
		w = g_wnd;
		th = std::move(g_thread);
		g_started = false;
		g_wnd = nullptr;
		g_ready = false;
		g_ok = false;
	}
	if (w) PostMessageW(w, kQuitWorker, 0, 0);
	if (th.joinable()) th.join();
}

bool McpPin::Create(int x, int y, int w, int h, const BYTE* pixels, const wchar_t* sourcePath, std::wstring& error)
{
	if (w <= 0 || h <= 0 || !pixels) {
		error = L"Invalid pin image.";
		return false;
	}
	const size_t bytes = (size_t)w * (size_t)h * 4u;
	std::vector<BYTE> data(pixels, pixels + bytes);
	std::wstring path = sourcePath ? sourcePath : L"";
	return RunOnWorker([&](std::wstring& local) {
		AnnotHost::setHeadlessToolSub(true);
		WinPin* pin = WinPin::initFromData(x, y, w, h, data, path);
		AnnotHost::setHeadlessToolSub(false);
		if (!pin) {
			local = L"Could not create the pin window.";
			return false;
		}
		return true;
	}, error);
}

bool McpPin::CloseAll(std::wstring& error)
{
	return RunOnWorker([](std::wstring&) {
		WinPin::dispose();
		ClipPin::closeAll();
		return true;
	}, error);
}

bool McpPin::ToggleHidden(std::wstring& error)
{
	return RunOnWorker([](std::wstring&) {
		WinPin::toggleAllHidden();
		return true;
	}, error);
}

bool McpPin::HasAny()
{
	bool any = false;
	std::wstring error;
	RunOnWorker([&](std::wstring&) {
		any = WinPin::hasWindow() || ClipPin::hasAny();
		return true;
	}, error);
	return any;
}

bool McpPin::ShowText(const std::wstring& text, std::wstring& error)
{
	if (text.empty()) {
		error = L"Invalid text: text pins need non-empty text.";
		return false;
	}
	return RunOnWorker([&](std::wstring& local) {
		if (!Setting::get()) Setting::initMinimal();
		ClipPin::showText(text);
		if (!ClipPin::hasAny()) {
			local = L"Could not create the text pin card.";
			return false;
		}
		return true;
	}, error);
}

bool McpPin::ShowFiles(const std::vector<std::wstring>& files, std::wstring& error)
{
	if (files.empty()) {
		error = L"Invalid files: file pins need at least one path.";
		return false;
	}
	return RunOnWorker([&](std::wstring& local) {
		if (!Setting::get()) Setting::initMinimal();
		ClipPin::showFiles(files);
		if (!ClipPin::hasAny()) {
			local = L"Could not create the file pin card.";
			return false;
		}
		return true;
	}, error);
}

bool McpPin::RestoreLast(bool& hasPin, std::wstring& error)
{
	return RunOnWorker([&](std::wstring& local) {
		if (!Setting::get()) Setting::initMinimal();
		if (!Setting::get()) {
			local = L"Setting storage is unavailable.";
			return false;
		}
		AnnotHost::setHeadlessToolSub(true);
		hasPin = WinPin::restoreLastClosed();
		AnnotHost::setHeadlessToolSub(false);
		return true;
	}, error);
}
