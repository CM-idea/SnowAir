#include "pch.h"
#include <include/Ling.h>
#include "McpRecord.h"
#include "CaptureTargets.h"
#include "../Setting.h"
#include "../Util.h"
// VideoMp4.hpp / VideoGif.hpp 里用的是裸 ComPtr，本项目的 pch 没有这条 using，
// 在包含它们之前补上，头文件本身保持原样。
using namespace Microsoft::WRL;
#include "VideoMp4.hpp"
#include "VideoGif.hpp"
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
	enum class Kind { None, Mp4, Gif };

	struct State
	{
		std::mutex mu;
		std::shared_ptr<std::jthread> thread;
		std::shared_ptr<VideoMp4::DESKTOPCAPTUREPARAMS> mp4;
		std::shared_ptr<VideoGif::GifParam> gif;
		Kind kind{ Kind::None };
		std::wstring outPath;
		std::wstring format;
		ULONGLONG startTick{ 0 };
		int width{ 0 }, height{ 0 }, fps{ 0 };
		bool active{ false };
		bool paused{ false };
		bool hasResult{ false };
		bool resultOk{ false };
		int resultCode{ 0 };
		std::wstring resultError;
		std::wstring resultPath;
		std::wstring resultFormat;
	} g;

	std::wstring Lower(std::wstring s)
	{
		for (auto& c : s) c = (wchar_t)towlower(c);
		return s;
	}

	std::string Utf8(const std::wstring& w)
	{
		if (w.empty()) return {};
		const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
		if (n <= 0) return {};
		std::string s((size_t)n, '\0');
		WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
		return s;
	}

	std::wstring Quote(const std::string& utf8)
	{
		static const char* hex = "0123456789abcdef";
		std::wstring o;
		o.push_back(L'"');
		for (unsigned char c : utf8) {
			switch (c) {
			case '"': o += L"\\\""; break;
			case '\\': o += L"\\\\"; break;
			case '\b': o += L"\\b"; break;
			case '\f': o += L"\\f"; break;
			case '\n': o += L"\\n"; break;
			case '\r': o += L"\\r"; break;
			case '\t': o += L"\\t"; break;
			default:
				if (c < 0x20) {
					o += L"\\u00";
					o.push_back((wchar_t)hex[(c >> 4) & 0xF]);
					o.push_back((wchar_t)hex[c & 0xF]);
				}
				else {
					o.push_back((wchar_t)c);
				}
			}
		}
		o.push_back(L'"');
		return o;
	}

	bool ResolveRect(const RECT& input, bool hasRect, RECT& deskRx, RECT& monitorRect, std::wstring& error)
	{
		if (!hasRect) {
			HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
			MONITORINFO mi{ sizeof(MONITORINFO) };
			if (!hMon || !GetMonitorInfoW(hMon, &mi)) {
				error = L"Could not resolve the primary monitor.";
				return false;
			}
			deskRx = mi.rcMonitor;
			monitorRect = mi.rcMonitor;
			return true;
		}
		const RECT desk{ GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
			GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN),
			GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN) };
		RECT r{};
		if (!IntersectRect(&r, &input, &desk)) {
			error = L"The rect does not intersect the desktop.";
			return false;
		}
		const POINT center{ (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
		HMONITOR hMon = MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
		MONITORINFO mi{ sizeof(MONITORINFO) };
		if (!hMon || !GetMonitorInfoW(hMon, &mi)) {
			error = L"Could not resolve the monitor.";
			return false;
		}
		monitorRect = mi.rcMonitor;
		long l = std::max((long)r.left, (long)monitorRect.left);
		long t = std::max((long)r.top, (long)monitorRect.top);
		long rr = std::min((long)r.right, (long)monitorRect.right);
		long b = std::min((long)r.bottom, (long)monitorRect.bottom);
		l = (l + 3) & ~3l;
		t = (t + 1) & ~1l;
		const long w = (rr - l) & ~3l;
		const long h = (b - t) & ~1l;
		if (w < 4 || h < 2) {
			error = L"The rect is too small after clipping and alignment.";
			return false;
		}
		deskRx = RECT{ l, t, l + w, t + h };
		return true;
	}

	void FillMp4(const McpRecord::StartOptions& opt, const RECT& deskRx,
		std::shared_ptr<VideoMp4::DESKTOPCAPTUREPARAMS>& out)
	{
		auto* st = Setting::get();
		auto p = std::make_shared<VideoMp4::DESKTOPCAPTUREPARAMS>();
		const long w = deskRx.right - deskRx.left;
		const long h = deskRx.bottom - deskRx.top;
		static const int kMaxOutH[]{ 480, 720, 1080, 1440, 2160 };
		p->MaxOutHeight = kMaxOutH[std::clamp(st->getVideoQuality(), 0, 4)];
		static const int kFps[]{ 24, 30, 60, 15, 10, 5 };
		int fps = kFps[std::clamp(st->getVideoFps(), 0, 5)];
		if (opt.fps > 0) fps = opt.fps;
		p->fps = std::clamp(fps, 1, 60);
		static const int kQuality[]{ 80, 88, 95 };
		static const int kQP[]{ 28, 25, 22 };
		const int speed = std::clamp(st->getEncodeSpeed(), 0, 2);
		static const double kBitsPerPixel[]{ 0.09, 0.16, 0.26 };
		const double bits = kBitsPerPixel[speed] * (double)w * (double)h * (double)p->fps;
		p->BR = (int)std::clamp(bits / 1000.0, 400.0, 50000.0);
		p->vbrq = kQuality[speed];
		p->vbrm = 2;
		p->QP = kQP[speed];
		static const int kQuHw[]{ 30, 50, 70 };
		p->Qu = kQuHw[speed];
		p->HwTransforms = st->getHwAccel();
		p->NumThreads = st->getSoftwareEncoderThreads();
		p->f = opt.out;
		p->VIDEO_ENCODING_FORMAT = st->getVideoEncoder() == 2 ? MFVideoFormat_HEVC : MFVideoFormat_H264;
		p->HasVideo = true;
		p->HasAudio = true;
		p->StartMS = 0;
		p->EndMS = 0;
		p->MustEnd = false;
		p->UserAbort = false;
		p->Pause = false;
		p->rxDesk = deskRx;
		p->Cursor = true;
		const bool mic = opt.mic && st->getRecordMic() != 1;
		VideoMp4::setAudio(p.get(), opt.audio, mic);
		out = std::move(p);
	}

	void FillGif(const McpRecord::StartOptions& opt, const RECT& deskRx,
		std::shared_ptr<VideoGif::GifParam>& out)
	{
		auto* st = Setting::get();
		auto p = std::make_shared<VideoGif::GifParam>();
		p->x = (int)deskRx.left;
		p->y = (int)deskRx.top;
		p->w = (int)(deskRx.right - deskRx.left);
		p->h = (int)(deskRx.bottom - deskRx.top);
		p->format = opt.format == L"webp" ? 1 : opt.format == L"apng" ? 2 : 0;
		static const int kGifFps[]{ 10, 15, 24 };
		p->fps = (UINT)(opt.fps > 0 ? std::clamp(opt.fps, 1, 50) : kGifFps[std::clamp(st->getGifFps(), 0, 2)]);
		static const int kGifMaxH[]{ 480, 720, 1080 };
		const int gifMaxH = kGifMaxH[std::clamp(st->getGifQuality(), 0, 2)];
		if (p->h > gifMaxH) {
			const double f = (double)gifMaxH / (double)p->h;
			p->outW = std::max(2, (int)(p->w * f + 0.5) & ~1);
			p->outH = gifMaxH & ~1;
			if (p->outW > p->w) p->outW = p->w;
			if (p->outH > p->h) p->outH = p->h;
		}
		p->path = opt.out;
		p->isFinish = false;
		p->isPaused = false;
		p->failed = false;
		out = std::move(p);
	}
}

