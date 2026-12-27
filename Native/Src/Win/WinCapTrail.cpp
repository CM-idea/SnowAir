#include "pch.h"
#include "WinCap.h"
#include "../Setting.h"
#include "../Util.h"
#include "../History.h"
#include "../Shape/ShapeBase.h"
#include "../Tool/ToolCap.h"
#include "../App.h"
#include <deque>
#include <filesystem>

namespace {
	struct CaptureTrailEntry {
		std::vector<BYTE> pixels;
		std::wstring imagePath;
		std::wstring annotatedPath;
		D2D1_RECT_F selection{};
		int width{ 0 };
		int height{ 0 };
		std::vector<std::unique_ptr<ShapeBase>> shapes;
		// 当前实时画面是从「查找元素」阶段离开的：回退后再前进到最新，应恢复该阶段，
		// 而不是把悬停框/空白选区当成一张已确认的截图进入 Adjust。
		bool restoreSelect{ false };
	};

	std::deque<CaptureTrailEntry> g_trail;
	CaptureTrailEntry g_live;
	bool g_liveValid{ false };
	int g_current{ -1 };
	int g_depth{ 0 };
	bool g_loaded{ false };
	std::wstring g_root;

	std::filesystem::path trailDir()
	{
		auto* s = Setting::get();
		if (!s) return {};
		auto dir = s->getCacheRoot() / L"CaptureTrail";
		std::error_code ec;
		std::filesystem::create_directories(dir, ec);
		static bool movedOld = false;
		if (!movedOld) {
			movedOld = true;
			const auto old = s->getDataPath() / L"CaptureTrail";
			if (std::filesystem::exists(old, ec) && !ec) {
				for (const auto& it : std::filesystem::directory_iterator(old, ec)) {
					if (ec) continue;
					const bool regular = it.is_regular_file(ec);
					if (ec || !regular) continue;
					const auto dst = dir / it.path().filename();
					if (std::filesystem::exists(dst, ec)) continue;
					std::filesystem::rename(it.path(), dst, ec);
					if (ec) {
						ec.clear();
						std::filesystem::copy_file(it.path(), dst,
							std::filesystem::copy_options::overwrite_existing, ec);
					}
				}
				ec.clear();
				std::filesystem::remove_all(old, ec);
			}
		}
		const auto now = dir.wstring();
		if (!g_root.empty() && _wcsicmp(g_root.c_str(), now.c_str()) != 0) {
			auto moveOne = [&](std::wstring& p) {
				if (p.empty()) return;
				std::filesystem::path src(p);
				if (_wcsicmp(src.parent_path().wstring().c_str(), now.c_str()) == 0) return;
				const auto dst = dir / src.filename();
				if (std::filesystem::exists(src, ec) && !ec) {
					if (std::filesystem::exists(dst, ec) && !ec) std::filesystem::remove(src, ec);
					else {
						ec.clear();
						std::filesystem::rename(src, dst, ec);
						if (ec) {
							ec.clear();
							std::filesystem::copy_file(src, dst,
								std::filesystem::copy_options::overwrite_existing, ec);
							if (!ec) std::filesystem::remove(src, ec);
						}
					}
				}
				ec.clear();
				p = dst.wstring();
			};
			for (auto& e : g_trail) { moveOne(e.imagePath); moveOne(e.annotatedPath); }
		}
		g_root = now;
		return dir;
	}

	void removeFile(const std::wstring& p)
	{
		if (p.empty()) return;
		std::error_code ec;
		std::filesystem::remove(p, ec);
	}

