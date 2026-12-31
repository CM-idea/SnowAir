#include "pch.h"
#include <set>
#include <thread>
#include "../Tool/ToolCap.h"
#include "../Tool/ToolSub.h"
#include "../Tool/IconCodes.h"
#include "../Tool/ToolbarTheme.h"
#include "../Tool/DpiUtil.h"
#include "../History.h"
#include "../Shape/ShapeBase.h"
#include "../Shape/ShapeText.h"
#include "../Shape/ShapeWatermark.h"
#include "AnnotHost.h"
#include "WinPin.h"
#include "ImageTransform.h"
#include "PinShadow.h"
#include "WinCap.h"
#include "ClipPin.h"
#include "PinMenu.h"
#include "TopMostGuard.h"
#include "WinImageEdit.h"
#include "ImeKeys.h"
#include "../Tool/ToolOcr.h"
#include "../Ocr/OcrService.h"
#include "../Ocr/LwPpOcrEngine.h"
#include "../Translate/BergamotEngine.h"
#include "../App.h"                 // 贴图全关后回收空闲资源
#include "../Lang.h"
#include "../App.h"
#include "../Setting.h"
#include "../RunLog.h"
#include "../Util.h"
#include "../Update.h"
#include "CaptureEsc.h"

using namespace Microsoft::WRL;
namespace {
	std::vector<std::unique_ptr<WinPin>> winPins;
	// 「隐藏/显示贴图」的临时态：只影响当前这些窗口，不落盘
	bool pinsHidden{ false };

	// 「恢复历史贴图」的本次会话进度：已经恢复过的历史条目（id + createdAt）。
	// 只存索引，不存图片像素 —— 恢复时按「历史记录 > 贴图」重新读文件贴出来。
	// 用 id+createdAt 做键：同一张图重新贴会沿用 id 但刷新 createdAt，仍可再次恢复。
	std::set<std::wstring> restoredPinKeys;

	int clampPos(float val, float size, int min, int max)
	{
		auto upper = max - static_cast<int>(size);
		if (upper < min) upper = min;
		auto result = static_cast<int>(val);
		if (result < min) result = min;
		if (result > upper) result = upper;
		return result;
	}

	bool ptInRect(const D2D1_RECT_F& r, POINT pos)
	{
		return pos.x >= r.left && pos.x < r.right && pos.y >= r.top && pos.y < r.bottom;
	}

	// 底图像素指纹：尺寸 + 全部像素，用来判断「是不是同一张图又贴了一次」。
	// 按 8 字节混一次，4K 截图（约 33MB）也只要几毫秒，不拖慢贴图落下。
	uint64_t hashPixels(int w, int h, const BYTE* data, size_t size)
	{
		uint64_t hsh = 1469598103934665603ull;
		auto mix = [&hsh](uint64_t v) {
			hsh ^= v + 0x9E3779B97F4A7C15ull + (hsh << 6) + (hsh >> 2);
			hsh *= 1099511628211ull;
			hsh ^= hsh >> 32;
			};
		mix((uint64_t)(uint32_t)w);
		mix((uint64_t)(uint32_t)h);
		size_t i = 0;
		for (; i + 8 <= size; i += 8) {
			uint64_t v{};
			memcpy(&v, data + i, 8);
			mix(v);
		}
		if (i < size) {
			uint64_t v{};
			memcpy(&v, data + i, size - i);
			mix(v);
		}
		return hsh;
	}
}

WinPin::WinPin(int x, int y, int w, int h, const std::vector<BYTE>* data, const std::wstring& initialTool, std::unique_ptr<ToolCap> cap)
	: AnnotHost()
{
	this->x = x;
	this->y = y;
	this->w = (float)w;
	this->h = (float)h;
	if (data) {
		D2D1_BITMAP_PROPERTIES1 props{};
		props.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
		props.bitmapOptions = D2D1_BITMAP_OPTIONS_NONE;
		props.dpiX = 96.0f;
		props.dpiY = 96.0f;
		Ling::D2D::get()->deviceContext->CreateBitmap(D2D1::SizeU(w, h), data->data(), w * 4, &props, screenImg.GetAddressOf());
		syncContentRect(data->data(), w, h);
	}
	else {
		screenImg = WinCap::get()->getCutImg();
	}
	ensureHistory();
	headless_ = toolSub && toolSub->isHeadless();
	if (cap) {
		toolCap = std::move(cap);
		toolCap->attachToPin(this, initialTool);
		if (!initialTool.empty()) pendingTool = initialTool;
		// 移交来的截图栏当前是显示态；钉图默认非编辑，先收起（退出编辑同样走 hide）
		if (toolCap->hwnd) toolCap->hide();
	}
	else {
		toolCap = std::make_unique<ToolCap>(this);
		if (!initialTool.empty()) pendingTool = initialTool;
	}
	editing = false;
	// 每张贴图的不透明度只属于它自己：新贴图一律 100%（不透明），
	// 不沿用上一张贴图调过的值，也不做全局持久化。
	opacityPercent = 100;
	onMoved.add([this]() { adoptMonitorDpi(); if (editing) layoutTools(); refreshOcrPanel(); });
	onDpiChanged.add([this]() {
		dpiChanged = true;
		// 图标布局按创建时的 dpi 定格（宽高 32*dpi、字号 18*dpi，见 makeHoverIcon），
		// 而按钮底座每次按当前 dpi 算（见 lockBtnRect）。跨屏后只更新 dpi 不重建图标，
		// 底座缩小、图标仍居在旧尺寸的布局里，就向右下偏出圆圈。换 dpi 必须重建再重画。
		refreshDpiResources();
		refresh();
		if (toolOcr && toolOcr->hwnd) {
			refreshOcrPanel();
			toolOcr->repaintChrome();   // 控件由识别浮层镜像绘制，也要跟着重画
		}
	});
	onSizeChanged.add([this]() {
		if (dpiChanged) {
			dpiChanged = false;
			applyWinSize();
			if (editing) layoutTools();
		}
		// 手动拖右边 / 下边改尺寸时窗口本身不移动，onMoved → refreshOcrPanel 不会触发，
		// 识别浮层会停在旧尺寸上（贴图里的字被拉伸、叠加的字还是原大小）。
		deferOcrRelayout();
	});
	onMouseDown.add([this](POINT pos, BOOL isRight) { this->onDown(pos, isRight); });
	onMouseMove.add([this](POINT pos) { this->onMove(pos); });
	onMouseUp.add([this](POINT pos, BOOL isRight) { this->onUp(pos, isRight); });
	onCaptureLost.add([this]() {
		// 捕获被系统对话框等抢走：不会再有 mouseup，复位拖动状态
		annotMouseDown = false;
		hasDragged = false;
		edgeResize = 0;
	});
	onMouseWheel.add([this](POINT pos, float space) {
		if (locked || thumbnail) return;
		const int wheelAction = Setting::get()->getPinWheelAction();
		const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
		const float steps = space / 60.f;   // space = 格数 * 60 * dpi
		const float factor = std::pow(1.1f, steps);
		if (ctrl) {
			// Ctrl+滚轮是普通滚轮之外的第二种操作：缩放模式下快速调透明度（10%/格，
			// 高精度滚轮 / 触摸板按比例累加余量）；透明模式下改为以光标为中心缩放。
			if (wheelAction == 2) applyScale(scale * factor, pos);
			else adjustOpacityByWheel(space, 10.f);
			return;
		}
		if (editing) {
			// 编辑态普通滚轮仍归标注（避免与标注交互冲突）。
			// 已选中的优先；未选中时只让刚画完的新标注悬停滚轮，其它旧标注仍须先点选（#259）。
			auto imgPos = toImgPos(pos);
			if (auto* wheelShape = annotWheelTargetAt((float)imgPos.x, (float)imgPos.y))
				wheelShape->mouseWheel((float)imgPos.x, (float)imgPos.y,
					space > 0 ? (short)WHEEL_DELTA : (short)-WHEEL_DELTA);
			return;
		}
		// 非编辑态：悬停滚轮按「功能设置 > 基本功能 > 滚动后执行」执行。
		//   0 光标中心缩放（默认）：锚点就是光标点，光标下的像素保持不动。
		//   1 对向边缘缩放：锚点取**离鼠标最近的那条边**上的点，那条边固定、对面那条边伸缩
		//     （鼠标靠左 ⇒ 像在拖右边；靠下 ⇒ 像在拖上边），适合"贴着某条边对齐"的用法。
		//   2 调整透明度：滚一格 ±5%，并在左下角胶囊里给出当前百分比。
		if (wheelAction == 2) {
			adjustOpacityByWheel(space, 5.f);
			return;
		}
		if (zoomMode == ZoomMode::Crop) {
			cropScale = std::clamp(cropScale * factor, 1.f, 10.f);
			refresh();
			return;
		}
		if (wheelAction == 0) {
			applyScale(scale * factor, pos);
			return;
		}
		const auto frame = contentClientFrame();
		const float px = std::clamp((float)pos.x, frame.left, frame.right);
		const float py = std::clamp((float)pos.y, frame.top, frame.bottom);
		const float dL = px - frame.left;
		const float dR = frame.right - px;
		const float dT = py - frame.top;
		const float dB = frame.bottom - py;
		const float nearest = (std::min)((std::min)(dL, dR), (std::min)(dT, dB));
		POINT anchor{};
		if (nearest == dL)      anchor = POINT{ (LONG)std::lround(frame.left), (LONG)std::lround(py) };
		else if (nearest == dR) anchor = POINT{ (LONG)std::lround(frame.right), (LONG)std::lround(py) };
		else if (nearest == dT) anchor = POINT{ (LONG)std::lround(px), (LONG)std::lround(frame.top) };
		else                    anchor = POINT{ (LONG)std::lround(px), (LONG)std::lround(frame.bottom) };
		applyScale(scale * factor, anchor);
	});
	onTimer.add([this](UINT id) { this->onTimerCB(id); });
	onKeyDown.add([this](UINT key) { this->onKey(key); });
	onChar.add([this](UINT ch) { annotChar(ch); });
	// 点击/激活会把贴图抬到置顶组最前，识别浮层就被压住了（看起来像"点了空白就只剩原图"）：
	// 激活后立刻把浮层抬回来。
	onFocus.add([this]() { this->raiseOcrPanel(); });
	onDestroy.add([this]() { this->onClosed(); });
}

void WinPin::onClosed()
{
	if (isClosed) return;
	isClosed = true;
	persistPinPosition();   // 误关后从历史再贴出来要回到原位
	// 还在后台识别的直接作废：结果回来时按句柄已经找不到这个贴图了，gen 再兜一层
	++ocrGen_;
	ocrPending_ = false;
	CaptureEsc::release(hwnd);
	// 若本贴图处于专注模式，关闭时恢复被它隐藏的其它贴图
	if (focusMode) {
		for (auto& p : winPins) {
			if (p && p.get() != this && p->hiddenByFocus) { p->hiddenByFocus = false; p->show(); }
		}
	}
	if (toolOcr) { toolOcr->close(); toolOcr.reset(); }
	if (toolSub) toolSub->close();
	if (toolCap) toolCap->close();
	// 贴图上做过识别/翻译时，引擎（PP-OCRv6 约 100MB、离线翻译模型几百 MB）也在本进程常驻。
	// 与截图窗一致：这张贴图收工就把它们还回去，下次要用再重建。
	// releaseIfIdle：本贴图的后台识别可能还没跑完，UI 线程不能在这里阻塞等它。
	LwPpOcrEngine::releaseIfIdle();
	BergamotEngine::release();
	shapeHover = nullptr;
	editingText = nullptr;
	s_textEditing.store(false, std::memory_order_relaxed);   // 连同跨线程镜像一起清掉
	Ling::App::get()->dq.TryEnqueue([this]() {
		std::erase_if(winPins, [this](const std::unique_ptr<WinPin>& p) { return p.get() == this; });
		if (winPins.empty()) {
			if (Ling::App::get()->args[L"--auto-quit"] == L"true") {
				Ling::App::get()->quit(0);
			}
			else {
				Update::checkLater();
			}
			// 一张贴图都不剩了：稍后把贴图/贴屏专用的资源（引擎、图形设备）还回去
			App::scheduleIdleRelease();
		}
	});
}

bool WinPin::hasWindow()
{
	return !winPins.empty();
}

void WinPin::dispose()
{
	// 同 WinSetting::dispose：~WinBase 不销毁 HWND，退出前把还开着的贴图窗逐个真正关掉
	for (auto& p : winPins) { if (p && p->hwnd) p->close(); }
	winPins.clear();
}

// 恢复历史贴图：以「历史记录 > 贴图」为准，按列表顺序（新的在前）每次贴下一条。
// 只记索引、不缓存像素：恢复时重新读历史文件贴出来；记录被删 / 文件不在了 /
// 这张图现在还贴在桌面上，都跳过。贴完当前历史为止，重复按不会回到已恢复过的条目。
bool WinPin::restoreLastClosed()
{
	auto* setting = Setting::get();
	if (!setting) return false;
	for (const auto& it : setting->getHistoryItems()) {
		if (it.source != L"pin") continue;
		// 用 id + createdAt 做键：同一张图重新贴时会沿用 id 但刷新 createdAt，仍可再次恢复
		const std::wstring key = it.id + L"@" + std::to_wstring(it.createdAt);
		if (restoredPinKeys.count(key)) continue;
		// 这张图现在就贴在桌面上（可能还没关）：不重复贴，留给下一次。
		// 被鼠标手势/系统最小化成图标态的贴图不算「正常在桌面上」：它没有任务栏按钮，
		// ShowWindow(SW_SHOW) 也不会还原，历史恢复必须把它当作待恢复项交给下面的重建/
		// pulseDuplicate 路径（#258）。
		bool alreadyOpen = false;
		for (const auto& p : winPins) {
			if (p && !p->isClosed && p->pinHistoryId == it.id && !IsIconic(p->hwnd)) {
				alreadyOpen = true; break;
			}
		}
		if (alreadyOpen) continue;
		if (!Util::pinHistoryFile(it.id)) continue;   // 文件丢失 / 解码失败：跳过
		restoredPinKeys.insert(key);
		return true;
	}
	return false;
}

// 全局热键「隐藏/显示贴图」：一次把所有贴图藏起来，再按一次全部放回来。
// 纯临时操作 —— 不落盘、不改贴图自身状态；"放回来"时一并清除专注模式遗留的隐藏标记。
// 快速贴屏产生的贴屏卡片（文字 / 文件 / 图片）不归 WinPin 管，但用户眼里同样是「贴图」，
// 必须一起参与，否则只按贴图那一边切，屏幕上还会剩下一堆卡片。
void WinPin::toggleAllHidden()
{
	if (winPins.empty() && !ClipPin::hasAny()) return;
	pinsHidden = !pinsHidden;
	for (auto& p : winPins) {
		if (!p) continue;
		if (pinsHidden) {
			p->hide();
		}
		else {
			p->hiddenByFocus = false;
			if (p->hwnd && IsIconic(p->hwnd)) p->restore();
			else p->show();
		}
	}
	if (pinsHidden) ClipPin::hideAll();
	else ClipPin::showAll();
}