bool McpRecord::Start(const StartOptions& opt, std::wstring& error)
{
	if (!Setting::get()) {
		error = L"Settings are not initialized.";
		return false;
	}
	std::wstring format = Lower(opt.format);
	const std::filesystem::path outPath(opt.out);
	const std::wstring ext = Lower(outPath.extension().wstring());
	if (format.empty()) {
		if (ext == L".mp4") format = L"mp4";
		else if (ext == L".gif") format = L"gif";
		else if (ext == L".webp") format = L"webp";
		else if (ext == L".png") format = L"apng";
	}
	const Kind kind = format == L"mp4" ? Kind::Mp4
		: (format == L"gif" || format == L"webp" || format == L"apng") ? Kind::Gif : Kind::None;
	if (kind == Kind::None) {
		error = L"Invalid format: expected mp4, gif, webp, or apng.";
		return false;
	}
	if (opt.out.empty() || !outPath.is_absolute()) {
		error = L"The out path must be an absolute path.";
		return false;
	}
	const wchar_t* wantExt = kind == Kind::Mp4 ? L".mp4"
		: format == L"gif" ? L".gif" : format == L"webp" ? L".webp" : L".png";
	if (ext != wantExt) {
		error = L"The out file extension does not match the requested format.";
		return false;
	}
	std::error_code ec;
	if (std::filesystem::exists(outPath, ec)) {
		error = L"The out file already exists; existing files are not replaced.";
		return false;
	}
	RECT deskRx{}, monitorRect{};
	if (!ResolveRect(opt.rect, opt.hasRect, deskRx, monitorRect, error)) return false;
	if (outPath.has_parent_path()) {
		std::filesystem::create_directories(outPath.parent_path(), ec);
		if (ec) {
			error = L"Could not create the out directory.";
			return false;
		}
	}

	McpRecord::StartOptions effective = opt;
	effective.format = format;
	std::lock_guard lock(g.mu);
	if (g.active) {
		error = L"A recording is already active in this MCP server process.";
		return false;
	}
	g.active = true;
	g.paused = false;
	g.kind = kind;
	g.outPath = opt.out;
	g.format = format;
	g.startTick = GetTickCount64();
	g.width = (int)(deskRx.right - deskRx.left);
	g.height = (int)(deskRx.bottom - deskRx.top);
	g.fps = 0;
	g.hasResult = false;
	g.resultOk = false;
	g.resultCode = 0;
	g.resultError.clear();
	g.resultPath.clear();
	g.resultFormat = format;
	const RECT deskForThread = deskRx;
	const std::wstring outForThread = opt.out;

	if (kind == Kind::Mp4) {
		std::shared_ptr<VideoMp4::DESKTOPCAPTUREPARAMS> p;
		FillMp4(effective, deskRx, p);
		g.fps = p->fps;
		g.mp4 = p;
		g.gif.reset();
		try {
			g.thread = std::make_shared<std::jthread>([p, deskForThread, outForThread](std::stop_token) {
				const HRESULT coHr = CoInitializeEx(0, COINIT_MULTITHREADED);
				HRESULT hr = FAILED(coHr) ? E_FAIL : MFStartup(MF_VERSION);
				int code = -100;
				if (SUCCEEDED(hr)) {
		std::vector<CaptureTargets::DupTarget> targets;
		CaptureTargets::CollectDupTargets(deskForThread, targets);
					auto* dp = p.get();
					dp->rxDesk = deskForThread;
					bool gdiOnly = false;
					code = -2;
					do {
						if (!gdiOnly) {
							if (targets.empty()) {
								dp->ad = nullptr;
								dp->nOutput = 0;
								dp->rx = deskForThread;
								code = VideoMp4::DesktopCapture(*dp);
							}
							for (auto& t : targets) {
								if (dp->MustEnd) break;
								if (code == 0) break;
								if (code != -1 && code != -2) break;
								dp->ad = t.ad;
								dp->nOutput = t.output;
			dp->rx = CaptureTargets::ToLocalRect(deskForThread, t.mon);
								code = VideoMp4::DesktopCapture(*dp);
							}
							if (dp->MustEnd) break;
							if (code == -1 || code == -2) gdiOnly = true;
							else if ((code == -5 || code == -10) && dp->LastCapturedHdr) gdiOnly = true;
						}
						if (gdiOnly) {
							dp->GdiFallback = true;
							dp->ad = nullptr;
							dp->rxDesk = deskForThread;
							code = VideoMp4::DesktopCapture(*dp);
							dp->GdiFallback = false;
						}
					} while (false);
					p->Failed = (code != 0);
					MFShutdown();
				}
				if (coHr == S_OK) CoUninitialize();
				{
					std::lock_guard lock(g.mu);
					g.active = false;
					g.paused = false;
					g.hasResult = true;
					g.resultOk = (code == 0);
					g.resultCode = code;
					g.resultPath = g.resultOk ? g.outPath : std::wstring();
					g.resultFormat = g.format;
					if (code != 0) {
						g.resultError = L"Screen recording failed (code " + std::to_wstring(code) + L").";
						g.mp4.reset();
						g.kind = Kind::None;
					}
					else {
						g.mp4.reset();
						g.kind = Kind::None;
					}
				}
				if (code != 0) DeleteFileW(outForThread.c_str());
			});
		}
		catch (...) {
			g.active = false;
			g.mp4.reset();
			g.kind = Kind::None;
			error = L"Could not start the recording thread.";
			return false;
		}
	}
	else {
		std::shared_ptr<VideoGif::GifParam> gp;
		FillGif(effective, deskRx, gp);
		g.fps = (int)gp->fps;
		g.gif = gp;
		g.mp4.reset();
		try {
			g.thread = std::make_shared<std::jthread>([gp, outForThread](std::stop_token) {
				VideoGif::createGif(gp.get());
				const bool ok = !gp->failed;
				{
					std::lock_guard lock(g.mu);
					g.active = false;
					g.paused = false;
					g.hasResult = true;
					g.resultOk = ok;
					g.resultCode = ok ? 0 : -1;
					g.resultPath = ok ? g.outPath : std::wstring();
					g.resultFormat = g.format;
					if (!ok) g.resultError = L"Animation recording failed.";
					g.gif.reset();
					g.kind = Kind::None;
				}
				if (!ok) DeleteFileW(outForThread.c_str());
			});
		}
		catch (...) {
			g.active = false;
			g.gif.reset();
			g.kind = Kind::None;
			error = L"Could not start the recording thread.";
			return false;
		}
	}
	return true;
}