	void saveMetadata()
	{
		auto* s = Setting::get();
		if (!s) return;
		JsonArray arr;
		for (const auto& e : g_trail) {
			JsonObject o;
			o.SetNamedValue(L"file", JsonValue::CreateStringValue(
				std::filesystem::path(e.imagePath).filename().wstring().c_str()));
			o.SetNamedValue(L"path", JsonValue::CreateStringValue(e.imagePath.c_str()));
			o.SetNamedValue(L"annotated", JsonValue::CreateStringValue(
				e.annotatedPath.empty() ? L"" :
				std::filesystem::path(e.annotatedPath).filename().wstring().c_str()));
			o.SetNamedValue(L"annotatedPath", JsonValue::CreateStringValue(e.annotatedPath.c_str()));
			o.SetNamedValue(L"left", JsonValue::CreateNumberValue(e.selection.left));
			o.SetNamedValue(L"top", JsonValue::CreateNumberValue(e.selection.top));
			o.SetNamedValue(L"right", JsonValue::CreateNumberValue(e.selection.right));
			o.SetNamedValue(L"bottom", JsonValue::CreateNumberValue(e.selection.bottom));
			o.SetNamedValue(L"width", JsonValue::CreateNumberValue(e.width));
			o.SetNamedValue(L"height", JsonValue::CreateNumberValue(e.height));
			arr.Append(o);
		}
		JsonObject root;
		root.SetNamedValue(L"items", arr);
		s->setLocalDataText(L"captureTrail", std::wstring(root.Stringify().c_str()));
	}

	void loadMetadata()
	{
		if (g_loaded) return;
		g_loaded = true;
		auto* s = Setting::get();
		if (!s) return;
		const auto text = s->getLocalDataText(L"captureTrail");
		if (text.empty()) return;
		const auto dir = trailDir();
		try {
			JsonObject root{ nullptr };
			if (!JsonObject::TryParse(text, root) || !root) return;
			const auto arr = root.GetNamedArray(L"items");
			for (uint32_t i = 0; i < arr.Size(); ++i) {
				const auto o = arr.GetObjectAt(i);
				const auto file = o.GetNamedString(L"file", L"");
				if (file.empty()) continue;
				CaptureTrailEntry e;
				const auto path = o.GetNamedString(L"path", L"");
				e.imagePath = path.empty() ? (dir / file.c_str()).wstring()
					: std::wstring(path.c_str());
				std::error_code ec;
				if (!std::filesystem::exists(e.imagePath, ec)) {
					e.imagePath = (dir / file.c_str()).wstring();
					if (!std::filesystem::exists(e.imagePath, ec)) continue;
				}
				const auto annotated = o.GetNamedString(L"annotated", L"");
				if (!annotated.empty()) {
					const auto ap = o.GetNamedString(L"annotatedPath", L"");
					e.annotatedPath = ap.empty() ? (dir / annotated.c_str()).wstring()
						: std::wstring(ap.c_str());
					if (!std::filesystem::exists(e.annotatedPath, ec))
						e.annotatedPath = (dir / annotated.c_str()).wstring();
					if (!std::filesystem::exists(e.annotatedPath, ec)) e.annotatedPath.clear();
				}
				e.selection = D2D1::RectF(
					static_cast<float>(o.GetNamedNumber(L"left", 0)),
					static_cast<float>(o.GetNamedNumber(L"top", 0)),
					static_cast<float>(o.GetNamedNumber(L"right", 0)),
					static_cast<float>(o.GetNamedNumber(L"bottom", 0)));
				e.width = static_cast<int>(o.GetNamedNumber(L"width", 0));
				e.height = static_cast<int>(o.GetNamedNumber(L"height", 0));
				g_trail.push_back(std::move(e));
			}
		}
		catch (...) {
			g_trail.clear();
		}
	}

	void trim()
	{
		if (g_depth < 0) return;
		while (static_cast<int>(g_trail.size()) > g_depth) {
			removeFile(g_trail.front().imagePath);
			removeFile(g_trail.front().annotatedPath);
			g_trail.pop_front();
			if (g_current > 0) --g_current;
			else if (g_current == 0) g_current = -1;
		}
	}
}