// 「软件外观 → 贴图边框」改色 / 改粗细 / 改圆角后立即推给已经贴在屏幕上的贴图。
// borderBrush 是建窗时按当时颜色建好的，不刷新它就要等下一次悬停（触发 refresh）才生效。
void WinPin::refreshBorderAppearance()
{
	if (!Setting::get()) return;
	const auto color = Ling::Color(Setting::get()->getPinBorderColor()).getD2DColor();
	for (auto& p : winPins) {
		if (!p || !p->hwnd) continue;
		if (p->borderBrush) p->borderBrush->SetColor(color);
		p->applyPinShadowAppearance();
		p->refresh();
	}
}

D2D1_SIZE_U WinPin::getImgSize() const
{
	if (!screenImg) return D2D1::SizeU(0, 0);
	return screenImg->GetPixelSize();
}

void WinPin::syncContentRect(const BYTE* bgra, int width, int height)
{
	const auto r = ImageTransform::opaqueContentRect(bgra, width, height);
	contentRect_ = D2D1::RectF((float)r.left, (float)r.top, (float)r.right, (float)r.bottom);
	contentCornerRadius_ = r.cornerRadius;
}

D2D1_RECT_F WinPin::annotContentRect() const
{
	if (contentRect_.right > contentRect_.left && contentRect_.bottom > contentRect_.top)
		return contentRect_;
	return AnnotHost::annotContentRect();
}

bool WinPin::annotShapeClip(D2D1_RECT_F& rect, float& radius) const
{
	if (contentRect_.right <= contentRect_.left || contentRect_.bottom <= contentRect_.top)
		return false;
	rect = contentRect_;
	radius = contentCornerRadius_;
	return true;
}

void WinPin::setBakedContent(const ImageTransform::PixelRect& content)
{
	if (content.width() < 1 || content.height() < 1) return;
	const auto sz = getImgSize();
	if ((UINT32)content.right > sz.width || (UINT32)content.bottom > sz.height) return;
	contentRect_ = D2D1::RectF((float)content.left, (float)content.top,
		(float)content.right, (float)content.bottom);
	contentCornerRadius_ = std::max(0.f, content.cornerRadius);
	if (hwnd) refresh();
}

void WinPin::setPinShadowSource(std::vector<BYTE> pixels, int width, int height,
	const ImageTransform::PixelRect& content)
{
	if (width <= 0 || height <= 0 || pixels.size() < (size_t)width * height * 4u) return;
	pinShadowSource_ = std::move(pixels);
	pinShadowSourceW_ = width;
	pinShadowSourceH_ = height;
	pinShadowSourceContent_ = content;
	pinRestImg_ = screenImg;          // setPinShadowSource 之前 screenImg 是无投影的原始内容
	pinShadowImg_.Reset();
	pinShadowImgRadius_ = -1.f;
	pinHoverShadowVisible_ = false;
	showingRebuiltShadow_ = false;
	rebuiltShadowRadius_ = 0.f;
	contentRect_ = D2D1::RectF((float)content.left, (float)content.top,
		(float)content.right, (float)content.bottom);
	contentCornerRadius_ = content.cornerRadius;
}

void WinPin::applyPinShadowAppearance()
{
	if (pinShadowSource_.empty() || pinShadowSourceW_ <= 0 || pinShadowSourceH_ <= 0 || !hwnd) return;
	auto* st = Setting::get();
	if (!st) return;
	// 与 layout 的 drawBorder 同一判定。投影只属于无边框贴图的悬停反馈：
	// 有边框时不画投影，锁定或缩略图态也不画。
	const bool drawBorder = borderVisible && st->getPinBorderWidth() > 0;
	const bool drawHoverShadow = !drawBorder && !locked && !thumbnail && isMouseIn;
	// 有边框时不需要投影：边框本身就是轮廓；只有无边框悬停时才显示投影。
	const bool withShadow = drawHoverShadow;
	if (!withShadow) {
		if (pinRestImg_ && screenImg.Get() != pinRestImg_.Get()) {
			screenImg = pinRestImg_;
			contentCornerRadius_ = pinShadowSourceContent_.cornerRadius;
			pinHoverShadowVisible_ = false;
			showingRebuiltShadow_ = false;
			refresh();
		}
		pinHoverShadowVisible_ = false;
		showingRebuiltShadow_ = false;
		return;
	}
	// 无边框悬停投影：按源图圆角从「无投影底图」重建。
	const float shadowRadius = pinShadowSourceContent_.cornerRadius;
	ID2D1Bitmap1* target = nullptr;
	if (pinShadowImg_ && std::fabs(pinShadowImgRadius_ - shadowRadius) < 0.01f) {
		target = pinShadowImg_.Get();
	}
	else {
		PinShadow::Result rebuilt = PinShadow::rebuild(pinShadowSource_, pinShadowSourceW_, pinShadowSourceH_,
			pinShadowSourceContent_, shadowRadius);
		if (rebuilt.pixels.empty()) return;
		D2D1_BITMAP_PROPERTIES1 props{};
		props.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
		props.bitmapOptions = D2D1_BITMAP_OPTIONS_NONE;
		props.dpiX = 96.f;
		props.dpiY = 96.f;
		Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
		if (FAILED(Ling::D2D::get()->deviceContext->CreateBitmap(
			D2D1::SizeU((UINT32)rebuilt.width, (UINT32)rebuilt.height),
			rebuilt.pixels.data(), (UINT32)rebuilt.width * 4u, &props, bmp.GetAddressOf())) || !bmp) return;
		pinShadowImg_ = bmp;
		pinShadowImgRadius_ = shadowRadius;
		target = pinShadowImg_.Get();
	}
	const bool changed = !screenImg || screenImg.Get() != target;
	const bool hoverChanged = pinHoverShadowVisible_ != drawHoverShadow;
	screenImg = target;
	contentCornerRadius_ = shadowRadius;
	pinHoverShadowVisible_ = drawHoverShadow;
	showingRebuiltShadow_ = true;
	rebuiltShadowRadius_ = shadowRadius;
	if (changed || hoverChanged) refresh();
}

D2D1_RECT_F WinPin::contentClientFrame() const
{
	const D2D1_RECT_F whole = D2D1::RectF(0.f, 0.f, w, h);
	if (thumbnail || !screenImg || w <= 0.f || h <= 0.f) return whole;
	const D2D1_RECT_F content = annotContentRect();
	if (content.right <= content.left || content.bottom <= content.top) return whole;
	const D2D1_POINT_2F p0 = annotToClientPt(content.left, content.top);
	const D2D1_POINT_2F p1 = annotToClientPt(content.right, content.bottom);
	D2D1_RECT_F frame = D2D1::RectF(
		std::clamp((std::min)(p0.x, p1.x), 0.f, w),
		std::clamp((std::min)(p0.y, p1.y), 0.f, h),
		std::clamp((std::max)(p0.x, p1.x), 0.f, w),
		std::clamp((std::max)(p0.y, p1.y), 0.f, h));
	if (frame.right - frame.left < 1.f || frame.bottom - frame.top < 1.f) return whole;
	return frame;
}