bool McpRecord::Pause(bool paused, std::wstring& error)
{
	std::lock_guard lock(g.mu);
	if (!g.active) {
		error = L"No recording is active.";
		return false;
	}
	if (g.kind == Kind::Mp4 && g.mp4) g.mp4->Pause = paused;
	else if (g.kind == Kind::Gif && g.gif) g.gif->isPaused = paused;
	else {
		error = L"No recording is active.";
		return false;
	}
	g.paused = paused;
	return true;
}

bool McpRecord::Stop(std::wstring& outPath, std::wstring& error)
{
	std::shared_ptr<std::jthread> thread;
	{
		std::lock_guard lock(g.mu);
		if (g.active) {
			if (g.kind == Kind::Mp4 && g.mp4) g.mp4->MustEnd = true;
			else if (g.kind == Kind::Gif && g.gif) g.gif->isFinish = true;
			thread = g.thread;
		}
		else if (g.hasResult) {
			const bool ok = g.resultOk;
			outPath = g.resultPath;
			if (!ok) error = g.resultError.empty() ? L"Recording failed." : g.resultError;
			g.hasResult = false;
			return ok;
		}
		else {
			error = L"No recording is active.";
			return false;
		}
	}
	if (thread && thread->joinable() && thread->get_id() != std::this_thread::get_id()) {
		thread->join();
	}
	std::lock_guard lock(g.mu);
	if (thread) g.thread.reset();
	if (g.kind == Kind::Mp4) g.mp4.reset();
	else if (g.kind == Kind::Gif) g.gif.reset();
	g.active = false;
	g.paused = false;
	g.kind = Kind::None;
	if (!g.hasResult) {
		error = L"The recording thread is still finishing.";
		return false;
	}
	const bool ok = g.resultOk;
	outPath = g.resultPath;
	if (!ok) error = g.resultError.empty() ? L"Recording failed." : g.resultError;
	g.hasResult = false;
	return ok;
}