void WinCap::initCaptureTrail()
{
	g_depth = Setting::get() ? Setting::get()->getCaptureTrailDepth() : 0;
	g_current = -1;
	g_liveValid = false;
	g_live = CaptureTrailEntry{};
	loadMetadata();
	if (g_depth == 0) {
		for (const auto& e : g_trail) { removeFile(e.imagePath); removeFile(e.annotatedPath); }
		g_trail.clear();
		saveMetadata();
		return;
	}
	trim();
	g_liveValid = true;
	if (pendingGrab_ && !pendingGrab_->empty()) {
		g_live.pixels = *pendingGrab_;
		g_live.width = static_cast<int>(w);
		g_live.height = static_cast<int>(h);
	}
	storeCaptureTrailCurrent();
}

void WinCap::storeCaptureTrailCurrent()
{
	if (!captureTrailEligible_ || g_depth == 0 || !screenImg) return;
	CaptureTrailEntry* e = nullptr;
	if (g_current < 0) {
		if (!g_liveValid) return;
		e = &g_live;
	}
	else if (g_current < static_cast<int>(g_trail.size())) {
		e = &g_trail[static_cast<size_t>(g_current)];
	}
	if (!e) return;
	if (e->width <= 0 || e->height <= 0) {
		e->width = static_cast<int>(w);
		e->height = static_cast<int>(h);
	}
	e->selection = cutMask ? cutMask->maskRect : D2D1_RECT_F{};
	ensureHistory();
	e->shapes = history ? cloneShapesForHost(nullptr, history->shapes)
		: std::vector<std::unique_ptr<ShapeBase>>{};
}

bool WinCap::commitCaptureTrail()
{
	if (!captureTrailEligible_ || g_depth == 0) return false;
	storeCaptureTrailCurrent();
	if (g_current < 0) {
		if (!g_liveValid || g_live.pixels.empty()) return false;
		const auto dir = trailDir();
		if (dir.empty()) return false;
		static unsigned long long seq = 0;
		const auto base = L"trail-" + std::to_wstring(GetTickCount64())
			+ L"-" + std::to_wstring(++seq);
		const auto clean = (dir / (base + L".png")).wstring();
		if (!Util::saveToFile(clean, g_live.width, g_live.height, g_live.pixels.data()))
			return false;
		g_live.imagePath = clean;
		if (history && !history->shapes.empty()) {
			std::vector<BYTE> annotated;
			D2D1_SIZE_U sz{};
			if (getAnnotPixels(annotated, sz, nullptr, true) && !annotated.empty()) {
				const auto ap = (dir / (base + L"-annotated.png")).wstring();
				if (Util::saveToFile(ap, static_cast<int>(sz.width),
					static_cast<int>(sz.height), annotated.data()))
					g_live.annotatedPath = ap;
			}
		}
		g_live.pixels.clear();
		g_trail.push_back(std::move(g_live));
		g_live = CaptureTrailEntry{};
		g_liveValid = false;
		g_current = static_cast<int>(g_trail.size()) - 1;
		trim();
		saveMetadata();
	}
	else if (g_current < static_cast<int>(g_trail.size())) {
		auto& e = g_trail[static_cast<size_t>(g_current)];
		if (!e.imagePath.empty() && history && !history->shapes.empty()) {
			std::vector<BYTE> annotated;
			D2D1_SIZE_U sz{};
			if (getAnnotPixels(annotated, sz, nullptr, true) && !annotated.empty()) {
				const auto ap = e.annotatedPath.empty() ? e.imagePath + L"-annotated.png" : e.annotatedPath;
				if (Util::saveToFile(ap, static_cast<int>(sz.width),
					static_cast<int>(sz.height), annotated.data())) {
					e.annotatedPath = ap;
				}
			}
		}
		saveMetadata();
	}
	else {
		return false;
	}
	return true;
}

void WinCap::captureTrailAbandon()
{
	captureTrailEligible_ = false;
	g_liveValid = false;
	g_live = CaptureTrailEntry{};
}