void WinPin::applyWinSize()
{
	auto sz = getImgSize();
	if (!hwnd || sz.width == 0 || sz.height == 0) return;
	auto newW = std::max(1, static_cast<int>(std::lround(sz.width * scale)));
	auto newH = std::max(1, static_cast<int>(std::lround(sz.height * scale)));
	w = static_cast<float>(newW);
	h = static_cast<float>(newH);
	SetWindowPos(hwnd, nullptr, 0, 0, newW, newH, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
}

void WinPin::adoptMonitorDpi()
{
	// 与 ToolbarWindow::adoptMonitorDpi 共用 DpiUtil 的同一套采纳逻辑：
	// dpi 真变了才重推子节点，同一个 dpi 只处理一次。
	DpiUtil::adoptWindowMonitorDpi(this, appliedDpi_, [this]() {
		refreshDpiResources();
		refresh();
		if (editing) layoutTools();
		refreshOcrPanel();
	});
}

void WinPin::applyScale(float newScale, POINT anchor)
{
	auto sz = getImgSize();
	if (sz.width == 0 || sz.height == 0) return;
	auto maxScale = std::max(1.f, std::min(10.f, 16000.f / std::max(sz.width, sz.height)));
	newScale = std::clamp(newScale, 0.1f, maxScale);
	if (std::abs(newScale - scale) < 0.0001f) return;
	if (editingText) editingText->finishEdit();
	auto imgX = anchor.x / scale;
	auto imgY = anchor.y / scale;
	scale = newScale;
	applyWinSize();
	setPosition(x + anchor.x - static_cast<int>(std::lround(imgX * scale)),
		y + anchor.y - static_cast<int>(std::lround(imgY * scale)));
	refreshScaleTip();
	setTimer(800, 101);
	if (editing) layoutTools();
	refresh();
	// 识别结果是"持续显示"的：缩放期间只暂时收起（不销毁、不丢识别结果），
	// 停手 200ms 后再按新尺寸重建并显示回来（见 onTimerCB 的 102）
	deferOcrRelayout();
}

void WinPin::deferOcrRelayout()
{
	if (thumbnail || !toolOcr || !toolOcr->hwnd || ocrHiddenByZoom) return;
	ocrHiddenByZoom = true;
	toolOcr->hide();
	setTimer(200, 102);
}

void WinPin::paintScaleTip(ID2D1DeviceContext* ctx)
{
	if (!scaleTip || !brushTipBg) return;
	DWRITE_TEXT_METRICS tm{};
	if (FAILED(scaleTip->GetMetrics(&tm))) return;
	auto padX = 7.f * dpi;
	auto padY = 3.f * dpi;
	auto margin = 5.f * dpi;
	// 左下角胶囊：高度的一半作圆角
	const float tipW = tm.width + padX * 2.f;
	const float tipH = tm.height + padY * 2.f;
	const auto frame = contentClientFrame();
	const D2D1_RECT_F bgRect{ frame.left + margin, frame.bottom - margin - tipH,
		frame.left + margin + tipW, frame.bottom - margin };
	ctx->FillRoundedRectangle(D2D1::RoundedRect(bgRect, tipH * 0.5f, tipH * 0.5f), brushTipBg.Get());
	ctx->DrawTextLayout({ bgRect.left + padX, bgRect.top + padY }, scaleTip.Get(), brushTipText.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
}

void WinPin::layoutTools()
{
	if (!editing || !toolCap || !toolSub) return;
	// 按真实内容边界排工具栏，不按含悬停投影透明边的整窗外框排：
	// 以前用 x+w/y+h 会把工具栏推远一整圈留白。
	const auto frame = contentClientFrame();
	RECT winRect{ x + static_cast<int>(std::lround(frame.left)),
		y + static_cast<int>(std::lround(frame.top)),
		x + static_cast<int>(std::lround(frame.right)),
		y + static_cast<int>(std::lround(frame.bottom)) };
	MONITORINFO mi{ .cbSize = sizeof(MONITORINFO) };
	auto monitor = MonitorFromRect(&winRect, MONITOR_DEFAULTTONEAREST);
	if (!monitor || !GetMonitorInfo(monitor, &mi)) {
		auto [sx, sy, sw, sh] = App::get()->getScreenArea();
		mi.rcWork = RECT{ sx, sy, sx + sw, sy + sh };
	}
	auto& wa = mi.rcWork;

	const auto gap = 5.f * dpi;
	const auto subGap = ToolSub::mainGap;
	const auto mainH = toolCap->h;
	const auto subH = toolSub->getDesiredHeight();
	const auto pad = ToolbarTheme::shadowPad * toolCap->dpi;
	const bool showSub = !getCurToolId().empty() && toolSub->hasContent();
	const auto stackH = showSub ? (mainH - pad + subGap + subH) : (mainH - pad);
	const auto visualGroupH = stackH - pad;

	float mainY;
	if (winRect.bottom + gap + visualGroupH <= wa.bottom) {
		mainY = winRect.bottom + gap - pad;
	}
	else if (winRect.top - gap - visualGroupH >= wa.top) {
		mainY = winRect.top - gap - stackH;
	}
	else {
		mainY = winRect.bottom - gap - stackH;
	}
	auto mainX = static_cast<float>(winRect.right) - toolCap->w + pad;
	if (!isMainToolUserPlaced()) {
		toolCap->setPosition(clampPos(mainX, toolCap->w, wa.left, wa.right), clampPos(mainY, stackH, wa.top, wa.bottom));
	}
	if (showSub) {
		toolSub->updatePosition(wa);
		raiseToolChrome();
	}
	else {
		toolSub->hideTools();
	}
}

void WinPin::bindToolChrome()
{
	if (!hwnd) return;
	if (toolCap) toolCap->bindOwner(hwnd);
	if (toolSub) toolSub->bindOwner(hwnd);
}

void WinPin::raiseToolChrome()
{
	if (!toolCap || !toolCap->hwnd) return;
	const bool subShown = toolSub && toolSub->hwnd && IsWindowVisible(toolSub->hwnd);
	if (subShown) {
		SetWindowPos(toolSub->hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		SetWindowPos(toolCap->hwnd, toolSub->hwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
	else {
		SetWindowPos(toolCap->hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
}

void WinPin::captureEditBaseline()
{
	editBaselineUndo.clear();
	editBaselineSize = 0;
	hasEditBaseline = true;
	if (!history) return;
	editBaselineSize = history->shapes.size();
	editBaselineUndo.reserve(editBaselineSize);
	for (auto& s : history->shapes)
		editBaselineUndo.push_back(s && s->isUndo);
}

void WinPin::restoreEditBaseline()
{
	if (!hasEditBaseline || !history) return;
	shapeHover = nullptr;
	newShape = nullptr;
	if (history->shapes.size() > editBaselineSize)
		history->shapes.resize(editBaselineSize);
	const size_t n = std::min(editBaselineUndo.size(), history->shapes.size());
	for (size_t i = 0; i < n; ++i) {
		if (history->shapes[i])
			history->shapes[i]->isUndo = editBaselineUndo[i];
	}
	onHistoryChanged();
}

void WinPin::clearEditBaseline()
{
	hasEditBaseline = false;
	editBaselineSize = 0;
	editBaselineUndo.clear();
}

void WinPin::adoptShapes(std::vector<std::unique_ptr<ShapeBase>> shapes, float dx, float dy)
{
	if (shapes.empty()) return;
	ensureHistory();
	// 同一张底图已有一张带矢量标注的贴图（例如被最小化后重复贴图把它还原）：
	// 保留原对象上的编辑，不把另一轮截图里的标注叠上去。
	if (!history->shapes.empty()) return;
	for (auto& s : shapes) {
		if (!s) continue;
		s->win = this;
		s->isUndo = false;
		if (dx != 0.f || dy != 0.f) s->translateBy(dx, dy);
		history->shapes.push_back(std::move(s));
	}
	// 水印等视口滤镜按新宿主的内容范围重铺；同时把原水印状态载入工具栏，
	// 这样进入贴图编辑后点“水印”看到的是原文字/字号/角度，而不是默认草稿。
	const auto content = annotContentRect();
	for (auto& s : history->shapes) {
		if (auto* wm = castAs<ShapeWatermark>(s.get())) {
			wm->setViewport(content);
			wm->syncToolFromShape();
		}
	}
	onHistoryChanged();
	refresh();
}

void WinPin::setEditing(bool on)
{
	if (on == editing) return;
	if (on && locked) return;
	if (on && headless_) return;
	if (on && thumbnail) exitThumbnail();
	if (on) pausePinAnimation();
	// 编辑按 1:1 坐标落笔；裁剪放大是取景视图，进编辑前回到「直接放大」避免标注错位。
	if (on && zoomMode != ZoomMode::Direct) {
		zoomMode = ZoomMode::Direct;
		cropScale = 1.f;
		cropCenterX = -1.f; cropCenterY = -1.f;
	}
	editing = on;
	hoverBtn = HoverBtn::None;
	hoverChromeVisible = false;
	if (on) {
		captureEditBaseline();
		clearMainToolUserPlaced();
		if (toolCap) {
			if (!toolCap->hwnd) {
				toolCap->createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP);
			}
			toolCap->applyPinLayout();
			bindToolChrome();
			if (!pendingTool.empty()) {
				toolCap->selectTool(pendingTool);
				pendingTool.clear();
			}
			layoutTools();
			toolCap->show();
			raiseToolChrome();
		}
	}
	else {
		// 退出编辑：收起工具栏（滤镜属于已提交的标注，不能被这次取消选中撤掉）
		if (toolCap) {
			toolCap->cancelSelect(false);
			if (toolCap->hwnd) toolCap->hide();
		}
		if (toolSub) toolSub->hideTools();
		clearAnnotSelection();
	}
	if (!on) resumePinAnimation();
	// 编辑进出会改变"能不能穿透"（锁定态下编辑关掉才恢复穿透），同步长按检测。
	// syncClickThrough 末尾会刷新，这里不再重复 refresh。
	syncClickThrough();
}

void WinPin::finishEditing(bool apply)
{
	if (!editing) return;
	if (editingText) editingText->finishEdit();
	shapeHover = nullptr;
	newShape = nullptr;
	if (apply) {
		// 保留矢量标注，仅清掉已撤销项；再次编辑仍可改/删
		if (history) history->purgeUndone();
	}
	else {
		restoreEditBaseline();
	}
	clearEditBaseline();
	setEditing(false);
}

void WinPin::toggleBorderVisible()
{
	borderVisible = !borderVisible;
	applyPinShadowAppearance();
	refresh();
}

void WinPin::persistPinPosition()
{
	if (pinHistoryId.empty()) return;
	if (auto* s = Setting::get())
		s->setPinHistoryPosition(pinHistoryId, x, y);
}

void WinPin::destroyPin()
{
	if (isClosed) return;
	if (!pinHistoryId.empty()) {
		if (auto* s = Setting::get()) s->removeHistoryItem(pinHistoryId, true);
		pinHistoryId.clear();   // onClosed 不再把位置写回已销毁的记录
	}
	close();
}

WinPin::~WinPin()
{
}

void WinPin::init(int x, int y, int w, int h, const std::wstring& initialTool, std::unique_ptr<ToolCap> cap)
{
	auto ptr = new WinPin(x, y, w, h, nullptr, initialTool, std::move(cap));
	std::unique_ptr<WinPin> winPin{ ptr };
	ptr->createNativeWindow(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, WS_MAXIMIZEBOX | WS_MINIMIZEBOX | WS_POPUP);
	// 未编辑时工具栏尚未建窗或已 hide；编辑中再绑/抬栏
	if (ptr->editing) {
		ptr->bindToolChrome();
		ptr->raiseToolChrome();
	}
	winPins.push_back(std::move(winPin));
}

WinPin* WinPin::findDuplicate(int w, int h, uint64_t hash)
{
	if (hash == 0) return nullptr;
	for (auto& p : winPins) {
		if (!p || p->isClosed || !p->hwnd || !IsWindow(p->hwnd)) continue;
		if (p->contentHash == 0 || p->contentHash != hash) continue;
		const auto sz = p->getImgSize();
		if ((int)sz.width != w || (int)sz.height != h) continue;
		// 已经画上标注的贴图不算「同一张」：用户可能正拿它当画板，
		// 这时重新贴原图应该另开一张，而不是把他正在编辑的东西抖出来（正常可见时）。
		// 但如果这张贴图已经被最小化、根本看不见：优先把原来那张（含标注）还原，
		// 否则会新建一张普通贴图而把用户带标注的那张贴图永远留在图标态（#258）。
		bool annotated = false;
		if (p->history) {
			for (auto& s : p->history->shapes) {
				// 渐隐笔迹不算改动过这张图（它自己会消失）
				if (s && !s->isUndo && !s->isEphemeral()) { annotated = true; break; }
			}
		}
		if (annotated && !IsIconic(p->hwnd)) continue;
		return p.get();
	}
	return nullptr;
}

// 重复贴图：把已有那张抬到最前并抖一下（不新建窗口）。
// 贴图可能被「隐藏/显示贴图」热键或专注模式收起过：先放出来，否则抖了也看不见。
void WinPin::pulseDuplicate()
{
	if (!hwnd || isClosed) return;
	hiddenByFocus = false;
	// 被最小化的贴图：IsWindowVisible 仍为 true（窗口只是收进了图标态），SW_SHOW 不会还原。
	// 必须先 SW_RESTORE，再抬到置顶组最前/抖动，否则重复贴图或从历史记录点「贴屏」都找不回来（#258）。
	if (IsIconic(hwnd)) {
		restore();
		RunLog::info(L"pin: restored from minimized");
	}
	else if (!IsWindowVisible(hwnd)) {
		show();
	}
	PinShake::start(shakeState, hwnd, topMost);
	// 贴图被抬到置顶组最前会把识别浮层压在下面：立刻把浮层抬回来
	raiseOcrPanel();
}

WinPin* WinPin::initFromData(int x, int y, int w, int h, std::vector<BYTE>& data,
	const std::wstring& sourcePath)
{
	// 尺寸必须和像素缓冲自洽：CreateBitmap 会按 w*4 的 stride 直接读这块内存，
	// 缓冲不够就是越界读（崩溃 / 花屏）。调用方有历史记录、插件、录屏拼接等多条路径，
	// 尺寸对不上时宁可不出贴图，也不要把一份错的数据交给 D2D。
	if (w <= 0 || h <= 0) return nullptr;
	if (data.size() < (size_t)w * 4u * (size_t)h) return nullptr;
	// 同一张图重复贴：不新建，抬到顶部抖一下提示（返回已有贴图给插件等调用方）
	const uint64_t hash = hashPixels(w, h, data.data(), data.size());
	if (WinPin* dup = findDuplicate(w, h, hash)) {
		RunLog::info(L"pin: duplicate, raised existing window");
		dup->pulseDuplicate();
		return dup;
	}
	auto ptr = new WinPin(x, y, w, h, &data);
	std::unique_ptr<WinPin> winPin{ ptr };
	// 底图没建出来（D3D 设备初始化失败 / 设备丢失）：这个贴图窗口没有可画的东西，
	// 建出来只会在后面绘制时踩空。直接放弃这一次贴图。
	if (!ptr->screenImg) {
		RunLog::error(L"pin: create failed (no screen image / D2D device)");
		return nullptr;
	}
	if (!sourcePath.empty() && Util::isAnimatedImage(sourcePath))
		ptr->loadPinAnimation(sourcePath);
	ptr->contentHash = hash;
	ptr->createNativeWindow(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, WS_MAXIMIZEBOX | WS_MINIMIZEBOX | WS_POPUP);
	if (ptr->editing) {
		ptr->bindToolChrome();
		ptr->raiseToolChrome();
	}
	// 贴图历史：有源文件就引用；没有源文件（截图直接贴图 / MCP 贴图）在 PinHistory 里按内容去重存一份
	if (Setting::get())
		ptr->pinHistoryId = Setting::get()->addPinHistory(sourcePath, w, h, data);
	ptr->persistPinPosition();
	winPins.push_back(std::move(winPin));
	RunLog::info(wfmt(L"pin: created %dx%d at %d,%d", w, h, x, y));
	return ptr;
}

Microsoft::WRL::ComPtr<IDWriteTextLayout> WinPin::makeHoverIcon(const wchar_t* code)
{
	ComPtr<IDWriteTextLayout> out;
	auto d2d = Ling::D2D::get();
	auto* format = d2d->getTextFormat(Icon::Family);
	const float slot = kBtn * dpi;
	d2d->dwriteFactory->CreateTextLayout(code, 1, format, slot, slot, out.GetAddressOf());
	if (out) {
		out->SetFontSize(18.f * dpi, { 0, 1 });
		out->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
		out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	}
	return out;
}

// 图标与缩放提示里都带着 dpi（布局边长 + 字号），只能在对应 dpi 下用。
// 贴图跨屏后由 WinBase 更新 dpi，这里必须按新 dpi 重建一次；否则它们仍是旧 dpi 的尺寸，
// 与按新 dpi 计算的按钮底座对不上（图标偏出圆圈、右下角错位）。
void WinPin::refreshDpiResources()
{
	iconLock = makeHoverIcon(Icon::Lock);
	iconUnlock = makeHoverIcon(Icon::Unlock);
	iconEdit = makeHoverIcon(Icon::Pen);
	iconClose = makeHoverIcon(Icon::Cancel);
	if (scaleTip) refreshTip();   // 没显示过提示就不必建
}

void WinPin::refreshScaleTip()
{
	// 缩放提示优先：Ctrl+滚轮缩放期间就算上一秒还在调透明度，这里也要切回缩放百分比。
	tipKind = 0;
	refreshTip();
}

// 左下角胶囊（见 paintScaleTip）缩放百分比 / 透明度共用：由 tipKind 决定文字。
void WinPin::refreshTip()
{
	scaleTip = Ling::D2D::get()->makeTextLayout(
		tipKind == 1
			? Lang::get(L"pin.menuOpacity") + L" " + std::to_wstring(opacityPercent) + L"%"
			: wfmt(L"%d%%", static_cast<int>(std::lround(scale * 100.f))),
		12.f * dpi);
}

void WinPin::showOpacityTip()
{
	tipKind = 1;
	refreshTip();
}

void WinPin::adjustOpacityByWheel(float space, float percentPerNotch)
{
	// 一格滚轮对应的 space 为 60*dpi（见 WinBase::mouseWheel）。高精度滚轮 / 触摸板
	// 的 delta 不一定是整格，累计小数余量后再取整，才能连续微调到每一档。
	const float delta = space / (60.f * dpi) * percentPerNotch + opacityWheelRemainder_;
	const int whole = static_cast<int>(std::trunc(delta));
	opacityWheelRemainder_ = delta - whole;
	if (whole == 0) return;
	const int raw = opacityPercent + whole;
	const int next = std::clamp(raw, 5, 100);
	if (next != raw) opacityWheelRemainder_ = 0.f;   // 到边界后不积压无效行程
	// 改的就是贴图自己的不透明度（与编辑工具栏里的「透明度」同一个值；每张贴图独立，不落盘）。
	// 悬停时画面本会抬到 100%（见 effectiveOpacity）：这次悬停期间要按设定值绘制，
	// 否则滚轮在转、画面却一直是实的，看不出调了多少；鼠标移出后恢复常规悬停显示。
	opacityWheelShown = true;
	setOpacityPercent(next);   // 值没变时内部会提前返回，这里统一再刷一次（提示文字也要更新）
	showOpacityTip();
	setTimer(800, 101);
	refresh();
}

void WinPin::onCreated()
{
	disableBorderRadius();
	// 与截图工具栏同一套：窗口落在哪块屏，就按那块屏的 dpi 采纳一次，再建图标/量尺寸。
	adoptMonitorDpi();
	// 置顶是这张图的不变量，不是建窗时设一次的属性：之后不论是系统壳层、第三方窗口管理器
	// 还是本进程别的代码想把它移出置顶带，都会在窗口这里被改回去（见 TopMostGuard.h）。
	// 菜单「取消置顶」后 want() 返回 false，守护自动让路。
	{
		TopMostGuard::State guard;
		guard.want = [this]() { return topMost; };
		guard.reasserted = [this]() { onTopMostReasserted(); };
		TopMostGuard::attach(hwnd, std::move(guard));
	}
	auto d2d = Ling::D2D::get();
	// 贴图的所有画刷/图标都建在这套设备资源上：设备没建起来（显卡初始化失败、设备丢失后
	// 重建失败）时，下面每一步都会踩空。这里先确认，宁可不显示也不崩。
	if (!d2d || !d2d->deviceContext) return;
	canvas = body->makeChild<Ling::Canvas>();
	canvas->enableSwapChain();
	canvas->setSizePercent(100.f, 100.f);
	// 贴图边框：颜色/粗细/圆角走设置，由「软件外观」页配置
	borderVisible = Setting::get()->getPinBorderDefaultEnabled();
	d2d->deviceContext->CreateSolidColorBrush(
		Ling::Color(Setting::get()->getPinBorderColor()).getD2DColor(), borderBrush.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0x000000, 0.46f), brushTipBg.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), brushTipText.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.45f), hoverBtnBg.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), hoverIconBrush.GetAddressOf());
	refreshDpiResources();
	// 功能设置 · 贴图：自动缩放窗口 —— 图比工作区大时等比缩到工作区内（只缩不放）
	if (Setting::get()->getPinAutoFit()) {
		const auto imgSz = getImgSize();
		RECT rc{ x, y, x + (int)std::lround(w), y + (int)std::lround(h) };
		MONITORINFO mi{ .cbSize = sizeof(MONITORINFO) };
		HMONITOR mon = MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
		if (imgSz.width > 0 && imgSz.height > 0 && mon && GetMonitorInfo(mon, &mi)) {
			const float availW = (float)(mi.rcWork.right - mi.rcWork.left);
			const float availH = (float)(mi.rcWork.bottom - mi.rcWork.top);
			const float fit = (std::min)(availW / (float)imgSz.width, availH / (float)imgSz.height);
			if (fit < 1.f) {
				scale = (std::max)(0.1f, fit);
				applyWinSize();
				const int maxX = (std::max)((int)mi.rcWork.left, (int)mi.rcWork.right - (int)std::lround(w));
				const int maxY = (std::max)((int)mi.rcWork.top, (int)mi.rcWork.bottom - (int)std::lround(h));
				x = std::clamp(x, (int)mi.rcWork.left, maxX);
				y = std::clamp(y, (int)mi.rcWork.top, maxY);
				setPosition(x, y);
			}
		}
	}
	// 功能设置 · 贴图：自动文本识别 —— 钉好后直接出识别结果（不抢剪贴板）。
	// 必须放在 show() 之后：识别结果浮层是独立置顶窗，若先建它再显示贴图，贴图会压到它上面，
	// 表现为"自动识别看不出结果，双击缩略图往返一次才出现"。
	show();
	if (Setting::get()->getPinAutoOcr() && !hasPinAnimation()) toggleOcrPanel();
	if (hasPinAnimation()) startPinAnimationTimer();
	// Esc 的归属看鼠标是否悬停在贴图上（不是看窗口焦点）：悬停时临时占住全局 Esc，
	// 移开就释放；定时轮询兜住贴图在光标下出现 / 被别的窗口盖住 / 会话抢走 Esc 的情况。
	updateHoverEsc();
	setTimer(kEscHoverPollMs, kEscHoverTimerId);
}

D2D1_RECT_F WinPin::lockBtnRect() const
{
	const auto frame = contentClientFrame();
	const float s = kBtn * dpi;
	const float inset = kBtnInset * dpi;
	return D2D1::RectF(frame.left + inset, frame.top + inset,
		frame.left + inset + s, frame.top + inset + s);
}

D2D1_RECT_F WinPin::closeBtnRect() const
{
	const auto frame = contentClientFrame();
	const float s = kBtn * dpi;
	const float inset = kBtnInset * dpi;
	return D2D1::RectF(frame.right - inset - s, frame.top + inset,
		frame.right - inset, frame.top + inset + s);
}

D2D1_RECT_F WinPin::editBtnRect() const
{
	const auto close = closeBtnRect();
	const float s = kBtn * dpi;
	const float gap = kBtnGap * dpi;
	return D2D1::RectF(close.left - gap - s, close.top, close.left - gap, close.bottom);
}

bool WinPin::hidesHoverChrome() const
{
	// 太小的贴图上三个 32px 控件会互相压住（还会盖掉半张图），索性全部收起；
	// 右键菜单仍走 showContextMenu，功能不会被小尺寸锁住。
	// 阈值乘 dpi：控件本身按 dpi 放大，判断标准也跟着走，逻辑尺寸始终是 50。
	const auto frame = contentClientFrame();
	return frame.right - frame.left < kChromeMinSide * dpi
		|| frame.bottom - frame.top < kChromeMinSide * dpi;
}

bool WinPin::hidesEditClose() const
{
	// 小贴图只留左上角锁按钮：编辑/关闭在右键菜单里都有，
	// 这两个按钮靠右排开，尺寸一小就把画面挡掉大半。
	const auto frame = contentClientFrame();
	return frame.right - frame.left < kEditCloseMinWidth * dpi
		|| frame.bottom - frame.top < kEditCloseMinHeight * dpi;
}

// 锁定 + 半透明 = 当参考图用：整窗鼠标穿透，能直接操作贴图下面的内容。
// 小到画不出悬停控件的贴图不进穿透 —— 那时连锁定按钮都没有，会彻底解不开。
bool WinPin::pinClickThrough() const
{
	if (!locked || editing || thumbnail) return false;
	if (hidesHoverChrome()) return false;
	return opacityPercent < 100;
}

// 穿透模式下整窗返回 HTTRANSPARENT：鼠标消息（含点击）全部落到下面的窗口，
// 用户能正常操作贴图下面的内容。锁定按钮不再接点击 —— 解锁改成"长按 2 秒"，
// 由定时器轮询系统按键与光标位置来判定（见 pollLockHold），
// 这样既不会误触解锁，也不需要点得穿不过去。
// 注意 onHitTest 收到的是屏幕坐标（WM_NCHITTEST 的 lParam）。
LRESULT WinPin::onHitTest(const POINT pos)
{
	(void)pos;
	if (pinClickThrough()) return HTTRANSPARENT;
	return Ling::WinBase::onHitTest(pos);
}

// 按 pinClickThrough() 统一切换"整窗鼠标穿透"，并同步长按解锁的检测定时器。
//
// 穿透必须同时加 WS_EX_LAYERED | WS_EX_TRANSPARENT，并调 SetLayeredWindowAttributes：
//   · 只加 WS_EX_TRANSPARENT（非分层窗口）系统命中的仍是它自己，点击被吞掉；
//   · WM_NCHITTEST 返回 HTTRANSPARENT 只在**同线程**窗口之间往下传，跨进程一样被丢。
// 这与本项目录屏「鼠标穿透」用的是同一套（见 WinCap::setMouseTransparent）。
void WinPin::syncClickThrough()
{
	const bool on = pinClickThrough();
	ensureLockHoldTimer(on);
	if (!hwnd) return;
	LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	const bool now = (ex & WS_EX_TRANSPARENT) != 0;
	if (on != now) {
		if (on) {
			ex |= WS_EX_LAYERED | WS_EX_TRANSPARENT;
			SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
			SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
		}
		else {
			ex &= ~(WS_EX_LAYERED | WS_EX_TRANSPARENT);
			SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
		}
		// 改完扩展样式要让系统重新合成一次，否则个别环境下仍按旧样式命中
		SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
	}
	// 锁定/解锁会改变“悬停是否显示投影”，穿透样式变化后同步一次底图。
	applyPinShadowAppearance();
	refresh();
}

// 穿透态下没有鼠标消息可用，靠定时器轮询"左键按住 + 光标停在锁定按钮上"：
// 连续按住满 2 秒才解锁，中途抬手/移开就清零；画面上画一圈绿色进度环作反馈。
void WinPin::ensureLockHoldTimer(bool on)
{
	if (on == lockHoldTimerOn_) return;
	lockHoldTimerOn_ = on;
	if (on) {
		setTimer(kLockHoldPollMs, kLockHoldTimerId);
		return;
	}
	killTimer(kLockHoldTimerId);
	if (lockHoldActive_ || lockHoldProgress_ > 0.f) {
		lockHoldActive_ = false;
		lockHoldStart_ = 0;
		lockHoldProgress_ = 0.f;
		refresh();
	}
}

void WinPin::pollLockHold()
{
	if (!pinClickThrough()) { syncClickThrough(); return; }
	POINT pt{};
	GetCursorPos(&pt);
	ScreenToClient(hwnd, &pt);
	const bool down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
	const bool onBtn = ptInRect(lockBtnRect(), pt);
	// 穿透态收不到鼠标消息：顺手用轮询维护"悬停才出现"的锁定按钮
	const HoverBtn want = onBtn ? HoverBtn::Lock : HoverBtn::None;
	if (onBtn != hoverChromeVisible || want != hoverBtn) {
		hoverChromeVisible = onBtn;
		hoverBtn = want;
		if (toolOcr && toolOcr->hwnd) toolOcr->repaintChrome();
		refresh();
	}
	if (!down || !onBtn) {
		if (lockHoldActive_ || lockHoldProgress_ > 0.f) {
			lockHoldActive_ = false;
			lockHoldStart_ = 0;
			lockHoldProgress_ = 0.f;
			refresh();
		}
		return;
	}
	if (!lockHoldActive_) {
		lockHoldActive_ = true;
		lockHoldStart_ = GetTickCount64();
		lockHoldProgress_ = 0.f;
		refresh();
		return;
	}
	const float progress = std::clamp(
		(float)(GetTickCount64() - lockHoldStart_) / (float)kLockHoldMs, 0.f, 1.f);
	if (progress >= 1.f) {
		// 长按满 2 秒：解锁并退出穿透，窗口恢复正常交互
		locked = false;
		lockHoldActive_ = false;
		lockHoldStart_ = 0;
		lockHoldProgress_ = 0.f;
		syncClickThrough();   // 解锁 → 撤掉 WS_EX_TRANSPARENT，窗口恢复正常交互
		return;
	}
	if (progress - lockHoldProgress_ >= 0.02f) {
		lockHoldProgress_ = progress;
		refresh();
	}
}

void WinPin::updateHoverEsc()
{
	if (!hwnd || isClosed) {
		if (hwnd) CaptureEsc::release(hwnd);
		return;
	}
	bool hover = cursorOverPin();
	// 贴图必须是前台窗口且鼠标停在贴图上，才临时接管 Esc。
	// 截图 / 录屏会话期间 Esc 归会话；属性栏输入框编辑中 Esc 归输入框，贴图都不抢。
	if (hover && !isPinForeground()) hover = false;
	if (hover && (WinCap::get() || ToolSub::textInputActive())) hover = false;
	if (hover) {
		if (!CaptureEsc::isOwner(hwnd)) CaptureEsc::claim(hwnd);
	}
	else if (CaptureEsc::isOwner(hwnd)) {
		CaptureEsc::release(hwnd);
	}
}

bool WinPin::cursorOverPin() const
{
	if (!hwnd || isClosed || !IsWindowVisible(hwnd)) return false;
	POINT pt{};
	RECT rc{};
	if (!GetCursorPos(&pt) || !GetWindowRect(hwnd, &rc)) return false;
	if (pt.x < rc.left || pt.x >= rc.right || pt.y < rc.top || pt.y >= rc.bottom) return false;
	// 贴图被别的窗口盖住时不算“在贴图上”；鼠标下的根窗口必须就是这张贴图。
	HWND under = WindowFromPoint(pt);
	if (!under) return false;
	const HWND root = GetAncestor(under, GA_ROOT);
	// 识别文字层是盖在贴图上的独立顶层窗口，不是子窗口；它铺在贴图上时，
	// 鼠标下的根窗口是它而不是贴图。对用户来说这块仍是贴图，不能因此判成"移出贴图"
	// （否则 Esc 热键被释放、前台判断也不认它，整张被文字铺满的小贴图就关不掉）。
	return isPinWindow(root);
}

bool WinPin::isPinWindow(HWND window) const
{
	return window && (window == hwnd || (toolOcr && toolOcr->hwnd && window == toolOcr->hwnd));
}

bool WinPin::isPinForeground() const
{
	return isPinWindow(GetForegroundWindow());
}

WinPin::HoverBtn WinPin::hitHoverBtn(POINT pos) const
{
	// 穿透模式下收不到悬停（isMouseIn 基本是 false），但锁定按钮必须还能点中 ——
	// 它是解除穿透的唯一入口。
	if (editing || thumbnail) return HoverBtn::None;
	if (!isMouseIn && !pinClickThrough()) return HoverBtn::None;
	return hitHoverBtnAt(pos);
}

// 悬停控件显隐的唯一入口：命中 / 显隐没变就什么也不做，变了才重绘。
// 识别浮层开着时控件画在浮层里，必须让浮层也重画，否则看起来就是"三个控件没了"。
void WinPin::syncHoverChrome(POINT pos)
{
	const auto hit = hitHoverBtn(pos);
	const bool show = isMouseIn && ptInRect(contentClientFrame(), pos);
	if (hit == hoverBtn && show == hoverChromeVisible) return;
	hoverBtn = hit;
	hoverChromeVisible = show;
	refresh();
	if (toolOcr && toolOcr->hwnd) toolOcr->repaintChrome();
}

void WinPin::hideHoverChrome()
{
	if (hoverBtn == HoverBtn::None && !hoverChromeVisible) return;
	hoverBtn = HoverBtn::None;
	hoverChromeVisible = false;
	refresh();
	if (toolOcr && toolOcr->hwnd) toolOcr->repaintChrome();
}

WinPin::HoverBtn WinPin::hitHoverBtnAt(POINT pos) const
{
	// 小尺寸贴图不画控件，也不能点中看不见的按钮（右键要能落到菜单上）
	if (hidesHoverChrome()) return HoverBtn::None;
	if (ptInRect(lockBtnRect(), pos)) return HoverBtn::Lock;
	if (!locked && !hidesEditClose()) {
		if (!headless_ && ptInRect(editBtnRect(), pos)) return HoverBtn::Edit;
		if (ptInRect(closeBtnRect(), pos)) return HoverBtn::Close;
	}
	return HoverBtn::None;
}

void WinPin::pinChromeHover(POINT pos)
{
	if (editing || thumbnail || !toolOcr || !toolOcr->hwnd) return;
	const bool inside = ptInRect(contentClientFrame(), pos);
	const auto hit = inside ? hitHoverBtnAt(pos) : HoverBtn::None;
	if (hit == hoverBtn && inside == hoverChromeVisible) return;
	hoverBtn = hit;
	hoverChromeVisible = inside;
	toolOcr->repaintChrome();
}

bool WinPin::pinChromeDown(POINT pos)
{
	if (editing || thumbnail || !toolOcr || !toolOcr->hwnd) return false;
	const auto hit = hitHoverBtnAt(pos);
	if (hit == HoverBtn::None) return false;
	if (hit == HoverBtn::Lock) {
		locked = !locked;
		syncClickThrough();   // 内部会刷新并同步穿透/长按检测
		toolOcr->repaintChrome();
	}
	else if (hit == HoverBtn::Edit) {
		setEditing(true);
	}
	else if (hit == HoverBtn::Close) {
		close();
	}
	return true;
}

void WinPin::raiseOcrPanel()
{
	if (!toolOcr || !toolOcr->hwnd || thumbnail) return;
	SetWindowPos(toolOcr->hwnd, HWND_TOPMOST, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	// HWND_TOPMOST 只保证"在置顶组里"，两个都是 topmost 时不会改变相对顺序：
	// 贴图可能仍压在浮层上，表现为识别完看不到高亮、鼠标拖选也点不到。
	// 这里把贴图显式放到浮层**下面**（hWndInsertAfter = 浮层，即贴图排在它之后）。
	if (hwnd && hwnd != toolOcr->hwnd) {
		SetWindowPos(hwnd, toolOcr->hwnd, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
}

void WinPin::paintHoverBtn(ID2D1DeviceContext* ctx, const D2D1_RECT_F& r, IDWriteTextLayout* icon,
	uint32_t iconColor, bool hovered, bool solid)
{
	if (!hoverBtnBg || !hoverIconBrush) return;
	// solid：穿透态用不透明底 —— 贴图本身是半透明的，按钮不能再跟着一起变淡
	hoverBtnBg->SetColor(solid ? D2D1::ColorF(0, 0, 0, 0.88f)
		: D2D1::ColorF(0, 0, 0, hovered ? 0.6f : 0.45f));
	const float cx = (r.left + r.right) * 0.5f;
	const float cy = (r.top + r.bottom) * 0.5f;
	const float rad = (r.right - r.left) * 0.5f;
	ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), hoverBtnBg.Get());
	if (icon) {
		hoverIconBrush->SetColor(Ling::Color(iconColor).getD2DColor());
		ctx->DrawTextLayout({ r.left, r.top }, icon, hoverIconBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
	}
}

void WinPin::paintHoverChrome(ID2D1DeviceContext* ctx)
{
	if (editing) return;
	// 小尺寸贴图不画悬停控件（锁/编辑/关闭）：三个圆圈会把小图整块盖住
	if (hidesHoverChrome()) return;
	// 穿透态也是"悬停才出现"：光标不在锁定按钮上就不画。
	// 穿透时收不到鼠标消息，这个 hoverChromeVisible 由 pollLockHold 轮询维护。
	const bool through = pinClickThrough();
	if (!hoverChromeVisible) return;
	paintHoverBtn(ctx, lockBtnRect(), locked ? iconLock.Get() : iconUnlock.Get(),
		locked ? Icon::ColorActive : 0xFFFFFFFFu, hoverBtn == HoverBtn::Lock, through);
	if (!locked && !hidesEditClose()) {
		if (!headless_) paintHoverBtn(ctx, editBtnRect(), iconEdit.Get(), 0xFFFFFFFFu, hoverBtn == HoverBtn::Edit);
		paintHoverBtn(ctx, closeBtnRect(), iconClose.Get(), Icon::ColorCancel, hoverBtn == HoverBtn::Close);
	}
	// 穿透态下"长按解锁"的绿色进度环：画在按钮**内圈**，不往外扩
	if (through && lockHoldProgress_ > 0.f && hoverIconBrush) {
		const auto r = lockBtnRect();
		const float cx = (r.left + r.right) * 0.5f;
		const float cy = (r.top + r.bottom) * 0.5f;
		const float rad = (r.right - r.left) * 0.5f - 3.f * dpi;
		const float width = 2.5f * dpi;
		// 抗锯齿按图元算（和工具栏的圆角气泡一致），否则小半径圆环边缘会发毛
		const auto oldAA = ctx->GetAntialiasMode();
		ctx->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
		// 底圈：一整条 DrawEllipse，单图元、边缘干净
		hoverIconBrush->SetColor(D2D1::ColorF(0, 0, 0, 0.35f));
		ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), hoverIconBrush.Get(), width);
		// 进度弧：画成一条真正的圆弧几何。分段 DrawLine 在小半径上会有接缝/锯齿
		auto* factory = Ling::D2D::get()->d2dFactory.Get();
		if (factory) {
			Microsoft::WRL::ComPtr<ID2D1PathGeometry> arc;
			Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
			if (SUCCEEDED(factory->CreatePathGeometry(arc.GetAddressOf()))
				&& SUCCEEDED(arc->Open(sink.GetAddressOf()))) {
				const float from = -3.14159265f * 0.5f;
				const float sweep = 2.f * 3.14159265f * (std::min)(0.999f, lockHoldProgress_);
				const D2D1_POINT_2F p0{ cx + std::cos(from) * rad, cy + std::sin(from) * rad };
				const D2D1_POINT_2F p1{ cx + std::cos(from + sweep) * rad, cy + std::sin(from + sweep) * rad };
				sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
				D2D1_ARC_SEGMENT seg{};
				seg.point = p1;
				seg.size = D2D1::SizeF(rad, rad);
				seg.rotationAngle = 0.f;
				seg.sweepDirection = D2D1_SWEEP_DIRECTION_CLOCKWISE;
				seg.arcSize = sweep > 3.14159265f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;
				sink->AddArc(seg);
				sink->EndFigure(D2D1_FIGURE_END_OPEN);
				sink->Close();
				hoverIconBrush->SetColor(Ling::Color(Icon::ColorActive).getD2DColor());
				ctx->DrawGeometry(arc.Get(), hoverIconBrush.Get(), width);
			}
		}
		ctx->SetAntialiasMode(oldAA);
	}
}

void WinPin::layout()
{
	Ling::WinBase::layout();
	if (!screenImg || !canvas) return;
	auto ctx = canvas->startPaint();
	if (!ctx) return;
	ctx->Clear(0);
	auto sz = screenImg->GetSize();
	if (sz.width == 0 || sz.height == 0) { canvas->finishPaint(); return; }

	// 颜色可能刚在「软件外观」里改过：每次重绘都同步一次画刷，
	// 不依赖建窗时的值（改色后 refreshBorderAppearance 会主动触发这里的重绘）。
	if (borderBrush)
		borderBrush->SetColor(Ling::Color(Setting::get()->getPinBorderColor()).getD2DColor());
	const int bw = Setting::get()->getPinBorderWidth();
	// 粗细 0 = 不画边框（连圆角裁剪也不做，否则会切出圆角但看不到边框）
	const bool drawBorder = borderVisible && bw > 0;
	const float sw = (bw > 0 ? (float)bw : 0.f) * dpi;
	const float hw = sw * 0.5f;

	// 取景映射只有 annotToClientPt() 一份（内部走 cropSourceRect）：
	// 底图、标注、命中检测、文字插入符全部用同一个变换。
	const D2D1::Matrix3x2F contentXform = annotToClientMatrix();
	// 截图圆角/阴影是烘焙在位图里的；贴图描边要贴着真实内容走的：
	//   内容矩形由宿主统一提供（导出方回传实际值），半径乘同一个取景倍率；
	//   以前按窗口外沿 + 设置项另画一圈，会把阴影留白也框进去、圆角也对不上原图。
	const D2D1_RECT_F contentAnnot = annotContentRect();
	const D2D1_RECT_F contentClient = contentClientFrame();
	const float contentScale = sz.width > 0.f ? w / sz.width : 1.f;
	const bool hasBakedFrame = zoomMode == ZoomMode::Direct && !thumbnail
		&& contentAnnot.right > contentAnnot.left && contentAnnot.bottom > contentAnnot.top
		&& (contentAnnot.left > 0.5f || contentAnnot.top > 0.5f
			|| contentAnnot.right < sz.width - 0.5f || contentAnnot.bottom < sz.height - 0.5f
			|| contentCornerRadius_ > 0.5f);
	const bool bakedRounded = hasBakedFrame && contentCornerRadius_ > 0.5f;
	// 贴图边框圆角是独立的外观设置；截图的烘焙圆角只有比它更大时才覆盖描边圆角。
	// 两边都换算到当前客户区物理像素再比较：设置值 * 贴图所在屏 DPI，
	// 截图值 * 当前贴图缩放倍率（原圆角半径随贴图同比缩放）。
	const float settingRad = (float)Setting::get()->getPinBorderRadius() * dpi;
	const float screenshotRad = bakedRounded ? contentCornerRadius_ * contentScale : 0.f;
	const float borderRad = bakedRounded ? std::max(settingRad, screenshotRad) : settingRad;

	// 画面层不透明度（最外层）：淡「底图 + 标注 + 边框」三者；
	// 悬停按钮 / 缩放提示留在图层外（不变淡）。
	const float op = effectiveOpacity();
	const bool useLayer = op < 0.999f;
	if (useLayer) {
		if (!opacityLayer) ctx->CreateLayer(nullptr, opacityLayer.GetAddressOf());
		D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters();
		lp.contentBounds = D2D1::InfiniteRect();
		lp.opacity = op;
		ctx->PushLayer(lp, opacityLayer.Get());
	}

	// 圆角裁剪：边框开启且圆角 > 0 时，把画面裁进与边框外缘一致的圆角形状。
	// 裁剪层在「单位变换」下推入 —— 蒙版按窗口坐标（不受随后的取景/缩放变换影响），
	// 再把取景变换设回去、在层内绘制，于是画面四角随边框一起变圆而不是方角。
	// 已烘焙圆角/阴影的底图自带真实 Alpha 轮廓，不能再按设置项半径裁窗口（会把阴影裁掉）。
	const bool clipRound = drawBorder && !hasBakedFrame && borderRad > 0.f;
	if (clipRound) {
		ctx->SetTransform(D2D1::Matrix3x2F::Identity());
		if (!clipLayer) ctx->CreateLayer(nullptr, clipLayer.GetAddressOf());
		const float outerRad = borderRad + hw;   // 描边以中线为基准，外缘圆角 = 圆角 + 半线宽
		if (!clipGeo || clipGeoW != w || clipGeoH != h || clipGeoRad != outerRad) {
			clipGeo = nullptr;   // ID2D1RoundedRectangleGeometry 无法原地改，尺寸/圆角变了就重建
			Ling::D2D::get()->d2dFactory->CreateRoundedRectangleGeometry(
				D2D1::RoundedRect(D2D1::RectF(0, 0, w, h), outerRad, outerRad), clipGeo.GetAddressOf());
			clipGeoW = w; clipGeoH = h; clipGeoRad = outerRad;
		}
		D2D1_LAYER_PARAMETERS clp = D2D1::LayerParameters();
		clp.contentBounds = D2D1::InfiniteRect();
		clp.geometricMask = clipGeo.Get();
		clp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
		ctx->PushLayer(clp, clipLayer.Get());
	}

	ctx->SetTransform(contentXform);
	D2D1_RECT_F destRect = D2D1::RectF(0, 0, sz.width, sz.height);
	ctx->DrawBitmap(screenImg.Get(), destRect);
	// 标注只画在真实内容区内。贴图窗口为了悬停投影带了一圈透明边，标注/控点
	// 若按整窗绘制就会溢到留白里；这里在单位变换下把裁剪层包在 paintShapes 外面：
	//   · 圆角内容按真实圆角裁；
	//   · 直角内容用轴对齐裁剪（不额外创建图层）；
	//   · 裁剪层在边框和悬停按钮之前弹出，后面的绘制状态保持干净。
	bool shapeClipRound = false;
	bool shapeClipAxis = false;
	if (hasBakedFrame) {
		const float half = (std::min)(contentClient.right - contentClient.left,
			contentClient.bottom - contentClient.top) * 0.5f;
		const float rad = std::clamp(screenshotRad, 0.f, half);
		ctx->SetTransform(D2D1::Matrix3x2F::Identity());
		if (rad > 0.5f) {
			if (!shapeClipLayer) ctx->CreateLayer(nullptr, shapeClipLayer.GetAddressOf());
			const bool geoChanged = !shapeClipGeo
				|| shapeClipGeoRect_.left != contentClient.left || shapeClipGeoRect_.top != contentClient.top
				|| shapeClipGeoRect_.right != contentClient.right || shapeClipGeoRect_.bottom != contentClient.bottom
				|| shapeClipGeoRad != rad;
			if (geoChanged) {
				shapeClipGeo = nullptr;
				Ling::D2D::get()->d2dFactory->CreateRoundedRectangleGeometry(
					D2D1::RoundedRect(contentClient, rad, rad), shapeClipGeo.GetAddressOf());
				shapeClipGeoRect_ = contentClient;
				shapeClipGeoRad = rad;
			}
			if (shapeClipLayer && shapeClipGeo) {
				D2D1_LAYER_PARAMETERS slp = D2D1::LayerParameters();
				slp.contentBounds = D2D1::InfiniteRect();
				slp.geometricMask = shapeClipGeo.Get();
				slp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
				ctx->PushLayer(slp, shapeClipLayer.Get());
				shapeClipRound = true;
			}
		}
		if (!shapeClipRound) {
			ctx->PushAxisAlignedClip(contentClient, D2D1_ANTIALIAS_MODE_ALIASED);
			shapeClipAxis = true;
		}
		ctx->SetTransform(contentXform);
	}
	paintShapes(ctx);
	if (shapeClipRound) ctx->PopLayer();
	if (shapeClipAxis) ctx->PopAxisAlignedClip();
	if (sizePreviewHold || GetTickCount64() < sizePreviewPulseUntil)
		paintSizePreview(ctx);
	if (clipRound) ctx->PopLayer();

	// 边框：不参与圆角裁剪（画在圆角形状的外缘），但在透明度层内 → 随画面一起变淡。
	ctx->SetTransform(D2D1::Matrix3x2F::Identity());
	if (drawBorder) {
		if (hasBakedFrame) {
			// 描边画在真实内容的边缘内：外缘圆角 = 本次采用的 borderRad，
			// 所以中线半径要减去半线宽；截图圆角覆盖时外缘贴住原图圆角。
			const float drawRad = borderRad > 0.f ? std::max(0.f, borderRad - hw) : 0.f;
			ctx->DrawRoundedRectangle(D2D1::RoundedRect(
				D2D1::RectF(contentClient.left + hw, contentClient.top + hw,
					contentClient.right - hw, contentClient.bottom - hw), drawRad, drawRad),
				borderBrush.Get(), sw);
		}
		else {
			ctx->DrawRoundedRectangle(
				D2D1::RoundedRect(D2D1::RectF(hw, hw, w - hw, h - hw), borderRad, borderRad),
				borderBrush.Get(), sw);
		}
	}
	if (useLayer) ctx->PopLayer();
	if (!editing && !thumbnail) paintScaleTip(ctx);
	// 识别浮层开着时，控件改由浮层镜像绘制（它压在贴图之上），这里不再重复画
	if (!thumbnail && !(toolOcr && toolOcr->hwnd)) paintHoverChrome(ctx);
	canvas->finishPaint();
}

D2D1_POINT_2F WinPin::annotToClientPt(float ax, float ay) const
{
	float f = 1.f;
	const D2D1_RECT_F src = cropSourceRect(f);
	return D2D1::Point2F((ax - src.left) * f, (ay - src.top) * f);
}

D2D1_POINT_2F WinPin::clientToAnnotPt(float cx, float cy) const
{
	float f = 1.f;
	const D2D1_RECT_F src = cropSourceRect(f);
	if (f < 1e-6f) f = 1.f;
	return D2D1::Point2F(cx / f + src.left, cy / f + src.top);
}

D2D1_RECT_F WinPin::cropSourceRect(float& f) const
{
	auto sz = getImgSize();
	const float imgW = (float)sz.width, imgH = (float)sz.height;
	if (imgW <= 0 || imgH <= 0 || w <= 0 || h <= 0) { f = 1.f; return D2D1::RectF(0, 0, imgW, imgH); }
	if (zoomMode == ZoomMode::Direct && !thumbnail) {
		f = w / imgW;
		return D2D1::RectF(0, 0, imgW, imgH);
	}
	const float sW = w / imgW, sH = h / imgH;
	const float zoom = thumbnail ? 1.f : std::max(1.f, cropScale);
	const float cover = std::max(sW, sH) * zoom;
	const float srcW = std::max(1.f, std::floor(w / cover));
	const float srcH = std::max(1.f, std::floor(h / cover));
	const bool useCenter = !thumbnail && cropCenterX >= 0 && cropCenterY >= 0;
	const float cx = useCenter ? cropCenterX : imgW * 0.5f;
	const float cy = useCenter ? cropCenterY : imgH * 0.5f;
	const float sx = std::clamp(cx - srcW * 0.5f, 0.f, std::max(0.f, imgW - srcW));
	const float sy = std::clamp(cy - srcH * 0.5f, 0.f, std::max(0.f, imgH - srcH));
	f = w / srcW;
	return D2D1::RectF(sx, sy, sx + srcW, sy + srcH);
}

float WinPin::effectiveOpacity() const
{
	// 悬停显示原图（未编辑时按 100%），移开恢复设定值。
	// 拖动（挪贴图）时同样按 100% 画：拖着的时候就是要看清它落在哪，不用保持半透明。
	// 编辑态按设定值绘制 —— 否则编辑工具栏里的「透明度」滑条拖了没反应。
	// 锁定态没有可交互的悬停控件（只剩解锁按钮），不需要"悬停看原图"这层临时提亮，
	// 否则锁成半透明当描摹底图时，鼠标一放上去就变实，反而没法用。
	// 滚轮调过透明度后（opacityWheelShown，鼠标移出即失效）同样按设定值绘制，
	// 否则刚调好的透明度会被"悬停显示原图"立刻盖掉，看不见调了多少。
	if (!locked && !editing && (isMouseIn || annotMouseDown) && !opacityWheelShown) return 1.f;
	return std::clamp(opacityPercent, 5, 100) / 100.f;
}

void WinPin::onMinMaxInfo(MINMAXINFO* mmi)
{
	auto [x, y, w, h] = App::get()->getScreenArea();
	mmi->ptMaxPosition.x = x;
	mmi->ptMaxPosition.y = y;
	mmi->ptMaxSize.x = w;
	mmi->ptMaxSize.y = h;
	mmi->ptMinTrackSize.x = 1;
	mmi->ptMinTrackSize.y = 1;
	mmi->ptMaxTrackSize.x = 20000;
	mmi->ptMaxTrackSize.y = 20000;
}

void WinPin::onDown(POINT pos, BOOL isRight)
{
	// 另存为对话框关闭后的一小段内吞掉鼠标按下：取消点击可能被系统回放到贴图上
	if (GetTickCount64() < suppressMouseUntil) return;
	// 用户已经动手了：结束「重复贴图」抖动并回到底座位置，别和拖动抢窗口坐标
	PinShake::cancel(shakeState, hwnd);
	// 识别浮层开着时，任何一次点击（可能把本窗抬到最前）之后都要把它抬回来
	raiseOcrPanel();
	const auto hit = hitHoverBtn(pos);
	if (hit != HoverBtn::None) {
		if (hit == HoverBtn::Lock) {
			locked = !locked;
			// 锁定 + 半透明 → 进入穿透；这时解锁改成长按（见 pollLockHold）
			syncClickThrough();   // 内部会刷新
		}
		else if (hit == HoverBtn::Edit) {
			setEditing(true);
		}
		else if (hit == HoverBtn::Close) {
			close();
		}
		return;
	}
	if (locked) return;
	// 手写笔笔尾橡皮：在贴图上直接进入编辑并擦除；抬笔后留在编辑态
	if (!editing && penEraserDown()) {
		setEditing(true);
	}
	if (!editing) {
		// 非编辑：右键弹菜单（菜单已开时收起）
		if (isRight) {
			if (PinMenu::isOpen()) { PinMenu::closeMenu(); return; }
			POINT screenPt = pos;
			ClientToScreen(hwnd, &screenPt);
			showContextMenu(screenPt);
			return;
		}
		// 识别结果开着：文字区域归文字（编辑/拖选），只有空白区域才拖窗、双击缩略图
		if (!thumbnail && toolOcr && toolOcr->hwnd && toolOcr->hitText(pos)) return;
		// 双击：按设置 → 缩略图 / 关闭
		POINT screenPos = pos;
		ClientToScreen(hwnd, &screenPos);
		const auto now = GetTickCount64();
		const bool dbl = (now - annotLastDownTime <= GetDoubleClickTime())
			&& std::abs(screenPos.x - annotLastDownPos.x) <= GetSystemMetrics(SM_CXDOUBLECLK)
			&& std::abs(screenPos.y - annotLastDownPos.y) <= GetSystemMetrics(SM_CYDOUBLECLK);
		annotLastDownTime = now;
		annotLastDownPos = screenPos;
		if (dbl) {
			const auto action = static_cast<Setting::PinDoubleClickAction>(
				Setting::get()->getPinDoubleClickAction());
			switch (action) {
			case Setting::PinDoubleClickAction::Close:
				close();
				break;
			case Setting::PinDoubleClickAction::Destroy:
				destroyPin();
				break;
			case Setting::PinDoubleClickAction::CopyAndClose:
				// 先复制（整张贴图，含标注）再关闭；与回车「复制并关闭」一致
				copyToClipboard();
				close();
				break;
			case Setting::PinDoubleClickAction::ToggleThumbnail:
			default:
				if (thumbnail) exitThumbnail();
				else enterThumbnail(pos);
				break;
			}
			return;
		}
		// 拖边缩放（缩略图态禁用）优先于点选拖窗
		const int edges = thumbnail ? 0 : hitResizeEdges(pos);
		if (edges) {
			edgeResize = edges;
			GetCursorPos(&edgeStartGlobal);
			edgeStartX = x; edgeStartY = y;
			edgeStartW = (int)std::lround(w); edgeStartH = (int)std::lround(h);
			edgeStartScale = scale;
			SetCapture(hwnd);
			return;
		}
		annotPressPos = pos;
		hasDragged = false;
		annotMouseDown = true;
		// 50×50 缩略图时鼠标一下就会移出窗口；不捕获就收不到后续 mousemove，
		// 贴图会停在原地。捕获后即使移出客户区也能继续按屏幕位移移动。
		SetCapture(hwnd);
		return;
	}
	annotDown(pos, isRight);
}

void WinPin::onMove(POINT pos)
{
	updateHoverEsc();
	// 无边框贴图的投影是悬停装饰：WinBase 已先更新 isMouseIn，这里即时切换底图。
	applyPinShadowAppearance();
	// 鼠标移出贴图（mouseLeave 以 INT_MAX 回调进来）：结束这次的"滚轮调透明度"会话，
	// 下次重新悬停仍按常规显示原图（见 effectiveOpacity）。
	if (!isMouseIn) {
		opacityWheelShown = false;
		opacityWheelRemainder_ = 0.f;
	}
	// 兜底：鼠标已松开却未收到 up（系统对话框 / 捕获丢失）时，避免贴图继续跟随鼠标
	const bool lbtnDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
	if ((annotMouseDown || edgeResize) && pos.x != INT_MAX && !lbtnDown) {
		annotMouseDown = false;
		hasDragged = false;
		edgeResize = 0;
		if (GetCapture() == hwnd) ReleaseCapture();
	}
	if (pos.x == INT_MAX) {
		// 识别浮层开着：悬停态由浮层的轮询统一维护（光标移到浮层上会先收到这里的 MOUSELEAVE）
		if (toolOcr && toolOcr->hwnd && !thumbnail) return;
		if (hoverBtn != HoverBtn::None || hoverChromeVisible) {
			this->hideHoverChrome();
		}
		else {
			refresh();   // 悬停原图 → 移开恢复设定不透明度
		}
		if (editing) annotMove(pos);
		return;
	}
	if (edgeResize) {
		POINT cur{};
		GetCursorPos(&cur);
		const int dx = cur.x - edgeStartGlobal.x;
		const int dy = cur.y - edgeStartGlobal.y;
		float newW = (float)edgeStartW, newH = (float)edgeStartH;
		if (edgeResize & 1) newW -= dx;   // left
		if (edgeResize & 4) newW += dx;   // right
		if (edgeResize & 2) newH -= dy;   // top
		if (edgeResize & 8) newH += dy;   // bottom
		const bool horiz = (edgeResize & (1 | 4)) != 0;
		const float ratio = horiz ? newW / std::max(1.f, (float)edgeStartW)
								  : newH / std::max(1.f, (float)edgeStartH);
		// 锚点 = 对边/对角（拖动边之外的那一侧固定）。热区属于真实内容，
		// 所以固定的是内容对边，而不是包含阴影的外窗边。
		const auto frame = contentClientFrame();
		POINT anchor{ (edgeResize & 1) ? (LONG)std::lround(frame.right) : (LONG)std::lround(frame.left),
					  (edgeResize & 2) ? (LONG)std::lround(frame.bottom) : (LONG)std::lround(frame.top) };
		applyScale(edgeStartScale * ratio, anchor);
		return;
	}
	if (!editing) {
		// 正在拖动贴图：先把悬停控件（锁 / 编辑 / 关闭）收起来，拖的时候画面干净、也不会误触；
		// 拖动期间不再更新悬停态，松手后由 onUp 按光标位置恢复
		if (annotMouseDown && !locked) {
			if (!hasDragged) {
				hasDragged = true;
				this->hideHoverChrome();
			}
			setPosition(x + pos.x - annotPressPos.x, y + pos.y - annotPressPos.y);
			return;
		}
		this->syncHoverChrome(pos);
		return;
	}
	annotMove(pos);
}

void WinPin::onUp(POINT pos, BOOL isRight)
{
	if (edgeResize) {
		edgeResize = 0;
		ReleaseCapture();
		persistPinPosition();
		return;
	}
	if (!editing) {
		const bool wasDragging = hasDragged;
		annotMouseDown = false;
		hasDragged = false;
		if (GetCapture() == hwnd) ReleaseCapture();
		// 拖动期间控件是收起的：松手后按当前光标位置重新决定显隐，不用等下一次移动
		if (wasDragging && pos.x != INT_MAX && pos.y != INT_MAX) this->syncHoverChrome(pos);
		if (wasDragging) persistPinPosition();
		return;
	}
	annotUp(pos, isRight);
}

bool WinPin::annotRightClick()
{
	if (locked) return true;
	if (!editing) {
		setEditing(true);
		return true;
	}
	// 右键 = 逐层退出，不是「收起 / 展开工具栏」：
	// 先取消选中的标注，再取消当前标注工具，最后退出编辑回到贴图层（标注保留）。
	if (hasAnyAnnotSelection()) {
		clearAnnotSelectionPublic();
		refresh();
		return true;
	}
	if (!getCurToolId().empty()) {
		// false：退出编辑时视口滤镜（水印 / 包浆）留在画面上，与 finishEditing 的处理一致
		if (toolCap) toolCap->cancelSelect(false);
		refresh();
		return true;
	}
	finishEditing(true);
	return true;
}

bool WinPin::annotDoubleClick()
{
	// 双击在非编辑态由 onDown 处理（缩略图 / 关闭）；编辑态双击留给标注（文字重编辑等）。
	return true;
}

bool WinPin::annotEmptyToolDrag(POINT pos)
{
	if (locked) return true;
	if (toolCap) toolCap->hide();
	setPosition(x + pos.x - annotPressPos.x, y + pos.y - annotPressPos.y);
	return true;
}

void WinPin::annotAfterEmptyToolUp()
{
	if (!editing) return;
	layoutTools();
	if (toolCap) toolCap->show();
}

void WinPin::onTimerCB(UINT id)
{
	if (id == kEscHoverTimerId) {
		updateHoverEsc();
		return;
	}
	if (id == PinShake::kTimerId) {
		PinShake::tick(shakeState, hwnd);
		return;
	}
	if (id == 101) {
		killTimer(101);
		scaleTip = nullptr;
		refresh();
		return;
	}
	if (id == 102) {
		// 缩放停手：按新尺寸把识别结果重新对齐一次再显示回来。
		// 顺序不能反：必须先 sync（改尺寸 + 重建叠加层），再 repaint 让它真的画出来，最后 show。
		killTimer(102);
		if (!toolOcr || !toolOcr->hwnd) { ocrHiddenByZoom = false; return; }
		ocrHiddenByZoom = false;
		if (thumbnail) return;   // 缩略图态不显示识别结果（菜单项也置灰）
		refreshOcrPanel();
		toolOcr->repaint();
		toolOcr->show();
		return;
	}
	if (id == kPinAnimTimerId) {
		if (!hasPinAnimation() || pinAnimPaused || editing || thumbnail) return;
		const size_t next = (pinAnimFrame + 1) % pinAnimation->frames.size();
		applyPinAnimationFrame(next);
		setTimer(pinAnimation->frames[next].delayMs, kPinAnimTimerId);
		return;
	}
	if (id == kLockHoldTimerId) {
		pollLockHold();
		return;
	}
	annotTimer(id);
}

bool WinPin::sizePreviewOrigin(float& cx, float& cy, float& halfSpan) const
{
	auto imgSize = getImgSize();
	if (imgSize.width == 0 || imgSize.height == 0) return false;
	cx = imgSize.width * 0.5f;
	cy = imgSize.height * 0.5f;
	halfSpan = std::min(80.f, std::max(40.f, imgSize.width * 0.14f));
	return true;
}

void WinPin::forwardKey(UINT key)
{
	// 工具栏 / 属性栏转发过来的键可能已被输入法换成 VK_PROCESSKEY，就地还原（见 ImeKeys.h）
	onKey(realKeyFromIme(GetFocus(), key));
}

void WinPin::onKey(UINT key)
{
	// 另存为对话框刚关闭：取消 / 确认用的 Esc、回车会漏到贴图上，这一小段直接吞掉
	if ((key == VK_ESCAPE || key == VK_RETURN) && GetTickCount64() < suppressKeysUntil) return;
	if (editingText) {
		annotKey(key);
		return;
	}
	if (editing) annotKey(key);
	// 选中标注后：方向键微调位置（客户区像素换算成标注坐标，Shift 加速）
	if (key == VK_UP || key == VK_DOWN || key == VK_LEFT || key == VK_RIGHT) {
		const int step = (GetKeyState(VK_SHIFT) & 0x8000) ? 10 : 1;
		// 客户区像素 → 标注坐标：用唯一映射的单位向量，别直接除 scale（取景倍率可能不同）。
		const D2D1_POINT_2F unit0 = annotToClientPt(0.f, 0.f);
		const D2D1_POINT_2F unit1 = annotToClientPt(1.f, 0.f);
		const float unitPx = unit1.x - unit0.x;
		const float d = static_cast<float>(step) / (unitPx > 0.001f ? unitPx : 1.f);
		const float dx = (key == VK_LEFT) ? -d : (key == VK_RIGHT) ? d : 0.f;
		const float dy = (key == VK_UP) ? -d : (key == VK_DOWN) ? d : 0.f;
		if (nudgeSelectedAnnot(dx, dy)) return;
	}
	bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
	// 识别结果浮层开着且鼠标在贴图上：Ctrl+C 复制识别文字（拖选过只复制选区，没拖选复制整段）。
	// 鼠标不在贴图上时一律不拦 Ctrl+C，留给系统/其他程序。
	const bool ocrOpen = toolOcr && toolOcr->hwnd && !thumbnail;
	auto cursorInPin = [this]() {
		POINT pt{};
		GetCursorPos(&pt);
		const int r = x + (int)std::lround(w), b = y + (int)std::lround(h);
		return pt.x >= x && pt.x < r && pt.y >= y && pt.y < b;
		};
	if (ctrl && key == 'C') {
		if (ocrOpen) {
			if (cursorInPin()) toolOcr->copyText();
			return;
		}
		// 选中了标注：复制标注本身（应用内缓冲，不进剪贴板历史）；没选中才是复制整张贴图
		if (copySelectedShapes()) return;
		copyToClipboard();
	}
	else if (ctrl && key == 'V') {
		// 粘贴标注：缓冲里有东西才吃掉这个键
		if (pasteShapes()) return;
	}
	else if (ctrl && key == 'S') {
		saveToFile();
	}
	else if (key == VK_RETURN) {
		if (editing) finishEditing(true);
		else if (!ocrOpen) { copyToClipboard(); close(); }
	}
	else if (key == VK_ESCAPE) {
		if (editing) finishEditing(false);
		else if (cursorOverPin() && isPinForeground()) close();
	}
}

void WinPin::copyToClipboard()
{
	std::vector<BYTE> pixels;
	D2D1_SIZE_U size{};
	if (!getAnnotPixels(pixels, size)) return;
	// getAnnotPixels 交出来的是 D2D 预乘 BGRA；透明圆角/投影的 24bpp CF_DIB 必须按预乘公式铺白底。
	Util::saveToClipboard((int)size.width, (int)size.height, pixels.data(), false, true);
	// 复制不再关闭贴图（用户确认）
}

// 右键「导入图片编辑」：底图导出成临时 PNG，贴图上的标注克隆成矢量对象一起交给编辑器。
// 编辑器的入口只认文件路径，所以底图需要一个落盘文件；文件留在 %TEMP%。
void WinPin::importToImageEditor()
{
	// 缩略图态只是显示用的缩略尺寸；导入的应该是完整贴图
	if (thumbnail) exitThumbnail();
	// 正在编辑：先把这一轮标注确认下来，保证导入的是屏幕上看到的内容
	if (editing) finishEditing(true);

	// 贴图上的矢量标注：全部克隆一份交给图片编辑器继续编辑
	std::vector<std::unique_ptr<ShapeBase>> shapes;
	if (history) shapes = cloneShapesForHost(nullptr, history->shapes);
	// 底图连同已烘焙的圆角/阴影整张交给编辑器；真实内容矩形另传，用于水印等内容裁剪。
	const D2D1_RECT_F content = annotContentRect();
	if (content.right - content.left < 1.f || content.bottom - content.top < 1.f) return;

	std::vector<BYTE> pixels;
	D2D1_SIZE_U size{};
	// 标注以矢量搬过去，底图不能再把标注画进去，否则编辑器里会叠两层
	if (!getAnnotPixels(pixels, size, nullptr, false)) return;
	if (size.width == 0 || size.height == 0) return;

	wchar_t tempDir[MAX_PATH]{};
	if (GetTempPathW(MAX_PATH, tempDir) == 0) return;
	const std::wstring path = std::wstring(tempDir)
		+ wfmt(L"SnowAir-pin-edit-%lu-%llu.png", GetCurrentProcessId(), GetTickCount64());
	if (!Util::saveToFile(path, (int)size.width, (int)size.height, pixels.data())) return;

	WinImageEdit::init();
	auto* editor = WinImageEdit::get();
	if (!editor) return;
	editor->importImageWithShapes(path, std::move(shapes), (int)size.width, (int)size.height,
		&content, annotContentCornerRadius());
}

void WinPin::saveToFile()
{	auto foregroundBeforeDialog = GetForegroundWindow();
	// 保存前后把窗口摆回原处：系统对话框可能带来 DPI / 焦点变化，避免贴图"移位"
	const RECT before{ x, y, x + (LONG)std::lround(w), y + (LONG)std::lround(h) };
	// 「保存格式」决定对话框里默认选中的类型；文件名默认给「手动保存文件名格式」的末段；起始目录固定「桌面」
	const std::wstring saveExt = Util::extensionFromSaveFormat(Setting::get()->getSaveFormat());
	std::wstring defName = Util::previewFileName(
		Setting::get()->getManualSaveFormat(), Setting::defaultManualSaveFormat(), L"");
	if (auto slash = defName.find_last_of(L'/'); slash != std::wstring::npos) defName = defName.substr(slash + 1);
	suppressKeysUntil = GetTickCount64() + 600;
	// 系统对话框会抢走鼠标捕获：先把拖拽 / 缩放状态复位，避免关闭后贴图跟着鼠标跑
	annotMouseDown = false;
	hasDragged = false;
	edgeResize = 0;
	if (GetCapture() == hwnd) ReleaseCapture();
	auto path = Util::getImageSaveFilePath(hwnd, saveExt, defName, Util::desktopDir().wstring());
	// 取消对话框的 Esc 有时会随后落到贴图上：收尾这一小段吞掉 Esc / 回车与鼠标按下
	suppressKeysUntil = GetTickCount64() + 400;
	suppressMouseUntil = GetTickCount64() + 300;
	if (path.empty()) {
		restoreWindowState(foregroundBeforeDialog, before);
		return;
	}
	std::vector<BYTE> pixels;
	D2D1_SIZE_U size{};
	if (!getAnnotPixels(pixels, size)) {
		restoreWindowState(foregroundBeforeDialog, before);
		return;
	}
	// 贴图可能带透明区域，而 JPEG / BMP 没有可靠的 alpha：不铺底的话透明像素会编码成黑块。
	// 导出像素是预乘 BGRA，按白底合成就是 c + (255 - a)。
	std::wstring outExt = std::filesystem::path(path).extension().wstring();
	for (auto& c : outExt) c = (wchar_t)towlower(c);
	if (outExt == L".jpg" || outExt == L".jpeg" || outExt == L".bmp") {
		for (size_t i = 0; i + 3 < pixels.size(); i += 4) {
			const int add = 255 - (int)pixels[i + 3];
			for (int ch = 0; ch < 3; ++ch)
				pixels[i + ch] = (BYTE)std::min(255, (int)pixels[i + ch] + add);
			pixels[i + 3] = 255;
		}
	}
	Util::saveToFile(path, (int)size.width, (int)size.height, pixels.data());
	// 另存为不关闭贴图（与复制一致）：保存完把窗口状态与属性栏复位，留在原位
	restoreWindowState(foregroundBeforeDialog, before);
}

void WinPin::restoreWindowState(HWND foregroundBeforeDialog, const RECT& before)
{
	if (hwnd) {
		// 位置 / 尺寸总是摆回；z 序只在仍置顶时压到顶，避免手动取消置顶的贴图在另存为后又被抬上去。
		UINT flags = SWP_NOACTIVATE;
		if (!topMost) flags |= SWP_NOZORDER;
		SetWindowPos(hwnd, topMost ? HWND_TOPMOST : nullptr, before.left, before.top,
			before.right - before.left, before.bottom - before.top, flags);
	}
	bindToolChrome();
	if (editing) raiseToolChrome();
	if (foregroundBeforeDialog && foregroundBeforeDialog != hwnd && IsWindowVisible(foregroundBeforeDialog)) {
		SetForegroundWindow(foregroundBeforeDialog);
	}
}

BOOL WinPin::setCursor()
{
	if (thumbnail) {
		SetCursor(LoadCursor(nullptr, IDC_ARROW));
		return TRUE;
	}
	if (!editing) {
		if (hoverBtn != HoverBtn::None) SetCursor(LoadCursor(nullptr, IDC_HAND));
		else if (locked) SetCursor(LoadCursor(nullptr, IDC_ARROW));
		else {
			POINT pt{};
			GetCursorPos(&pt);
			ScreenToClient(hwnd, &pt);
			const int e = hitResizeEdges(pt);
			if (e) {
				const bool l = (e & 1) != 0, t = (e & 2) != 0, r = (e & 4) != 0, b = (e & 8) != 0;
				LPCTSTR id = ((l && t) || (r && b)) ? IDC_SIZENWSE
					: ((r && t) || (l && b)) ? IDC_SIZENESW
					: (l || r) ? IDC_SIZEWE : IDC_SIZENS;
				SetCursor(LoadCursor(nullptr, id));
			}
			else {
				SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
			}
		}
		return TRUE;
	}
	applyAnnotCursor();
	return TRUE;
}

void WinPin::applyEmptyToolCursor()
{
	// 没选工具时：图上还空着 → 按住能拖整张图（SizeAll）；**已经有标注 → 普通箭头**
	//（用户要的：有标注 + 没选工具 = 正常鼠标样式，十字只属于"选了工具"）
	bool any = false;
	if (history) {
		for (auto& s : history->shapes) {
			if (s && !s->isUndo) { any = true; break; }
		}
	}
	SetCursor(LoadCursor(nullptr, any ? IDC_ARROW : IDC_SIZEALL));
}

// ============================================================================
// 本次新增：右键菜单 / 缩略图 / 缩放 / 变换 / 外观 / 识别文字
// ============================================================================

int WinPin::hitResizeEdges(POINT pos) const
{
	if (thumbnail) return 0;
	const auto frame = contentClientFrame();
	if (!ptInRect(frame, pos)) return 0;
	const int m = (int)std::lround(7 * dpi);
	const int l = (int)std::lround(frame.left), t = (int)std::lround(frame.top);
	const int r = (int)std::lround(frame.right), b = (int)std::lround(frame.bottom);
	int e = 0;
	if (pos.x <= l + m) e |= 1;
	if (pos.y <= t + m) e |= 2;
	if (pos.x >= r - m) e |= 4;
	if (pos.y >= b - m) e |= 8;
	return e;
}

void WinPin::enterThumbnail(POINT cursorClientPos)
{
	if (thumbnail) return;
	if (editing) finishEditing(true);
	preThumbX = x; preThumbY = y;
	preThumbW = (int)std::lround(w); preThumbH = (int)std::lround(h);
	preThumbScale = scale;
	thumbnail = true;
	locked = false;
	hoverBtn = HoverBtn::None;
	hoverChromeVisible = false;

	const int thumb = std::max(16, (int)std::lround(50 * dpi));
	POINT g = cursorClientPos;
	ClientToScreen(hwnd, &g);
	auto [sx, sy, sw, sh] = App::get()->getScreenArea();
	int nx = g.x - thumb / 2, ny = g.y - thumb / 2;
	if (sw >= thumb) nx = std::clamp(nx, sx, sx + sw - thumb);
	if (sh >= thumb) ny = std::clamp(ny, sy, sy + sh - thumb);
	setSize((float)thumb / dpi, (float)thumb / dpi);
	setPosition(nx, ny);
	refresh();
	// 缩略图态不显示识别结果（50px 的窗口里叠加层没有意义，菜单里那一项也会置灰）。
	// 只隐藏、不销毁：退出缩略图后如果还勾着，原样恢复出来。
	killTimer(102);
	ocrHiddenByZoom = false;
	if (toolOcr && toolOcr->hwnd) toolOcr->hide();
	pausePinAnimation();
	syncClickThrough();   // 进缩略图会解锁：退出穿透态
}

void WinPin::exitThumbnail()
{
	if (!thumbnail) return;
	thumbnail = false;
	setSize((float)preThumbW / dpi, (float)preThumbH / dpi);
	setPosition(preThumbX, preThumbY);
	scale = preThumbScale;
	refresh();
	// 退出缩略图：还勾着"显示识别结果"就原样恢复（缩略图期间只是藏起来了）
	if (toolOcr && toolOcr->hwnd) {
		refreshOcrPanel();
		toolOcr->repaint();
		toolOcr->show();
	}
	resumePinAnimation();
}

void WinPin::applyTopMost(bool on)
{
	topMost = on;
	SetWindowPos(hwnd, on ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	refresh();
}

// 置顶守护把贴图抬回置顶带后，独立的置顶识别浮层会被压在下面。
// 必须等本次 WM_WINDOWPOSCHANGING 结束再抬，直接在其中 SetWindowPos 会被紧接着的置顶盖回去。
// 只把浮层句柄带进队列、不带 this：贴图可能在队列执行前已经关掉。
void WinPin::onTopMostReasserted()
{
	if (!toolOcr || !toolOcr->hwnd) return;
	const HWND ocr = toolOcr->hwnd;
	auto* lingApp = Ling::App::get();
	if (!lingApp) return;
	lingApp->dq.TryEnqueue([ocr]() {
		if (IsWindow(ocr))
			SetWindowPos(ocr, HWND_TOPMOST, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	});
}

void WinPin::setFocusMode(bool on)
{
	focusMode = on;
	for (auto& p : winPins) {
		if (!p || p.get() == this) continue;
		if (on) {
			if (IsWindowVisible(p->hwnd)) { p->hiddenByFocus = true; p->hide(); }
		}
		else if (p->hiddenByFocus) {
			p->hiddenByFocus = false; p->show();
		}
	}
	refresh();
}

void WinPin::setZoomMode(ZoomMode m)
{
	if (zoomMode == m) return;
	if (m == ZoomMode::Crop) pausePinAnimation();
	zoomMode = m;
	cropScale = 1.f;
	cropCenterX = -1.f; cropCenterY = -1.f;
	// 裁剪放大下没法把识别浮层映射到取景后的画面（整图坐标 ≠ 取景坐标），只能收起。
	if (m == ZoomMode::Crop && toolOcr) toolOcr.reset();
	if (m == ZoomMode::Direct) resumePinAnimation();
	refresh();
}

void WinPin::setOpacityPercent(int percent)
{
	percent = std::clamp(percent, 5, 100);
	if (opacityPercent == percent) return;
	opacityPercent = percent;
	// 不写进全局设置：不同贴图的不透明度互不影响，新贴图始终从 100% 开始
	// 跨过 100% 会进出"穿透态"：穿透时开长按检测，回到不透明就停掉。
	// syncClickThrough 末尾会刷新。
	syncClickThrough();
}

void WinPin::rotateImage90(bool clockwise) { applyImageTransform(clockwise ? 1 : -1, false); }
void WinPin::mirrorImage(bool horizontal) { applyImageTransform(0, horizontal, !horizontal); }

void WinPin::applyImageTransform(int quarterTurns, bool flipH, bool flipV)
{
	if (quarterTurns == 0 && !flipH && !flipV) return;
	stopPinAnimation();
	if (editing) finishEditing(true);
	std::vector<BYTE> px;
	D2D1_SIZE_U sz{};
	if (!getAnnotPixels(px, sz)) return;
	int W = (int)sz.width, H = (int)sz.height;
	if (W <= 0 || H <= 0) return;

	if (quarterTurns != 0) {
		const bool cw = quarterTurns > 0;
		const int nW = H, nH = W;
		std::vector<BYTE> out((size_t)nW * nH * 4);
		for (int y = 0; y < H; ++y) {
			for (int x = 0; x < W; ++x) {
				const int dx = cw ? (H - 1 - y) : y;
				const int dy = cw ? x : (W - 1 - x);
				memcpy(&out[((size_t)dy * nW + dx) * 4], &px[((size_t)y * W + x) * 4], 4);
			}
		}
		px.swap(out);
		W = nW; H = nH;
	}
	if (flipH) {
		ImageTransform::flipHorizontal(px, W, H);
	}
	if (flipV) {
		ImageTransform::flipVertical(px, W, H);
	}

	D2D1_BITMAP_PROPERTIES1 props{};
	props.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
	props.bitmapOptions = D2D1_BITMAP_OPTIONS_NONE;
	props.dpiX = 96.0f; props.dpiY = 96.0f;
	Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
	Ling::D2D::get()->deviceContext->CreateBitmap(D2D1::SizeU(W, H), px.data(), W * 4, &props, bmp.GetAddressOf());
	if (!bmp) return;
	// 旋转/镜像把当前选定外观烘焙进新底图；原始方向的备份不再可安全换回。
	pinShadowSource_.clear();
	pinRestImg_.Reset();
	pinShadowImg_.Reset();
	pinShadowImgRadius_ = -1.f;
	pinHoverShadowVisible_ = false;
	showingRebuiltShadow_ = false;
	screenImg = bmp;
	syncContentRect(px.data(), W, H);
	// 底图已经旋/翻过了：指纹跟着新像素走，之后贴原图（未旋转的）不会被误判成重复
	contentHash = hashPixels(W, H, px.data(), px.size());
	clearAllShapes();   // 标注已烘焙进底图，清掉矢量层

	// 保持中心，按原比例重排窗口
	const int cx = x + (int)std::lround(w * 0.5f), cy = y + (int)std::lround(h * 0.5f);
	const int nWinW = std::max(1, (int)std::lround(W * scale));
	const int nWinH = std::max(1, (int)std::lround(H * scale));
	x = cx - nWinW / 2; y = cy - nWinH / 2;
	w = (float)nWinW; h = (float)nWinH;
	SetWindowPos(hwnd, nullptr, x, y, nWinW, nWinH, SWP_NOZORDER | SWP_NOACTIVATE);
	cropCenterX = -1.f; cropCenterY = -1.f;
	refresh();
	// 旋转 / 镜像换了底图，识别框还是旧图的坐标：继续按新尺寸铺开会整层"缩一圈 + 贴左上"。
	// 结果本身也已经过时，直接收起；要看识别结果重新点一次即可。
	if (toolOcr) toolOcr.reset();
}

void WinPin::refreshOcrPanel()
{
	// 缩放中 / 缩略图态：先不动叠加层。缩放是逐帧的，每帧重建一遍叠加层既慢，
	// 重建又会遇到"窗口改尺寸（SWP_NOREDRAW）还没重绘"的空档，看起来就是"一缩放结果就没了"。
	// 这两种情况下统一等停手（定时器 102）或退出缩略图后再重建一次。
	if (ocrHiddenByZoom || thumbnail) return;
	if (toolOcr && toolOcr->hwnd) {
		const D2D1_RECT_F r = D2D1::RectF(0, 0, w, h);
		toolOcr->syncToMask(r, x, y);
	}
}

void WinPin::loadPinAnimation(const std::wstring& sourcePath)
{
	AnimatedImage::Animation anim;
	if (!AnimatedImage::Load(sourcePath, anim)) return;
	if (anim.width != (int)std::lround(w) || anim.height != (int)std::lround(h)) return;
	pinAnimation = std::make_unique<AnimatedImage::Animation>(std::move(anim));
	pinAnimFrame = 0;
	applyPinAnimationFrame(0);
}

void WinPin::applyPinAnimationFrame(size_t index)
{
	if (!hasPinAnimation() || index >= pinAnimation->frames.size()) return;
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->deviceContext) return;
	D2D1_BITMAP_PROPERTIES1 props{};
	props.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
	props.bitmapOptions = D2D1_BITMAP_OPTIONS_NONE;
	props.dpiX = 96.0f;
	props.dpiY = 96.0f;
	const auto& frame = pinAnimation->frames[index];
	Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
	if (FAILED(d2d->deviceContext->CreateBitmap(D2D1::SizeU((UINT32)pinAnimation->width,
		(UINT32)pinAnimation->height), frame.bgra.data(), (UINT32)pinAnimation->width * 4,
		&props, bmp.GetAddressOf())) || !bmp)
	{
		return;
	}
	screenImg = bmp;
	pinShadowSource_.clear();
	pinRestImg_.Reset();
	pinShadowImg_.Reset();
	pinShadowImgRadius_ = -1.f;
	pinHoverShadowVisible_ = false;
	showingRebuiltShadow_ = false;
	syncContentRect(frame.bgra.data(), pinAnimation->width, pinAnimation->height);
	pinAnimFrame = index;
	if (hwnd) refresh();
}

void WinPin::startPinAnimationTimer()
{
	if (!hasPinAnimation() || pinAnimPaused) return;
	setTimer(pinAnimation->frames[pinAnimFrame].delayMs, kPinAnimTimerId);
}

void WinPin::pausePinAnimation()
{
	if (!hasPinAnimation() || pinAnimPaused) return;
	pinAnimPaused = true;
	if (hwnd) killTimer(kPinAnimTimerId);
}

void WinPin::resumePinAnimation()
{
	if (!hasPinAnimation() || !pinAnimPaused) return;
	if (editing || thumbnail || zoomMode != ZoomMode::Direct) return;
	pinAnimPaused = false;
	startPinAnimationTimer();
}

void WinPin::stopPinAnimation()
{
	if (hwnd) killTimer(kPinAnimTimerId);
	pinAnimation.reset();
	pinAnimFrame = 0;
	pinAnimPaused = false;
}

// 按句柄找回贴图：后台线程只带 HWND 回来，不能带 this（识别期间贴图可能已经关掉）
WinPin* WinPin::findByHwnd(HWND h)
{
	if (!h) return nullptr;
	for (auto& p : winPins) {
		if (p && p->hwnd == h && !p->isClosed) return p.get();
	}
	return nullptr;
}

void WinPin::toggleOcrPanel()
{
	if (hasPinAnimation()) return;
	killTimer(102);
	ocrHiddenByZoom = false;
	if (toolOcr) { toolOcr.reset(); refresh(); return; }
	if (ocrPending_) { ++ocrGen_; ocrPending_ = false; return; }   // 正在识别时再点一次 = 取消
	// 裁剪放大是"取景视图"：画面只显示整图的一块并放大，而识别浮层按整图坐标铺，
	// 两者对不上（整层按整图比例缩小并贴向左上）。与进入编辑时同一处理：先回到直接放大。
	if (zoomMode != ZoomMode::Direct) {
		zoomMode = ZoomMode::Direct;
		cropScale = 1.f;
		cropCenterX = -1.f; cropCenterY = -1.f;
		refresh();
	}
	std::vector<BYTE> px;
	D2D1_SIZE_U sz{};
	if (!getAnnotPixels(px, sz)) return;
	// 识别放到后台线程：引擎是百 MB 级的本地库，大图/冷启动要几百毫秒到几秒，
	// 放 UI 线程上就是整窗卡死（贴图的"自动文本识别"尤其明显：钉完图直接无响应）。
	// 截图窗那边一直是后台线程跑的，这里对齐同一套模型。
	const unsigned gen = ++ocrGen_;
	ocrPending_ = true;
	HWND self = hwnd;
	const int imgW = (int)sz.width, imgH = (int)sz.height;
	std::thread([self, gen, imgW, imgH, px = std::move(px)]() mutable {
		// 后台线程会碰 WinRT（系统 OCR），先初始化 apartment；已初始化会抛，忽略即可。
		// 与截图窗的 OCR 线程同一套前置。
		try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
		if (!IsWindow(self)) {
			App::scheduleIdleRelease();
			return;
		}
		OcrResult result = OcrService::instance().recognize(imgW, imgH, px.data());
		if (!IsWindow(self)) {
			// onClosed 时本贴图的识别仍持着引擎锁，releaseIfIdle 被跳过；识别已结束，补收。
			App::scheduleIdleRelease();
			return;
		}
		auto* app = Ling::App::get();
		if (!app) return;
		app->dq.TryEnqueue([self, gen, imgW, imgH,
			result = std::move(result), px = std::move(px)]() mutable {
			if (auto* pin = WinPin::findByHwnd(self))
				pin->applyOcrResult(gen, std::move(result), std::move(px), imgW, imgH);
		});
	}).detach();
}

// 识别结果回主线程后落地：建识别浮层、贴到贴图上、按需把整段文字放进剪贴板。
void WinPin::applyOcrResult(unsigned gen, OcrResult result, std::vector<BYTE> px, int imgW, int imgH)
{
	if (gen != ocrGen_ || isClosed) return;   // 取消 / 关了窗：这份结果作废
	ocrPending_ = false;
	// 「贴图并复制文字」+「自动文本识别」：贴图后 OCR 出结果时，把整段文字放进剪贴板。
	// 手动点「文本识别」也走这里；开关是显式开启的，按同一规则处理。
	if (Setting::get() && Setting::get()->getPinCopyOcrText() && !result.text.empty())
		Ling::Util::setTextToClipboard(result.text);
	toolOcr = std::make_unique<ToolOcr>(this, result, false, std::move(px), imgW, imgH);
	// 贴图叠加：不显示右上角复制按钮；只有识别文本框接收鼠标事件（可选中/复制），其余穿透。
	// 必须在建窗之前设置。
	toolOcr->setPinOverlay(true);
	// 浮层压在贴图之上：锁定/编辑/关闭改由浮层镜像绘制并转发点击，
	// 否则识别文字会压住贴图控件（控件本来该在最顶部）。
	toolOcr->setChromePainter([this](ID2D1DeviceContext* ctx) { paintHoverChrome(ctx); });
	toolOcr->setChromeHover([this](POINT pos) { pinChromeHover(pos); });
	toolOcr->setChromeHitTest(
		[this](POINT pos) { return !thumbnail && hitHoverBtnAt(pos) != HoverBtn::None; },
		[this](POINT pos) { return pinChromeDown(pos); });
	toolOcr->createNativeWindow(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, WS_POPUP);
	// 浮层盖住的是贴图**窗口**（含缩放后的画面），不是原图像素尺寸
	const D2D1_RECT_F r = D2D1::RectF(0, 0, w, h);
	toolOcr->syncToMask(r, x, y);
	// 贴图与浮层同为置顶窗：不仅要把浮层放进置顶组，还要把它排到贴图之上，
	// 否则识别完高亮看不见、拖选也点不到（见 raiseOcrPanel）。
	raiseOcrPanel();
	// 首次布局时把当前悬停态下的控件一起画出来（鼠标本来就停在贴图上时不用再等一次移动）
	toolOcr->repaintChrome();
	// 识别只生成可拖选/可复制的透明文本层，不主动写剪贴板；用户选中后自己 Ctrl+C。
	// 贴图识别的是同一张图，结果出来之后就不会再需要引擎了 —— 立刻还回去（常驻约 100MB），
	// 仅在更换贴图或重新识别时重建，避免其随贴图长期驻留。
	// 用 releaseIfIdle：另一张贴图的识别可能正跑着，UI 线程不能在这里等它。
	LwPpOcrEngine::releaseIfIdle();
	refresh();
}

void WinPin::showContextMenu(POINT screenPt)
{
	std::vector<PinMenu::Item> items;
	auto add = [&](const std::wstring& t, std::function<void()> a, bool checkable = false, bool checked = false) {
		PinMenu::Item it;
		it.text = t;
		it.action = std::move(a);
		it.checkable = checkable;
		it.checked = checked;
		items.push_back(std::move(it));
	};
	// 生成一个子菜单项（文本 + 回调 + 可选勾选态）
	auto sub = [](const std::wstring& t, std::function<void()> a, bool checkable = false, bool checked = false) {
		PinMenu::Item it;
		it.text = t;
		it.action = std::move(a);
		it.checkable = checkable;
		it.checked = checked;
		return it;
	};
	// 生成一个带右侧箭头的子菜单父项
	auto addSub = [&](const std::wstring& t, std::vector<PinMenu::Item> children) {
		PinMenu::Item it;
		it.text = t;
		it.submenu = std::move(children);
		items.push_back(std::move(it));
	};
	auto sep = [&]() { PinMenu::Item it; it.separator = true; items.push_back(it); };

	add(Lang::get(L"pin.menuCopy"), [this]() { copyToClipboard(); });
	add(Lang::get(L"pin.menuCopyFile"), [this]() {
		std::vector<BYTE> pixels;
		D2D1_SIZE_U size{};
		if (!getAnnotPixels(pixels, size)) return;
		const std::wstring path = Util::buildSavePath(
			Setting::get()->getManualSaveFormat(), Setting::defaultManualSaveFormat(),
			Util::extensionFromSaveFormat(Setting::get()->getSaveFormat()));
		if (path.empty() || !Util::saveToFile(path, (int)size.width, (int)size.height, pixels.data())) return;
		Util::addFileToClipboard(path);
	});
	add(Lang::get(L"pin.menuSaveAs"), [this]() { saveToFile(); });
	if (!hasPinAnimation())
		add(Lang::get(L"pin.menuOcr"), [this]() { toggleOcrPanel(); }, true, toolOcr != nullptr);
	// 缩略图态不提供识别结果（窗口只有 50px，叠加层没有意义）：整项置灰、不可点
	items.back().enabled = !thumbnail;
	sep();
	add(Lang::get(L"pin.menuImportEdit"), [this]() { importToImageEditor(); });
	add(Lang::get(L"pin.menuEdit"), [this]() { if (thumbnail) exitThumbnail(); setEditing(true); });
	addSub(Lang::get(L"pin.menuTransform"), {
		sub(Lang::get(L"pin.menuRotateL"), [this]() { rotateImage90(false); }),
		sub(Lang::get(L"pin.menuRotateR"), [this]() { rotateImage90(true); }),
		sub(Lang::get(L"pin.menuFlipH"), [this]() { mirrorImage(true); }),
		sub(Lang::get(L"pin.menuFlipV"), [this]() { mirrorImage(false); }),
	});
	sep();
	add(Lang::get(L"pin.menuThumb"), [this]() {
		if (thumbnail) { exitThumbnail(); }
		else { POINT c{ (LONG)std::lround(w * 0.5f), (LONG)std::lround(h * 0.5f) }; enterThumbnail(c); }
	}, true, thumbnail);
	add(Lang::get(L"pin.menuFocus"), [this]() { setFocusMode(!focusMode); }, true, focusMode);
	add(Lang::get(L"pin.menuTop"), [this]() { applyTopMost(!topMost); }, true, topMost);
	add(Lang::get(L"pin.showBorder"), [this]() { toggleBorderVisible(); }, true, borderVisible);
	sep();
	{
		std::vector<PinMenu::Item> opItems;
		for (int v : { 25, 50, 75, 100 })
			opItems.push_back(sub(std::to_wstring(v) + L"%",
				[this, v]() { setOpacityPercent(v); }, true, opacityPercent == v));
		addSub(Lang::get(L"pin.menuOpacity"), std::move(opItems));
	}
	addSub(Lang::get(L"pin.menuZoomMode"), {
		sub(Lang::get(L"pin.zoomDirect"), [this]() { setZoomMode(ZoomMode::Direct); }, true, zoomMode == ZoomMode::Direct),
		sub(Lang::get(L"pin.zoomCrop"), [this]() { setZoomMode(ZoomMode::Crop); }, true, zoomMode == ZoomMode::Crop),
	});
	sep();
	add(Lang::get(L"pin.menuDestroy"), [this]() { destroyPin(); });
	add(Lang::get(L"pin.menuClose"), [this]() { close(); });

	PinMenu::popup(std::move(items), screenPt);
}