std::wstring McpRecord::StatusJson()
{
	std::lock_guard lock(g.mu);
	bool paused = false;
	unsigned long long frames = 0;
	if (g.active) {
		if (g.kind == Kind::Mp4 && g.mp4) {
			paused = g.mp4->Pause.load(std::memory_order_relaxed);
			frames = g.mp4->framesWritten;
		}
		else if (g.kind == Kind::Gif && g.gif) {
			paused = g.gif->isPaused.load(std::memory_order_relaxed);
		}
	}
	const ULONGLONG elapsed = g.active && g.startTick ? GetTickCount64() - g.startTick : 0;
	std::wstring j = L"{\"active\":";
	j += g.active ? L"true" : L"false";
	j += L",\"paused\":";
	j += paused ? L"true" : L"false";
	j += L",\"format\":";
	j += Quote(Utf8(g.active ? g.format : (g.hasResult ? g.resultFormat : g.format)));
	j += L",\"out\":";
	j += Quote(Utf8(g.active ? g.outPath : (g.hasResult ? g.resultPath : std::wstring())));
	j += L",\"width\":" + std::to_wstring(g.width);
	j += L",\"height\":" + std::to_wstring(g.height);
	j += L",\"fps\":" + std::to_wstring(g.fps);
	j += L",\"elapsedMs\":" + std::to_wstring(elapsed);
	j += L",\"frames\":" + std::to_wstring(frames);
	j += L",\"finished\":";
	j += (!g.active && g.hasResult) ? L"true" : L"false";
	j += L",\"ok\":";
	j += g.hasResult ? (g.resultOk ? L"true" : L"false") : L"false";
	if (!g.active && g.hasResult) {
		j += L",\"error\":" + Quote(Utf8(g.resultError));
	}
	else {
		j += L",\"error\":\"\"";
	}
	j += L"}";
	return j;
}

void McpRecord::Shutdown()
{
	std::wstring outPath, error;
	Stop(outPath, error);
}