void WinCap::captureTrailSessionClosed()
{
	g_liveValid = false;
	g_live = CaptureTrailEntry{};
	g_current = -1;
}

bool WinCap::navigateCaptureTrail(int delta)
{
	if (!captureTrailEligible_ || g_depth == 0) return false;
	// 查找元素（Select）阶段同样属于可回溯的截图会话：此时还没有选区工具栏，
	// 命中回溯后载入历史截图并进入 Adjust；有历史选中态时再往回看。
	// 拖拽中/待转录屏不切换，避免指针按下状态与旧会话的选区调整互相干扰。
	if ((stage != CapStage::Adjust && stage != CapStage::Select) || pendingRecord || isPress)
		return false;
	if (!cutMask) return false;
	if (g_current < 0 && !g_liveValid) return false;
	storeCaptureTrailCurrent();

	int target = g_current;
	if (delta < 0) {
		if (g_current < 0) {
			if (g_trail.empty()) return false;
			target = static_cast<int>(g_trail.size()) - 1;
		}
		else if (g_current > 0) target = g_current - 1;
		else return false;
	}
	else {
		if (g_current < 0) return false;
		if (g_current + 1 < static_cast<int>(g_trail.size()))
			target = g_current + 1;
		else if (g_liveValid) target = -1;
		else return false;
	}
	if (target == g_current) return false;
	if (g_current < 0)
		g_live.restoreSelect = (stage == CapStage::Select);

	CaptureTrailEntry* e = target < 0 ? &g_live : &g_trail[static_cast<size_t>(target)];
	std::vector<BYTE> loaded;
	if (e->pixels.empty()) {
		const std::wstring source = (!e->shapes.empty() || e->annotatedPath.empty())
			? e->imagePath : e->annotatedPath;
		if (source.empty()) return false;
		auto [iw, ih, px] = Util::loadImagePixels(source);
		if (iw <= 0 || ih <= 0 || px.empty()) return false;
		e->width = iw;
		e->height = ih;
		loaded = std::move(px);
	}
	const auto& pixels = e->pixels.empty() ? loaded : e->pixels;
	App::createBitmapFromBGRA(e->width, e->height, pixels, &screenImg);
	if (!screenImg) return false;
	if (stage == CapStage::Select) {
		// 查找元素阶段可能已有悬停高亮/在途查询：先从 Select 干净退出，再套用历史选区，
		// 否则迟到的悬停结果会把刚载入的历史截图选区覆盖掉。
		cutMask->cancelHoverQuery();
		cutMask->clearRect();
		selectionFromElement_ = false;
		selectDragging_ = false;
		isPress = false;
	}
	if (target >= 0) e->pixels.clear();
	hideScreenImg = false;
	g_current = target;
	if (target < 0 && e->restoreSelect) {
		// 最新画面最初是从查找元素阶段进入回溯的：前进回来仍回到查找元素，
		// 清掉临时选区/工具栏与标注，不要停在上一张历史图的 Adjust。
		e->restoreSelect = false;
		enterReselect();
		layoutTools();
		refresh();
		return true;
	}
	const float sx = e->width > 0 ? w / static_cast<float>(e->width) : 1.f;
	const float sy = e->height > 0 ? h / static_cast<float>(e->height) : 1.f;
	cutMask->maskRect = D2D1::RectF(
		e->selection.left * sx, e->selection.top * sy,
		e->selection.right * sx, e->selection.bottom * sy);
	enterAdjustSelection();
	ensureHistory();
	if (history) {
		if (!e->shapes.empty()) {
			history->shapes = cloneShapesForHost(this, e->shapes);
			annotLive = true;
		}
		else {
			history->shapes.clear();
			annotLive = false;
		}
	}
	if (!toolCap || !toolCap->hwnd) makeToolCap();
	if (toolCap) {
		toolCap->curId.clear();
		toolCap->show();
	}
	layoutTools();
	refresh();
	return true;
}
