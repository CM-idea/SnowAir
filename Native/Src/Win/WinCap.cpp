#include "pch.h"
#include <include/Ling.h>
#include <atomic>
#include <cmath>
#include "../Tool/DesignKeys.h"
#include "../Tool/DpiUtil.h"
#include "ImageTransform.h"
#include "PinShadow.h"
#include "WinCap.h"
#include "PixLens.h"
#include "CursorImage.h"
#include "MagLens.h"
#include "FeatureDemoOverlayState.h"
#include "KeySimManager.h"
#include "WinPin.h"
#include "CutMask.h"
#include "../App.h"
#include "../Util.h"
#include "../Lang.h"
#include "../Update.h"
#include "CapLong.h"
#include "CapVideo.h"
#include "../Tool/ToolCap.h"
#include "../Tool/ToolSub.h"
#include "../Tool/ToolOcr.h"
#include "../Tool/ToolQrcode.h"
#include "../Ocr/OcrService.h"
#include "../Ocr/OcrInk.h"
#include "../Translate/TranslateService.h"
#include "../Translate/BergamotEngine.h"
#include "../Ocr/LwPpOcrEngine.h"
#include "../CommandKeys.h"
#include "../Tool/ToolVideo.h"
#include "../Tool/ToolLong.h"
#include "HotkeyHook.h"
#include "../History.h"
#include "../Shape/ShapeBase.h"
#include "../Shape/ShapeText.h"
#include "../Shape/ShapeRect.h"
#include "../Shape/ShapeHighlight.h"
#include "../Shape/ShapeWatermark.h"
#include "../Tool/ToolbarTheme.h"
#include "../Tool/ToolbarChrome.h"
#include "SettingWidgets.h"   // 自绘颜色选择器浮层（演示画布的自定义背景色）
#include "SettingWidgets.h"
#include "CaptureEsc.h"
#include "CaptureShield.h"
#include "ScreenCapture.h"
#include "../Tip.h"
#include "../Setting.h"
#include "../App.h"
#include "../Lang.h"
#include "../RunLog.h"
#include "../TrayIcon.h"
#include "ImeKeys.h"
#include "../Translate/TranslateTypes.h"
#include <sstream>
#include <algorithm>
#include <commctrl.h>
#include <imm.h>
#include <filesystem>
#include <thread>
#include <dwmapi.h>
#include <wincodec.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <commdlg.h>
#include <oleauto.h>
#include <cstdarg>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "oleaut32.lib")
using namespace Microsoft::WRL;


// 选区矩形 → 截图像素矩形：左/上向下取整，右/下向上取整。
// 选区在 DPI 换算或补间后可能带小数，按宽度截断会丢掉右/下边那一列像素；
// 向外对齐才能保证截图边界和屏幕上看到的选框一致。
static D2D1_RECT_U pixelAlignedRect(const D2D1_RECT_F& r)
{
	return D2D1::RectU((UINT32)std::floor(r.left), (UINT32)std::floor(r.top),
		(UINT32)std::ceil(r.right), (UINT32)std::ceil(r.bottom));
}

// ===================== 录制期选框层（排除捕获） =====================
// 录制画面来自桌面复制，屏幕上的选框描边/控点也会被一起录进去（描边以选区边界为中心线，
// 一半落在录制区域内）。WDA_EXCLUDEFROMCAPTURE 只能整窗排除，而主窗口还要录标注、鼠标高亮，
// 不能排除 —— 于是把选框 chrome 单独放到这个透明、鼠标穿透的置顶窗里，只排除它。
class SelectionChrome : public Ling::WinBase
{
public:
	explicit SelectionChrome(WinCap* owner, bool drawChrome = true)
		: owner_(owner), drawChrome_(drawChrome)
	{
		dpi = (owner && owner->dpi > 0.f) ? owner->dpi : 1.f;
		// 和演示画布的穿透同一套：WS_EX_LAYERED + WS_EX_TRANSPARENT + 分层 alpha 255，
		// 系统才会在命中测试里整窗跳过它（只加 WS_EX_TRANSPARENT 对 Composition 窗口不生效，
		// 会把整屏点击吃掉 —— 工具栏点不动、鼠标穿透也到不了桌面）。
		createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW
			| WS_EX_LAYERED | WS_EX_TRANSPARENT, WS_POPUP);
		SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
	}
	~SelectionChrome()
	{
		if (hwnd) { close(); hwnd = nullptr; }
	}
	// 与主窗口同位置同尺寸（物理像素）：cutMask 的客户坐标在这里可以直接复用
	void place(int px, int py, int pw, int ph)
	{
		setPosition(px, py);
		setSize((float)pw / dpi, (float)ph / dpi);
		show();
		refresh();
	}
protected:
	// 只显示、不接收鼠标：WS_EX_TRANSPARENT 对非分层（Composition）窗口不保证穿透，
	// 必须让 WM_NCHITTEST 返回 HTTRANSPARENT —— 系统会把这一下继续交给同线程的下层窗口
	// （工具栏在上面时优先给工具栏，否则给 WinCap 主窗口）。否则开始录制后整块屏幕（含工具栏）
	// 的点击都会被这层吃掉，表现为"工具栏点不动"。
	LRESULT onHitTest(const POINT) override { return HTTRANSPARENT; }
	void onCreated() override
	{
		body->setBg(0);
		canvas_ = body->makeChild<Ling::Canvas>();
		// 单击波纹/光标动画也在这一层：必须双缓冲提交，避免高频重画被合成器读到中间态。
		canvas_->enableSwapChain();
		canvas_->setSizePercent(100.f, 100.f);
	}
	void layout() override
	{
		Ling::WinBase::layout();
		if (!canvas_ || !owner_ || !owner_->cutMask) return;
		auto ctx = canvas_->startPaint();
		if (!ctx) return;
		ctx->Clear(0);
		if (drawChrome_) owner_->cutMask->paintChrome(ctx, true);   // 描边画在选区外侧，避免被录进视频
		// 鼠标轨迹效果（高亮/线条）和单击层都必须位于放大镜之上、且不进放大源；
		// 采集侧会在镜头之后按同一时间戳补画同一批效果。
		if (App::supportsCaptureExclusion()) {
			owner_->paintMouseHighlight(ctx);
			owner_->paintMouseTrail(ctx);
			owner_->paintClickRipple(ctx);
			owner_->paintZoomCursor(ctx);
		}
		canvas_->finishPaint();
	}
private:
	WinCap* owner_{ nullptr };
	Ling::Canvas* canvas_{ nullptr };
	bool drawChrome_{ true };
};

namespace
{
	// 放大镜：120 画布 / 9 倍 / 绿十字 / 坐标+色值
	constexpr float kCanvas{ 120.f };
	constexpr float kScale{ 9.f };
	constexpr float kCursorGap{ 12.f };   // 外壳与光标的间距（不紧贴十字准星）
	constexpr float kPad{ 4.f };
	constexpr float kMetaGap{ 6.f };
	constexpr float kRowH{ 18.f };
	constexpr float kHintH{ 16.f };
	constexpr float kShellW{ kCanvas + kPad * 2.f };
	constexpr float kShellH{ kPad + kCanvas + kMetaGap + kRowH * 2.f + 4.f + kHintH + kPad };

	// OCR 临时缓存：识别是同步的（几百毫秒起），同一块选区反复点的时候没必要重跑。
	// 只在同一次截图会话里有效（重开截图 / 换了选区都作废）。
	OcrResult g_ocrCache;
	D2D1_RECT_F g_ocrCacheRect{};
	bool g_ocrCacheValid{ false };
	// 译文缓存：选区没动 + 识别出来的文字一致 + 翻译服务/方向一致 → 直接复用上次译文。
	// 只在 UI 线程读写（后台线程通过回投的 lambda 调用 WinCap::storeTranslateCache）。
	TranslateResult g_trCache;
	D2D1_RECT_F g_trCacheRect{};
	std::wstring g_trCacheKey;
	std::wstring g_trCacheText;
	bool g_trCacheValid{ false };

	// 译文缓存的"设置键"：换服务 / 换翻译方向 / 换识别引擎，缓存都要作废
	std::wstring translateCacheKey(const TranslateRequest& req)
	{
		return req.provider + L"|" + req.sourceLang + L"|" + req.targetLang + L"|"
			+ std::to_wstring(Setting::get()->getOcrEngine())
			+ (req.lockTarget ? L"|locked" : L"|auto");
	}

	// 「显示光标」：会话开始那一刻鼠标下面那个**真实窗口**正在用的光标。
	// 这里有三个已知问题（均在真机上验证过）：
	//   1) GetCursor() 返回的是**本线程**的光标，不是屏幕上那个。上一次截图里我们给覆盖窗设过
	//      IDC_CROSS / IDC_SIZEALL，鼠标不动就不会被刷掉，于是这次抓到的还是"我们自己的
	//      框选 / 移动光标" —— 用户报的「工字型变成了十字移动光标」就是它；
	//   2) 目标窗口要是不处理 WM_SETCURSOR（有些自绘控件只在 WM_MOUSEMOVE 里设），
	//      补发之后也未必能拿到真实光标；
	//   3) 少数程序会把光标藏起来（CURSOR_SHOWING 清零）。
	// 做法：**先信屏幕上那个全局光标**（GetCursorInfo 拿到的就是当前真正显示的光标，
	// 网页的 CSS 自定义光标也在这一层）；只有它明显还是我们本线程留下的那个（上一次会话的
	// 框选/移动光标）时才补发 WM_SETCURSOR 去刷新 —— 补发对网页自定义光标只能拿到类光标
	// （普通系统光标），所以能不问就不问。
	HCURSOR g_cursorForCapture{ nullptr };
	bool g_cursorForCaptureShown{ false };
	POINT g_cursorPosForCapture{};

	void primeCursorForCapture()
	{
		g_cursorForCapture = nullptr;
		g_cursorForCaptureShown = false;
		g_cursorPosForCapture = POINT{};

		POINT p{};
		if (!GetCursorPos(&p)) return;
		g_cursorPosForCapture = p;

		CURSORINFO ci{ sizeof(CURSORINFO) };
		if (!GetCursorInfo(&ci)) return;
		g_cursorForCapture = ci.hCursor;
		g_cursorForCaptureShown = (ci.flags & CURSOR_SHOWING) != 0;
		g_cursorPosForCapture = ci.ptScreenPos;

		HWND under = WindowFromPoint(p);
		DWORD pid = 0;
		if (under) GetWindowThreadProcessId(under, &pid);
		const bool foreign = under && pid && pid != GetCurrentProcessId();
		if (!foreign) return;

		// 屏幕上的光标还是本线程最后一次设的那个 → 上一次会话没刷新掉，才需要补发
		const HCURSOR ours = GetCursor();
		const bool stale = !g_cursorForCapture || (ours && g_cursorForCapture == ours);
		if (!stale) return;

		DWORD_PTR res = 0;
		SendMessageTimeoutW(under, WM_SETCURSOR, (WPARAM)under,
			MAKELPARAM(HTCLIENT, WM_MOUSEMOVE), SMTO_ABORTIFHUNG | SMTO_BLOCK, 80, &res);
		if (!GetCursorInfo(&ci)) return;
		if (ci.hCursor) {
			g_cursorForCapture = ci.hCursor;
			g_cursorForCaptureShown = (ci.flags & CURSOR_SHOWING) != 0;
			g_cursorPosForCapture = ci.ptScreenPos;
		}

		// 补发也没生效：读回来的仍是我们的光标 → 退回该窗口的类光标。
		// 类光标是那个窗口的"默认光标"，对文本框/编辑器通常就是工字型，比画我们自己的准。
		if (g_cursorForCapture == ours) {
			if (HCURSOR cls = (HCURSOR)GetClassLongPtrW(under, GCLP_HCURSOR))
				g_cursorForCapture = cls;
		}
	}

	bool sameOcrRect(const D2D1_RECT_F& a, const D2D1_RECT_F& b)
	{
		return std::abs(a.left - b.left) < 0.5f && std::abs(a.top - b.top) < 0.5f
			&& std::abs(a.right - b.right) < 0.5f && std::abs(a.bottom - b.bottom) < 0.5f;
	}

	// 「录制中显示按键」：低级键盘钩子。由装了消息泵的 UI 线程安装，回调也在该线程执行，
	// 所以可以直接回调 WinCap，不需要跨线程投递。
	HHOOK g_keyHook{ nullptr };

	std::wstring keyComboText(DWORD vk)
	{
		// 修饰键按下就先显示到 "+" 为止（例如 "Ctrl + "），等主键按下再续成 "Ctrl + C"。
		const bool isCtrl = (vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_CONTROL);
		const bool isShift = (vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_SHIFT);
		const bool isAlt = (vk == VK_LMENU || vk == VK_RMENU || vk == VK_MENU);
		const bool isWin = (vk == VK_LWIN || vk == VK_RWIN);

		std::wstring s;
		if (isCtrl || (GetAsyncKeyState(VK_CONTROL) & 0x8000)) s += L"Ctrl + ";
		if (isShift || (GetAsyncKeyState(VK_SHIFT) & 0x8000)) s += L"Shift + ";
		if (isAlt || (GetAsyncKeyState(VK_MENU) & 0x8000)) s += L"Alt + ";
		if (isWin || ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000)) s += L"Win + ";
		// 纯修饰键：只显示组合前缀，不当作主键处理
		if (isCtrl || isShift || isAlt || isWin) return s;

		UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
		LONG lp = (LONG)(sc << 16);
		wchar_t nameW[64]{};
		if (GetKeyNameTextW(lp, nameW, 64) > 0) {
			s += nameW;
			return s;
		}
		s += (wchar_t)vk;
		return s;
	}

	// 录屏期间挂在全局钩子上的「临时全局键」（开始/暂停录制、鼠标穿透等）是控制键，
	// 不属于教程内容；按键覆盖层要把它们漏掉。按当前录屏界面 + 用户实际键位判断。
	bool isRecordingGlobalHotkey(UINT vk)
	{
		for (const auto& group : CommandKeys::groupOrder()) {
			for (const auto& id : CommandKeys::idsInGroup(group)) {
				if (CommandKeys::scopeOf(id) != CommandKeys::Scope::Global) continue;
				if ((CommandKeys::surfaceMaskForId(id) & CommandKeys::SurfaceRecord) == 0) continue;
				if (CommandKeys::keyHits(id, vk)) return true;
			}
		}
		return false;
	}

	// 同一个动作在这段时间内再次出现才算「连击」，数量累加；超过就重新从 1 开始计数
	constexpr ULONGLONG kKeyOverlayBurstMs{ 700 };
	// 普通单键并排到同一行的最大间隔：窗口很短，避免一行越排越长
	constexpr ULONGLONG kKeyOverlayPlainBurstMs{ 250 };
	// 同一行最多并排的普通按键气泡数，到上限就另起一行，避免提示行超出录制画面
	constexpr size_t kKeyOverlayPlainMaxKeys{ 12 };

	// 按住不放时系统会连发 WM_KEYDOWN（自动重复）：那不是用户又按了一次，
	// 不能累加到覆盖层的数量里。用「这个键是否还按着」过滤。
	bool g_keyIsDown[256]{};

	LRESULT CALLBACK keyHookProc(int code, WPARAM wp, LPARAM lp)
	{
		if (code == HC_ACTION
			&& (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN || wp == WM_KEYUP || wp == WM_SYSKEYUP)) {
			auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);
			if (kb && !(kb->flags & LLKHF_INJECTED)) {
				const bool down = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
				const bool repeat = down && kb->vkCode < 256 && g_keyIsDown[kb->vkCode];
				if (kb->vkCode < 256) g_keyIsDown[kb->vkCode] = down;
				WinCap* target = WinCap::effectsKeyHost();
				if (!target) target = WinCap::get();
				// 录屏期间所有按键都记录，不论鼠标是否穿透；只有临时全局键（开始/暂停录制、
				// 切换鼠标穿透等）属于录制控制，不作为操作内容显示。
				const bool demoOverlay = target && (target->isEffectsHost() || FeatureDemo::isActive());
				const bool demoAllowed = !demoOverlay || FeatureDemo::allowKeyOverlay(kb->vkCode);
				// 功能演示本身就是在讲解这些功能：F2 这类录屏控制热键也要显示提示，
				// 不能套用真实录屏时“控制键不算操作内容”的过滤。
				const bool effectsTarget = target && target->isEffectsHost();
				if (down && !repeat && target && demoAllowed
					&& (effectsTarget || !demoOverlay || !isRecordingGlobalHotkey(kb->vkCode))) {
					std::wstring t = keyComboText(kb->vkCode);
					if (!t.empty()) {
						// 不带 "+" 前缀的是普通单键；组合键（含纯修饰键前缀）仍合成一个气泡。
						target->onGlobalKeyCombo(t, t.find(L" + ") == std::wstring::npos);
					}
				}
			}
		}
		return CallNextHookEx(g_keyHook, code, wp, lp);
	}

	// 「录制中显示按键」也要能反映鼠标操作（做教程时点按比键盘更需要被看见）
	HHOOK g_mouseHook{ nullptr };

	// 局部放大：修饰键 + 滚轮临时改倍率。单独一个鼠标钩子，避免和按键浮层的钩子互相影响。
	HHOOK g_magHook{ nullptr };
	LRESULT CALLBACK magHookProc(int code, WPARAM wp, LPARAM lp)
	{
		if (code == HC_ACTION && wp == WM_MOUSEWHEEL) {
			auto* ms = reinterpret_cast<MSLLHOOKSTRUCT*>(lp);
			if (ms && !(ms->flags & LLMHF_INJECTED)) {
				WinCap* cap = WinCap::effectsHost();
				if (!cap) cap = WinCap::get();
				if (cap && cap->adjustMagnifierZoom((short)HIWORD(ms->mouseData)))
					return 1;   // 调倍率时吞掉滚轮，别让下层页面跟着滚
			}
		}
		return CallNextHookEx(g_magHook, code, wp, lp);
	}
	void ensureMagHook(bool on)
	{
		if (on && !g_magHook)
			g_magHook = SetWindowsHookExW(WH_MOUSE_LL, magHookProc, GetModuleHandleW(nullptr), 0);
		else if (!on && g_magHook) {
			UnhookWindowsHookEx(g_magHook);
			g_magHook = nullptr;
		}
	}

	LRESULT CALLBACK mouseHookProc(int code, WPARAM wp, LPARAM lp)
	{
		if (code == HC_ACTION) {
			auto* ms = reinterpret_cast<MSLLHOOKSTRUCT*>(lp);
			if (ms && !(ms->flags & LLMHF_INJECTED)) {
				WinCap* cap = WinCap::effectsKeyHost();
				if (!cap) cap = WinCap::get();
				// 「鼠标单击效果」改成由 WinCap::updateMouseFx 轮询按键沿，
				// 不再依赖这个全局钩子是否安装成功。
				// 下面这段是「录制中显示按键」里的鼠标操作
				const wchar_t* t = nullptr;
				switch (wp) {
				case WM_LBUTTONDOWN: t = L"鼠标左键"; break;
				case WM_RBUTTONDOWN: t = L"鼠标右键"; break;
				case WM_MBUTTONDOWN: t = L"鼠标中键"; break;
				case WM_MOUSEWHEEL:  t = ((short)HIWORD(ms->mouseData) > 0) ? L"滚轮 ↑" : L"滚轮 ↓"; break;
				default: break;
				}
				if (t && cap && cap->mouseTransparent()
					&& Setting::get()->getKeyOverlayPos() != Setting::kKeyOverlayNone)
					cap->onGlobalKeyCombo(t);
			}
		}
		return CallNextHookEx(g_mouseHook, code, wp, lp);
	}

	// 点击放大动画期间隐藏系统光标。
	// ShowCursor 的显示计数按线程/输入队列生效：只有当光标压在本线程拥有的窗口上时才有效。
	// 功能演示效果层和「鼠标穿透」的录屏窗口是点击穿透的，光标实际落在下层其他程序窗口上，
	// 只调用本线程的 ShowCursor(FALSE) 会让系统光标继续盖在放大光标上面。
	// 这种情况下临时把系统标准光标换成空白光标（点击穿透 overlay 的常规做法），
	// 动画结束或会话关闭时用 SPI_SETCURSORS 恢复用户的光标方案。
	int g_blankSystemCursorRefs{ 0 };

	bool acquireBlankSystemCursors()
	{
		if (g_blankSystemCursorRefs > 0) {
			++g_blankSystemCursorRefs;
			return true;
		}
		constexpr int kW = 32, kH = 32;
		BYTE andMask[kW * kH / 8];
		BYTE xorMask[kW * kH / 8];
		memset(andMask, 0xFF, sizeof(andMask));   // AND=1 保留背景
		memset(xorMask, 0x00, sizeof(xorMask));   // XOR=0 不改像素 -> 完全透明
		HCURSOR blank = CreateCursor(GetModuleHandleW(nullptr), 0, 0, kW, kH, andMask, xorMask);
		if (!blank) return false;
		// OCR_* 系统光标 ID。pch 已先于 OEMRESOURCE 包含 windows.h，这里直接用数值。
		static const DWORD kIds[]{
			32512,   // OCR_NORMAL
			32513,   // OCR_IBEAM
			32514,   // OCR_WAIT
			32515,   // OCR_CROSS
			32516,   // OCR_UP
			32642,   // OCR_SIZENWSE
			32643,   // OCR_SIZENESW
			32644,   // OCR_SIZEWE
			32645,   // OCR_SIZENS
			32646,   // OCR_SIZEALL
			32648,   // OCR_NO
			32649,   // OCR_HAND
			32650,   // OCR_APPSTARTING
			32651,   // OCR_HELP
		};
		bool any = false;
		for (DWORD id : kIds) {
			HCURSOR copy = CopyCursor(blank);
			if (!copy) continue;
			if (SetSystemCursor(copy, id)) any = true;
			else DestroyCursor(copy);   // SetSystemCursor 失败时句柄仍归调用方
		}
		DestroyCursor(blank);
		if (!any) return false;
		g_blankSystemCursorRefs = 1;
		return true;
	}

	void releaseBlankSystemCursors()
	{
		if (g_blankSystemCursorRefs <= 0) return;
		if (--g_blankSystemCursorRefs == 0)
			SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);
	}

}

void WinCap::hideZoomCursor()
{
	if (zoomCursorHidden_) return;
	ShowCursor(FALSE);
	zoomCursorHidden_ = true;
	// 点击穿透时本线程的 ShowCursor 管不到下层窗口的光标 → 用空白系统光标兜底。
	if ((effectsHostMode_ || isMouseTransparent) && acquireBlankSystemCursors())
		zoomCursorSystemBlank_ = true;
}

void WinCap::restoreZoomCursor()
{
	if (!zoomCursorHidden_) return;
	if (zoomCursorSystemBlank_) {
		zoomCursorSystemBlank_ = false;
		releaseBlankSystemCursors();
	}
	ShowCursor(TRUE);
	zoomCursorHidden_ = false;
}

std::unique_ptr<WinCap> winCap;
std::unique_ptr<WinCap> winCapEffects;
std::unique_ptr<WinCap> winCapEffectsKey;

namespace {
	// 静默截图关闭时的一次性预置选区（屏幕坐标），由 initNow 消费。
	bool g_pendingRectValid = false;
	RECT g_pendingRect{};
	// 预置选区是否来自「截取焦点窗口」热键（决定这次会话的落盘文件名）
	bool g_pendingFocusWindow = false;
	std::atomic<uint64_t> g_nextSessionToken{ 1 };
	// 抓屏线程已经出发、但还没有回到 UI 线程建窗的这一段空窗。
	// 连续按热键会多次进入 init；没有这道闸，每次都会再抓一张全屏图并排队建窗。
	std::atomic<bool> g_captureInitPending{ false };
	// 最近一次 syncGlobalCommandKeys 的会话界面掩码：功能演示开始/结束需要在不打断
	// 已开 F1/F2/F3 会话的前提下，重新计算「会话临时全局键」列表时使用。
	unsigned g_commandSurface{ 0 };
}

WinCap::WinCap() : AnnotHost()
{
	sessionToken_ = g_nextSessionToken.fetch_add(1, std::memory_order_relaxed);
	setTitle(L"SnowAir 轻雪");
	// 覆盖窗还没建，此刻的前台窗口就是用户当时正在用的 App —— 留给 {{FOCUS_WINDOW_APP_NAME}}
	focusAppName_ = Util::foregroundAppName();
    auto [x1, y1, w1, h1] = App::get()->getScreenArea();
	this->x = x1;this->y = y1;this->w = (float)w1;this->h = (float)h1;
    onMouseDown.add([this](POINT pos, bool isRight) { this->onDown(pos, isRight); });
    onMouseMove.add([this](POINT pos) { this->onMove(pos); });
    onMouseUp.add([this](POINT pos, bool isRight) { this->onUp(pos, isRight); });
    onKeyDown.add([this](UINT key) {
        // 信息栏尺寸数字正在输入：按键（数字、退格、回车、ESC、Tab）都先给它
        if (cutMask && cutMask->numberEditKey(key)) return;
        this->onKey(key);
        });
    // 修饰键抬起 = 解除「切换色值」的去抖闩（它绑成纯修饰键时按住会重复发 keydown）
    onKeyUp.add([this](UINT key) { if (this->modToggleHeld_ == key) this->modToggleHeld_ = 0; });
    onChar.add([this](UINT ch) {
        // 尺寸数字输入中：数字字符进输入框，别再当标注文字
        if (cutMask && cutMask->numberEditChar(ch)) return;
        annotChar(ch);
        });
    onTimer.add([this](UINT id) {
		// 识别/翻译结果栏长按：到时把 OCR 浮层藏起来，露出下面的原图
		if (id == ocrLongPressTimerId) {
			killTimer(ocrLongPressTimerId);
			if (!ocrLongPressArmed_ || !toolOcr || !toolOcr->hwnd) { cancelOcrLongPress(); return; }
			if ((GetKeyState(VK_LBUTTON) & 0x8000) == 0) { cancelOcrLongPress(); return; }
			ocrLongPressArmed_ = false;
			ShowWindow(toolOcr->hwnd, SW_HIDE);
			ocrOriginalShown_ = true;
			return;
		}
		// 框选定格后的自动扫码去抖到期：真的扫一遍（后台线程，不占 UI）
		if (id == codeScanTimerId) {
			killTimer(codeScanTimerId);
			startCodeScan();
			return;
		}
		// 未框选时 Ctrl+C 只取色：提示显示完后退出截图（期间用户开始框选/按下则取消）
		if (id == colorCopyCloseTimerId) {
			killTimer(colorCopyCloseTimerId);
			if (stage == CapStage::Select && !isPress) close();
			return;
		}
		annotTimer(id);
		if (capLong) capLong->onTimerCB(id);
		if (cutMask) cutMask->onHoverDwellTimer(id);
		if (cutMask) cutMask->onHoverAnimTick(id);
		if (id == keyOverlayTimerId) onKeyOverlayTimer();
		if (id == recCursorTimerId) {
			// 光标跟随与鼠标特效在每个定时周期合并为一次 refresh，
			// 避免录制期间以 60 Hz 重复刷新整个虚拟桌面覆盖层，导致 D2D 重绘开销翻倍。
			const bool dirtyFollow = updateSelFollowCursor();
			const bool dirtyFx = updateMouseFx();
			if (dirtyFollow || dirtyFx) refresh();
		}
		if (id == demoMagnifierTimerId) updateDemoMagnifier();
		if (id == boardPierceTimerId) demoBoardApplyPierce();
		if (id == demoRecTickTimerId) {
			if (demoRecRunning_ && !demoRecPaused_) {
				++demoRecElapsed_;
				// 动图仍有 10 分钟上限（与录屏工具栏一致）：到点自动收工并弹保存框
				if (demoRecGif_ && demoRecElapsed_ >= 10 * 60) { demoRecSaveAs(); return; }
				if (toolSub) toolSub->refreshDemoRecState();
			}
		}
		if (id == pptRaiseTimerId) {
			// PPT 放映窗是后出现的 TOPMOST：把它压回下面，画布和工具栏重新置顶
			killTimer(pptRaiseTimerId);
			if (hwnd) SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
			if (toolCap && toolCap->hwnd) SetWindowPos(toolCap->hwnd, HWND_TOPMOST, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
			// COM 没给出 HWND 时，放映窗这时已经建出来了
			if (demoBoard_.mode == DemoBoard::Mode::Ppt && (!demoBoard_.pptWnd || !IsWindow(demoBoard_.pptWnd)))
				demoBoard_.pptWnd = demoBoardPptWindow();
			refresh();
		}
	});
    onMouseWheel.add([this](POINT pos, float space) { this->onWheel(pos, space); });
    onCaptureLost.add([this]() { cancelOcrLongPress(); });
    onDestroy.add([this]() { this->onClosed(); });
    // DPI 变了（用户改了缩放比例）：系统会按新旧缩放比把窗口整体缩放一圈，但本窗口是铺满整个
    // 虚拟桌面的，缩放之后就盖不住桌面了，而且底图、选区（cutMask->maskRect）用的都是物理像素，
    // 窗口一变形它们全部错位，挂在选区上的工具条自然也跟着偏。改缩放不会改分辨率，
    // 桌面还是那么多像素，所以等系统把建议矩形应用完（紧随而来的 WM_SIZE）再把窗口掰回桌面大小。
    // 位置不能在 onDpiChanged 里改 —— 那个事件在建议矩形生效之前触发，改了马上被覆盖
    onDpiChanged.add([this]() { dpiChanged = true; });
    onSizeChanged.add([this]() {
        if (!dpiChanged) return;
        dpiChanged = false;
        auto [x1, y1, w1, h1] = App::get()->getScreenArea();
        this->x = x1; this->y = y1; this->w = (float)w1; this->h = (float)h1;
        SetWindowPos(hwnd, nullptr, x1, y1, (int)w1, (int)h1, SWP_NOZORDER | SWP_NOACTIVATE);
        relayoutTool();
    });
}

WinCap::~WinCap()
{
    SettingUi::closeColorPicker(this);
}

// 进入截图会话。
// 【为什么要拆两段】建窗 + 整屏抓屏（GDI BitBlt+GetDIBits）在整屏分辨率下要几十~几百毫秒；
// 如果整段都发生在热键回调里，系统会认为"应用正忙"，鼠标上会短暂闪一下"忙"光标。
// 这里把抓屏丢给工作线程、建窗推给调度队列的下一轮：热键回调立即返回、应用回到空闲态，
// 抓屏完成后再回 UI 线程建窗（抓屏发生在覆盖窗 show() 之前，底图不会带上本窗口）。
// 【盾牌也要晚铺】盾牌是置顶、可收鼠标的窗口；若在抓屏前就出现，会顶掉光标下目标窗口的悬停态
// （网页 tooltip / 菜单高亮等"要停悬才出现"的效果），抓到的底图就缺这些效果。故先抓屏、抓完再
// 铺盾牌 —— 盾牌仍覆盖"抓屏后到覆盖窗 show() 之间"的建窗空窗，拖动照旧不会漏给下层。
void WinCap::init(StartMode mode, bool simulatedSession)
{
    // 双击托盘图标会连着来两下，已经开着就不再建第二个
    if (winCap) {
        RunLog::info(L"capture: ignored (session already open)");
        g_pendingRectValid = false;
        g_pendingFocusWindow = false;
        return;
    }
    // 异步抓屏期间同样只有一个入口：否则连续热键会同时派出多个全屏抓图线程，
    // 后续 initNow 虽然只建一个窗口，前面的抓图却已经白白吃满 CPU/内存。
    bool initExpected = false;
    if (!g_captureInitPending.compare_exchange_strong(initExpected, true,
            std::memory_order_acq_rel)) {
        RunLog::info(L"capture: ignored (session is starting)");
        g_pendingRectValid = false;
        g_pendingFocusWindow = false;
        return;
    }
    RunLog::info(wfmt(L"capture: init mode=%d", (int)mode));

    // 命令行入口 --enter=... 是**一次性**的：在这里取走并从 args 删掉，只带进本次会话。
    // 不删的话参数会随进程一直留着，之后每次 F1 / 托盘截图框完都再走一遍录屏/长截图/识别，
    // 表现就是「区域截图明明是 F1，按下去框完却弹出录屏工具栏」（见 enterByArg）。
    std::wstring enterArg;
    auto* app = Ling::App::get();
    if (app) {
        if (auto it = app->args.find(L"--enter"); it != app->args.end()) {
            enterArg = it->second;
            app->args.erase(it);
        }
    }

    // --enter=demo（别名 canvas）不是「框选后进入某个工具」，而是整屏实时画布：
    // 没有框选阶段，也没有要带进会话的一次性动作。这里直接把起始形态改成 Demo，
    // 值不必留到 enterByArg（那边只认框选完成后才生效的工具）。
    if (enterArg == L"demo" || enterArg == L"canvas") {
        mode = StartMode::Demo;
        enterArg.clear();
    }

    // 抢在铺盾牌 / 建覆盖窗之前，抓一次"鼠标下真实窗口此刻的光标"（见 primeCursorForCapture）
    primeCursorForCapture();

    if (!app) {   // 无调度队列：退回同步（正常不会走到）
        CaptureShield::arm();
        initNow(mode, nullptr, enterArg, simulatedSession);
        return;
    }
    const auto [sx, sy, sw, sh] = App::get()->getScreenArea();
    RunLog::info(wfmt(L"capture: area=%d,%d %dx%d", sx, sy, sw, sh));
    auto grab = std::make_shared<std::vector<BYTE>>();
    std::thread([grab, sx, sy, sw, sh, app, mode, enterArg, simulatedSession]() {
        // 演示画布不用底图（实时桌面），省掉这次抓屏
        // 截图统一走 ScreenCapture：HDR 屏用 DXGI 桌面复制（系统做 HDR→SDR），失败再回退 GDI
        if (mode != StartMode::Demo) *grab = ScreenCapture::captureOrGdi(sx, sy, sw, sh);
        RunLog::info(wfmt(L"capture: grabbed %llu bytes",
            (unsigned long long)grab->size()));
        if (!app->dq.TryEnqueue([grab, mode, enterArg, simulatedSession]() {
            CaptureShield::arm();   // 抓屏完成后再铺盾牌：不遮挡目标窗口的悬停态
            WinCap::initNow(mode, grab, enterArg, simulatedSession);
        })) {
            // 退出过程中队列已关闭：不留下永远为真的“启动中”，否则之后再也开不了会话。
            g_captureInitPending.store(false, std::memory_order_release);
            RunLog::warn(L"capture: ui queue unavailable, capture start dropped");
        }
    }).detach();
}

void WinCap::initNow(StartMode mode, std::shared_ptr<std::vector<BYTE>> grab,
    const std::wstring& enterArg, bool simulatedSession)
{
    g_captureInitPending.store(false, std::memory_order_release);
    if (winCap) return;   // 抓屏这段空窗里已经开过了
    auto ptr = new WinCap();
    winCap.reset(ptr);
    ptr->simulatedSession_ = simulatedSession;
    RunLog::info(wfmt(L"capture: creating window %dx%d", (int)ptr->w, (int)ptr->h));
    ptr->enterArg_ = enterArg;   // 一次性命令行入口，随本会话生命周期
    // 初始属性：默认显示光标（每次会话开始时按设置重置）
    if (auto* s = Setting::get()) {
        ptr->showCursor = s->getToolDesignInt(ToolKey::ShowCursor, DesignKey::Enabled, 0) != 0;
        // 截图翻译的目标语言不记忆：每次开始新的截图会话都恢复「自动」。
        // 用户本次截图里选了语言后 retranslateSelection 不会重置它（这里只在会话初始化走一次）。
        s->setCapTranslateTargetLang(L"auto");
    }
    ptr->cutMask = std::make_unique<CutMask>(ptr);
    // 选区挪动 → 通知录制侧把裁剪框一起平移（拖拽/鼠标跟随/方向键/滚轮全走 CutMask 这一处）
    ptr->cutMask->onRectMoved = [p = ptr]() { p->onMaskRectChanged(); };
    ptr->pendingGrab_ = std::move(grab);
    // 预置选区：跳过框选，直接进入 Adjust 并显示工具栏
    bool hasPreset = false;
    if (mode == StartMode::Normal && g_pendingRectValid) {
        const bool fromFocusWindow = g_pendingFocusWindow;
        g_pendingRectValid = false;
        g_pendingFocusWindow = false;
        const auto clampf = [](float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); };
        const D2D1_RECT_F rect = D2D1::RectF(
            clampf((float)(g_pendingRect.left - ptr->x), 0.f, ptr->w),
            clampf((float)(g_pendingRect.top - ptr->y), 0.f, ptr->h),
            clampf((float)(g_pendingRect.right - ptr->x), 0.f, ptr->w),
            clampf((float)(g_pendingRect.bottom - ptr->y), 0.f, ptr->h));
        if (rect.right > rect.left && rect.bottom > rect.top) {
            ptr->stage = CapStage::Adjust;
            ptr->cutMask->maskRect = rect;
            ptr->focusWindowCapture_ = fromFocusWindow;
            hasPreset = true;
        }
    }
    if (mode == StartMode::Demo) {
        // 演示画布：不画静帧（实时桌面）、不压暗/不描边/不画控点
        ptr->demoMode = true;
        ptr->hideScreenImg = true;
        ptr->stage = CapStage::Adjust;
        // 标注引擎要求 hasRect() 才给画；选区铺满整屏，但一个像素都不画出来
        ptr->cutMask->maskRect = D2D1::RectF(0.f, 0.f, (float)ptr->w, (float)ptr->h);
        ptr->cutMask->showDim = false;
        ptr->cutMask->showBorder = false;
        ptr->cutMask->showHandles = false;
        ptr->cutMask->hideLabel = true;
    }
    if (mode == StartMode::Normal) {
        // 手动框选，以及关闭静默截图后的全屏 / 重复 / 焦点窗口，都进回溯栈。
        ptr->captureTrailEligible_ = true;
    }
    ptr->createNativeWindow(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, WS_POPUP);
    if (mode == StartMode::Demo) {
        ptr->refresh();
        // 演示画布：局部放大用独立的 16ms 定时器跟随光标（快捷键临时开关 / 录制时按设置显示）
        ptr->setTimer(16, demoMagnifierTimerId);
        ptr->makeDemoToolCap();
        // 「功能设置 → 演示 → 默认工具」：0 渐隐画笔（默认）/ 1 画笔 / 2 无
        const int tool = Setting::get()->getDemoDefaultTool();
        if (tool != 2) {
            ptr->startPenSlot(tool == 0);
            // 默认工具只选中、不展开属性栏：点一下工具才打开属性栏，再点一下才关闭画笔
            if (ptr->toolSub) ptr->toolSub->hideTools();
        }
        // 画布起来后把「鼠标穿透」「隐藏/显示工具栏」挂到全局钩子上（穿透之后焦点就不在本软件了）。
        // 必须在这里（会话真正建立之后）同步：beginDemoCanvas() 中的 init() 会命中"会话已开"
        //   会直接 return，同步却照做，会把手上那个会话的临时全局键换成演示画布这一组。
        syncGlobalCommandKeys(CommandKeys::SurfaceFullscreen);
        KeySimManager::get().setSceneActive(true);
    }
    else if (mode == StartMode::Record) {
        ptr->pendingRecord = true;
        // 从托盘「屏幕录制」进来的：框选阶段起就按单块屏约束（框完直接开录，不能跨屏）
        if (ptr->cutMask) ptr->cutMask->setSingleMonitorMode(true);
    }
    else if (hasPreset) {
        ptr->cutMask->refreshLabel();
        ptr->onMaskRectChanged();
        ptr->refresh();
        ptr->makeToolCap();
        ptr->scheduleCodeScan(true);
    }
    // 演示效果层必须压在普通截图/录屏会话之上；两层都整窗点击穿透，不会挡住工具条操作。
    // 先抬按键提示层、再抬鼠标效果层：中间留给局部放大镜（镜头在鼠标效果层之下）。
    if (WinCap* keys = WinCap::effectsKeyHost()) {
        SetWindowPos(keys->hwnd, HWND_TOPMOST, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (WinCap* fx = WinCap::effectsHost()) {
        SetWindowPos(fx->hwnd, HWND_TOPMOST, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

WinCap* WinCap::get()
{
    return winCap.get();
}

WinCap* WinCap::effectsHost()
{
    return (winCapEffects && !winCapEffects->isClosed) ? winCapEffects.get() : nullptr;
}

WinCap* WinCap::effectsKeyHost()
{
    return (winCapEffectsKey && !winCapEffectsKey->isClosed) ? winCapEffectsKey.get() : nullptr;
}

void WinCap::beginFeatureDemoEffects()
{
    if (winCapEffects && !winCapEffects->isClosed) return;
    // 上一轮已关闭但延迟释放还没执行：这里直接换新；延迟任务按指针/令牌比对，不会误删新对象。
    winCapEffects.reset();
    winCapEffectsKey.reset();
    auto setup = [](WinCap* p) {
        p->cutMask = std::make_unique<CutMask>(p);
        p->cutMask->onRectMoved = [q = p]() { q->onMaskRectChanged(); };
        p->demoMode = true;
        p->hideScreenImg = true;
        p->stage = CapStage::Adjust;
        p->cutMask->maskRect = D2D1::RectF(0.f, 0.f, (float)p->w, (float)p->h);
        p->cutMask->showDim = false;
        p->cutMask->showBorder = false;
        p->cutMask->showHandles = false;
        p->cutMask->hideLabel = true;
        p->createNativeWindow(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE
            | WS_EX_TRANSPARENT, WS_POPUP);
        p->setMouseTransparent(true);
    };
    // ① 按键提示层：在镜头下面（与 F3/F2 的 WinCap 画布位置一致），保持可被捕获，
    //    主录制抓到的桌面底图里自然带着按键提示，镜头取景也能看到它。
    auto keys = new WinCap();
    winCapEffectsKey.reset(keys);
    keys->effectsKeyHostMode_ = true;
    setup(keys);
    keys->refresh();
    keys->startKeyOverlay();
    // ② 鼠标效果层（高亮/轨迹/单击/放大光标）：在镜头上面，整体排除捕获。
    //    镜头取景和主录制底图都不会拍到它（不会出现"镜头里又放大一份轨迹"）；
    //    主录制由宿主按状态快照在镜头之后重画，层级与屏幕一致。
    auto ptr = new WinCap();
    winCapEffects.reset(ptr);
    ptr->effectsHostMode_ = true;
    setup(ptr);
    App::excludeFromCapture(ptr->hwnd);
    ptr->refresh();
    ptr->setTimer(16, demoMagnifierTimerId);
    KeySimManager::get().setSceneActive(true);
    // 双击 Ctrl 等「系统按键」原本只在会话窗口存在时生效；效果宿主本身不建捕获会话，
    // 这里按当前会话界面重挂一次，把演示需要的系统按键接进来。
    refreshGlobalCommandKeys();
}

void WinCap::endFeatureDemoEffects()
{
    if (winCapEffects && !winCapEffects->isClosed) {
        winCapEffects->close();
        refreshGlobalCommandKeys();
    }
    if (winCapEffectsKey && !winCapEffectsKey->isClosed)
        winCapEffectsKey->close();
}

// 托盘「屏幕录制」：照常进截图态（找元素 / 框选），框完由 onUp 直接切到录屏
void WinCap::beginRecordPick(bool simulatedSession)
{
    init(StartMode::Record, simulatedSession);
}

// 托盘「演示画布 / 演示模式」：
//   · 画面是**实时的**：不画会话开始时抓的静帧，桌面直接透出来（只留标注）
//   · **没有框选**：不压暗、不描边、不画控点、不画尺寸标签，整屏就是画布
//   · 工具栏按 Fullscreen 布局，默认摆在屏幕顶部居中（拖动/贴边逻辑后续再补）
void WinCap::beginDemoCanvas(bool simulatedSession)
{
    init(StartMode::Demo, simulatedSession);
    // 临时全局键的镜像在 initNow() 的演示分支里做：会话没真正建起来时不能去改钩子上的绑定
}

void WinCap::beginWithRect(const RECT& screenRect, bool focusWindow, bool simulatedSession)
{
    if (winCap) return;
    g_pendingRect = screenRect;
    g_pendingRectValid = true;
    g_pendingFocusWindow = focusWindow;
    init(StartMode::Normal, simulatedSession);
}

namespace {
// 极轻量宿主：只建一个 64×64、不激活、鼠标穿透的小 Ling 窗口 + Tip，
// 把 comctl32/tooltip 的首次初始化提前做掉。不建全屏 Canvas / 交换链，内存代价接近零。
class TipWarmupWindow : public Ling::WinBase
{
public:
    TipWarmupWindow()
    {
        setSize(64.f, 64.f);
        createNativeWindow(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE, WS_POPUP);
    }
    ~TipWarmupWindow() { if (hwnd) close(); }
protected:
    void onCreated() override { tip = std::make_unique<Tip>(this); }
private:
    std::unique_ptr<Tip> tip;
};
}

// 进程空闲时的一次性预热：首次截图慢的大头是 Tip/comctl32 首次初始化（约 150ms），
// 这里用一个隐藏小窗 + Tip 把它提前付掉；tipd2d 再把 D3D/D2D 设备也热掉（约 +15MB，首次 ~48ms）。
// requestedMode 为空时读 SNOWAIR_WARMUP；再为空则默认 "tip"。
void WinCap::warmupOnce(const std::wstring& requestedMode)
{
    if (winCap) return;
    std::wstring modeStr = requestedMode;
    if (modeStr.empty()) {
        wchar_t mode[16]{};
        GetEnvironmentVariableW(L"SNOWAIR_WARMUP", mode, 16);
        modeStr = mode;
    }
    if (modeStr.empty()) modeStr = L"tip";       // 默认只预热 tooltip/comctl32
    if (modeStr == L"off" || modeStr == L"0") return;

    auto host = std::make_unique<TipWarmupWindow>();
    host->close();
    if (modeStr == L"tipd2d") Ling::D2D::get();
}

void WinCap::makeDemoToolCap()
{
    if (!toolCap) {
        clearMainToolUserPlaced();
        toolCap = std::make_unique<ToolCap>(this);
        toolCap->applyDemoLayout();            // 必须在 createNativeWindow 之前换槽位表
        toolCap->createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP);
        toolCap->bindOwner(hwnd);
    }
    layoutTool(toolCap.get());
}

// 「渐隐画笔」/「画笔」：工具栏上并列的一级槽位，底层工具都是 pen，区别只在 isPenFade。
// curId 用槽位 id（laser / pen），标注引擎经 resolveToolId 拿 pen。
// isPenFade 的设定放在 ToolCap::selectAnnotTool → ToolSub::setPenSlotMode，
// 这样截图栏 / 贴图栏 / 演示栏三条路径同一套逻辑（必须在建属性栏之前定好）。
void WinCap::startPenSlot(bool fade)
{
    ensureHistory();                           // 先有 toolSub，isPenFade 才能在建属性栏前定好
    // selectAnnotTool 会按槽位做排他高亮（旧的取消、新的选中）并把 curId 设为该槽位
    startAnnotate(fade ? L"laser" : L"pen");
    // 与旧路径一致：工具样式变了要通知一次（选中的滤镜/文字等按新属性重刷）
    if (toolSub) toolSub->notifyStyleChanged();
}

void WinCap::toggleDemoThrough()
{
    if (!demoMode) return;
    // 快照编辑期间穿透不可用（按钮已置灰）：否则键盘又回到下层应用，Delete / Ctrl+S 会失效
    if (demoSnapshotActive()) return;
    setMouseTransparent(!isMouseTransparent);
    if (toolCap) toolCap->setDemoThroughState(isMouseTransparent);
    refresh();
}

// ---------------- 演示画布：屏幕录制 ----------------
// 演示里的录制不切 CapStage::Video：画布（标注/白板）继续留在屏幕上被录进去，
// CapVideo 只负责采集与编码；属性栏仍挂在演示工具栏下方。
void WinCap::toggleDemoRecorder()
{
	if (!demoMode) return;
	ensureHistory();
	const bool barShown = toolSub && toolSub->demoRecToolsBuilt();
	// 再点一次 = 收起属性栏；录制中收起栏不影响录制，按钮仍保持选中态
	if (barShown) { closeDemoRecBar(); return; }
	// 两个属性栏互斥
	if (toolSub && toolSub->demoSnapToolsBuilt()) closeDemoSnapBar();
	demoRecBarOpen_ = true;
	if (toolCap) toolCap->setDemoRecordState(true);
	if (toolSub) {
		toolSub->bindOwner(hwnd);
		// 属性栏不能出现在录制画面里；录制停止时恢复（见 stopDemoRecording）
		App::excludeFromCapture(toolSub->hwnd);
		toolSub->showDemoRecTools();
	}
	layoutTools();
	refresh();
}

void WinCap::closeDemoRecBar()
{
	demoRecBarOpen_ = false;
	// 录制中收栏不解锁选中态：按钮同时表示"正在录制"
	if (toolCap) toolCap->setDemoRecordState(demoRecRunning_);
	if (toolSub) toolSub->hideTools();
	refresh();
}

// ---------------- 演示画布：快照 ----------------
// 快照 = 冻结的整屏画面（桌面 + 白板）+ 当前标注的深拷贝。
// 选中某个快照后，history->shapes 换成它自己的那一份，标注照常可编辑；
// 切走时再整体 move 回去，所以实时画布的撤销栈与内容都不受影响。
// 快照按钮绿色 = 快照栏开着，或选中了某个快照。
// 两种取消方式不同：有选中时收栏仍保持绿色（还在编辑那张快照）；
// 没选中时收栏就一并取消绿色。
void WinCap::refreshDemoSnapshotButton()
{
	if (toolCap) toolCap->setDemoSnapshotState(demoSnapBarOpen_ || demoSnapshotActive());
}

// 点工具栏 / 属性栏后把键盘焦点拉回会话窗口。
// 这两条栏都是 WS_EX_NOACTIVATE 悬浮窗：点它们不会激活会话窗，键盘焦点却会留在栏上，
// 于是窗口内按键（Delete / Ctrl+S / 「系统按键」）要经栏转发一圈才回来；栏带着线程默认的
// 输入法上下文，字符键还会先被输入法换成 VK_PROCESSKEY —— 表现就是"按了没反应，切一下
// 输入法又好了"。所以点完就当场把焦点还回去，让按键走"直接在画布上按"那条路。
// reclaimForeground=true 只给演示画布用：它本来就该占着前台，前台丢了也要拿回来。
// 截图 / 录屏会话不抢别人的前台，只在"本来就是我们的前台"时把焦点要回来。
void WinCap::refocusSessionWindow(bool reclaimForeground)
{
	if (!hwnd || isMouseTransparent) return;   // 鼠标穿透时键盘归下层应用，不抢
	if (GetForegroundWindow() == hwnd) {
		if (GetFocus() != hwnd) SetFocus(hwnd);
		return;
	}
	if (reclaimForeground) takeForegroundFocus();
}

// 进入快照编辑 = 全屏看冻结画面，这时键盘（Delete / Backspace / Ctrl+S）必须是我们的。
// 鼠标穿透会把键盘交给下层应用，所以临时关掉，并把工具栏的穿透按钮置灰（表示暂时不可用）；
// 回到实时画布时再恢复用户原来的穿透状态。
void WinCap::suspendDemoThroughForSnapshot()
{
	if (!isMouseTransparent) return;
	demoThroughBeforeSnap_ = true;
	setMouseTransparent(false);
	if (toolCap) {
		toolCap->setDemoThroughState(false);
		toolCap->setDemoThroughDisabled(true);
	}
}

void WinCap::restoreDemoThroughAfterSnapshot()
{
	if (!demoThroughBeforeSnap_) return;
	demoThroughBeforeSnap_ = false;
	if (toolCap) toolCap->setDemoThroughDisabled(false);
	setMouseTransparent(true);
	if (toolCap) toolCap->setDemoThroughState(true);
}

// 抢前台 + 键盘焦点。SetForegroundWindow 可能被前台锁挡下，
// 用「临时置顶再取消」和 AttachThreadInput 两级兜底（与设置窗同招）。
void WinCap::takeForegroundFocus()
{
	if (!hwnd) return;
	SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	if (GetForegroundWindow() != hwnd && !SetForegroundWindow(hwnd)) {
		// 前台锁：借"临时取消置顶再置顶"把窗口顶到前台
		SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
		SetForegroundWindow(hwnd);
		SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
	}
	if (GetForegroundWindow() != hwnd) {
		// 仍被挡：临时共享前台线程的输入队列，抢到焦点后再脱离
		HWND fg = GetForegroundWindow();
		const DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
		const DWORD myThread = GetCurrentThreadId();
		const bool attached = fgThread && fgThread != myThread
			&& AttachThreadInput(fgThread, myThread, TRUE);
		SetForegroundWindow(hwnd);
		if (attached) AttachThreadInput(fgThread, myThread, FALSE);
	}
	SetFocus(hwnd);
}

// 点工具栏「快照」：展开 / 收起快照属性栏（收栏时的绿色规则见上）
void WinCap::toggleDemoSnapshotBar()
{
	if (!demoMode) return;
	ensureHistory();
	if (toolSub && toolSub->demoSnapToolsBuilt()) { closeDemoSnapBar(); return; }
	// 两个属性栏互斥
	if (toolSub && toolSub->demoRecToolsBuilt()) closeDemoRecBar();
	demoSnapBarOpen_ = true;
	if (toolSub) {
		toolSub->bindOwner(hwnd);
		// 属性栏和工具栏都不能出现在快照画面里：打开快照栏期间一直保持「不参与屏幕捕获」
		App::excludeFromCapture(toolSub->hwnd);
		if (toolCap) App::excludeFromCapture(toolCap->hwnd);
		toolSub->showDemoSnapshotTools();
	}
	// 绿色表示"快照栏开着或选中了某个快照"
	refreshDemoSnapshotButton();
	refocusSessionWindow(true);
	layoutTools();
	refresh();
}

void WinCap::closeDemoSnapBar()
{
	demoSnapBarOpen_ = false;
	// 手动收栏只收栏：当前选中的快照保持不动（有选中时按钮仍绿）
	if (toolSub) toolSub->hideTools();
	refreshDemoSnapshotButton();
	// 抓图排除是随快照栏一起开的，收栏时恢复（录制中仍要保持排除）
	if (!demoRecRunning_) {
		if (toolCap) App::clearCaptureExclusion(toolCap->hwnd);
		if (toolSub) App::clearCaptureExclusion(toolSub->hwnd);
	}
	refresh();
}

void WinCap::demoSnapshotDetachSelection()
{
	// 切换/删除前把指向标注的裸指针全部摘掉，避免 move 后悬空
	if (editingText) editingText->finishEdit();
	dropStaleEditingText();
	shapeHover = nullptr;
	newShape = nullptr;
	extraSelection_.clear();
}

ComPtr<ID2D1Bitmap1> WinCap::grabDemoSnapshotBg()
{
	ComPtr<ID2D1Bitmap1> bmp;
	if (!hwnd || w <= 0 || h <= 0) return bmp;
	// 抓图这一帧只留桌面和白板：工具栏/属性栏用「不参与屏幕捕获」标记剔除。
	// 不再 hide/show —— 那样每建一张快照工具栏都会闪一下。
	const bool canExclude = App::supportsCaptureExclusion();
	const bool capVis = toolCap && IsWindowVisible(toolCap->hwnd);
	const bool subVis = toolSub && IsWindowVisible(toolSub->hwnd);
	if (capVis) App::excludeFromCapture(toolCap->hwnd);
	if (subVis) App::excludeFromCapture(toolSub->hwnd);
	// 老系统不支持该标记时只能退回隐藏（会闪一下，但没有别的办法）
	const bool capHidden = capVis && !canExclude;
	const bool subHidden = subVis && !canExclude;
	if (capHidden) toolCap->hide();
	if (subHidden) toolSub->hide();
	snapshotCapturing_ = true;
	layout();
	DwmFlush();
	auto pixels = Util::captureScreen((int)x, (int)y, (int)w, (int)h);
	snapshotCapturing_ = false;
	if (capHidden) toolCap->show();
	if (subHidden) toolSub->show();
	// 恢复排除标记：录制中、快照属性栏开着时本来就该保持排除
	if (capVis && !capHidden && !demoRecRunning_ && !demoSnapBarOpen_) App::clearCaptureExclusion(toolCap->hwnd);
	if (subVis && !subHidden && !demoRecRunning_ && !demoSnapBarOpen_) App::clearCaptureExclusion(toolSub->hwnd);
	if (!pixels.empty())
		App::createBitmapFromBGRA((int)w, (int)h, pixels, bmp.GetAddressOf());
	refresh();
	return bmp;
}

void WinCap::createDemoSnapshot()
{
	if (!demoMode) return;
	ensureHistory();
	auto snap = std::make_unique<DemoSnapshot>();
	if (demoSnapshotActive() && demoSnaps_[demoSelSnap_]) {
		// 在某个快照上再建：沿用当前冻结画面（不重抓，避免把编辑中的标注拍进去）
		snap->bg = demoSnaps_[demoSelSnap_]->bg;
	}
	else {
		snap->bg = grabDemoSnapshotBg();
	}
	if (!snap->bg) return;
	snap->shapes = cloneShapesForHost(this, history->shapes);
	demoSnaps_.push_back(std::move(snap));
	demoSnapsDirty_ = true;
	// 不自动选中：实时画布保持原样
	if (toolSub) toolSub->refreshDemoSnapshot();
	refresh();
}

void WinCap::demoSnapshotReturnToLive()
{
	if (demoSelSnap_ < 0 || !history) return;
	demoSnapshotDetachSelection();
	demoSnaps_[demoSelSnap_]->shapes = std::move(history->shapes);
	history->shapes = std::move(demoLiveShapes_);
	demoSelSnap_ = -1;
	// 回到实时画布：恢复进入快照前的穿透状态（如果原来是开着的）
	restoreDemoThroughAfterSnapshot();
	refreshDemoSnapshotButton();
	refresh();
}

void WinCap::selectDemoSnapshot(int index)
{
	if (!demoMode || !history) return;
	const int n = (int)demoSnaps_.size();
	if (index < 0 || index >= n) return;
	if (index == demoSelSnap_) {
		demoSnapshotReturnToLive();
		refocusSessionWindow(true);
		if (toolSub) toolSub->refreshDemoSnapshot();
		return;
	}
	// PPT 放映窗会盖住冻结画面，先结束放映
	if (demoBoard_.mode == DemoBoard::Mode::Ppt) demoBoardStopPpt();
	demoSnapshotDetachSelection();
	if (demoSelSnap_ < 0) demoLiveShapes_ = std::move(history->shapes);
	else demoSnaps_[demoSelSnap_]->shapes = std::move(history->shapes);
	history->shapes = std::move(demoSnaps_[index]->shapes);
	demoSelSnap_ = index;
	// 快照编辑期间键盘必须归画布：穿透开着就先临时关掉（按钮置灰）
	suspendDemoThroughForSnapshot();
	// 绿色 = 快照栏开着或已选中某个快照
	refreshDemoSnapshotButton();
	refocusSessionWindow(true);
	if (toolSub) toolSub->refreshDemoSnapshot();
	refresh();
}

void WinCap::deleteDemoSnapshot()
{
	if (!demoMode || !history) return;
	const int n = (int)demoSnaps_.size();
	if (demoSelSnap_ < 0 || demoSelSnap_ >= n) return;
	demoSnapshotDetachSelection();
	// 正在编辑的这份标注随快照一起丢弃；先断开 history 的引用再释放
	history->shapes.clear();
	demoSnaps_.erase(demoSnaps_.begin() + demoSelSnap_);
	demoSnapsDirty_ = true;
	history->shapes = std::move(demoLiveShapes_);
	demoSelSnap_ = -1;
	// 删除后回到实时画布，穿透状态同样要还原
	restoreDemoThroughAfterSnapshot();
	refreshDemoSnapshotButton();
	if (toolSub) toolSub->refreshDemoSnapshot();
	refresh();
}

void WinCap::moveDemoSnapshot(int from, int to)
{
	const int n = (int)demoSnaps_.size();
	if (from < 0 || to < 0 || from >= n || to >= n || from == to) return;
	if (from < to) std::rotate(demoSnaps_.begin() + from, demoSnaps_.begin() + from + 1, demoSnaps_.begin() + to + 1);
	else std::rotate(demoSnaps_.begin() + to, demoSnaps_.begin() + from, demoSnaps_.begin() + from + 1);
	// 选中项跟着被拖动的那一项走，其余下标平移
	if (demoSelSnap_ == from) demoSelSnap_ = to;
	else if (from < demoSelSnap_ && demoSelSnap_ <= to) --demoSelSnap_;
	else if (to <= demoSelSnap_ && demoSelSnap_ < from) ++demoSelSnap_;
	// 顺序就是导出顺序：换过序就算有未保存改动
	demoSnapsDirty_ = true;
	// 只重绘不重建网格：拖拽过程中命中测试还要用当前的布局坐标
	if (toolSub) toolSub->refresh();
	refresh();
}

ComPtr<ID2D1Bitmap1> WinCap::demoSnapshotBitmap(int index) const
{
	if (index < 0 || index >= (int)demoSnaps_.size()) return nullptr;
	auto& snap = demoSnaps_[index];
	return snap ? snap->bg : nullptr;
}

ID2D1Bitmap* WinCap::annotSampleBitmap() const
{
	if (demoMode && demoSnapshotActive() && demoSnaps_[demoSelSnap_])
		return demoSnaps_[demoSelSnap_]->bg.Get();
	return screenImg.Get();
}

bool WinCap::annotBlendBackdropAvailable() const
{
	// 长图：预览底图是"当前一屏"的缩放位图，与标注的长图像素坐标不是 1:1；
	// 演示画布：标注画在白板上，底图不是 screenImg；录屏：screenImg 已释放。
	// 这几种情况都回退普通半透明笔迹。
	if (stage == CapStage::Long || demoMode) return false;
	return annotSampleBitmap() != nullptr;
}

bool WinCap::renderDemoSnapshot(int index, std::vector<BYTE>& out, int& outW, int& outH)
{
	if (index < 0 || index >= (int)demoSnaps_.size()) return false;
	auto& snap = demoSnaps_[index];
	if (!snap || !snap->bg) return false;
	auto d2d = Ling::D2D::get();
	auto ctx = d2d ? d2d->deviceContext.Get() : nullptr;
	if (!ctx) return false;
	const auto px = snap->bg->GetPixelSize();
	const UINT32 bw = px.width, bh = px.height;
	if (!bw || !bh) return false;

	D2D1_BITMAP_PROPERTIES1 targetProps{
		.pixelFormat{ D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED) },
		.dpiX{ 96.0f }, .dpiY{ 96.0f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_TARGET }
	};
	ComPtr<ID2D1Bitmap1> target;
	if (FAILED(ctx->CreateBitmap(D2D1::SizeU(bw, bh), nullptr, 0, &targetProps, target.GetAddressOf())))
		return false;

	ctx->SetTarget(target.Get());
	ctx->SetTransform(D2D1::Matrix3x2F::Identity());
	ctx->BeginDraw();
	ctx->Clear(D2D1::ColorF(0, 0.f));
	ctx->DrawBitmap(snap->bg.Get(), D2D1::RectF(0.f, 0.f, (float)bw, (float)bh));
	std::vector<ShapeHighlight*> highlights;
	// 正在编辑的那张：最新标注还在 history 里（切走才回写），导出一律以它为准
	auto& shapes = (demoSnapshotActive() && index == demoSelSnap_ && history)
		? history->shapes : snap->shapes;
	for (auto& shape : shapes) {
		if (!shape || shape->isUndo || shape->isEphemeral()) continue;
		if (auto* h = castAs<ShapeHighlight>(shape.get())) { highlights.push_back(h); continue; }
		shape->paint(ctx);
	}
	ShapeHighlight::paintMerged(ctx, this, highlights);
	HRESULT hr = ctx->EndDraw();
	ctx->SetTransform(D2D1::Matrix3x2F::Identity());
	ctx->SetTarget(nullptr);
	if (FAILED(hr)) return false;

	D2D1_BITMAP_PROPERTIES1 cpuProps{
		.pixelFormat{ D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED) },
		.dpiX{ 96.0f }, .dpiY{ 96.0f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW }
	};
	ComPtr<ID2D1Bitmap1> cpu;
	if (FAILED(ctx->CreateBitmap(D2D1::SizeU(bw, bh), nullptr, 0, &cpuProps, cpu.GetAddressOf())))
		return false;
	if (FAILED(cpu->CopyFromBitmap(nullptr, target.Get(), nullptr))) return false;
	D2D1_MAPPED_RECT mapped{};
	if (FAILED(cpu->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return false;
	out.resize((size_t)bw * bh * 4);
	for (UINT32 y = 0; y < bh; ++y)
		memcpy(out.data() + (size_t)y * bw * 4, mapped.bits + (size_t)y * mapped.pitch, (size_t)bw * 4);
	cpu->Unmap();
	outW = (int)bw;
	outH = (int)bh;
	return true;
}

void WinCap::saveDemoSnapshots()
{
	if (!demoMode || demoSnaps_.empty()) return;
	auto* st = Setting::get();
	const std::wstring ext = Util::extensionFromSaveFormat(st->getSaveFormat());
	// 默认文件名与「截图」一致（手动保存文件名格式的末段），导出时再拼 -1、-2…
	std::wstring defName = Util::previewFileName(
		st->getManualSaveFormat(), Setting::defaultManualSaveFormat(), focusAppName_);
	if (auto slash = defName.find_last_of(L'/'); slash != std::wstring::npos)
		defName = defName.substr(slash + 1);
	const std::wstring first = Util::getImageSaveFilePath(hwnd, ext, defName, Util::lastSaveDir(false));
	if (first.empty()) return;
	if (simulatedSession_) {
		// 功能演示中的演示画布：保存对话框照常弹出，但快照不落盘；
		// 视为已保存，退出演示时不再弹“快照有未保存修改”的确认。
		demoSnapsDirty_ = false;
		refresh();
		return;
	}
	// 用户给的是基础名：实际落盘为 base-1、base-2…（序号与缩略图顺序一致）
	std::filesystem::path base(first);
	if (!base.has_extension()) base += L"." + ext;
	const std::wstring stem = base.parent_path() / base.stem();
	const std::wstring extDot = base.extension().wstring();
	bool savedAny = false;
	bool allOk = true;
	for (size_t i = 0; i < demoSnaps_.size(); ++i) {
		std::vector<BYTE> pixels;
		int bw = 0, bh = 0;
		if (!renderDemoSnapshot((int)i, pixels, bw, bh)) { allOk = false; continue; }
		const std::wstring path = stem + L"-" + std::to_wstring(i + 1) + extDot;
		if (Util::saveToFile(path, bw, bh, pixels.data())) {
			if (!savedAny) Util::rememberSaveDir(false, path);
			savedAny = true;
		}
		else {
			allOk = false;
		}
	}
	// 全部落盘成功才算「已保存」：之后无修改时退出演示不再弹确认
	if (allOk) demoSnapsDirty_ = false;
	refresh();
}

void WinCap::endDemoSnapshotSession()
{
	// 退出演示不需要把穿透"恢复"回来（紧接着 exitDemoCanvas 会统一关掉），
	// 先清标记，避免回来时又把穿透打开一下
	demoThroughBeforeSnap_ = false;
	if (demoSelSnap_ >= 0 && history) demoSnapshotReturnToLive();
	demoSnapshotDetachSelection();
	demoSnaps_.clear();
	demoLiveShapes_.clear();
	demoSelSnap_ = -1;
	demoSnapBarOpen_ = false;
	demoSnapsDirty_ = false;
	refreshDemoSnapshotButton();
	if (!demoRecRunning_) {
		if (toolCap && toolCap->hwnd) App::clearCaptureExclusion(toolCap->hwnd);
		if (toolSub && toolSub->hwnd) App::clearCaptureExclusion(toolSub->hwnd);
	}
}

void WinCap::startDemoRecording()
{
	if (!demoMode || demoRecRunning_ || demoRecFinishing_ || !cutMask) return;
	// 旧画布/旧播放的录制还没完全收尾时不能再开一路：同时跑多套全屏抓屏和编码器会把界面拖死。
	if (CapVideo::hasActiveRecording()) {
		RunLog::info(L"record: ignored (another recording is finishing)");
		return;
	}
	if (!capVideo) capVideo = std::make_unique<CapVideo>(this);
	// 工具栏/属性栏是独立顶层窗：不排除的话会被录进画面
	if (toolCap) App::excludeFromCapture(toolCap->hwnd);
	if (toolSub) App::excludeFromCapture(toolSub->hwnd);
	// 演示录制与普通录屏共用独立单击层：只画特效，不画选框。
	if (!chrome_) chrome_ = std::make_unique<SelectionChrome>(this, false);
	chrome_->place(x, y, (int)w, (int)h);
	App::excludeFromCapture(chrome_->hwnd);
	SetWindowPos(chrome_->hwnd, hwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	setSelChrome(SelChrome::Separate);
	cutMask->hideLabel = true;
	const bool started = demoRecGif_
		? capVideo->startGif()
		: capVideo->startMp4(demoRecAudio_, demoRecMic_);
	if (!started) return;
	if (Setting::get()->getKeyOverlayPos() != Setting::kKeyOverlayNone)
		startKeyOverlay();
	// 单击效果：先记下当前按键，避免「开始录制」这一下被当成第一次点击
	mouseClicks_.clear();
	mouseTrail_ = {};
	mouseHlPos_ = POINT{ -1, -1 };
	{
		const int vks[3]{ VK_LBUTTON, VK_RBUTTON, VK_MBUTTON };
		for (int i = 0; i < 3; ++i)
			mouseBtnDown_[i] = (GetAsyncKeyState(vks[i]) & 0x8000) != 0;
	}
	demoRecRunning_ = true;
	// 开始录制这一刻才按「设置 / 临时开关」决定录制画面里要不要镜头
	if (capVideo) capVideo->setLocalMagnifier(localMagnifierOn());
	demoRecPaused_ = false;
	demoRecElapsed_ = 0;
	setTimer(1000, demoRecTickTimerId);
	if (toolCap) toolCap->setDemoRecordState(true);
	if (toolSub) toolSub->refreshDemoRecState();
	refresh();
}

void WinCap::stopDemoRecordingAsync(
	std::function<void(const RecordFinishResult&, int durationSec)> cb, bool userAbort)
{
	if (!demoRecRunning_) {
		RecordFinishResult empty{};
		if (cb) cb(empty, 0);
		return;
	}
	const int dur = demoRecElapsed_;
	const uint64_t token = sessionToken_;
	const bool abort = userAbort || !cb;
	// 先发收工信号：后面的 stopAsync 还会做收框/清状态，让采集线程并行收尾。
	if (capVideo) capVideo->requestStop();
	killTimer(demoRecTickTimerId);
	stopKeyOverlay();
	setSelChrome(SelChrome::InHost);
	demoRecRunning_ = false;
	demoRecFinishing_ = true;
	demoRecPaused_ = false;
	demoRecElapsed_ = 0;
	mouseClicks_.clear();
	mouseTrail_ = {};
	mouseHlPos_ = POINT{ -1, -1 };
	restoreZoomCursor();
	if (capVideo) capVideo->setCursorHidden(false);
	App::clearCaptureExclusion(toolCap ? toolCap->hwnd : nullptr);
	App::clearCaptureExclusion(toolSub ? toolSub->hwnd : nullptr);
	// 录制中若被别的工具顶掉属性栏，停止后按钮不该再显示选中态
	demoRecBarOpen_ = toolSub && toolSub->demoRecToolsBuilt();
	if (toolCap) toolCap->setDemoRecordState(demoRecBarOpen_);
	if (toolSub) toolSub->refreshDemoRecState();
	refresh();
	// hideHost=false：停止采集后画布必须留在屏幕上（演示模式不能跟着一起隐藏）
	if (!capVideo) {
		demoRecFinishing_ = false;
		if (toolSub) toolSub->refreshDemoRecState();
		if (cb) cb(RecordFinishResult{}, dur);
		return;
	}
	WinCap* w = this;
	capVideo->stopAsync([w, token, cb = std::move(cb), dur](const RecordFinishResult& r) {
		if (WinCap::get() != w || !w->isRecordSessionCurrent(token)) {
			if (!r.path.empty()) DeleteFileW(r.path.c_str());
			return;
		}
		w->demoRecFinishing_ = false;
		if (w->toolSub) w->toolSub->refreshDemoRecState();
		if (cb) cb(r, dur);
		else if (!r.path.empty()) DeleteFileW(r.path.c_str());
	}, false, abort);
}

void WinCap::demoRecToggle()
{
	if (!demoMode) return;
	if (demoRecFinishing_) return;
	if (!demoRecRunning_) {
		// 快捷键直接开录时把属性栏一并摆出来，让计时与暂停/完成可见
		// （工具栏整体被隐藏时不单独冒出来）
		if (!toolHidden && (!toolSub || !toolSub->chromeVisible() || !toolSub->demoRecToolsBuilt()))
			toggleDemoRecorder();
		startDemoRecording();
		return;
	}
	demoRecPaused_ = !demoRecPaused_;
	if (capVideo) capVideo->setPaused(demoRecPaused_);
	if (toolSub) toolSub->refreshDemoRecState();
	refresh();
}

void WinCap::demoRecToggleAudio()
{
	if (demoRecRunning_ || demoRecFinishing_ || demoRecGif_) return;
	demoRecAudio_ = !demoRecAudio_;
	if (toolSub) toolSub->refreshDemoRecState();
}

void WinCap::demoRecToggleMic()
{
	if (demoRecRunning_ || demoRecFinishing_ || demoRecGif_) return;
	demoRecMic_ = !demoRecMic_;
	if (toolSub) toolSub->refreshDemoRecState();
}

void WinCap::demoRecToggleGif()
{
	if (demoRecRunning_ || demoRecFinishing_) return;
	demoRecGif_ = !demoRecGif_;
	if (toolSub) toolSub->refreshDemoRecState();
}

void WinCap::demoRecSaveAs()
{
	if (!demoRecRunning_) return;
	const bool isGif = demoRecGif_;
	stopDemoRecordingAsync([this, isGif](const RecordFinishResult& r, int dur) {
		if (r.path.empty()) return;
		// 与 ToolVideo::saveFile 同一套命名/目录规则；录完留在演示画布
		auto* st = Setting::get();
		std::wstring ext = std::filesystem::path(r.path).extension().wstring();
		if (!ext.empty() && ext[0] == L'.') ext.erase(0, 1);
		if (ext.empty()) ext = isGif ? L"gif" : L"mp4";
		std::wstring defName = Util::previewFileName(
			st->getVideoRecordFormat(), Setting::defaultVideoRecordFormat(), L"");
		if (auto slash = defName.find_last_of(L'/'); slash != std::wstring::npos) defName = defName.substr(slash + 1);
		// 画布是置顶全屏窗：用 hwnd 做 owner，保存框才会压在画布之上且模态
		auto tarPath = Util::getSaveFilePath(hwnd, ext, defName, Util::lastSaveDir(true));
		if (!tarPath.empty() && CopyFileW(r.path.c_str(), tarPath.c_str(), FALSE)) {
			Util::rememberSaveDir(true, tarPath);
			addRecordHistory(tarPath, dur);
		}
		DeleteFileW(r.path.c_str());
		refresh();
	});
}

void WinCap::addRecordHistory(const std::wstring& path, int durationSec)
{
	if (path.empty()) return;
	// 历史封面用收工这一刻的选区画面（HDR 屏走 ScreenCapture，避免 GDI 抓黑）
	int vw = 0, vh = 0;
	std::vector<BYTE> cover;
	if (cutMask) {
		const auto& sel = cutMask->maskRect;
		const int cx = x + (int)sel.left;
		const int cy = y + (int)sel.top;
		const int cw2 = (int)(sel.right - sel.left);
		const int ch2 = (int)(sel.bottom - sel.top);
		if (cw2 > 0 && ch2 > 0) {
			cover = ScreenCapture::captureOrGdi(cx, cy, cw2, ch2);
			if (cover.size() == (size_t)cw2 * (size_t)ch2 * 4) { vw = cw2; vh = ch2; }
			else cover.clear();
		}
	}
	Setting::get()->addHistoryMedia(path, vw, vh, L"record", durationSec, cover);
}

void WinCap::demoRecCancel()
{
	if (!demoRecRunning_) return;
	// 取消 = 不保存 + 留在演示，同时收起属性栏并恢复按钮常态
	closeDemoRecBar();
	stopDemoRecordingAsync([](const RecordFinishResult& r, int) {
		if (!r.path.empty()) DeleteFileW(r.path.c_str());
	}, true);
}

void WinCap::demoRecFinish()
{
	if (!demoRecRunning_) return;
	stopDemoRecordingAsync([this](const RecordFinishResult& r, int dur) {
		if (!r.path.empty()) {
			// 同录屏收尾：先落到「录屏文件路径」，剪贴板贴这份稳定文件
			auto tarPath = Util::commitRecordedFile(r.path);
			Util::addFileToClipboard(tarPath.empty() ? r.path : tarPath);
			// 登记进历史，否则历史页只能按目录扫描把它当「其他」里的用户文件
			if (!tarPath.empty()) addRecordHistory(tarPath, dur);
		}
		exitDemoCanvas();
	});
}

// ---------------- 演示画布：白板背景 ----------------
namespace {
    constexpr float kBoardMin{ 80.f };      // 背景最小宽/高（逻辑）
    constexpr float kBoardGrab{ 10.f };     // 边缘命中带宽（逻辑）
    // 截图选区最小边长（物理像素）：所有确认/导出路径共用这一条规则
    constexpr float kMinCaptureSidePx{ 5.f };
    bool captureRectTooSmall(const D2D1_RECT_F& r)
    {
        return (r.right - r.left) < kMinCaptureSidePx
            || (r.bottom - r.top) < kMinCaptureSidePx;
    }

    bool IsPptPath(const std::wstring& path)
    {
        const size_t dot = path.find_last_of(L'.');
        if (dot == std::wstring::npos) return false;
        std::wstring ext = path.substr(dot);
        for (auto& ch : ext) ch = (wchar_t)towlower(ch);
        return ext == L".ppt" || ext == L".pptx" || ext == L".pptm"
            || ext == L".pps" || ext == L".ppsx"
            || ext == L".dps" || ext == L".dpt";   // WPS 演示自己的格式
    }

    bool LoadBoardBitmap(IWICImagingFactory* wic, ID2D1DeviceContext* d2d, const std::wstring& path,
        ComPtr<ID2D1Bitmap>& out, UINT32& outW, UINT32& outH)
    {
        if (!wic || !d2d) return false;
        ComPtr<IWICBitmapDecoder> dec;
        if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
            WICDecodeMetadataCacheOnDemand, dec.GetAddressOf())) || !dec) return false;
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(dec->GetFrame(0, frame.GetAddressOf())) || !frame) return false;
        ComPtr<IWICFormatConverter> conv;
        if (FAILED(wic->CreateFormatConverter(conv.GetAddressOf())) || !conv) return false;
        if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
        UINT bw = 0, bh = 0;
        if (FAILED(conv->GetSize(&bw, &bh)) || bw == 0 || bh == 0) return false;
        const UINT stride = bw * 4;
        std::vector<BYTE> px((size_t)stride * bh);
        if (FAILED(conv->CopyPixels(nullptr, stride, (UINT)px.size(), px.data()))) return false;
        D2D1_BITMAP_PROPERTIES props{};
        props.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
            D2D1_ALPHA_MODE_PREMULTIPLIED);
        props.dpiX = 96.f;
        props.dpiY = 96.f;
        if (FAILED(d2d->CreateBitmap(D2D1::SizeU(bw, bh), px.data(), stride, &props,
            out.GetAddressOf())) || !out) return false;
        outW = bw;
        outH = bh;
        return true;
    }

    // ---------- PPT 放映：IDispatch 晚绑定 ----------
    // 不引用类型库，按成员名调用；Microsoft PowerPoint 与 WPS 演示（KWPP.Application）共用一套。

    // WPS 的自动化服务经常处于"忙"状态（启动、云同步、模态提示），会直接拒绝调用。
    // 这类 HRESULT 是"稍后重试"的意思，不是真的失败，必须重试，否则表现为"打开没反应"。
    bool PptRetryable(HRESULT hr)
    {
        return hr == RPC_E_CALL_REJECTED || hr == RPC_E_SERVERCALL_RETRYLATER;
    }

    // 排障用：把每一步的 HRESULT 落到 %TEMP%\SnowAir-ppt.log（追加，不影响功能）。
    // 默认关闭：只有设置环境变量 SNOWAIR_PPT_LOG=1 时才写，正常使用不会往临时目录追加日志。
    void PptLog(const wchar_t* fmt, ...)
    {
        static const bool enabled = [] {
            wchar_t value[8]{};
            return GetEnvironmentVariableW(L"SNOWAIR_PPT_LOG", value, _countof(value)) > 0;
        }();
        if (!enabled) return;
        wchar_t body[1024]{};
        va_list ap;
        va_start(ap, fmt);
        vswprintf_s(body, fmt, ap);
        va_end(ap);
        wchar_t tmp[MAX_PATH]{};
        if (!GetTempPathW(MAX_PATH, tmp)) return;
        const std::wstring file = std::wstring(tmp) + L"SnowAir-ppt.log";
        HANDLE h = CreateFileW(file.c_str(), FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t line[1200]{};
        const int n = swprintf_s(line, L"[%02d:%02d:%02d.%03d] %s\r\n",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, body);
        DWORD written = 0;
        if (n > 0) WriteFile(h, line, (DWORD)n * sizeof(wchar_t), &written, nullptr);
        CloseHandle(h);
    }

    bool PptId(IDispatch* obj, const wchar_t* name, DISPID& id)
    {
        if (!obj) return false;
        LPOLESTR n = const_cast<LPOLESTR>(name);
        id = 0;
        HRESULT hr = E_FAIL;
        for (int i = 0; i < 40; ++i) {
            hr = obj->GetIDsOfNames(IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id);
            if (!PptRetryable(hr)) break;
            Sleep(50);
        }
        return SUCCEEDED(hr);
    }

    // args 按书写顺序传入；DISPPARAMS 要逆序，这里翻转，并在调用后统一释放。
    bool PptInvoke(IDispatch* obj, const wchar_t* name, WORD flags,
        std::vector<VARIANT> args, VARIANT* out)
    {
        DISPID id = 0;
        if (!PptId(obj, name, id)) {
            for (auto& a : args) VariantClear(&a);
            return false;
        }
        std::reverse(args.begin(), args.end());
        DISPPARAMS dp{};
        dp.cArgs = (UINT)args.size();
        dp.rgvarg = args.empty() ? nullptr : args.data();
        VARIANT local;
        VariantInit(&local);
        if (out) VariantInit(out);
        HRESULT hr = E_FAIL;
        for (int i = 0; i < 40; ++i) {
            hr = obj->Invoke(id, IID_NULL, LOCALE_USER_DEFAULT, flags, &dp,
                out ? out : &local, nullptr, nullptr);
            if (!PptRetryable(hr)) break;
            Sleep(50);
        }
        for (auto& a : args) VariantClear(&a);
        if (!out) VariantClear(&local);
        return SUCCEEDED(hr);
    }

    bool PptGet(IDispatch* obj, const wchar_t* name, VARIANT* out)
    {
        return PptInvoke(obj, name, DISPATCH_PROPERTYGET, {}, out);
    }

    bool PptPut(IDispatch* obj, const wchar_t* name, VARIANT value)
    {
        DISPID id = 0;
        if (!PptId(obj, name, id)) { VariantClear(&value); return false; }
        DISPID putId = DISPID_PROPERTYPUT;
        DISPPARAMS dp{};
        dp.rgvarg = &value;
        dp.cArgs = 1;
        dp.rgdispidNamedArgs = &putId;
        dp.cNamedArgs = 1;
        HRESULT hr = E_FAIL;
        for (int i = 0; i < 40; ++i) {
            hr = obj->Invoke(id, IID_NULL, LOCALE_USER_DEFAULT,
                DISPATCH_PROPERTYPUT, &dp, nullptr, nullptr, nullptr);
            if (!PptRetryable(hr)) break;
            Sleep(50);
        }
        VariantClear(&value);
        return SUCCEEDED(hr);
    }

    // 取子对象（属性或返回对象的调用都能覆盖），失败返回空
    ComPtr<IDispatch> PptChild(IDispatch* obj, const wchar_t* name)
    {
        VARIANT v;
        VariantInit(&v);
        ComPtr<IDispatch> child;
        if (PptGet(obj, name, &v) && v.vt == VT_DISPATCH && v.pdispVal)
            child = v.pdispVal;                      // ComPtr 赋值会自动 AddRef
        VariantClear(&v);
        return child;
    }

    // 放映窗 HWND 属性是 Long；个别实现不提供，调用方再回退到枚举 screenClass
    HWND PptWindowOf(IDispatch* show)
    {
        VARIANT v;
        VariantInit(&v);
        HWND h = nullptr;
        if (PptGet(show, L"HWND", &v)) {
            if (v.vt == VT_I4) h = (HWND)(INT_PTR)v.lVal;
            else if (v.vt == VT_I8) h = (HWND)(INT_PTR)v.llVal;
            else if (v.vt == VT_UI4) h = (HWND)(INT_PTR)v.ulVal;
        }
        VariantClear(&v);
        return h;
    }

    ComPtr<IDispatch> PptCreateApp()
    {
        static const wchar_t* kProgIds[] = { L"PowerPoint.Application", L"KWPP.Application" };
        for (auto prog : kProgIds) {
            CLSID clsid{};
            HRESULT hr = CLSIDFromProgID(prog, &clsid);
            PptLog(L"CLSIDFromProgID(%s) hr=0x%08X", prog, hr);
            if (FAILED(hr)) continue;
            ComPtr<IDispatch> app;
            for (int i = 0; i < 40; ++i) {
                hr = CoCreateInstance(clsid, nullptr, CLSCTX_LOCAL_SERVER,
                    IID_PPV_ARGS(app.GetAddressOf()));
                if (!PptRetryable(hr)) break;
                Sleep(50);
            }
            PptLog(L"CoCreateInstance(%s) hr=0x%08X app=%p", prog, hr, app.Get());
            if (SUCCEEDED(hr) && app) return app;
        }
        return nullptr;
    }
}

void WinCap::toggleDemoBoard()
{
    if (!demoMode) return;
    if (!demoBoardActive()) {
        demoBoard_.mode = DemoBoard::Mode::Color;
        demoBoard_.color = 0xFFFFFFFF;             // 默认白色
        demoBoard_.opacity = 100;
        demoBoard_.rect = D2D1::RectF(0.f, 0.f, (float)w, (float)h);
        demoBoard_.adjust = false;
        demoBoard_.pages.clear();
        demoBoard_.page = 0;
        demoBoard_.chips.clear();
        if (toolCap) toolCap->setDemoBoardState(true);
        ensureHistory();
        if (toolSub) toolSub->showBoardTools();
        demoBoardBarOpen_ = true;
        // 打开白板属性栏时临时取消渐隐画笔：用户此时多半是要编辑背景，
        // 留着它会在点背景边缘时落下渐隐笔迹；收起属性栏时再还原。
        if (toolCap && toolCap->curId == L"laser") {
            toolCap->cancelSelect();
            restoreLaserOnBoardBarClose_ = true;
        }
        layoutTools();                              // 属性栏首次显示要靠这里定位/现身
        setMouseTransparent(isMouseTransparent);   // 穿透改为"按点让开"
        refresh();
        return;
    }
    // 已开启：只收/展属性栏，背景保留
    if (!toolSub) return;
    if (toolSub->boardToolsVisible()) {
        toolSub->hideTools();
        demoBoardBarOpen_ = false;
        restoreTemporaryLaser();
    }
    else {
        toolSub->showBoardTools();
        demoBoardBarOpen_ = true;
        if (toolCap && toolCap->curId == L"laser") {
            toolCap->cancelSelect();
            restoreLaserOnBoardBarClose_ = true;
        }
    }
    layoutTools();
    refresh();
}

void WinCap::restoreDemoBoardBar()
{
    // 只有"编辑背景"状态下，选标注工具才算背景标注阶段：工具属性栏是临时替换，
    // 取消工具后要把白板属性栏还回来。平时选标注工具就是直接收起白板属性栏。
    if (!demoMode || !demoBoardActive() || !demoBoard_.adjust || !demoBoardBarOpen_ || !toolSub) return;
    toolSub->showBoardTools();
    layoutTools();
}

void WinCap::restoreTemporaryLaser()
{
    if (!restoreLaserOnBoardBarClose_) return;
    restoreLaserOnBoardBarClose_ = false;
    if (toolCap) toolCap->restoreToolSelection(L"laser");
    refresh();
}

void WinCap::demoBoardClear()
{
    if (!demoBoardActive()) {
        if (toolSub) toolSub->hideTools();
        return;
    }
    demoBoardStopPpt();
    demoBoard_.mode = DemoBoard::Mode::None;
    demoBoardBarOpen_ = false;
    demoBoard_.opacity = 100;
    demoBoard_.adjust = false;
    demoBoard_.dragging = false;
    demoBoard_.pages.clear();
    demoBoard_.page = 0;
    demoBoard_.chips.clear();
    if (toolCap) toolCap->setDemoBoardState(false);
    if (toolSub) toolSub->hideTools();
    restoreTemporaryLaser();
    layoutTools();
    setMouseTransparent(isMouseTransparent);
    refresh();
}

void WinCap::demoBoardSetColor(UINT32 color)
{
    if (!demoMode) return;
    if (demoBoard_.mode == DemoBoard::Mode::Ppt) demoBoardStopPpt();
    if (demoBoard_.mode != DemoBoard::Mode::Color) {
        demoBoard_.pages.clear();
        demoBoard_.page = 0;
        demoBoard_.chips.clear();
        demoBoard_.rect = D2D1::RectF(0.f, 0.f, (float)w, (float)h);
        demoBoard_.adjust = false;
    }
    demoBoard_.mode = DemoBoard::Mode::Color;
    demoBoard_.color = color;
    if (toolCap) toolCap->setDemoBoardState(true);
    if (toolSub && toolSub->boardToolsVisible()) toolSub->refreshBoardState();
    refresh();
}

void WinCap::demoBoardSetOpacity(int percent)
{
    if (!demoMode || !demoBoardActive()) return;
    // 只有纯色背景支持透明度；图片 / PPT 时滑条禁用
    if (demoBoard_.mode != DemoBoard::Mode::Color) return;
    demoBoard_.opacity = std::clamp(percent, 10, 100);
    refresh();
}

void WinCap::demoBoardPickColor(Ling::Button* anchor)
{
    if (!demoMode || !anchor) return;
    const UINT32 cur = demoBoard_.color;
    const int pct = std::clamp((int)std::lround(((cur & 0xFFu) * 100.0) / 255.0), 10, 100);
    // 演示画布的自定义背景色同样用自绘取色板（色板 / 色相 / 透明度 / 色号 / 吸管）
    SettingUi::openColorPicker(this, anchor, cur, pct, 10, 100,
        [this](UINT32 color, int) { this->demoBoardSetColor(color); });
}

void WinCap::demoBoardPickBackground()
{
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(dlg.GetAddressOf()))) || !dlg) return;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
    const COMDLG_FILTERSPEC filters[] = {
        { L"图片", L"*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.gif" },
        { L"演示文稿", L"*.ppt;*.pptx;*.pptm;*.pps;*.ppsx;*.dps;*.dpt" },
    };
    dlg->SetFileTypes(_countof(filters), filters);
    dlg->SetTitle(L"选择背景");
    if (FAILED(dlg->Show(hwnd))) return;
    ComPtr<IShellItemArray> items;
    if (FAILED(dlg->GetResults(items.GetAddressOf())) || !items) return;
    DWORD count = 0;
    items->GetCount(&count);
    std::vector<std::wstring> paths;
    paths.reserve(count);
    for (DWORD i = 0; i < count; ++i) {
        ComPtr<IShellItem> item;
        if (FAILED(items->GetItemAt(i, item.GetAddressOf())) || !item) continue;
        PWSTR file = nullptr;
        if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &file)) || !file) continue;
        paths.emplace_back(file);
        CoTaskMemFree(file);
    }
    if (paths.empty()) return;
    // 只要选了 PPT 就按 PPT 处理（忽略同批图片）
    for (const auto& p : paths) {
        if (IsPptPath(p)) { demoBoardStartPpt(p); return; }
    }
    demoBoardLoadImages(paths);
}

void WinCap::demoBoardToggleAdjust()
{
    if (!demoMode || !demoBoardActive()) return;
    if (demoBoard_.mode == DemoBoard::Mode::Ppt) return;   // PPT 暂不支持调整
    demoBoard_.adjust = !demoBoard_.adjust;
    demoBoard_.dragging = false;
    // 退出编辑背景时，背景层标注不能再保持选中（平时它不可单独点选）
    if (!demoBoard_.adjust && shapeHover && shapeHover->backgroundLayer)
        clearAnnotSelection();
    if (toolSub && toolSub->boardToolsVisible()) toolSub->refreshBoardState();
    refresh();
}

void WinCap::demoBoardStepPage(int delta)
{
    if (!demoMode || !demoBoardActive() || delta == 0) return;
    if (demoBoard_.mode == DemoBoard::Mode::Ppt) {
        demoBoardForwardKey(delta > 0 ? VK_NEXT : VK_PRIOR);
        return;
    }
    if (demoBoard_.mode != DemoBoard::Mode::Images || demoBoard_.pages.size() < 2) return;
    const int n = (int)demoBoard_.pages.size();
    demoBoard_.page = ((demoBoard_.page + delta) % n + n) % n;
    refresh();
}

D2D1_RECT_F WinCap::demoBoardCurrentRect() const
{
    if (demoBoard_.mode == DemoBoard::Mode::Color) return demoBoard_.rect;
    if (demoBoard_.mode == DemoBoard::Mode::Images && !demoBoard_.pages.empty()) {
        const int i = std::clamp(demoBoard_.page, 0, (int)demoBoard_.pages.size() - 1);
        return demoBoard_.pages[i]->rect;
    }
    return D2D1::RectF(0.f, 0.f, (float)w, (float)h);
}

int WinCap::demoBoardPageIndex() const
{
    return demoBoard_.mode == DemoBoard::Mode::Images ? demoBoard_.page : -1;
}

void WinCap::demoBoardRestoreRect(int page, const D2D1_RECT_F& r)
{
    if (page < 0) {
        demoBoard_.rect = r;
    }
    else if (page < (int)demoBoard_.pages.size() && demoBoard_.pages[page]) {
        demoBoard_.pages[page]->rect = r;
    }
}

bool WinCap::demoBoardContains(POINT client) const
{
    if (!demoBoardActive()) return false;
    // PPT 模式画布不画任何东西（透明），整屏都算"未覆盖"，穿透时鼠标要能点到放映窗
    if (demoBoard_.mode == DemoBoard::Mode::Ppt) return false;
    const auto r = demoBoardCurrentRect();
    return client.x >= r.left && client.x < r.right && client.y >= r.top && client.y < r.bottom;
}

int WinCap::demoBoardEdgeAt(POINT client) const
{
    if (!demoBoard_.adjust || demoBoard_.mode == DemoBoard::Mode::Ppt) return 0;
    const auto r = demoBoardCurrentRect();
    const float grab = kBoardGrab * dpi;
    if (client.x < r.left - grab || client.x > r.right + grab
        || client.y < r.top - grab || client.y > r.bottom + grab) return 0;
    int edge = 0;
    if (std::fabs(client.x - r.left) <= grab) edge |= 1;
    if (std::fabs(client.y - r.top) <= grab) edge |= 2;
    if (std::fabs(client.x - r.right) <= grab) edge |= 4;
    if (std::fabs(client.y - r.bottom) <= grab) edge |= 8;
    return edge;
}

void WinCap::demoBoardUpdateResize(POINT client)
{
    if (!demoBoard_.dragging || !demoBoard_.dragEdge) return;
    D2D1_RECT_F r = demoBoard_.dragRect;
    const float minSize = kBoardMin * dpi;
    if (demoBoard_.dragEdge & 1) r.left = (std::min)((float)client.x, r.right - minSize);
    if (demoBoard_.dragEdge & 4) r.right = (std::max)((float)client.x, r.left + minSize);
    if (demoBoard_.dragEdge & 2) r.top = (std::min)((float)client.y, r.bottom - minSize);
    if (demoBoard_.dragEdge & 8) r.bottom = (std::max)((float)client.y, r.top + minSize);
    r.left = std::clamp(r.left, 0.f, (float)w);
    r.right = std::clamp(r.right, 0.f, (float)w);
    r.top = std::clamp(r.top, 0.f, (float)h);
    r.bottom = std::clamp(r.bottom, 0.f, (float)h);
    if (demoBoard_.mode == DemoBoard::Mode::Color) {
        demoBoard_.rect = r;
    }
    else if (demoBoard_.mode == DemoBoard::Mode::Images && !demoBoard_.pages.empty()) {
        const int i = std::clamp(demoBoard_.page, 0, (int)demoBoard_.pages.size() - 1);
        demoBoard_.pages[i]->rect = r;
    }
    refresh();
}

void WinCap::demoBoardLoadImages(const std::vector<std::wstring>& paths)
{
    demoBoardStopPpt();
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(wic.GetAddressOf())))) return;
    auto d2d = Ling::D2D::get();
    std::vector<std::shared_ptr<DemoBoardPage>> pages;
    pages.reserve(paths.size());
    for (const auto& p : paths) {
        auto page = std::make_shared<DemoBoardPage>();
        page->path = p;
        if (!LoadBoardBitmap(wic.Get(), d2d->deviceContext.Get(), p, page->bmp, page->srcW, page->srcH))
            continue;
        const float bw = (float)page->srcW, bh = (float)page->srcH;
        page->rect = D2D1::RectF(((float)w - bw) * 0.5f, ((float)h - bh) * 0.5f,
            ((float)w + bw) * 0.5f, ((float)h + bh) * 0.5f);
        pages.push_back(page);
    }
    if (pages.empty()) return;
    demoBoard_.pages = std::move(pages);
    demoBoard_.page = 0;
    demoBoard_.mode = DemoBoard::Mode::Images;
    demoBoard_.adjust = false;
    demoBoard_.chips.clear();
    if (toolCap) toolCap->setDemoBoardState(true);
    if (toolSub && toolSub->boardToolsVisible()) toolSub->refreshBoardState();
    refresh();
}

void WinCap::demoBoardStartPpt(const std::wstring& path)
{
    demoBoardStopPpt();
    demoBoard_.pages.clear();
    demoBoard_.page = 0;
    demoBoard_.chips.clear();
    demoBoard_.mode = DemoBoard::Mode::Ppt;
    demoBoard_.adjust = false;
    demoBoard_.pptWnd = nullptr;
    // 先把画布刷成透明（PPT 模式不画背景），再去做可能耗时的 COM 调用，
    // 否则这段时间屏幕上还是上一次的纯色/图片，看起来像"点了没反应"。
    refresh();

    // 用 COM 打开并直接放映：ShellExecute 的 /S 只对老版本/pps 有效，新版 PowerPoint
    // 会老老实实打开编辑窗口，于是没有放映、按键也没有可转发的目标。
    PptLog(L"start path=%s", path.c_str());
    bool launched = false;
    auto app = PptCreateApp();
    if (app) {
        VARIANT vis;
        VariantInit(&vis);
        vis.vt = VT_I4;
        vis.lVal = -1;                             // msoTrue
        PptLog(L"Visible hr=0x%08X", PptPut(app.Get(), L"Visible", vis) ? 0 : E_FAIL);

        auto presentations = PptChild(app.Get(), L"Presentations");
        PptLog(L"Presentations=%p", presentations.Get());
        if (presentations) {
            VARIANT file;
            VariantInit(&file);
            file.vt = VT_BSTR;
            file.bstrVal = SysAllocString(path.c_str());
            VARIANT readOnly;
            VariantInit(&readOnly);
            readOnly.vt = VT_I4;
            readOnly.lVal = -1;                    // 只读，避免改到用户文件
            VARIANT untitled;
            VariantInit(&untitled);
            untitled.vt = VT_I4;
            untitled.lVal = 0;                     // 保留原文件名
            VARIANT withWin;
            VariantInit(&withWin);
            withWin.vt = VT_I4;
            withWin.lVal = -1;                     // 带窗口打开，退放映后就是普通窗口

            VARIANT opened;
            VariantInit(&opened);
            ComPtr<IDispatch> pres;
            const bool openOk = PptInvoke(presentations.Get(), L"Open", DISPATCH_METHOD,
                { file, readOnly, untitled, withWin }, &opened);
            PptLog(L"Open ok=%d vt=%d", openOk ? 1 : 0, opened.vt);
            if (openOk && opened.vt == VT_DISPATCH && opened.pdispVal) pres = opened.pdispVal;
            VariantClear(&opened);

            if (pres) {
                auto settings = PptChild(pres.Get(), L"SlideShowSettings");
                PptLog(L"SlideShowSettings=%p", settings.Get());
                if (settings) {
                    // ShowType=1（ppShowTypeSpeaker）：强制整屏放映，不跟随文件里保存的"窗口播放"
                    VariantInit(&vis);
                    vis.vt = VT_I4;
                    vis.lVal = 1;
                    PptLog(L"ShowType hr=0x%08X", PptPut(settings.Get(), L"ShowType", vis) ? 0 : E_FAIL);

                    VARIANT running;
                    VariantInit(&running);
                    const bool runOk = PptInvoke(settings.Get(), L"Run", DISPATCH_METHOD, {}, &running);
                    PptLog(L"Run ok=%d vt=%d", runOk ? 1 : 0, running.vt);
                    if (runOk && running.vt == VT_DISPATCH && running.pdispVal)
                        demoBoard_.pptShow = running.pdispVal;
                    VariantClear(&running);
                    launched = runOk;
                }
            }
        }
        if (launched) {
            demoBoard_.pptApp = app;
            // Run 的返回值不是所有实现都给，取不到就从放映窗集合补
            if (!demoBoard_.pptShow) {
                auto shows = PptChild(app.Get(), L"SlideShowWindows");
                if (shows) {
                    VARIANT idx;
                    VariantInit(&idx);
                    idx.vt = VT_I4;
                    idx.lVal = 1;
                    VARIANT item;
                    VariantInit(&item);
                    if (PptInvoke(shows.Get(), L"Item", DISPATCH_METHOD, { idx }, &item)
                        && item.vt == VT_DISPATCH && item.pdispVal)
                        demoBoard_.pptShow = item.pdispVal;
                    VariantClear(&item);
                }
            }
            if (demoBoard_.pptShow) demoBoard_.pptWnd = PptWindowOf(demoBoard_.pptShow.Get());
            PptLog(L"launched show=%p hwnd=%p", demoBoard_.pptShow.Get(), demoBoard_.pptWnd);
        }
        else {
            // 打开/放映失败：不要留下一个空的 PowerPoint 进程窗口，直接放掉
            demoBoard_.pptShow.Reset();
        }
    }
    if (!launched) {
        // COM 不可用：至少用系统关联把文件打开（不要再写死 POWERPNT.EXE，WPS 机器上没有这个 exe）
        PptLog(L"fallback shell open");
        ShellExecuteW(hwnd, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    // 放映窗口是后创建的 TOPMOST，会把我们盖住：等它出来后再把画布和工具栏抬回最上层
    if (hwnd) setTimer(1200, pptRaiseTimerId);
    if (toolSub && toolSub->boardToolsVisible()) toolSub->refreshBoardState();
    refresh();
}

HWND WinCap::demoBoardPptWindow()
{
    if (demoBoard_.pptWnd && IsWindow(demoBoard_.pptWnd)) return demoBoard_.pptWnd;
    struct Ctx { HWND wnd; } ctx{ nullptr };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        wchar_t cls[64]{};
        if (GetClassNameW(h, cls, 64) <= 0) return TRUE;
        if (!IsWindowVisible(h)) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!proc) return TRUE;
        wchar_t exe[MAX_PATH]{};
        DWORD n = MAX_PATH;
        const bool ok = QueryFullProcessImageNameW(proc, 0, exe, &n) != 0;
        CloseHandle(proc);
        if (!ok) return TRUE;
        std::wstring name = exe;
        const size_t slash = name.find_last_of(L"\\/");
        if (slash != std::wstring::npos) name = name.substr(slash + 1);
        for (auto& ch : name) ch = (wchar_t)towlower(ch);
        if (name != L"powerpnt.exe" && name != L"wpp.exe" && name != L"wps.exe") return TRUE;

        bool accept = _wcsicmp(cls, L"screenClass") == 0;   // PowerPoint 的放映窗
        if (!accept) {
            // WPS 11 的放映窗是 Qt 的 QWidget：没有专用类名，用"无标题 + 铺满整个显示器"识别。
            // 编辑窗有标题、最大化时也只铺满工作区（任务栏还在），两者能区分开。
            if (!Util::windowTitle(h).empty()) return TRUE;
            RECT r{};
            if (GetWindowRect(h, &r)) {
                HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{ sizeof(MONITORINFO) };
                if (GetMonitorInfoW(mon, &mi)) {
                    const RECT& m = mi.rcMonitor;
                    accept = r.left <= m.left + 2 && r.top <= m.top + 2
                        && r.right >= m.right - 2 && r.bottom >= m.bottom - 2;
                }
            }
        }
        if (!accept) return TRUE;
        c->wnd = h;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&ctx));
    demoBoard_.pptWnd = ctx.wnd;
    return ctx.wnd;
}

void WinCap::demoBoardStopPpt()
{
    // 只结束放映，文件保持打开（普通编辑窗口）。释放最后一个自动化引用时
    // WPS 可能把文档一起关掉，所以这里刻意不 Reset pptApp / pptShow。
    bool exited = false;
    if (demoBoard_.pptShow) {
        auto view = PptChild(demoBoard_.pptShow.Get(), L"View");
        if (view) exited = PptInvoke(view.Get(), L"Exit", DISPATCH_METHOD, {}, nullptr);
    }
    PptLog(L"stop ppt exit=%d", exited ? 1 : 0);
    // 只有 COM 没成功退出时才发 Esc 兜底；只发给放映窗，不碰编辑窗口
    if (!exited) {
        HWND h = demoBoard_.pptWnd;
        if (!h || !IsWindow(h)) h = demoBoardPptWindow();
        if (h && IsWindow(h)) {
            PostMessageW(h, WM_KEYDOWN, VK_ESCAPE, 0);
            PostMessageW(h, WM_KEYUP, VK_ESCAPE, 1);
        }
    }
    demoBoard_.pptWnd = nullptr;
}

void WinCap::demoBoardForwardKey(UINT key)
{
    // 放映窗有焦点时本来就能收到 PgUp/PgDn；焦点在画布上时由这里代翻页
    if (demoBoard_.pptShow) {
        auto view = PptChild(demoBoard_.pptShow.Get(), L"View");
        if (view && PptInvoke(view.Get(), key == VK_NEXT ? L"Next" : L"Previous",
            DISPATCH_METHOD, {}, nullptr)) return;
    }
    HWND h = demoBoardPptWindow();
    if (!h || !IsWindow(h)) return;
    PostMessageW(h, WM_KEYDOWN, key, 0);
    PostMessageW(h, WM_KEYUP, key, 1);
}

void WinCap::paintDemoBoard(ID2D1DeviceContext* ctx)
{
    if (!ctx || !demoBoardActive()) return;
    auto d2d = Ling::D2D::get();
    if (!brushBoard_) {
        d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0.f, 0.f, 0.f, 1.f),
            brushBoard_.GetAddressOf());
    }
    if (!brushBoard_) return;

    if (demoBoard_.mode == DemoBoard::Mode::Color) {
        auto c = Ling::Color(demoBoard_.color).getD2DColor();
        c.a *= std::clamp(demoBoard_.opacity, 10, 100) / 100.f;
        brushBoard_->SetColor(c);
        ctx->FillRectangle(demoBoard_.rect, brushBoard_.Get());
    }
    else if (demoBoard_.mode == DemoBoard::Mode::Images && !demoBoard_.pages.empty()) {
        const int i = std::clamp(demoBoard_.page, 0, (int)demoBoard_.pages.size() - 1);
        auto& pg = demoBoard_.pages[i];
        if (pg && pg->bmp)
            ctx->DrawBitmap(pg->bmp.Get(), pg->rect, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
    // PPT：画布保持透明，露出下面 PowerPoint 的放映窗口

    // 底部页码（仅多图）
    demoBoard_.chips.clear();
    if (demoBoard_.mode == DemoBoard::Mode::Images && demoBoard_.pages.size() > 1) {
        const int n = (int)demoBoard_.pages.size();
        const float gap = 4.f * dpi;
        float cw = 26.f * dpi;
        const float chh = 20.f * dpi;
        const float maxW = (float)w * 0.8f;
        if (n * (cw + gap) > maxW)
            cw = (std::max)(14.f * dpi, (maxW - gap * (n - 1)) / n);
        const float total = n * cw + (n - 1) * gap;
        float x = ((float)w - total) * 0.5f;
        const float y = (float)h - 34.f * dpi;
        for (int i = 0; i < n; ++i) {
            const D2D1_RECT_F r{ x, y, x + cw, y + chh };
            demoBoard_.chips.push_back(r);
            const bool active = (i == demoBoard_.page);
            brushBoard_->SetColor(active ? D2D1::ColorF(0x34C759, 1.f)
                : D2D1::ColorF(0.f, 0.f, 0.f, 0.55f));
            ctx->FillRoundedRectangle(D2D1::RoundedRect(r, chh * 0.5f, chh * 0.5f),
                brushBoard_.Get());
            auto layout = d2d->makeTextLayout(std::to_wstring(i + 1), 11.f * dpi, cw, chh);
            if (layout) {
                layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                ctx->DrawTextLayout(D2D1::Point2F(r.left, r.top), layout.Get(),
                    active ? brushBg.Get() : brushText.Get());
            }
            x += cw + gap;
        }
    }

    // 编辑背景：只描一圈 2px 的边提示（贴内侧），不再画八个控点
    if (demoBoard_.adjust && demoBoard_.mode != DemoBoard::Mode::Ppt) {
        const auto r = demoBoardCurrentRect();
        const float bw = 2.f * dpi;               // 描边宽度（逻辑 2px）
        brushBoard_->SetColor(D2D1::ColorF(0x34C759, 1.f));
        // 描边以路径为中线，向内缩半个线宽，保证整条线都落在背景内侧
        ctx->DrawRectangle(D2D1::RectF(r.left + bw * 0.5f, r.top + bw * 0.5f,
            r.right - bw * 0.5f, r.bottom - bw * 0.5f), brushBoard_.Get(), bw);
    }
}


void WinCap::resetDemoCanvas()
{
    // 走 clearAllShapes：先断开 shapeHover/editingText 再释放，否则下一个工具栏点击
    // （onClick 里要读 hasSelectedAnnot）就会在已释放对象上做虚调用 → 闪退
    // 编辑背景关闭时保留背景层标注；打开时连背景层一起清
    clearAllShapes(!demoBoard_.adjust);
    newShape = nullptr;
    refresh();
}

// 退出演示的统一入口：有快照时先确认，避免点 ✕ / 按 Esc 时把未保存的快照一起清掉
void WinCap::requestExitDemoCanvas()
{
	// 正在编码收尾：先让这一次的完成/另存为走完，不能现在把会话销毁让回调丢结果。
	if (demoRecFinishing_) return;
	// 没有快照、或快照都已保存且之后没改过：直接退出，不打扰
	if (!demoMode || demoSnaps_.empty() || !demoSnapsDirty_) { exitDemoCanvas(); return; }
    // 确认框本身盖住宿主窗口，弹框期间不会重复触发
    if (SettingUi::ConfirmDialog::isOpen()) return;
    // 弹框期间把 Esc 让出来：这一次 Esc 只用来取消弹框，不能再让画布收到同一个按键
    const bool hadEsc = CaptureEsc::isOwner(hwnd);
    if (hadEsc) CaptureEsc::release(hwnd);
    SettingUi::ConfirmDialog::ask(this,
        Lang::get(L"snapshot.exitConfirm"),
        [this, hadEsc](bool yes) {
            if (yes) exitDemoCanvas();
            else if (hadEsc) CaptureEsc::claim(hwnd);   // 取消：恢复 Esc 的原有职责
        },
        Lang::get(L"setting.confirm"), Lang::get(L"setting.cancel"));
}

void WinCap::exitDemoCanvas()
{
	if (demoRecFinishing_) return;
    // 还在录制就按「取消」收工：异步丢弃临时文件，不拖住退出
    if (demoRecRunning_) {
        stopDemoRecordingAsync([](const RecordFinishResult& r, int) {
            if (!r.path.empty()) DeleteFileW(r.path.c_str());
        }, true);
    }
    demoRecBarOpen_ = false;
    // 退出演示：PPT 还在放映就先结束放映（文件保持打开，不关 PowerPoint）
    demoBoardStopPpt();
    // 快照只活在本会话：先回到实时，再连冻结位图一起释放
    endDemoSnapshotSession();
    // 关闭白板/演示前，把开栏时临时取消的渐隐画笔还原
    restoreTemporaryLaser();
    demoBoard_.mode = DemoBoard::Mode::None;
    // 穿透状态下退出：先把命中样式恢复回来，再按安全顺序清标注并关窗
    setMouseTransparent(false);
    clearAllShapes();
    close();
}

void WinCap::selectFullScreenRect()
{
    if (!cutMask) return;
    cutMask->maskRect = D2D1::RectF(0.f, 0.f, (float)w, (float)h);
    enterAdjustSelection();
    // 选区被整块换掉：识别/翻译浮层对不上新选区了（见 onMaskRectChanged）
    onMaskRectChanged();
    makeToolCap();
}

void WinCap::dispose()
{
    // 同 WinSetting::dispose：~WinBase 不销毁 HWND，退出前必须先关窗，否则残留空白窗
    if (winCap && winCap->hwnd) winCap->close();
    winCap.reset();
}

void WinCap::onCreated()
{
    // 输入法会把字符键标记成 VK_PROCESSKEY；子类化后在 Ling 派发前还原成真实按键。
    SetWindowSubclass(hwnd, &WinCap::keySubclassProc, 1, reinterpret_cast<DWORD_PTR>(this));
    // 新一次截图会话：底图换了，OCR / 译文临时缓存一并作废
    g_ocrCacheValid = false;
    g_trCacheValid = false;
    // 底图：优先用工作线程抓好的 BGRA（init 里已抓完，UI 线程只做 CreateBitmap）；
    // 失败/未就绪则兜底同步抓一次。演示画布不画静帧，直接跳过。
    if (pendingGrab_ && !pendingGrab_->empty()) {
        App::createBitmapFromBGRA((int)w, (int)h, *pendingGrab_, &screenImg);
    }
    else if (!hideScreenImg) {
        App::get()->takeScreenShot((int)x, (int)y, (int)w, (int)h, &screenImg);
    }
    if (captureTrailEligible_) initCaptureTrail();
    pendingGrab_.reset();
    // 「显示光标」快照：必须在窗口显示前抓，否则抓到的是覆盖窗自己的光标
    // 功能演示效果宿主不画光标、不建会话，不需要抓快照。
    if (!effectsKeyHostMode_) captureCursorSnapshot();
	auto d2d = Ling::D2D::get();
    // 画布铺满窗口，走 swap chain（双缓冲）后端，避免调整选区时整帧闪烁
    canvas = body->makeChild<Ling::Canvas>();
    canvas->enableSwapChain();
    canvas->setSizePercent(100.f, 100.f);
    // Tip 改为懒创建（见 updateInfoBarTip）：首次截图不再为 comctl32/tooltip 首次初始化付 150ms。
    // 启动后的 SNOWAIR_WARMUP 预热仍会提前创建 Tip，工具栏自己的 Tip 不受影响。
    d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), brushText.GetAddressOf());
    d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(1.f, 1.f, 1.f, 0.75f), brushMuted.GetAddressOf());
    d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(1.f, 1.f, 1.f, 0.45f), brushHint.GetAddressOf());
    d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0x1E1E1F), brushBg.GetAddressOf());
    d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0, 0.f, 0.f, 0.24f), brushShadow.GetAddressOf());
    d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0x34C759), crossBrush.GetAddressOf());
    POINT pos;
    GetCursorPos(&pos);
    ScreenToClient(hwnd, &pos);
    setPixPos(pos);
    show();
    if (effectsHostMode_ || effectsKeyHostMode_) {
        // 功能演示的效果宿主只是视觉层：不抢前台焦点、不接管 Esc，
        // 也不注册截图/录屏会话的全局键，避免干扰用户正在操作的应用。
        refresh();
        return;
    }
    // 覆盖窗必须真的拿到键盘焦点：热键唤起截图时前台仍属于其他进程，不主动抢焦点的话
    // Ctrl+C（取色）/ 方向键 / Enter 这些窗口内按键全都送不到这里。
    takeForegroundFocus();
    CaptureEsc::claim(hwnd);
    setAnnotTextImeEnabled(hwnd, false);
    // 会话一建立就把「窗口内按键」挂到键盘钩子上（无修饰键的系统按键在中文输入法下会被
    // 输入法直接吃掉，窗口收不到 WM_KEYDOWN，只能回到钩子上按物理键位判定）。
    // 这里只挂 capture 这一组；长截图 / 录屏 / 演示画布进入各自阶段时会再同步一次。
    syncGlobalCommandKeys(CommandKeys::SurfaceCapture);
    // 窗口已能接收鼠标事件：补发无窗口期间被捕获保护层丢弃的按下事件（仍在按下则继续拖动）
    CaptureShield::drain(hwnd);
}

// 选区控件渲染归属的唯一写入口：其他功能只声明所需模式，
// 不直接创建或隐藏 chrome_，也不设置临时抑制标志，避免状态残留导致视觉选区与逻辑选区不一致。
void WinCap::setSelChrome(SelChrome mode)
{
	if (selChrome_ == mode) return;
	selChrome_ = mode;
	if (mode == SelChrome::InHost) {
		if (chrome_) {
			if (chrome_->hwnd) chrome_->hide();
			chrome_.reset();
		}
	}
	else if (mode == SelChrome::Suppressed) {
		if (chrome_ && chrome_->hwnd) chrome_->hide();
	}
	else {
		if (!chrome_ && cutMask) {
			chrome_ = std::make_unique<SelectionChrome>(this);
			chrome_->place(x, y, (int)w, (int)h);
			App::excludeFromCapture(chrome_->hwnd);
			SetWindowPos(chrome_->hwnd, hwnd, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		}
		else if (chrome_ && chrome_->hwnd) chrome_->show();
	}
}

// 进入普通选区调整态（含截图回溯）的唯一入口：视觉选区与逻辑选区在这里一次对齐。
void WinCap::enterAdjustSelection()
{
	setSelChrome(SelChrome::InHost);
	stage = CapStage::Adjust;
	isPress = false;
	selectDragging_ = false;
	if (cutMask) {
		cutMask->showDim = true;
		cutMask->showBorder = true;
		cutMask->showHandles = true;
		cutMask->hideLabel = false;
		cutMask->refreshLabel();
	}
	refresh();
}

void WinCap::layout()
{
    Ling::WinBase::layout();    if (!canvas) return;
    auto ctx = canvas->startPaint();
    if (!ctx) return;
    ctx->Clear(0);
    D2D1_RECT_F destRect = D2D1::RectF(0, 0, (float)w, (float)h);
    // 选中快照时整屏换成那张冻结画面（白板已经烘焙进去，不再重画实时白板）
    ID2D1Bitmap1* snapBg = nullptr;
    if (demoMode && demoSnapshotActive()) {
        auto b = demoSnapshotBitmap(demoSelSnap_);
        snapBg = b.Get();
    }
    if (snapBg) {
        ctx->DrawBitmap(snapBg, destRect);
    }
    else if (!hideScreenImg) {
        ctx->DrawBitmap(screenImg.Get(), destRect);
    }
    // 演示画布：白板背景先于标注绘制（PPT 模式不画，露出下面放映窗口）
    if (demoMode && !snapBg) paintDemoBoard(ctx);
    // 压暗先画：标注绘制会切换 transform/clip（尤其文字/滤镜），若压暗后画会被这些状态裁掉。
    // 标注阶段压暗必须常驻，不再受 stage/isPress 的悬停分区影响。
    const bool selInHost = selChrome_ == SelChrome::InHost;
    const bool selSuppressed = selChrome_ == SelChrome::Suppressed;
    const bool predim = annotLive && !demoMode && selInHost && stage != CapStage::Long;
    if (predim && cutMask) {
        const bool recording = pendingRecord || stage == CapStage::Video;
        cutMask->showDim = !recording;
        cutMask->paintDimLayer(ctx);
    }
    // 标注在底图上、暗色遮罩下：选区外被压暗，洞内正常显示（与「全屏纸+导出裁切」一致）
    // 长图选区大图由 CapLong 后画，标注需叠在其上
    if (!snapshotCapturing_ && (annotLive || (stage == CapStage::Video && hasAnnotShapes()))) {
        if (stage != CapStage::Long) paintShapes(ctx);
    }
    if (!snapshotCapturing_ && !selSuppressed && annotLive
        && (sizePreviewHold || GetTickCount64() < sizePreviewPulseUntil))
		paintSizePreview(ctx);
    // 查找元素悬停：仅描边；已框选/标注中：截图选区控点一直显示
    // 演示模式不画遮罩的任何部件（不压暗、不描边、不控点、不标签）—— 整屏就是画布
    if (cutMask && !demoMode && selInHost) {
        const bool findHover = (stage == CapStage::Select && !isPress);
        // 录屏相关阶段不压暗：框选录制区域时要能看清整屏（不然选到屏幕上的什么都看不准），
        // 录起来之后选区外也保持原样。pendingRecord = 托盘「屏幕录制」进来、还没框完这一段。
        const bool recording = pendingRecord || stage == CapStage::Video;
        cutMask->showDim = !findHover && !recording;
        // 拖选区时不画控点，少一圈 FillRectangle（对齐跟手）
        const bool editingSel = isPress && (stage == CapStage::Adjust || maskDragging
            || videoCanAdjust() || (stage == CapStage::Select));
		// 长图：真正开始滚动前仍可二次调整选区；开始（含暂停/编辑）后锁定
        const bool longEdit = stage == CapStage::Long && capLong && capLong->isEditMode();
		const bool longIdle = stage == CapStage::Long && capLong
			&& capLong->canAdjustSelection() && !longEdit;
        cutMask->showHandles = !editingSel && !longEdit
			&& (stage == CapStage::Adjust || videoCanAdjust() || longIdle);
		if (stage == CapStage::Long && capLong)
			cutMask->hideLabel = !capLong->canAdjustSelection();
		// 偏移滚动时不显示绿框（只有悬停预览结果时才恢复）；其它阶段照常显示
		cutMask->showBorder = !(capLong && capLong->isOffsetHidingFrame());
        cutMask->paint(ctx, !predim);
    }
    // 「全屏参考线」：盖在压暗层与选区描边之上、放大镜之下（放大镜后画，避免被细线穿过）
    if (!selSuppressed) paintGuideLines(ctx);
    if (capLong) capLong->paint(ctx);
    if (stage == CapStage::Long && (annotLive || hasAnnotShapes()) && capLong) {
        D2D1_MATRIX_3X2_F oldXform{};
        ctx->GetTransform(&oldXform);
		if (capLong->beginLongPreviewAnnotPaint(ctx, oldXform)) {
			paintShapes(ctx, false);
			capLong->endLongAnnotPaint(ctx, oldXform);
		}
        if (capLong->beginLongAnnotPaint(ctx, oldXform)) {
            paintShapes(ctx);
            capLong->endLongAnnotPaint(ctx, oldXform);
        }
    }
    // 长图：拼接预览/标注会盖在 cutMask 之上，把描边压掉 —— 内容之后补画一遍。
    // 还没开始滚动（仍可调整选区）时内容不会盖住选框，不再补画：否则同一圈线/控点
    // 会画两遍，从截图页切到长图时看起来比原来粗/样式不一致。
	if (stage == CapStage::Long && cutMask && !demoMode && capLong
		&& !capLong->canAdjustSelection() && !capLong->isOffsetHidingFrame())
		cutMask->paintBorderOverlay(ctx);
    // 抓快照这一帧只留桌面和白板：光标/高亮/按键提示都不进冻结画面
    if (!snapshotCapturing_ && !selSuppressed) {
        paintPix(ctx);
        // 支持排除捕获时，鼠标轨迹效果（高亮/线条）与单击效果都改在 SelectionChrome 绘制：
        // 它们不会进入镜头源帧，采集侧在镜头之后按同一时间戳补画，层级是「镜头 < 效果 < 光标」。
        const bool separateMouseFx = selChrome_ == SelChrome::Separate && App::supportsCaptureExclusion();
        if (!separateMouseFx) {
            paintMouseHighlight(ctx);
            paintMouseTrail(ctx);
        }
        if (!separateMouseFx) paintClickRipple(ctx);
        // 放大动画期间系统光标被临时藏起，改由覆盖层画放大的实时光标。
        // 录制中光标只由采集线程画（镜头之后、1:1）：覆盖层再画一份会变成两个光标；
        // 屏幕上的实时预览用的是系统光标本身，不需要这里补。非录制状态才画快照光标。
        const bool recordingSurface = (stage == CapStage::Video && capVideo && capVideo->isRecording())
            || (demoMode && demoRecRunning_);
        if (!zoomCursorHidden_ && !recordingSurface && !FeatureDemo::isActive()
            && !effectsHostMode_ && !effectsKeyHostMode_) paintCursor(ctx);
        if (!separateMouseFx) paintZoomCursor(ctx);
        paintKeyOverlay(ctx);
    }
    canvas->finishPaint();
    // 识别浮层里的"标注镜像"跟着本窗口一起重画（标注一变就同步，避免两个窗口错帧）
    if (toolOcr) toolOcr->repaintOverlay();
    // 录制期：选框 chrome 在独立窗口里，跟着本帧一起重画（同坐标，直接复用 cutMask 几何）
    if (chrome_) chrome_->refresh();
}

void WinCap::applyMaskHitCursor(MaskHit hit)
{
	switch (hit) {
	case MaskHit::TopLeft:
	case MaskHit::BottomRight:
		SetCursor(LoadCursor(nullptr, IDC_SIZENWSE));
		break;
	case MaskHit::TopRight:
	case MaskHit::BottomLeft:
		SetCursor(LoadCursor(nullptr, IDC_SIZENESW));
		break;
	case MaskHit::Top:
	case MaskHit::Bottom:
		SetCursor(LoadCursor(nullptr, IDC_SIZENS));
		break;
	case MaskHit::Left:
	case MaskHit::Right:
		SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
		break;
	case MaskHit::Inside:
		SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
		break;
	default:
		SetCursor(LoadCursor(nullptr, IDC_ARROW));
		break;
	}
}

bool WinCap::hasAnnotShapes() const
{
	if (!history) return false;
	for (auto& s : history->shapes) {
		if (s && !s->isUndo) return true;
	}
	return false;
}

// 视口滤镜（水印 / 包浆 / 高亮）不算"标注"：它们打开的是某个功能，
// 画面上并没有用户画出来的东西。选框的拖移/拖边就看这个判据。
bool WinCap::hasRealAnnotShapes() const
{
	if (!history) return false;
	for (auto& s : history->shapes) {
		if (s && !s->isUndo && !s->isViewportFilter()) return true;
	}
	return false;
}

// 当前工具下选区能不能拖 / 调边：没选工具可以；选了水印/包浆/高亮、
// 且画面上还没有真正的标注时也可以 —— 这样"开了水印但没画标注"还能继续调截图选区。
bool WinCap::selectionAdjustAllowedWithTool() const
{
	const auto tool = getCurToolId();
	if (tool.empty()) return true;
	const bool filterTool = (tool == L"watermark" || tool == L"patina" || tool == L"highlight");
	return filterTool && !hasRealAnnotShapes();
}

bool WinCap::selectionResizeAllowedWithTool() const
{
	const auto tool = getCurToolId();
	return tool.empty() || tool == L"watermark" || tool == L"patina" || tool == L"highlight";
}

// 拖选区 / 拖边过程中让便宜的视口滤镜实时跟手：
//   · 水印：只改覆盖矩形（铺排是画的时候算的），每帧更新没有成本；
//   · 高亮：范围由 viewportOf(win) 现算，本来就跟手，不用管；
//   · 包浆：按新矩形整块重新取样重建位图（rebuild），拖动中每帧重建会卡，
//     这里先不动，松手后 onUp 里的 syncViewportFilters() 会统一重建。
void WinCap::syncViewportFiltersGeometry()
{
	if (!history) return;
	const auto vp = annotContentRect();
	if (vp.right - vp.left < 2.f || vp.bottom - vp.top < 2.f) return;
	for (auto& s : history->shapes) {
		if (!s || s->isUndo) continue;
		if (auto* wm = castAs<ShapeWatermark>(s.get())) wm->setViewport(vp);
	}
}

bool WinCap::beginMaskResize(POINT pos)
{
	if (!cutMask || !cutMask->hasRect()) return false;
	// 演示画布没有"选区"这个概念（铺满整屏、不描边不压暗）：不许拖/调边，
	// 否则一拖就把看不见的选区挪走、还会 setToolChromeHidden 把工具条藏掉
	if (demoMode) return false;
	// 缩放只能由一次新的按下发起：拖动（拖选区/拖标注）过程中经过边缘不触发
	if (isPress || maskDragging || annotMouseDown) return false;
	const auto hit = cutMask->hitTest(pos);
	if (hit == MaskHit::None) return false;
	// 拖边/拖角：包浆/水印/高亮开启、甚至已有标注时也允许缩放；
	// 区内整体平移仍走 selectionAdjustAllowedWithTool（有真正的标注就交给标注层）。
	const bool inside = (hit == MaskHit::Inside);
	if (inside ? !selectionAdjustAllowedWithTool() : !selectionResizeAllowedWithTool()) return false;

	// 画幅已锁定（录屏开录 / 长图滚动）时：一律不许拖边、拖角；
	// 录屏开录后连整体挪动也禁止（见 maskMoveLocked），鼠标事件留给标注层。
	const bool sizeLocked = maskSizeLocked();
	// 锁定画幅时拖边框没有"缩放"语义；长图未滚动/录屏未开录不会走到这里
	bool moveFromBorder = false;
	if (sizeLocked) {
		if (maskMoveLocked()) return false;
		if (isMouseTransparent) return false;
		if (hit != MaskHit::Inside) {
			// 按在已有标注上：这一下是点选/拖动标注，不能被"拖选区"抢走
			// （水印/包浆/高亮是功能不是标注，不参与这个判断）
			if (hasRealAnnotShapes()) {
				const auto img = toImgPos(pos);
				if (probeShapeUnder((float)img.x, (float)img.y, shapeHover)) return false;
			}
			moveFromBorder = true;
		}
	}

	if (hit == MaskHit::Inside) {
		// 识别结果面板开着：整体拖移会把结果一起带走，禁用（边/角缩放仍保留）。
		// 码卡片不拦 —— 它贴在码旁边，不跟着选区走，选区照常能拖。
		if (toolOcr) return false;
		// 区内平移：工具闸门已在函数开头统一判过（水印这类"功能型"工具放行）；
		// 截图与长图还要求未绘制真正的标注，录屏开录后不作要求
		if (sizeLocked) {
			// 开录后：按下的位置是已有标注 → 交给标注层（点选 / 拖动 / 缩放），
			// 否则录制中永远点不中标注（"标注不能二次编辑"的根因就在这里）。
			if (hasRealAnnotShapes()) {
				const auto img = toImgPos(pos);
				if (probeShapeUnder((float)img.x, (float)img.y, shapeHover)) return false;
			}
		}
		else if (hasRealAnnotShapes()) return false;
	}
	else if (hasRealAnnotShapes() && !moveFromBorder && (!getCurToolId().empty() || hasSelectedAnnot())) {
		// 选中了工具、或已经选中了标注时，按下点落在标注上仍归标注处理；
		// 只有空工具且没有选中任何标注时，选框边/角控件才优先于下方标注。
		const auto img = toImgPos(pos);
		if (probeShapeUnder((float)img.x, (float)img.y, shapeHover)) return false;
	}
	maskDragging = true;
	isPress = true;
	SetCapture(hwnd);
	if (moveFromBorder) cutMask->startDragMove(pos);   // 锁定画幅：拖边 = 整体挪动
	else cutMask->startAdjust(pos);
	setPixForMask(pos);
	setToolChromeHidden(true);
	refresh();
	return true;
}

// 双击空白处 = 「复制并退出」。判定口径：
//   · 只在截图 Adjust：录屏/长图/演示画布各有自己的收尾方式；
//   · 命中标注本体/控点/文字 → 交给标注自己的双击手势（进编辑、切端点、选中）；
//   · 命中选区边/角 → 交给 beginMaskResize（拖边缩放优先，不算空白）；
//   · 文字编辑中、刚结束编辑的抑制窗口、正在绘制/拖动 → 不算空白。
// 第一下点击可能已经落了一笔（序号/画笔点）：先撤销它，否则双击手势本身会留在图里。
bool WinCap::canFinishOnBlankDoubleClick(POINT pos)
{
	if (stage != CapStage::Adjust || demoMode) return false;
	if (!cutMask || !cutMask->hasRect()) return false;
	if (editingText || annotMouseDown || newShape || isPress || maskDragging) return false;
	if (GetTickCount64() < annotSuppressUntil) return false;
	if (hasSelectedAnnot()) return false;

	// 先撤掉"双击第一下"刚落的形状，再做空白命中：否则序号/画笔点正好在光标下，
	// hitShapeAt 会把它当成"点到了标注"，这次双击永远完成不了。
	if (prevPressCreatedShape && history && history->canUndo()) {
		prevPressCreatedShape = false;
		history->undo();
	}

	// None = 选区外（全屏都能标注，外面同样是画布）；Inside = 选区内空白。
	// 其余边/角是选区控件，不参与"完成"。
	const MaskHit hit = cutMask->hitTest(pos);
	if (hit != MaskHit::None && hit != MaskHit::Inside) return false;

	const auto img = toImgPos(pos);
	return hitShapeAt((float)img.x, (float)img.y) == nullptr;
}

void WinCap::setToolChromeHidden(bool hidden)
{
	// 按当前阶段只显隐「自己的」工具栏，截图栏与录屏栏互不串台
	if (stage == CapStage::Video) {
		if (capVideo) capVideo->setToolVisible(!hidden);
		return;
	}
	if (stage == CapStage::Long) {
		if (capLong) capLong->setToolVisible(!hidden);
		return;
	}
	if (hidden) {
		if (toolCap) {
			toolCap->hideHoverTip();
			toolCap->hide();
		}
		if (toolSub) toolSub->suspendChrome();
		return;
	}
	if (toolCap) toolCap->show();
	layoutTools();
	if (toolSub && toolSub->hasContent()) {
		RECT winRect{ x, y, x + (int)w, y + (int)h };
		toolSub->resumeChrome(ToolbarChrome::workAreaNear(winRect));
	}
}

BOOL WinCap::setCursor()
{
	POINT pos{};
	GetCursorPos(&pos);
	ScreenToClient(hwnd, &pos);
	// 识别结果面板开着时选区已定：不再给拖移/调边光标，与 beginMaskResize 的闸门一致。
	// 码卡片不在此列 —— 它只是贴在码旁边的一张小卡，不挡画面，选区照常能调。
	const bool panelLocked = (toolOcr != nullptr);

	// 偏移模式：截图选框可上下拖动，光标跟随偏移模式的命中结果
	if (stage == CapStage::Long && capLong && capLong->isOffsetMode()) {
		capLong->setCursor();
		return TRUE;
	}

	// 演示画布调整背景：缩放光标优先于当前绘图工具的光标（画笔/橡皮等会把它盖掉）
	if (demoMode && demoBoardActive() && demoBoard_.adjust) {
		const int e = demoBoard_.dragging ? demoBoard_.dragEdge : demoBoardEdgeAt(pos);
		if (e) {
			const bool h = (e & 1) || (e & 4);
			const bool v = (e & 2) || (e & 8);
			if (h && v) {
				const bool nwse = ((e & 1) && (e & 2)) || ((e & 4) && (e & 8));
				SetCursor(LoadCursor(nullptr, nwse ? IDC_SIZENWSE : IDC_SIZENESW));
			}
			else if (h) SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
			else SetCursor(LoadCursor(nullptr, IDC_SIZENS));
			return TRUE;
		}
	}

	// 码角标：指上去给手型 —— 它是这一版里唯一"浮在画面上还能点"的东西，
	// 没有光标反馈就会被当成装饰
	if (!demoMode && !isPress && !hasAnnotShapes() && cutMask && cutMask->codeHover() >= 0) {
		SetCursor(LoadCursor(nullptr, IDC_HAND));
		return TRUE;
	}

	if (annotLive) {
		if (stage == CapStage::Long && capLong
			&& (capLong->isPreviewPanning() || capLong->isSelViewportPanning()
				|| capLong->hitPreview(pos)
				|| (capLong->isEditMode() && !shapeHover
					&& capLong->hitSelViewport(pos)
					&& (getCurToolId().empty() || !hitShapeAt(
						(float)toImgPos(pos).x, (float)toImgPos(pos).y))))) {
			// 未选中标注：选区内示意可拖浏览（有工具且点在图形上时除外）
			if (capLong->isEditMode() && getCurToolId().empty()
				&& capLong->hitSelViewport(pos)) {
				capLong->setCursor();
				return TRUE;
			}
			if (capLong->isPreviewPanning() || capLong->isSelViewportPanning()
				|| capLong->hitPreview(pos)) {
				capLong->setCursor();
				return TRUE;
			}
		}
		if (maskDragging && cutMask) {
			const auto hit = cutMask->adjustingHit();
			applyMaskHitCursor(hit != MaskHit::None ? hit : cutMask->hitTest(pos));
			return TRUE;
		}
		const auto img = toImgPos(pos);
		const float ix = (float)img.x, iy = (float)img.y;

		// 未选择工具且未选中标注时，选区控件绘制在未选中标注之上，悬停时优先响应控件。
		// 否则覆盖在选区边、角或信息栏上的标注会抢占光标与悬停反馈，
		// 导致选区看似无法拖动，且与按下时控件优先的实际行为不一致。
		const bool longEdit = stage == CapStage::Long && capLong && capLong->isEditMode();
		const bool selResizable = !maskSizeLocked() && selectionResizeAllowedWithTool();
		const bool selMovable = !maskMoveLocked() && !panelLocked
			&& selectionAdjustAllowedWithTool() && !isMouseTransparent
			&& (maskSizeLocked() || !hasRealAnnotShapes());
		if (getCurToolId().empty() && !hasSelectedAnnot()
			&& !demoMode && cutMask && cutMask->hasRect() && !longEdit) {
			if (!isPress && cutMask->hitSizeNumber(pos)) {
				SetCursor(LoadCursor(nullptr, IDC_IBEAM));
				return TRUE;
			}
			if (cutMask->hitInfoControl(pos) != InfoHit::None) {
				SetCursor(LoadCursor(nullptr, IDC_HAND));
				return TRUE;
			}
			const auto hit = cutMask->hitTest(pos);
			if (hit != MaskHit::None && hit != MaskHit::Inside && selResizable) {
				applyMaskHitCursor(hit);
				return TRUE;
			}
		}

		// 1) 已选中标注：控点缩放 / 平移（优先于选区边）
		if (shapeHover && !shapeHover->isUndo && shapeHover != newShape
			&& !shapeHover->isViewportFilter()) {
			if (annotMouseDown) {
				shapeHover->setCursor();
				return TRUE;
			}
			shapeHover->mouseMove(ix, iy);
			if (shapeHover->hoverDraggerIndex >= 0) {
				shapeHover->setCursor();
				return TRUE;
			}
		}

		// 2) 截图选区边/角：悬停即 ↔ ↕（不必等到拖动）
		// 长图编辑态选区已定死，不提供调边光标；演示画布没有可调选区
		// 画幅锁定后不再给缩放光标（避免可拖动的误导）；区内可整体挪动时给四向光标。
		// 这两项须与 beginMaskResize 的闸门一一对应，否则光标与实际可操作性不符。
		// 水印 / 包浆 / 高亮是"功能"不是标注：拖边框缩放不受"有没有标注"影响；
		// 只有区内整体平移才要求没有真正的标注（有标注时按下先归标注层）。
		if (!demoMode && cutMask && cutMask->hasRect() && !longEdit) {
			if (cutMask->hitInfoControl(pos) != InfoHit::None) {
				SetCursor(LoadCursor(nullptr, IDC_HAND));
				return TRUE;
			}
			const auto hit = cutMask->hitTest(pos);
			if (hit != MaskHit::None && hit != MaskHit::Inside && selResizable) {
				// 与 beginMaskResize 一致：按下去会落到已有标注上时，光标给标注而不是拖边
				if (hasRealAnnotShapes() && probeShapeUnder(ix, iy, shapeHover)) {
					applyAnnotCursor();
					return TRUE;
				}
				applyMaskHitCursor(hit);
				return TRUE;
			}
			if (hit == MaskHit::Inside && selMovable) {
				// 区内可以整体拖动选区（没标注 / 只开了水印包浆这类功能）→ 四向"拖拽"光标，
				// 和"没选工具、没有标注"时给的一模一样；不能因为有工具在身就退回普通箭头。
				SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
				return TRUE;
			}
		}
		// 长图编辑且未选中标注：空白处可拖浏览
		if (longEdit && !shapeHover && getCurToolId().empty()
			&& capLong->hitSelViewport(pos)) {
			capLong->setCursor();
			return TRUE;
		}

		// 3) 未选中标注悬停手型 / 工具光标 / 无标注时区内平移
		applyAnnotCursor();
		return TRUE;
	}
	// 演示画布：没开标注会话时画布不可交互，光标固定普通箭头
	if (demoMode) {
		SetCursor(LoadCursor(nullptr, IDC_ARROW));
		return TRUE;
	}
	if (stage == CapStage::Select) {
		// 「全屏参考线」只是十字光标后面的辅助线：系统十字光标本身始终显示。
		SetCursor(LoadCursor(nullptr, IDC_CROSS));
		return TRUE;
	}
	if (stage == CapStage::Long && capLong) {
		capLong->setCursor();
		return TRUE;
	}
	if (stage == CapStage::Adjust && cutMask) {
		// 尺寸数字可点：光标给工字型，告诉用户这里能直接改
		if (!isPress && cutMask->hitSizeNumber(pos)) {
			SetCursor(LoadCursor(nullptr, IDC_IBEAM));
			return TRUE;
		}
		if (!isPress && cutMask->hitInfoControl(pos) != InfoHit::None) {
			SetCursor(LoadCursor(nullptr, IDC_HAND));
			return TRUE;
		}
		if (isPress) {
			const auto hit = cutMask->adjustingHit();
			applyMaskHitCursor(hit != MaskHit::None ? hit : cutMask->hitTest(pos));
		}
		else {
			const auto hit = cutMask->hitTest(pos);
			// 结果面板开着时区内不可拖移，别给出四向光标
			if (panelLocked && hit == MaskHit::Inside)
				SetCursor(LoadCursor(nullptr, IDC_ARROW));
			else
				applyMaskHitCursor(hit);
		}
		return TRUE;
	}
	if (videoCanAdjust() && cutMask) {
		if (!isPress && cutMask->hitInfoControl(pos) != InfoHit::None) {
			SetCursor(LoadCursor(nullptr, IDC_HAND));
			return TRUE;
		}
		if (isPress) {
			const auto hit = cutMask->adjustingHit();
			applyMaskHitCursor(hit != MaskHit::None ? hit : cutMask->hitTest(pos));
		}
		else {
			applyMaskHitCursor(cutMask->hitTest(pos));
		}
		return TRUE;
	}
	SetCursor(LoadCursor(nullptr, IDC_ARROW));
	return TRUE;
}

void WinCap::applyEmptyToolCursor()
{
	// 演示画布没选中工具 = 什么都不做：不该给出"可平移选区"的移动光标
	//（全屏画布"无工具时不拖选区、不重开框选"）
	if (demoMode) {
		SetCursor(LoadCursor(nullptr, IDC_ARROW));
		return;
	}
	POINT pos{};
	GetCursorPos(&pos);
	ScreenToClient(hwnd, &pos);
	if (stage == CapStage::Long && capLong && capLong->isEditMode()
		&& capLong->hitSelViewport(pos)) {
		capLong->setCursor();
		return;
	}
	if (cutMask && cutMask->hasRect()) {
		const auto hit = cutMask->hitTest(pos);
		// 区内：无标注 → 可平移(SizeAll)；**有标注 → 普通箭头**
		//（用户要的：有标注 + 没选工具 = 正常鼠标样式；十字只属于"选了工具"）
		if (hit == MaskHit::Inside) {
			SetCursor(LoadCursor(nullptr, hasAnnotShapes() ? IDC_ARROW : IDC_SIZEALL));
			return;
		}
		if (hit != MaskHit::None) {
			applyMaskHitCursor(hit);
			return;
		}
	}
	// 框还没框 / 点在选区外：保持十字（拖框选、重开选区）
	SetCursor(LoadCursor(nullptr, IDC_CROSS));
}

void WinCap::setPixPos(POINT pos)
{
	setPixPosAt(pos, pos);
}

// 选区上的统一入口：贴边/拖角时把放大镜的取样中心挪到边线上（光标此时可能离边十几像素）
void WinCap::setPixForMask(POINT cur)
{
	setPixPosAt(cur, (cutMask && cutMask->isResizingEdge()) ? cutMask->edgePointNear(cur) : cur);
}

// pos：外壳朝哪边避让的依据（= 光标）；focus：放大镜的取样中心。
// 拖边时 focus 传"边上的点"（见 CutMask::edgePointNear）—— 光标可以在命中带里离边十几像素，
// 以光标为中心的话边线会落在放大镜视野边上，根本没法做 1 像素精修。
void WinCap::setPixPosAt(POINT pos, POINT focus)
{
	// 外壳默认贴在光标**右下角**，与准星留 12 逻辑像素间距（不紧贴十字准星）。
	// 贴边时不能再用「夹回窗口」：截图覆盖窗是整个虚拟桌面（多屏时比一块屏宽得多），
	// 夹的边界可能是另一块屏 —— 表现就是「放大镜跑出屏幕了」。
	// 现在改成：右下放不下就在 左下 / 右上 / 左上 里挑第一个放得下的，能放下就立刻回右下
	//（只避让、不记忆）；四个都放不下（显示器比外壳还小）才退回右下并夹进该显示器。
	POINT sp{ pos.x, pos.y };
	ClientToScreen(hwnd, &sp);
	// 放大镜按取样点（拖边时是边上的点）所在显示器取缩放，而不是宿主窗口的 dpi。
	POINT fsp{ focus.x, focus.y };
	if (!ClientToScreen(hwnd, &fsp)) fsp = sp;
	const float dpiLens = DpiUtil::dpiForPoint(fsp);
	pixLensDpi_ = dpiLens;
	const float gap = kCursorGap * dpiLens;
	const float shellW = kShellW * dpiLens;
	const float shellH = kShellH * dpiLens;

	// 光标所在显示器（屏幕坐标）→ 客户区坐标；再夹一层窗口范围，防止窗口本身比显示器小
	MONITORINFO mi{ sizeof(MONITORINFO) };
	float areaL = 0.f, areaT = 0.f, areaR = w, areaB = h;
	if (GetMonitorInfoW(MonitorFromPoint(sp, MONITOR_DEFAULTTONEAREST), &mi)) {
		POINT tl{ mi.rcMonitor.left, mi.rcMonitor.top };
		POINT br{ mi.rcMonitor.right, mi.rcMonitor.bottom };
		ScreenToClient(hwnd, &tl);
		ScreenToClient(hwnd, &br);
		areaL = (float)tl.x;
		areaT = (float)tl.y;
		areaR = (float)(std::min)(br.x, (LONG)std::lround(w));
		areaB = (float)(std::min)(br.y, (LONG)std::lround(h));
		// 显示器与窗口几乎不重叠（或窄到放不下外壳）：退回整窗范围，别算出负尺寸
		if (areaR - areaL < shellW || areaB - areaT < shellH) {
			areaL = 0.f; areaT = 0.f; areaR = w; areaB = h;
		}
	}

	PixLensBox box{};
	pixLensQuadrant((float)pos.x, (float)pos.y, shellW, shellH, gap,
		areaL, areaT, areaR, areaB, &box);
	pixPos.x = (LONG)std::lround(box.x);
	pixPos.y = (LONG)std::lround(box.y);
	pixFocus = focus;
}

void WinCap::samplePixColor()
{
	if (!screenImg) return;
	const int px = (int)std::clamp(pixFocus.x, 0L, (LONG)std::max(0.f, w - 1.f));
	const int py = (int)std::clamp(pixFocus.y, 0L, (LONG)std::max(0.f, h - 1.f));
	if (px == pixSampleX_ && py == pixSampleY_) return;
	auto d2d = Ling::D2D::get();
	if (!pixSampleBmp_) {
		D2D1_BITMAP_PROPERTIES1 prop{};
		// 必须与底图同格式：原先写死 PREMULTIPLIED，与底图(IGNORE)不一致会令
		// CopyFromBitmap 失败 → 色值恒为黑（"无法识别颜色"的根因）。
		prop.pixelFormat = screenImg->GetPixelFormat();
		prop.bitmapOptions = D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
		screenImg->GetDpi(&prop.dpiX, &prop.dpiY);
		d2d->deviceContext->CreateBitmap(D2D1::SizeU(1, 1), nullptr, 0, &prop, pixSampleBmp_.GetAddressOf());
	}
	if (!pixSampleBmp_) return;
	D2D1_POINT_2U dest{ 0, 0 };
	D2D1_RECT_U src{ (UINT)px, (UINT)py, (UINT)px + 1, (UINT)py + 1 };
	if (FAILED(pixSampleBmp_->CopyFromBitmap(&dest, screenImg.Get(), &src))) return;
	D2D1_MAPPED_RECT mapped{};
	if (FAILED(pixSampleBmp_->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return;
	const BYTE* p = mapped.bits;
	pixColor_ = RGB(p[2], p[1], p[0]);
	pixSampleBmp_->Unmap();
	// 只有真正读到值才记缓存：失败时下帧重试，不会被 -1/旧坐标误跳过
	pixSampleX_ = px;
	pixSampleY_ = py;
}

bool WinCap::copyFrozenSnapshot(POINT& origin, int& width, int& height,
	std::vector<BYTE>& bgra)
{
	if (!screenImg) return false;
	const D2D1_SIZE_U sz = screenImg->GetPixelSize();
	if (sz.width == 0 || sz.height == 0) return false;
	auto d2d = Ling::D2D::get();
	if (!d2d || !d2d->deviceContext) return false;
	D2D1_BITMAP_PROPERTIES1 prop{};
	prop.pixelFormat = screenImg->GetPixelFormat();
	prop.bitmapOptions = D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
	screenImg->GetDpi(&prop.dpiX, &prop.dpiY);
	ComPtr<ID2D1Bitmap1> cpu;
	if (FAILED(d2d->deviceContext->CreateBitmap(sz, nullptr, 0, &prop, cpu.GetAddressOf())) || !cpu)
		return false;
	D2D1_POINT_2U dest{ 0, 0 };
	D2D1_RECT_U src{};
	src.left = 0; src.top = 0; src.right = sz.width; src.bottom = sz.height;
	if (FAILED(cpu->CopyFromBitmap(&dest, screenImg.Get(), &src))) return false;
	D2D1_MAPPED_RECT mapped{};
	if (FAILED(cpu->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return false;
	const size_t rowBytes = (size_t)sz.width * 4;
	if (mapped.pitch < rowBytes) {
		cpu->Unmap();
		return false;
	}
	bgra.resize(rowBytes * sz.height);
	for (UINT y = 0; y < sz.height; ++y) {
		memcpy(bgra.data() + y * rowBytes,
			mapped.bits + (size_t)y * mapped.pitch, rowBytes);
	}
	cpu->Unmap();
	origin = POINT{ x, y };
	width = (int)sz.width;
	height = (int)sz.height;
	return true;
}

std::wstring WinCap::pixColorText() const
{
    const int r = GetRValue(pixColor_), g = GetGValue(pixColor_), b = GetBValue(pixColor_);
    // RGB 模式不写前缀：行的标签已经变成「RGB」，信息区也窄，只留分量
    return pixColorRgb_ ? wfmt(L"%d,%d,%d", (int)r, (int)g, (int)b)
                        : wfmt(L"#%02X%02X%02X", (int)r, (int)g, (int)b);
}

std::wstring WinCap::pixColorCopyText() const
{
    if (!pixColorRgb_) return pixColorText();
    return wfmt(L"rgb(%d,%d,%d)",
        GetRValue(pixColor_), GetGValue(pixColor_), GetBValue(pixColor_));
}

bool WinCap::magnifierVisible() const
{
	// 与 paintPix 完全同一套判据：
	//   框选真正拖动 / 调四边四角 / 查找元素悬停（未按下、未进演示画布）
	if (!screenImg || !cutMask) return false;
	const bool framing = (stage == CapStage::Select && isPress && selectDragging_);
	const bool resizing = cutMask->isResizingEdge()
		&& (maskDragging || ((stage == CapStage::Adjust || videoCanAdjust()) && isPress));
	const bool elementHover = stage == CapStage::Select && !isPress && !demoMode;
	// 还没开始框选（Select 且没有按住鼠标）时按 Ctrl+C 取色：
	// 让放大镜临时露出来显示「复制成功」，随后自动退出
	const bool colorFlash = stage == CapStage::Select && !isPress
		&& GetTickCount64() < pixCopiedUntil_;
	return framing || resizing || elementHover || colorFlash;
}

bool WinCap::screenshotMagnifierScreenRect(RECT& out) const
{
	if (!hwnd || !IsWindow(hwnd) || !magnifierVisible()) return false;
	float d = pixLensDpi_;
	if (d <= 0.f) {
		POINT f{ pixFocus.x, pixFocus.y };
		if (!ClientToScreen(hwnd, &f)) return false;
		d = DpiUtil::dpiForPoint(f);
	}
	POINT tl{ pixPos.x, pixPos.y };
	if (!ClientToScreen(hwnd, &tl)) return false;
	const int sw = (int)std::lround(kShellW * d);
	const int sh = (int)std::lround(kShellH * d);
	if (sw <= 0 || sh <= 0) return false;
	// 外壳下沿还有 1 逻辑像素的投影，一并算进避让范围。
	out = RECT{ tl.x, tl.y, tl.x + sw, tl.y + sh + (LONG)std::lround(d) };
	return out.right > out.left && out.bottom > out.top;
}

void WinCap::paintPix(ID2D1DeviceContext* ctx)
{
	if (!magnifierVisible()) return;
	// 与 setPixPosAt 共用同一个 dpiLens：外壳尺寸、内容倍率、十字和字号必须同源。
	float dpiLens = pixLensDpi_;
	if (dpiLens <= 0.f) {
		POINT p{ pixFocus.x, pixFocus.y };
		dpiLens = ClientToScreen(hwnd, &p) ? DpiUtil::dpiForPoint(p) : dpi;
	}
	const float pad = kPad * dpiLens;
	const float canvas = kCanvas * dpiLens;
	const float shellW = kShellW * dpiLens;
	const float shellH = kShellH * dpiLens;
	const float x0 = (float)pixPos.x, y0 = (float)pixPos.y;
	const float radius = 6.f * dpiLens;

	ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x0, y0 + dpiLens, x0 + shellW, y0 + shellH + dpiLens), radius, radius), brushShadow.Get());
	ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x0, y0, x0 + shellW, y0 + shellH), radius, radius), brushBg.Get());

	const D2D1_RECT_F canvasRect{ x0 + pad, y0 + pad, x0 + pad + canvas, y0 + pad + canvas };
	// 画面区四角给一点点圆角（与外壳同心：外壳半径 6、内缩 pad=4 → 内圆角 2）。
	// 几何/图层缓存复用：只有设备上下文或 dpi 变了才重建，拖动时每帧只是 Push/Pop。
	const float innerRadius = (std::max)(1.f, radius - pad);
	if (!pixClipGeom_ || pixClipCtx_ != ctx || pixClipRadius_ != innerRadius
		|| pixClipDpi_ != dpiLens) {
		pixClipGeom_.Reset();
		pixClipLayer_.Reset();
		pixClipCtx_ = nullptr;
		pixClipRadius_ = 0.f;
		pixClipDpi_ = 0.f;
		auto* d2d = Ling::D2D::get();
		if (d2d && d2d->d2dFactory) {
			const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
				D2D1::RectF(0.f, 0.f, canvas, canvas), innerRadius, innerRadius);
			ComPtr<ID2D1RoundedRectangleGeometry> geom;
			ComPtr<ID2D1Layer> layer;
			if (SUCCEEDED(d2d->d2dFactory->CreateRoundedRectangleGeometry(rr, geom.GetAddressOf()))
				&& SUCCEEDED(ctx->CreateLayer(nullptr, layer.GetAddressOf()))) {
				pixClipGeom_ = geom;
				pixClipLayer_ = layer;
				pixClipCtx_ = ctx;
				pixClipRadius_ = innerRadius;
				pixClipDpi_ = dpiLens;
			}
		}
	}
	bool rounded = false;
	if (pixClipGeom_ && pixClipLayer_ && pixClipCtx_ == ctx && pixClipRadius_ == innerRadius) {
		D2D1_LAYER_PARAMETERS1 lp{};
		lp.contentBounds = D2D1::InfiniteRect();
		lp.geometricMask = pixClipGeom_.Get();
		lp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
		lp.maskTransform = D2D1::Matrix3x2F::Translation(canvasRect.left, canvasRect.top);
		lp.opacity = 1.f;
		lp.layerOptions = D2D1_LAYER_OPTIONS1_NONE;
		ctx->PushLayer(lp, pixClipLayer_.Get());
		rounded = true;
	}
	if (!rounded) {
		// 兜底：几何/图层建不出来时退回旧的直角裁剪（至少能画）
		ctx->PushAxisAlignedClip(canvasRect, D2D1_ANTIALIAS_MODE_ALIASED);
	}
	ctx->FillRectangle(canvasRect, brushBg.Get());

	const float picker = canvas / kScale;
	const float half = picker * 0.5f;
	D2D1_RECT_F src{
		(float)pixFocus.x - half, (float)pixFocus.y - half,
		(float)pixFocus.x + half, (float)pixFocus.y + half
	};
	ctx->DrawBitmap(screenImg.Get(), canvasRect, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &src);

	const float cx = canvasRect.left + canvas * 0.5f;
	const float cy = canvasRect.top + canvas * 0.5f;
	const float stroke = 1.5f * dpiLens;
	ctx->DrawLine(D2D1::Point2F(cx, canvasRect.top), D2D1::Point2F(cx, canvasRect.bottom), crossBrush.Get(), stroke);
	ctx->DrawLine(D2D1::Point2F(canvasRect.left, cy), D2D1::Point2F(canvasRect.right, cy), crossBrush.Get(), stroke);
	if (rounded) ctx->PopLayer();
	else ctx->PopAxisAlignedClip();

	// 色值从底图取样（避免 GetPixel 同步读屏拖垮帧率）
	samplePixColor();
	const auto colorText = pixColorText();
	const auto posText = wfmt(L"%ld, %ld", pixFocus.x, pixFocus.y);

	const float metaLeft = x0 + pad + 2.f * dpiLens;
	const float metaW = canvas - 4.f * dpiLens;
	const float rowH = kRowH * dpiLens;
	const float fontSize = 12.f * dpiLens;
	const float hintSize = 11.f * dpiLens;
	float metaY = y0 + pad + canvas + kMetaGap * dpiLens;
	auto d2d = Ling::D2D::get();

	auto drawRow = [&](float y, const wchar_t* label, const std::wstring& value, ID2D1SolidColorBrush* valueBrush) {
		ComPtr<IDWriteTextLayout> left, right;
		d2d->dwriteFactory->CreateTextLayout(label, (UINT32)wcslen(label), d2d->baseTextFormat.Get(), metaW, rowH, left.GetAddressOf());
		d2d->dwriteFactory->CreateTextLayout(value.data(), (UINT32)value.size(), d2d->baseTextFormat.Get(), metaW, rowH, right.GetAddressOf());
		if (left) {
			left->SetFontSize(fontSize, { 0, UINT32_MAX });
			left->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
			ctx->DrawTextLayout({ metaLeft, y }, left.Get(), brushMuted.Get());
		}
		if (right) {
			right->SetFontSize(fontSize, { 0, UINT32_MAX });
			right->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
			right->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
			ctx->DrawTextLayout({ metaLeft, y }, right.Get(), valueBrush);
		}
	};
	drawRow(metaY, L"坐标", posText, brushText.Get());
	metaY += rowH + 2.f * dpiLens;
	// 行的标签就是色值口径：Hex 模式写「色值」，RGB 模式写「RGB」，值里不再带前缀
	drawRow(metaY, pixColorRgb_ ? L"RGB" : L"色值", colorText, brushText.Get());
	metaY += rowH + 2.f * dpiLens;

	// 复制成功后提示行临时变绿显示「色值复制成功！」，1.5s 后自动恢复
	const bool copied = GetTickCount64() < pixCopiedUntil_;
	const wchar_t* hintStr = copied ? L"色值复制成功！" : L"按 Ctrl+C 复制色值";
	ComPtr<IDWriteTextLayout> hint;
	d2d->dwriteFactory->CreateTextLayout(hintStr, (UINT32)wcslen(hintStr), d2d->baseTextFormat.Get(), metaW, kHintH * dpiLens, hint.GetAddressOf());
	if (hint) {
		hint->SetFontSize(hintSize, { 0, UINT32_MAX });
		hint->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
		ctx->DrawTextLayout({ metaLeft, metaY }, hint.Get(), copied ? crossBrush.Get() : brushHint.Get());
	}
}

unsigned WinCap::currentSurface() const
{
	return demoMode ? CommandKeys::SurfaceFullscreen
		: (stage == CapStage::Video ? CommandKeys::SurfaceRecord : CommandKeys::SurfaceCapture);
}

// 「系统按键」派发：按键 → 命令表 → 与工具栏点击同一批 WinCap 入口（不写第二套实现）。
// 「常规」组整组（关闭 / 完成 / 复制 / 存为文件 / 工具循环）也在此接管，语义与原 onKey 的
// 硬编码分支一致；该组在设置页为只读行 —— 不可改绑，但照旧派发。
bool WinCap::commandKey(UINT key)
{
	// 正在编辑标注文字：键盘交给文字编辑器，命令键不得抢占
	if (editingText) return false;
	const std::wstring id = CommandKeys::actionForKey(key, currentSurface());
	return id.empty() ? false : runCommand(id);
}

// 会话开着时，全局热键的按键会被 RegisterHotKey / 钩子吃掉，窗口里根本收不到。
// 例如「全局热键 F1」+「系统按键 贴图 F1」：第二次 F1 应该贴图，而不是落到热键上变成空转。
bool WinCap::commandFromChord(const std::wstring& chord)
{
	if (editingText || chord.empty()) return false;
	const std::wstring id = CommandKeys::actionForChord(chord, currentSurface());
	return id.empty() ? false : runCommand(id);
}

bool WinCap::reuseLastSelection()
{
	if (!cutMask || demoMode || isPress) return false;
	// 框选阶段和调整阶段都可以复用；长截图 / 录屏阶段不参与（它们有各自的会话）。
	if (stage != CapStage::Select && stage != CapStage::Adjust) return false;
	int lx = 0, ly = 0, lw = 0, lh = 0;
	auto* setting = Setting::get();
	if (!setting || !setting->getLastCaptureRect(lx, ly, lw, lh)
		|| lw <= 0 || lh <= 0)
		return false;
	const auto clampf = [](float v, float lo, float hi)
	{
		return v < lo ? lo : (v > hi ? hi : v);
	};
	const D2D1_RECT_F rect = D2D1::RectF(
		clampf(static_cast<float>(lx - x), 0.f, static_cast<float>(w)),
		clampf(static_cast<float>(ly - y), 0.f, static_cast<float>(h)),
		clampf(static_cast<float>(lx + lw - x), 0.f, static_cast<float>(w)),
		clampf(static_cast<float>(ly + lh - y), 0.f, static_cast<float>(h)));
	if (captureRectTooSmall(rect)) return false;
	// 悬停高亮可能已经铺了另一个元素框/在途查询；先彻底停掉，再套用上次选区。
	if (stage == CapStage::Select)
	{
		cutMask->cancelHoverQuery();
		cutMask->clearRect();
	}
	cutMask->maskRect = rect;
	selectionFromElement_ = false;
	enterAdjustSelection();
	onMaskRectChanged();
	scheduleCodeScan(true);
	makeToolCap();
	return true;
}

// 执行一条命令：窗口内按键（commandKey）与全局钩子（临时全局键）**共用这一段**
bool WinCap::runCommand(const std::wstring& id)
{
	if (editingText) return false;
	if (id == L"cmd_capture_back") return navigateCaptureTrail(-1);
	if (id == L"cmd_capture_forward") return navigateCaptureTrail(1);
	// 码卡片开着时：「完成 / 复制」= 复制二维码结果并收工（Enter、Ctrl+C、工具栏 ✓ 都走这里）；
	// 其余命令照常执行，但先把卡片收掉。
	if (qrCardOpen()) {
		if (id == L"cmd_done" || id == L"cmd_copy") {
			finishWithQrCard();
			return true;
		}
		closeQrcodeCard();
		refresh();
	}
	// 「删除标注」为只读行，scan 不会返回它，此处再兜一层
	if (id == L"cmd_delete_sel") return false;
	// 「切换色值」只在查找元素阶段有意义（见 onKey 里按阶段判的那一段）；
	// 从命令表兜底命中时不做任何处理，不要吞掉按键
	if (id == L"cmd_toggle_pix_color") return false;

	// —— 「常规」组中带阶段差别的四条 ——
	// 语义与原 onKey 的硬编码分支逐条一致（原分支已删除）：演示画布的 Enter 不结束会话、
	// Esc 先退穿透，以及长图与录屏阶段的存图路径都在此分流。
	if (id == L"cmd_close") {
		// 演示画布 + 穿透中：第一次先退出穿透，再按一次才关画布
		if (demoMode && isMouseTransparent) { toggleDemoThrough(); return true; }
		// 演示画布：有快照时先确认（与工具栏 ✕ 同一入口）
		if (demoMode) { requestExitDemoCanvas(); return true; }
		closeByUser();
		return true;
	}
	// 录屏中（含暂停）按「完成 / 复制 / 存文件」：一律结束录制，与工具条 ✓ / 存文件同一入口。
	// 不能先看 annotLive —— 录屏阶段整屏静帧（screenImg）已经释放，走"复制图片"分支会在
	// exportSelection 里静默失败，表现就是暂停后按回车没反应（标注是否激活都一样）
	if (!demoMode && stage == CapStage::Video && capVideo && capVideo->isRecording()) {
		if (id == L"cmd_done" || id == L"cmd_copy") { capVideo->onSaveKey(true); return true; }
		if (id == L"cmd_save") { capVideo->onSaveKey(false); return true; }
	}
	if (id == L"cmd_done") {
		// 画布：Enter 不做"完成复制"（只靠 ✕ / Esc 退出）；标注中 = 复制，否则按当前阶段收尾
		if (annotLive) { if (!demoMode) copyToClipboard(); return true; }
		copyCurrentStage();
		return true;
	}
	if (id == L"cmd_copy") {
		if (annotLive) { copyToClipboard(demoMode); return true; }
		if (stage == CapStage::Long && capLong && capLong->hasImage()) {
			if (longCopyToClipboard()) close();
			return true;
		}
		if (stage == CapStage::Video && capVideo) { capVideo->onSaveKey(true); return true; }
		// 框完选区、还没点任何绘图工具（标注未激活）时也要能复制：
		// 与 Enter（cmd_done）走同一条 Adjust 路径，不再等用户先点一次工具
		if (stage == CapStage::Adjust && !demoMode) { copyToClipboard(); return true; }
		return true;
	}
	if (id == L"cmd_save") {
		// 演示画布 + 快照属性栏开着：Ctrl+S 保存的是快照（与截图/录屏的保存区分）
		if (demoMode && demoSnapBarOpen_ && !demoSnaps_.empty()) {
			saveDemoSnapshots();
			return true;
		}
		if (annotLive) { saveToFile(demoMode); return true; }
		if (stage == CapStage::Long && capLong && capLong->hasImage()) {
			if (longSaveToFile()) close();   // 存失败就别关，让用户看到失败提示
			return true;
		}
		if (stage == CapStage::Video && capVideo) { capVideo->onSaveKey(false); return true; }
		// 同复制：刚框完选区就能直接存文件
		if (stage == CapStage::Adjust && !demoMode) { saveToFile(false); return true; }
		return true;
	}

	// —— 工具栏动作：与"点那颗按钮"调同一批 WinCap 入口 ——
	//（动作 id 口径即工具栏槽位 id，映射见 CommandKeys 的 kActionMap）
	const std::wstring act = CommandKeys::toolbarActionForId(id);
	if (!act.empty()) {
		// 「系统按键 = 点那颗按钮」：这颗按钮不在本栏上（被「工具栏外观」隐藏、或这条栏没有它）
		// 就等于点不到，按键不生效。按当前阶段问**那条栏**：
		// 录屏栏的穿透是 pierce 槽位，演示画布是 mouse-through 槽位，其余问截图/画布栏。
		bool available = true;
		if (act == L"mouse-through" && stage == CapStage::Video && capVideo && capVideo->toolBar())
			available = capVideo->toolBar()->slotPresent(L"pierce");
		else if (toolCap)
			available = toolCap->slotAvailable(act);
		if (!available) return true;
		// 「鼠标穿透」两个工具栏上都有：录屏会话走录屏条那颗（它同时管按钮状态），
		// 全屏画布走演示画布自己的穿透
		if (act == L"mouse-through") {
			ToolVideo* tv = (stage == CapStage::Video && capVideo) ? capVideo->toolBar() : nullptr;
			if (tv) tv->cmdTogglePierce();
			else toggleDemoThrough();
			return true;
		}
		if (act == L"extra") { startVideo(); return true; }
		if (act == L"pin") { startPin(); return true; }
		if (act == L"ocr") { startOcr(); return true; }
		if (act == L"translate") { startTranslate(); return true; }
		if (act == L"long") { startLong(); return true; }
		// 绘图工具：包浆/水印/高亮按子工具直选。
		// 三个阶段各有自己的工具条与入口（录屏 = ToolVideo、长图 = ToolLong、其余 = 截图条），
		// 走各自入口才能同时更新选中态与属性栏锚点。
		const std::wstring sub = CommandKeys::subToolForId(id);
		const std::wstring tool = sub.empty() ? act : sub;
		if (stage == CapStage::Video && capVideo && capVideo->toolBar()) {
			capVideo->toolBar()->cmdAnnotTool(tool);
		}
		else if (stage == CapStage::Long && capLong && capLong->toolBar()) {
			capLong->toolBar()->cmdAnnotTool(tool);
		}
		else if (toolCap) {
			// 命令键与点击按钮使用同一入口：选中工具，再次执行则关闭，均经工具栏处理。
			toolCap->activateSlot(act, sub);
		}
		else {
			startAnnotate(tool);
		}
		return true;
	}

	// —— 录屏组的四条：动作在录屏工具条上（与点按钮同一段实现）——
	// （它们同时是临时全局键，焦点不在本软件时由全局钩子那侧派发，见 HotkeyHook）
	// 演示画布内也能录屏：同一组命令在演示会话里改走 demoRec* 入口
	if (id == L"cmd_toggle_magnifier") {
		auto* s = Setting::get();
		if (!s) return false;
		if (demoMode) {
			// 演示画布：只临时开关，不改设置；设置默认开了「局部放大」时也能临时取消
			magnifierOverride_ = localMagnifierOn() ? 0 : 1;
			if (capVideo && demoRecRunning_) capVideo->setLocalMagnifier(localMagnifierOn());
			// 功能演示：双击识别成功后，在效果宿主上明确显示这次手势（"Ctrl ×2"）。
			// 纯修饰键不作为单键录入，避免和后续组合键的前缀补全互相干扰。
			if (effectsHostMode_ && s->getKeyOverlayPos() != Setting::kKeyOverlayNone) {
				std::wstring label = L"Ctrl";
				std::wstring chord = CommandKeys::binding(L"cmd_toggle_magnifier");
				std::wstring lower = chord;
				std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
				if (lower.find(L"alt") != std::wstring::npos) label = L"Alt";
				else if (lower.find(L"shift") != std::wstring::npos) label = L"Shift";
				// 按键提示画在镜头下面的按键提示宿主上，这里只负责把这次手势交给它。
				if (auto* keys = WinCap::effectsKeyHost()) keys->showDoubleModifierGesture(label);
			}
			updateDemoMagnifier();
			return true;
		}
		// 录屏：局部放大是**独立叠加**，不改「鼠标轨迹效果」下拉的选择。
		// 选的是线条/高亮时，按快捷键只是把镜头加进来（镜头在它们下面）；
		// 选的是「局部放大」时，按快捷键就是本次会话临时关掉。
		if (s->getMouseTrailEffect() == Setting::kMouseTrailMagnifier) {
			// 下拉本身就是"只有镜头"：保持旧语义，快捷键在 开/关 之间切设置
			s->setMouseTrailEffect(Setting::kMouseTrailNone);
			magnifierOverride_ = -1;
		}
		else {
			magnifierOverride_ = localMagnifierOn() ? 0 : 1;
		}
		if (capVideo && capVideo->isRecording()) capVideo->setLocalMagnifier(localMagnifierOn());
		return true;
	}
	if (demoMode) {
		if (id == L"cmd_record_toggle") { demoRecToggle(); return true; }
		if (id == L"cmd_toggle_gif") { demoRecToggleGif(); return true; }
		if (id == L"cmd_toggle_system_audio") { demoRecToggleAudio(); return true; }
		if (id == L"cmd_toggle_mic") { demoRecToggleMic(); return true; }
		if (id == L"cmd_demo_snapshot") { createDemoSnapshot(); return true; }
	}
	if (stage == CapStage::Video && capVideo) {
		if (auto* tv = capVideo->toolBar()) {
			// 与图形工具同一条规则：这颗按钮被「工具栏外观」删掉，命令键就不响应。
			// （录制那颗在设置页是锁定项、删不掉，这里也照样问一句，规则不打折）
			if (id == L"cmd_record_toggle") { if (tv->slotPresent(L"play")) tv->cmdToggleRecord(); return true; }
			if (id == L"cmd_toggle_gif") { if (tv->slotPresent(L"gif")) tv->cmdToggleGif(); return true; }
			if (id == L"cmd_toggle_system_audio") { if (tv->slotPresent(L"audio")) tv->cmdToggleSystemAudio(); return true; }
			if (id == L"cmd_toggle_mic") { if (tv->slotPresent(L"mic")) tv->cmdToggleMic(); return true; }
		}
	}

	// —— 常规动作（工具栏上没有对应按钮的那些）——
	// 「工具循环」：在工具栏的绘图工具之间循环切换一个；同样按阶段作用在当前可见的工具条
	if (id == L"cmd_quick_switch") {
		if (stage == CapStage::Video && capVideo && capVideo->toolBar()) capVideo->toolBar()->cycleAnnotTool();
		else if (stage == CapStage::Long && capLong && capLong->toolBar()) capLong->toolBar()->cycleAnnotTool();
		else if (toolCap) toolCap->cycleTool();
		return true;
	}
	if (id == L"cmd_undo") {
		// 绘制中（钢笔未收笔）：只撤销最近一个落点，不撤整条还没画完的形状
		if (penPendingActive()) { penPendingUndoAnchor(); return true; }
		if (annotLive && history) history->undo();
		return true;
	}
	if (id == L"cmd_redo") {
		if (penPendingActive()) return true;   // 绘制中没有可重做的
		if (annotLive && history) history->redo();
		return true;
	}
	// 下面两条工具栏上**没有对应按钮**，只有命令键能触发
	if (id == L"cmd_clear") { clearAllShapes(); return true; }
	if (id == L"cmd_toggle_toolbar") {
		toolHidden = !toolHidden;
		if (toolCap) { if (toolHidden) toolCap->hide(); else toolCap->show(); }
		// 属性栏是独立顶层窗，必须跟着一起收/展；用 suspend 保留内容，展开时交给 layoutTools 复位
		if (toolSub) {
			if (toolHidden) toolSub->suspendChrome();
			else layoutTools();
		}
		return true;
	}
	if (id == L"cmd_show_cursor") {
		// 与点那颗按钮同一条路：它被隐藏 / 不在本栏时按键不生效（见 ToolCap::slotAvailable）
		if (toolCap) toolCap->activateSlot(L"show-cursor");
		else toggleShowCursor();
		return true;
	}
	if (id == L"cmd_last_region") { reuseLastSelection(); return true; }
	if (id == L"cmd_scroll_pause") { if (capLong) capLong->toggleCapture(); return true; }
	// 长截图「编辑」：与长图工具条上那颗笔形按钮同一个入口，进 / 出编辑态都走它
	if (id == L"cmd_scroll_edit") { toggleLongEdit(); return true; }
	// 长截图「选区偏移」：与长图工具条上的偏移按钮同一个入口
	if (id == L"cmd_scroll_offset") { toggleLongOffset(); return true; }
	return false;
}

void WinCap::forwardKey(UINT key)
{
	// 工具栏 / 属性栏转发过来的键：它们的窗口带着输入法上下文，字符键可能已经是
	// VK_PROCESSKEY，就地还原成用户真正按下的键（见 ImeKeys.h）。
	onKey(realKeyFromIme(GetFocus(), key));
}

// 会话期间把「系统按键」里 Scope::Global 的那几条**临时**挂到全局钩子上；surface=0 即撤。
// 为什么非挂不可：录屏时焦点在被录的程序上，而鼠标穿透 / 收起工具栏之后焦点也不在本软件上 ——
// 窗口内根本收不到这些键。其余命令键一律**不挂**（以免在其他进程中消费用户的按键）。
void WinCap::syncGlobalCommandKeys(unsigned surface, bool includeLongScroll)
{
	g_commandSurface = surface;
	std::vector<HotkeyHook::Binding> list;
	bool hasMagnifier = false;
	// 系统按键的派发目标：功能演示的放大镜由效果宿主统一承载（与按键/波纹同一层），
	// 其余命令仍交给当前普通会话；没有效果宿主时全部按原逻辑走 WinCap::get()。
	auto pushGlobalBinding = [&](const std::wstring& id) {
		const std::wstring chord = CommandKeys::binding(id);
		if (chord.empty()) return;   // 用户清空过 → 不绑
		if (id == L"cmd_toggle_magnifier") hasMagnifier = true;
		list.push_back({ chord, [id]() {
			// 现取当前实例：钩子回调可能在会话销毁后才到，捕获 this 就是悬空指针
			if (id == L"cmd_toggle_magnifier") {
				if (auto* fx = WinCap::effectsHost()) { fx->runCommand(id); return; }
			}
			if (auto* w = WinCap::get()) w->runCommand(id);
		} });
	};
	if (surface != 0) {
		for (const auto& gkey : CommandKeys::groupOrder()) {
			for (const auto& id : CommandKeys::idsInGroup(gkey)) {
				const bool isGlobal = CommandKeys::scopeOf(id) == CommandKeys::Scope::Global;
				const bool longPause = includeLongScroll && id == L"cmd_scroll_pause";
				if (!isGlobal && !longPause) continue;
				// 仅拦截「未实装」：只读 ≠ 不生效（见 CommandKeys::scan 的说明）
				if (!CommandKeys::implemented(id)) continue;
				if ((CommandKeys::surfaceMaskForId(id) & surface) == 0) continue;
				pushGlobalBinding(id);
			}
		}
	}
	// 功能演示从准备态起就是一个全屏会话：即使没有打开 F1/F2/F3，双击 Ctrl（局部放大）
	// 也必须可用；有普通会话时它的界面可能不含录屏组，同样补上这一条。
	if (FeatureDemo::isShowing() && !hasMagnifier
		&& CommandKeys::implemented(L"cmd_toggle_magnifier")) {
		pushGlobalBinding(L"cmd_toggle_magnifier");
	}
	// 文字编辑期间把所有「系统按键」（会话临时全局键 + 窗口内无修饰键）
	// 一起让给输入法：退格 / 空格 / 数字 / 字母都可能是在组字或选候选词。
	const auto textInputAllowsKeys = []() -> bool {
		if (AnnotHost::textEditingAnywhere()) return false;
		if (ToolSub::textInputActive()) return false;
		return true;
	};
	const int globalKeyCount = static_cast<int>(list.size());
	HotkeyHook::setSessionBindings(std::move(list), textInputAllowsKeys);

	// 「窗口内按键」：不带修饰键的系统按键（`、1~9、W/Q/F…）在中文输入法下会被输入法直接吃掉，
	// 窗口连 WM_KEYDOWN 都收不到（切英文就正常）。这类键只能在低级钩子上按**物理键位**判定：
	// 命中后照样走 runCommand，与窗口内派发同一套实现；allow 为假时钩子不吞键，交给输入法。
	std::vector<HotkeyHook::Binding> windowKeys;
	if (surface != 0) {
		for (const auto& gkey : CommandKeys::groupOrder()) {
			for (const auto& id : CommandKeys::idsInGroup(gkey)) {
				if (CommandKeys::scopeOf(id) == CommandKeys::Scope::Global) continue;   // 上面已挂
				if (!CommandKeys::implemented(id)) continue;
				if ((CommandKeys::surfaceMaskForId(id) & surface) == 0) continue;
				// 删除标注只由会话窗口的 annotKey 处理（Backspace / Delete 同一入口）。
				// cmd_delete_sel 在 runCommand 里是空实现；若挂在低级钩子上会把 Backspace
				// 吞掉但不做任何事，表现为只剩 Delete 能删除。必须让它落到窗口消息。
				if (id == L"cmd_delete_sel") continue;
				const std::wstring chord = CommandKeys::binding(id);
				if (chord.empty()) continue;
				unsigned mods = 0, key = 0;
				if (!CommandKeys::splitChord(chord, mods, key) || key == 0 || mods != 0) continue;
				windowKeys.push_back({ chord, [id]() {
					// 现取当前会话实例：钩子回调可能在会话销毁后才到
					RunLog::info(L"syskeys: fire " + id);
					if (auto* w = WinCap::get()) w->runCommand(id);
				} });
			}
		}
	}
	const int windowKeyCount = static_cast<int>(windowKeys.size());
	HotkeyHook::setWindowKeyBindings(std::move(windowKeys), [textInputAllowsKeys]() -> bool {
		if (!textInputAllowsKeys()) return false;
		auto* w = WinCap::get();
		if (!w || !w->hwnd) return false;
		HWND fg = GetForegroundWindow();
		if (!fg) return false;
		// 前台必须是本软件：会话窗口、工具栏、属性栏都算 —— 点过工具栏之后键盘焦点会留在栏上，
		// 按键要走 forwardKey 转一圈才回到会话窗口，只认「焦点在会话窗口」会把这条路径漏掉。
		DWORD pid = 0;
		GetWindowThreadProcessId(fg, &pid);
		if (pid != GetCurrentProcessId()) return false;
		// 唯一要避开的：焦点在文本框里。Ling 的 TextBox 是自绘控件、不是 Win32 Edit，
		// 上面已按属性栏窗口焦点放过；这里再兜住宿主里真正的 Edit 控件。
		const DWORD tid = GetWindowThreadProcessId(fg, nullptr);
		GUITHREADINFO gti{};
		gti.cbSize = sizeof(gti);
		if (tid && GetGUIThreadInfo(tid, &gti) && gti.hwndFocus) {
			wchar_t cls[64]{};
			if (GetClassNameW(gti.hwndFocus, cls, 64) && _wcsicmp(cls, L"Edit") == 0)
				return false;
		}
		return true;
	});
	// 排查「按键录进去了、按了没反应」时先看这一行：窗口内按键挂了几条、全局挂了几条
	RunLog::info(wfmt(L"syskeys: window=%d global=%d surface=%u",
		windowKeyCount, globalKeyCount, surface));
}

void WinCap::refreshGlobalCommandKeys()
{
	syncGlobalCommandKeys(g_commandSurface);
}

// 中文输入法激活时，字符键会先被输入法处理：窗口收到的是 WM_KEYDOWN + VK_PROCESSKEY，
// 真实按键只剩 lParam 里的扫描码。不还原的话，「系统按键」里所有不带修饰键的键
// （`、W/Q/F、1~9）在中文状态下都命中不了 —— 表现为"快捷键能录进去、按了没反应"
//（录制走的是低级键盘钩子，输入法还没介入就能看到真实按键）。
// 正在编辑标注文字时不还原：那一层必须把按键交给输入法组字，字符仍从 WM_CHAR 回来。
// 还原后顺手取消输入法刚开的组字框，避免候选框残留在截图窗口上。
LRESULT CALLBACK WinCap::keySubclassProc(HWND h, UINT msg, WPARAM wp, LPARAM lp,
	UINT_PTR id, DWORD_PTR ref)
{
	auto* self = reinterpret_cast<WinCap*>(ref);
	(void)id;
	if (self && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && wp == VK_PROCESSKEY
		&& !self->editingText) {
		// 先问输入法要真实按键；拿不到再按扫描码反查（两条路互为兜底）
		UINT vk = realKeyFromIme(h, (UINT)wp);
		if (vk == VK_PROCESSKEY) {
			const UINT scan = ((UINT)lp >> 16) & 0xFFu;
			const UINT ext = (((UINT)lp >> 24) & 1u) ? 0xE000u : 0u;
			vk = MapVirtualKeyW(scan | ext, MAPVK_VSC_TO_VK_EX);
		}
		if (vk != 0 && vk != VK_PROCESSKEY) {
			wp = vk;
			if (HIMC himc = ImmGetContext(h)) {
				ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
				ImmReleaseContext(h, himc);
			}
		}
	}
	return DefSubclassProc(h, msg, wp, lp);
}

void WinCap::onKey(UINT key)
{
    // 划词翻译等工具会在鼠标划选后注入 Ctrl+C 去取词（LLKHF_INJECTED）。它是给外部工具
    // 的按键，不是用户对 SnowAir 的“完成/复制”命令；不拦下来会在刚出现工具栏时直接把截图完成。
    if (HotkeyHook::consumeInjectedKey(key)) return;
    // 自带文字编辑：所有按键先给标注文字（字符走 onChar），不让命令表/选区抢
    if (editingText) { annotKey(key); return; }
    // 码卡片开着时 Esc 只收卡片 —— 否则用户想关掉那张小卡，整次截图都没了
    if (key == VK_ESCAPE && qrCardOpen() && !isMouseTransparent) {
        closeQrcodeCard();
        refresh();
        return;
    }
    // 演示画布 + 白板：PgUp/PgDn 翻页（多图）或转发给 PPT 放映
    if (demoMode && demoBoardActive() && (key == VK_PRIOR || key == VK_NEXT)) {
        demoBoardStepPage(key == VK_NEXT ? 1 : -1);
        return;
    }
    // 演示画布·快照：Delete / Backspace 删当前选中的快照
    //（Ctrl+S 保存走命令表 cmd_save，见 runCommand）
    // 鼠标穿透时键盘归下层应用，不算数（穿透下本就不该删快照）
    if (demoMode && !isMouseTransparent && (key == VK_DELETE || key == VK_BACK) && demoSnapshotActive()) {
        deleteDemoSnapshot();
        return;
    }
    // 鼠标穿透态：键盘也归下层应用 —— ESC 等不应关掉本会话。
    // 演示画布例外：它的「Esc 先退穿透」是既有交互（见 cmd_close 分支）。
    if (isMouseTransparent && !demoMode && key == VK_ESCAPE) return;
    // 录制中（未穿透）按 Esc：先弹确认，避免误触直接丢掉整段录制。
    // 暂停态不弹：用户是主动停下来的，Esc 直接按"放弃本次录制"退出。
    // 标注文字编辑时例外 —— 那一层的 Esc 是"结束编辑"，不能拿去弹框。
    if (key == VK_ESCAPE && !editingText && !isMouseTransparent
        && capVideo && capVideo->isRecording() && !capVideo->isPaused()) {
        confirmExitRecording();
        return;
    }
    // 查找元素阶段：切换放大镜的色值口径（#RRGGBB ⇄ rgb(r, g, b)）。
    // 键位默认 Tab，可在「设置 → 系统按键 → 常规」里改，也可以清空成不绑；
    // 只认"完全一致"的组合：带别的修饰键仍走命令表，不抢用户自定义的键位。
    const bool elementLookup = stage == CapStage::Select && !isPress && !demoMode;
    if (elementLookup && CommandKeys::keyHits(L"cmd_toggle_pix_color", key)) {
        // 纯修饰键（Alt / Ctrl / Shift）按住时系统会反复发 keydown：按下到松开之间只切一次
        if (CommandKeys::isModifierOnlyBinding(L"cmd_toggle_pix_color")) {
            if (modToggleHeld_ == key) return;
            modToggleHeld_ = key;
        }
        pixColorRgb_ = !pixColorRgb_;
        // 就地重取一次样再重绘：不然放大镜要等鼠标下一次移动才换格式（按了键像没反应）
        POINT cur{};
        GetCursorPos(&cur);
        ScreenToClient(hwnd, &cur);
        setPixPos(cur);
        samplePixColor();
        refresh();
        return;
    }
    // —— 键盘归属：鼠标按在选区上时，键盘属于选区 ——
    // 这是唯一判据：微调（WASD / 方向键）在这里吃掉，其余键一律不参与命令表
    // （只有 Esc 例外：它仍是"退出截图"的唯一通道）。
    // 以前是按"是否真的开始了拖拽"判断，工具选中/面板开着时按下不起拖拽就漏判，
    // 所以会出现"按住选框按 W 反而触发识别文字"。
    if (selectionOwnsKeyboard()) {
        if (handleSelectionAdjustKey(key)) return;
        if (key != VK_ESCAPE) return;
    }
    // 方向键：挪选区 / 挪光标（没有对应的命令，所以不走命令表）
    if (key == VK_UP || key == VK_DOWN || key == VK_LEFT || key == VK_RIGHT) {
        const int step = (GetKeyState(VK_SHIFT) & 0x8000) ? 10 : 1;
        const int dx = (key == VK_LEFT) ? -step : (key == VK_RIGHT) ? step : 0;
        const int dy = (key == VK_UP) ? -step : (key == VK_DOWN) ? step : 0;
        if (nudgeSelectionByArrow(dx, dy)) return;
        // 二次选中标注后：方向键微调标注位置（有标注时选框本身不动，见 nudgeSelectionByArrow）
        const POINT base = toImgPos(POINT{ 0, 0 });
        const POINT moved = toImgPos(POINT{ dx, dy });
        if (nudgeSelectedAnnot((float)(moved.x - base.x), (float)(moved.y - base.y))) return;
        // 有标注但没选中：选框不挪（见 nudgeSelectionByArrow），方向键也不再去挪系统光标
        if (annotLive && hasAnnotShapes()) return;
        // 查找元素阶段：方向键挪光标跟手高亮
        POINT pos;
        GetCursorPos(&pos);
        pos.x += dx;
        pos.y += dy;
        SetCursorPos(pos.x, pos.y);
        return;
    }
    // 放大镜可见时 Ctrl+C 为「取色值」，优先于「复制」命令本身。
    // 判据直接复用放大镜的可见性（含"选中工具后拖调选区边角"的情况）：
    // 只要屏幕上显示着「按 Ctrl+C 复制色值」，Ctrl+C 就必须复制色值，而不是整张图。
    // 另外：还没开始框选时也允许直接 Ctrl+C 取光标下的颜色 —— 用户可能只是想取色，
    // 这时不需要先出放大镜，复制成功后显示提示并自动退出截图。
    // 注意不能用 hasRect 判断：开启「查找元素」时，悬停就会先把 maskRect 铺好；
    // 真正"已经开始/完成框选"的标志是按下鼠标（isPress）或进入 Adjust 阶段。
    const bool preSelectPick = !demoMode && cutMask && stage == CapStage::Select && !isPress;
    if (key == 'C' && (GetKeyState(VK_CONTROL) & 0x8000)
        && (magnifierVisible() || preSelectPick)) {
        if (preSelectPick) {
            POINT cur{};
            GetCursorPos(&cur);
            ScreenToClient(hwnd, &cur);
            setPixPos(cur);   // 让放大镜壳体出现在光标旁，显示"复制成功"
        }
        samplePixColor();
        Ling::Util::setTextToClipboard(pixColorCopyText());
        pixCopiedUntil_ = GetTickCount64() + (preSelectPick ? 100ull : 1500ull);
        refresh();
        // 只取色：几乎同时就退出，只留够看清「复制成功」的一瞬
        if (preSelectPick) setTimer(100, colorCopyCloseTimerId);
        return;
    }
    // 选中标注时：Ctrl+C / Ctrl+V 复制粘贴标注本身（应用内缓冲，不写系统剪贴板，
    // 因此不会进剪贴板历史）。这里不按“当前选了哪个工具”区别对待：文字工具激活时，
    // 只要没有进入文字编辑，选中的标注照样可以复制/粘贴。
    // 真正的文字编辑由上面的 onKey(editingText) 分支和 AnnotHost::annotKey 处理：
    // Ctrl+A/C/X/V 属于输入框文本，不会再落到这里。
    if (annotLive && (GetKeyState(VK_CONTROL) & 0x8000) && (key == 'C' || key == 'V')) {
        if (key == 'C' ? copySelectedShapes() : pasteShapes()) return;
    }
    // 「系统按键」：按当前界面查命令表，命中即执行并吃掉。关闭/完成/复制/存为文件/撤销/重做/
    // 清除/绘图工具等均在此表内，键位可在设置页配置（阶段分流见 runCommand）
    if (commandKey(key)) return;
    // 表外的键（Ctrl+Z/Y 兜底、Delete/Backspace 删标注、Esc 取消选中）归标注层
    if (annotLive) annotKey(key);
}

// 键盘归属：按下点落在选区上（内部或边框）→ 键盘属于选区。
// 判据不看 maskDragging：有工具选中、识别面板开着时按下不会起拖拽，
// 但用户的意图仍然是"在调这个选区"，这时键盘照样该归它。
bool WinCap::selectionOwnsKeyboard() const
{
	if (!isPress || !pressOnSelection_) return false;
	if (demoMode || annotMouseDown) return false;   // 拖标注时键盘归标注
	if (!cutMask || !cutMask->hasRect()) return false;
	return true;
}

// 真正动选区：正在拖拽就改拖拽基准（下一次鼠标移动不会弹回），没在拖拽就直接平移。
// 只负责"动"，归属判定由调用方决定（键盘/滚轮各自的持有条件不同）。
bool WinCap::nudgeSelectionNow(int dx, int dy)
{
	if (dx == 0 && dy == 0) return false;
	if (!cutMask || !cutMask->hasRect()) return false;
	if (maskMoveLocked() || toolOcr) return false;
	bool moved = cutMask->nudgeDuringDrag((float)dx, (float)dy);
	if (!moved) moved = cutMask->translateBy((float)dx, (float)dy);
	if (!moved) return false;
	// 与方向键微调同一套收尾：先把栏跟着摆好再 refresh
	if (annotLive) syncViewportFilters();
	if (annotLive) layoutTools();
	else if (videoCanAdjust() && capVideo) capVideo->layoutTool();
	else if (toolCap) layoutTool(toolCap.get());
	syncQrcodePanel();
	syncOcrPanel();
	refresh();
	return true;
}

// 键盘/按住状态下的微调：必须先满足"键盘归选区"
bool WinCap::nudgeSelectionWhilePressed(int dx, int dy)
{
	if (!selectionOwnsKeyboard()) return false;
	return nudgeSelectionNow(dx, dy);
}

// 选区持有键盘时的按键表：WASD / 方向键 = 微调。返回 true = 已消费。
bool WinCap::handleSelectionAdjustKey(UINT key)
{
	int dx = 0, dy = 0;
	switch (key) {
	case VK_LEFT:  case 'A': dx = -1; break;
	case VK_RIGHT: case 'D': dx = 1; break;
	case VK_UP:    case 'W': dy = -1; break;
	case VK_DOWN:  case 'S': dy = 1; break;
	default: return false;
	}
	const int step = (GetKeyState(VK_SHIFT) & 0x8000) ? 10 : 1;
	return nudgeSelectionWhilePressed(dx * step, dy * step);
}

bool WinCap::nudgeSelectionByArrow(int dx, int dy)
{
	if (dx == 0 && dy == 0) return false;
	if (!cutMask || !cutMask->hasRect()) return false;
	// 演示画布没有可挪的选区（全屏画布方向键不微调选区）
	if (demoMode) return false;
	// 长图滚动中：方向键同样不挪选区（与鼠标拖动同一规则，见 maskMoveLocked）
	if (maskMoveLocked()) return false;
	// 识别面板开着时选区已定，不让它带着结果一起挪（码卡片是贴在码上的小卡，不跟着走）
	if (toolOcr) return false;
	if (stage != CapStage::Adjust && !annotLive && !videoCanAdjust()) return false;
	if (maskDragging || isPress) return false;
	// 已有"真正的标注"时方向键不挪选区；水印 / 包浆 / 高亮是滤镜不算标注，
	// 只开着它们时方向键照样可以微调选区（滤镜会跟着重铺）。
	if (annotLive && hasRealAnnotShapes()) return false;
	cutMask->translateBy((float)dx, (float)dy);
	if (annotLive) syncViewportFilters();
	if (annotLive) layoutTools();
	else if (videoCanAdjust() && capVideo) capVideo->layoutTool();
	else if (toolCap) layoutTool(toolCap.get());
	syncQrcodePanel();
	syncOcrPanel();
	refresh();
	return true;
}

bool WinCap::nudgeSelectionByOutsideWheel(POINT pos, int dir)
{
	if (!cutMask || !cutMask->hasRect()) return false;
	if (maskMoveLocked()) return false;   // 录屏开录 / 长图滚动：滚轮也不许挪选区
	if (stage != CapStage::Adjust && !annotLive && !videoCanAdjust()) return false;
	const auto& sel = cutMask->maskRect;
	const float px = (float)pos.x, py = (float)pos.y;
	const bool inColumn = px >= sel.left && px <= sel.right;
	const bool inRow = py >= sel.top && py <= sel.bottom;
	const bool isAbove = py < sel.top;
	const bool isBelow = py > sel.bottom;
	const bool isLeft = px < sel.left;
	const bool isRight = px > sel.right;
	const bool isVerticalSide = (isAbove || isBelow) && inColumn;
	const bool isHorizontalSide = (isLeft || isRight) && inRow;
	if (!isVerticalSide && !isHorizontalSide) return false;

	constexpr float kNudge = 2.f;
	float dx = 0.f, dy = 0.f;
	if (isVerticalSide) {
		const float sideSign = isAbove ? 1.f : -1.f;
		dy = sideSign * (float)dir * kNudge;
	}
	else {
		const float sideSign = isLeft ? 1.f : -1.f;
		dx = sideSign * (float)dir * kNudge;
	}
	if (!cutMask->translateBy(dx, dy)) return true;
	// 跟方向键一样：先跟栏再 refresh，否则只见工具栏动、选区画面不跟
	if (annotLive) syncViewportFilters();
	if (annotLive) layoutTools();
	else if (videoCanAdjust() && capVideo) capVideo->layoutTool();
	else if (toolCap) layoutTool(toolCap.get());
	syncQrcodePanel();
	syncOcrPanel();
	refresh();
	return true;
}

bool WinCap::sizePreviewOrigin(float& cx, float& cy, float& halfSpan) const
{
	if (!cutMask || !cutMask->hasRect()) return false;
	const auto& r = cutMask->maskRect;
	cx = (r.left + r.right) * 0.5f;
	cy = (r.top + r.bottom) * 0.5f;
	halfSpan = std::min(80.f, std::max(40.f, (r.right - r.left) * 0.14f));
	return true;
}

POINT WinCap::toImgPos(const POINT& pos) const
{
	if (stage == CapStage::Long && capLong && (capLong->isEditMode() || hasAnnotShapes()))
		return capLong->clientToLongImg(pos);
	return AnnotHost::toImgPos(pos);
}

D2D1_POINT_2F WinCap::annotToClientPt(float ax, float ay) const
{
	if (stage == CapStage::Long && capLong && (capLong->isEditMode() || hasAnnotShapes()))
		return capLong->longImgToClient(ax, ay);
	return AnnotHost::annotToClientPt(ax, ay);
}

D2D1_RECT_F WinCap::annotContentRect() const
{
	// 截图标注坐标 = 窗口客户区：选区矩形才是“底图范围”（不是整屏）。
	if (cutMask && cutMask->hasRect()) return cutMask->maskRect;
	return AnnotHost::annotContentRect();
}

D2D1_POINT_2F WinCap::clientToAnnotPt(float cx, float cy) const
{
	if (stage == CapStage::Long && capLong && (capLong->isEditMode() || hasAnnotShapes())) {
		const auto p = capLong->clientToLongImg(POINT{ (LONG)std::lround(cx), (LONG)std::lround(cy) });
		return D2D1::Point2F((float)p.x, (float)p.y);
	}
	return AnnotHost::clientToAnnotPt(cx, cy);
}

void WinCap::onWheel(POINT pos, float space)
{
	if (space == 0.f) return;
	const int dir = space > 0.f ? 1 : -1;
	// 查找元素阶段：滚轮向上放大到父元素，向下缩小到子元素
	if (stage == CapStage::Select && !demoMode && cutMask && cutMask->wheelHover(dir)) {
		refresh();
		return;
	}
	// 鼠标停在属性栏的序号输入框上（未在编辑）：滚轮直接加减序号
	if (toolSub && toolSub->wheelNumberAt(dir)) return;
	// 滚轮微调：作用在"这次抓住的控件"上。
	// 滚轮只有一个标量，所以按抓住的边决定它走哪个轴：
	//   左/右边只吃 x、上/下边只吃 y、角两边都动、按住整体时上下挪。
	// 条件用"键盘归属"（按下点落在选区上）而不是 maskDragging —— Adjust 阶段有几条
	// 按下分支是直接 startAdjust 的，不会置 maskDragging，用它会漏掉捏边的情况。
	if (selectionOwnsKeyboard() && cutMask) {
		const MaskHit hit = cutMask->adjustingHit();
		if (hit != MaskHit::None) {
			const int d = (dir > 0) ? -1 : 1;   // 滚轮向上 = 往上/往左收
			int dx = 0, dy = 0;
			switch (hit) {
			case MaskHit::Left: case MaskHit::Right: dx = d; break;
			case MaskHit::Top: case MaskHit::Bottom: dy = d; break;
			case MaskHit::TopLeft: case MaskHit::BottomLeft:
			case MaskHit::TopRight: case MaskHit::BottomRight: dx = d; dy = d; break;
			case MaskHit::Inside: dy = d; break;
			default: break;
			}
			if ((dx != 0 || dy != 0) && nudgeSelectionNow(dx, dy)) return;
		}
	}
	// 长截图：预览区优先；编辑标注时其余走标注滚轮
	if (stage == CapStage::Long) {
		if (capLong && capLong->onWheel(pos, space)) return;
		if (annotLive && capLong && capLong->isEditMode()) {
			const auto img = toImgPos(pos);
			if (auto* wheelShape = annotWheelTargetAt((float)img.x, (float)img.y)) {
				wheelShape->mouseWheel((float)img.x, (float)img.y,
					dir > 0 ? (short)WHEEL_DELTA : (short)-WHEEL_DELTA);
				if (wheelShape == shapeHover) pulseSizePreview();
				return;
			}
			if (cutMask && cutMask->hasRect()) {
				const auto& r = cutMask->maskRect;
				if (pos.x >= (int)r.left && pos.x <= (int)r.right
					&& pos.y >= (int)r.top && pos.y <= (int)r.bottom
					&& toolSub && !getCurToolId().empty()
					&& getCurToolId() != L"eraser") {
					toolSub->adjustPrimarySize(dir);
				}
			}
		}
		return;
	}

	if (annotLive) {
		const auto img = toImgPos(pos);
		// 已选中的优先；没有选中时只取刚画完的新标注（并且鼠标要悬停在它上面）。
		// 新标注统一走自己的 mouseWheel，不再按形状类型挑食：矩形、椭圆、箭头、标注线
		// 都与多边形/星形一样；未选中的旧标注仍需先点选，不会因为本次修改而可直接滚。
		if (auto* wheelShape = annotWheelTargetAt((float)img.x, (float)img.y)) {
			wheelShape->mouseWheel((float)img.x, (float)img.y,
				dir > 0 ? (short)WHEEL_DELTA : (short)-WHEEL_DELTA);
			// 改粗/圆角会改像素：上层盖着的模糊/马赛克要重新取样
			refreshFiltersAbove(wheelShape);
			if (wheelShape == shapeHover) pulseSizePreview();
			return;
		}
		// 视窗外上/下/左/右：微调选区
		if (nudgeSelectionByOutsideWheel(pos, dir)) return;
		// 视窗内 + 有工具：改默认粗细 + 临时预览
		if (cutMask && cutMask->hasRect()) {
			const auto& r = cutMask->maskRect;
			if (pos.x >= (int)r.left && pos.x <= (int)r.right
				&& pos.y >= (int)r.top && pos.y <= (int)r.bottom
				&& toolSub && !getCurToolId().empty()
				&& getCurToolId() != L"eraser") {
				toolSub->adjustPrimarySize(dir);
				return;
			}
		}
		return;
	}

	// 框选 / 录屏开录前：区外滚轮微调位置
	if (stage == CapStage::Adjust || videoCanAdjust())
		nudgeSelectionByOutsideWheel(pos, dir);
}

void WinCap::copyCurrentStage()
{
    if (stage == CapStage::Adjust) {
        copyToClipboard();
    }
    else if (stage == CapStage::Long && capLong && capLong->hasImage()) {
        // 还没点"开始"滚动时一张图都没有（hasImage），此时不该收工
        if (longCopyToClipboard()) close();
    }
    else if (stage == CapStage::Video && capVideo) {
        // 停录、存盘、关窗都在 ToolVideo 那边一条龙做完
        capVideo->onSaveKey(true);
    }
}

ComPtr<ID2D1Bitmap1> WinCap::getCutImg()
{
    ComPtr<ID2D1Bitmap1> cutImg;
    // 选区可能带小数：统一向外对齐到整像素，避免右下边被截掉一列
    const D2D1_RECT_U rect = pixelAlignedRect(cutMask->maskRect);
    const UINT32 cw = rect.right - rect.left;
    const UINT32 ch = rect.bottom - rect.top;
    if (cw == 0 || ch == 0) return cutImg;
    D2D1_BITMAP_PROPERTIES1 prop{};
    prop.pixelFormat = screenImg->GetPixelFormat();
    prop.bitmapOptions = D2D1_BITMAP_OPTIONS_NONE;
    screenImg->GetDpi(&prop.dpiX, &prop.dpiY);
    Ling::D2D::get()->deviceContext->CreateBitmap(D2D1::SizeU(cw, ch), nullptr, 0, &prop, cutImg.GetAddressOf());
    auto start = D2D1::Point2U(0, 0);
    cutImg->CopyFromBitmap(&start, screenImg.Get(), &rect);
    return cutImg;
}

LRESULT WinCap::onHitTest(const POINT pos)
{
    // 仅「正在录制」时整窗穿透；开录前还要拖选区
    if (!isMouseTransparent) return HTCLIENT;
    // 白板的按点穿透由 demoBoardApplyPierce 直接切 WS_EX_TRANSPARENT：
    // 走到这里说明窗口这一帧是可交互的，正常接收点击。
    if (demoMode && demoBoardActive()) return HTCLIENT;
    return HTTRANSPARENT;
}

void WinCap::beginOcrLongPress(POINT pos)
{
    if (!toolOcr || !cutMask || !cutMask->hasRect()) return;
    // 只接"选区内"的空白：边框/控点留给调边，外面不处理
    if (cutMask->hitTest(pos) != MaskHit::Inside) return;
    cancelOcrLongPress();
    ocrLongPressArmed_ = true;
    ocrLongPressPos_ = pos;
    setTimer(ocrLongPressMs, ocrLongPressTimerId);
}

void WinCap::cancelOcrLongPress()
{
    ocrLongPressArmed_ = false;
    if (hwnd) killTimer(ocrLongPressTimerId);
    if (ocrOriginalShown_) {
        ocrOriginalShown_ = false;
        if (toolOcr && toolOcr->hwnd) {
            ShowWindow(toolOcr->hwnd, SW_SHOWNOACTIVATE);
            raiseToolsAboveOcr();
        }
    }
}

void WinCap::onDown(POINT pos, bool isRight)
{
    // 记录"这一下按在了选区上（内部或边框）"：键盘归属只看它。
    // 不能用 maskDragging —— 有工具选中 / 识别面板开着时按下不会起拖拽，
    // 但用户意图仍然是"在调这个选区"，漏判就会出现"按住选框按 W 却触发识别文字"。
    pressOnSelection_ = !isRight && !demoMode && cutMask && cutMask->hasRect()
        && cutMask->hitTest(pos) != MaskHit::None;
    // 手写笔笔尾橡皮：优先级最高，按下即临时擦除；不改变当前工具/工具栏选择
    if (penEraserDown()) {
        annotDown(pos, false);
        return;
    }
    if (!isRight) beginOcrLongPress(pos);
    // 序号 / 水印输入框常态编辑中：点画布结束编辑。左键不吞（继续原操作），右键只收编辑
    if (toolSub && (toolSub->numberEditActive() || toolSub->watermarkEditActive())) {
        toolSub->endNumberEdit();
        toolSub->endWatermarkEdit();
        if (isRight) return;
    }
    // 信息栏尺寸数字输入中：点到别处先按"确认"，别让输入框一直挂着
    if (cutMask && cutMask->editingNumber() && !cutMask->hitSizeNumber(pos)) {
        cutMask->commitNumberEdit();
        if (isRight) return;
    }
    // 按下即结束"查找元素"：作废在途查询，免得悬停高亮的结果回来再改矩形、和下面的拖框打架。
    // 查询本身不碰遮罩样式与鼠标捕获，所以这里不需要为输入做任何补救。
    if (cutMask) cutMask->cancelHoverQuery();
    // 点码角标：开着就收、没开就开（同一个角标再点一次 = 收回）。
    // 必须放在"点到卡外就收卡"之前 —— 否则第二次点角标会先把卡收掉、再重新开一张。
    if (!isRight && !demoMode && stage == CapStage::Adjust && !hasAnnotShapes() && cutMask) {
        const int badge = cutMask->hitCodeBadge(pos);
        if (badge >= 0) {
            if (qrCardOpen() && qrCardBadge_ == badge) {
                closeQrcodeCard();
            }
            else {
                openCodeCard(badge);
            }
            refresh();
            return;
        }
    }
    // 卡片是独立窗口（WS_EX_NOACTIVATE）：能收到这一下就说明点在卡外。
    // 这一下只做一件事 —— 收卡，然后吞掉：不启动选区拖移、不触发双击完成。
    // 想继续操作，点第二次即可。
    if (toolQrcode) {
        closeQrcodeCard();
        refresh();
        return;
    }
    if (isRight) {
        // 钢笔式笔画还没收笔：右键先以当前位置收尾，不进入"逐层退出"
        if (finishPenStroke(pos)) {
            refresh();
            return;
        }
        if (handleLayerCancel(false))
            requestExitAfterRightUp();
        return;
    }
    // 点遮罩易把全屏窗抬到前；侧栏是 owned 窗，再抬一次确保可点
    if (stage == CapStage::Long && capLong) {
		capLong->raiseTool();
		if (capLong->hitPreview(pos)) {
			capLong->onDown(pos, false);
			return;
		}
		// 裁剪线优先：它画在选区里，但按下不能被标注层吃掉（否则主窗口拖不动线）
		if (capLong->beginTrimLineDrag(pos)) return;
		if (annotLive && capLong->isEditMode()) {
			if (cutMask && cutMask->hasRect()) {
				const auto& r = cutMask->maskRect;
				if (pos.x >= (int)r.left && pos.x <= (int)r.right
					&& pos.y >= (int)r.top && pos.y <= (int)r.bottom) {
					annotDown(pos, isRight);
				}
			}
			return;
		}
		// 未开始滚动：选区仍可拖边 / 整体移动（点按不再开始滚动）
		if (!isRight && capLong->canAdjustSelection() && beginMaskResize(pos)) return;
		capLong->onDown(pos, false);
		return;
	}
    if (cutMask && !demoMode && cutMask->onInfoDown(pos)) {
        // 仅拖圆角滑条需要 Capture；点开关/色块立刻放开会抢工具栏鼠标
        if (cutMask->infoInteracting())
            SetCapture(hwnd);
        if (tip) { tip->hide(); infoTipHit_ = InfoHit::None; }
        return;
    }
    // 选区框好之后、双击空白处 = 点工具条上的「完成」（复制并退出）。有没有标注都走同一条规则：
    //   · 选区边/角是控件，交给拖边缩放，不算空白；
    //   · 标注本体/控点/文字由 annotDown 的双击手势处理，不算空白；
    //   · 无标注时这里直接完成；有标注时交给下面的 annotLive 分支再判一次。
    // 双击判定自己做：Ling 的窗口类没带 CS_DBLCLKS，WM_LBUTTONDBLCLK 根本不会来，
    // 所以用系统双击间隔（控制面板里调的那个）+ 双击判定框来认。
    bool doubleClickDown = false;
    {
        const auto now = GetTickCount64();
        doubleClickDown = (now - lastDownTime <= GetDoubleClickTime())
            && std::abs(pos.x - lastDownPos.x) <= GetSystemMetrics(SM_CXDOUBLECLK)
            && std::abs(pos.y - lastDownPos.y) <= GetSystemMetrics(SM_CYDOUBLECLK);
        lastDownTime = now;
        lastDownPos = pos;
        if (doubleClickDown && !demoMode && cutMask && cutMask->hasRect()
            && !hasAnnotShapes() && stage == CapStage::Adjust) {
            // 选区边/角是控件：不当作空白，继续走下面的拖边缩放
            const MaskHit maskHit = cutMask->hitTest(pos);
            if (maskHit == MaskHit::None || maskHit == MaskHit::Inside) {
                copyToClipboard();
                return;
            }
        }
    }
    // 演示画布：白板交互（调整背景拖边 / 底部页码）优先于标注
    if (demoMode && demoBoardActive() && !isRight) {
        if (demoBoard_.adjust) {
            const int edge = demoBoardEdgeAt(pos);
            if (edge) {
                demoBoard_.dragging = true;
                demoBoard_.dragEdge = edge;
                demoBoard_.dragStart = pos;
                demoBoard_.dragRect = demoBoardCurrentRect();
                isPress = true;
                SetCapture(hwnd);
                return;
            }
        }
        else if (demoBoard_.mode == DemoBoard::Mode::Images && !demoBoard_.chips.empty()) {
            for (size_t i = 0; i < demoBoard_.chips.size(); ++i) {
                const auto& r = demoBoard_.chips[i];
                if ((float)pos.x >= r.left && (float)pos.x < r.right
                    && (float)pos.y >= r.top && (float)pos.y < r.bottom) {
                    demoBoard_.page = (int)i;
                    refresh();
                    return;
                }
            }
        }
    }
    if (annotLive) {
        if (beginMaskResize(pos)) return;
        // 有标注时：双击空白（无标注命中、无选中、非编辑、非绘制）同样 = 完成。
        if (doubleClickDown && canFinishOnBlankDoubleClick(pos)) {
            copyToClipboard();
            return;
        }
        annotDown(pos, isRight);
        return;
    }
    // 演示画布：没开标注会话（默认工具=无）时画布不响应点击，别退化成"拖选区"
    if (demoMode) return;
    // 录屏开录后：选框完全锁死，不能再拖/挪；标注的点击与拖动由上面的 annotLive
    // 分支处理（选了标注工具后 annotLive 为 true），这里没有别的事可做。
    if (stage == CapStage::Video && capVideo && capVideo->isRecording()) return;
    if (stage == CapStage::Select) {
        isPress = true;
        selectDragging_ = false;
        selectionFromElement_ = false;
        cutMask->startMakeRect(pos);
        refresh();
    }
    else if (stage == CapStage::Adjust) {
        // 识别结果面板开着时，选区内部整体拖移会把面板一起带走（"拖着结果走"）。
        // beginMaskResize 里已经挡了，但无标注时 annotLive 为 false，会从这条分支溜过去；
        // 这里同样只放行边/角缩放，选区内部按下不启动调整。
        if (toolOcr && cutMask->hitTest(pos) == MaskHit::Inside) return;
        isPress = true;
        cutMask->startAdjust(pos);
        setPixForMask(pos);
        if (cutMask->adjustingHit() != MaskHit::None) {
            SetCapture(hwnd); // 拖边时结果窗盖在选区上，无 Capture 则抬起被抢走、isPress 卡死
            setToolChromeHidden(true);
        }
        refresh();
    }
    else if (videoCanAdjust()) {
        isPress = true;
        cutMask->startAdjust(pos);
        setPixForMask(pos);
        if (cutMask->adjustingHit() != MaskHit::None) {
            SetCapture(hwnd);
            setToolChromeHidden(true);
        }
        refresh();
    }
}

void WinCap::updateInfoBarTip(POINT pos)
{
	if (!cutMask || cutMask->hideLabel) {
		if (tip && infoTipHit_ != InfoHit::None) {
			tip->hide();
			infoTipHit_ = InfoHit::None;
		}
		return;
	}
	const auto hit = cutMask->hitInfoControl(pos);
	const wchar_t* text = nullptr;
	switch (hit) {
	case InfoHit::Lock: text = L"锁定比例"; break;
	case InfoHit::Radius: text = L"圆角"; break;
	case InfoHit::Shadow: text = L"投影"; break;
	default: break;
	}
	if (!text) {
		if (tip && infoTipHit_ != InfoHit::None) {
			tip->hide();
			infoTipHit_ = InfoHit::None;
		}
		return;
	}
	float sx = 0.f, sy = 0.f;
	if (!cutMask->infoTipAnchor(hit, sx, sy)) return;
	// 同一个控件就别每次鼠标移动都重挂一遍：Tip 的锚点在信息栏上是固定的，
	// 旧代码在信息栏上滑动时会把 showAt（重排 + 定位 + 显示）跑满每一个 WM_MOUSEMOVE
	if (hit == infoTipHit_) return;
	// Tip 用 Node* 做归属比较；信息栏无 Node，用稳定哨兵指针
	static char tipIds[3]{};
	Ling::Node* owner = nullptr;
	if (hit == InfoHit::Lock) owner = reinterpret_cast<Ling::Node*>(&tipIds[0]);
	else if (hit == InfoHit::Radius) owner = reinterpret_cast<Ling::Node*>(&tipIds[1]);
	else owner = reinterpret_cast<Ling::Node*>(&tipIds[2]);
	infoTipHit_ = hit;
	if (!tip) tip = std::make_unique<Tip>(this);   // 懒创建：只有真的要用提示时才付 comctl32 初始化
	tip->showAt(owner, sx, sy, text);
}

void WinCap::onMove(POINT pos)
{
    // 光标离开窗口时 Ling 会投递一个 INT_MAX 的哨兵位置（其它浮层也是这么判的）。
    // 不能拿它当真实坐标：setPixPos 会把它夹到窗口右下角，放大镜就闪到右下角去了。
    if (pos.x == INT_MAX || pos.y == INT_MAX) {
        // 光标离开窗口：把角标的停悬态清掉，否则它会一直亮着
        if (ocrLongPressArmed_ || ocrOriginalShown_) cancelOcrLongPress();
        if (cutMask && cutMask->codeHover() >= 0) {
            cutMask->setCodeHover(-1);
            refresh();
        }
        return;
    }
    if ((ocrLongPressArmed_ || ocrOriginalShown_)
        && std::abs(pos.x - ocrLongPressPos_.x) + std::abs(pos.y - ocrLongPressPos_.y) > 6)
        cancelOcrLongPress();
    if (penEraseActive()) {
        annotMove(pos);
        return;
    }
    // 白板：正在拖背景边/角
    if (demoMode && demoBoard_.dragging) { demoBoardUpdateResize(pos); return; }
    if (cutMask && cutMask->infoInteracting()) {
        cutMask->onInfoMove(pos);
        return;
    }
    // 演示画布不绘制信息栏（也不应命中它），不再弹出该区域的悬停提示
    if (!demoMode) updateInfoBarTip(pos);
    // 码角标停悬：纯矩形命中，不再解码（解码早在框选定格时做完了）
    if (!demoMode && !isPress && !annotLive && cutMask && stage == CapStage::Adjust) {
        const int badge = cutMask->hitCodeBadge(pos);
        if (badge != cutMask->codeHover()) {
            cutMask->setCodeHover(badge);
            refresh();
        }
    }
    // 长截图：预览交互优先于标注（编辑态也要能拖/悬停预览）
    if (stage == CapStage::Long && capLong) {
        // 未开始滚动：拖边 / 整体移动选区（与 Adjust 同一套跟手逻辑）
        if (maskDragging && isPress) {
            POINT cur{};
            GetCursorPos(&cur);
            ScreenToClient(hwnd, &cur);
            cutMask->adjust(cur);
            if (cutMask->isResizingEdge()) setPixForMask(cur);
            syncViewportFiltersGeometry();   // 水印实时跟手（包浆等松手再重建）
            refresh();
            return;
        }
        capLong->onMove(pos);
        if (capLong->isPreviewPanning() || capLong->isSelViewportPanning()
			|| capLong->isTrimming()
			|| capLong->hitPreview(pos)) {
            setCursor();
            return;
        }
        if (annotLive && capLong->isEditMode()) {
            annotMove(pos);
            setCursor();
            return;
        }
        setCursor();
        return;
    }
    // 拖选区（开录后整体挪动 / 长图编辑态）：不管有没有标注会话都要跟手
    if (maskDragging && isPress) {
        POINT cur{};
        GetCursorPos(&cur);
        ScreenToClient(hwnd, &cur);
        cutMask->adjust(cur);
        if (cutMask->isResizingEdge()) setPixForMask(cur);
        syncViewportFiltersGeometry();   // 水印实时跟手（包浆等松手再重建）
        syncQrcodePanel();
        refresh();
        return;
    }
    if (annotLive) {
        annotMove(pos);
        setCursor();
        return;
    }
    if (stage == CapStage::Select) {
        if (isPress) {
            POINT cur{};
            GetCursorPos(&cur);
            ScreenToClient(hwnd, &cur);
            // 超过单击抖动阈值才算拖动 → 才出放大镜
            if (!selectDragging_) {
                const int moved = std::abs(cur.x - lastDownPos.x) + std::abs(cur.y - lastDownPos.y);
                if (moved > 3) selectDragging_ = true;
            }
            // 只有真正拖动后才改写选区：单击时保留「查找元素」悬停到的那个框。
            // 否则一点点手抖就会 makeRect 出一个极小的框（常是 0 宽或 0 高），hasRect() 判空后
            // onUp 直接 return —— 表现就是"单击没确认、要连点好几次才成"。
            if (selectDragging_) {
                cutMask->makeRect(cur);
                setPixPos(cur);
            }
            refresh();
        }
        else {
            // 「查找窗口元素」只控制**悬停吸附**：highlight() 才是发元素查询、
            // 把选框吸到窗口/控件上的那一步。放大镜是独立能力 ——
            // 关掉查找元素也照常跟随光标，取色/看像素不受影响。
            if (!demoMode && Setting::get()->getFindWindowElements()) cutMask->highlight(pos);
            if (!demoMode) {
                setPixPos(pos);
                refresh();
            }
        }
        setCursor();
    }
    else if (stage == CapStage::Adjust) {
        if (isPress) {
            POINT cur{};
            GetCursorPos(&cur);
            ScreenToClient(hwnd, &cur);
            cutMask->adjust(cur);
            if (cutMask->isResizingEdge()) setPixForMask(cur);
            syncViewportFiltersGeometry();   // 没选工具但水印还留着时也要跟手
            syncQrcodePanel();
            refresh();
        }
        setCursor();
    }
    else if (videoCanAdjust()) {
        if (isPress) {
            POINT cur{};
            GetCursorPos(&cur);
            ScreenToClient(hwnd, &cur);
            cutMask->adjust(cur);
            if (cutMask->isResizingEdge()) setPixForMask(cur);
            syncViewportFiltersGeometry();
            syncQrcodePanel();
            refresh();
        }
        setCursor();
    }
}

void WinCap::onUp(POINT pos, bool isRight)
{
    pressOnSelection_ = false;   // 松手即交还键盘归属
    // 长按看原图：松开只恢复 OCR 浮层，不把这次按下当成点选/完成
    const bool wasOcrOriginal = ocrOriginalShown_;
    cancelOcrLongPress();
    if (penEraseActive()) {
        annotUp(pos, false);
        return;
    }
    if (wasOcrOriginal) {
        // 长按只是看原图：收掉按下时可能起了一半的拖拽/点按状态
        isPress = false;
        maskDragging = false;
        if (GetCapture() == hwnd) ReleaseCapture();
        return;
    }
    // 白板：结束背景拖拽
    if (demoMode && demoBoard_.dragging) {
        demoBoardUpdateResize(pos);                 // 补最后一次移动，保证落点精确
        const int page = demoBoardPageIndex();
        const D2D1_RECT_F before = demoBoard_.dragRect;
        const D2D1_RECT_F after = demoBoardCurrentRect();
        demoBoard_.dragging = false;
        demoBoard_.dragEdge = 0;
        isPress = false;
        if (GetCapture() == hwnd) ReleaseCapture();
        const bool changed = std::fabs(after.left - before.left) > 0.5f
            || std::fabs(after.top - before.top) > 0.5f
            || std::fabs(after.right - before.right) > 0.5f
            || std::fabs(after.bottom - before.bottom) > 0.5f;
        // 调整背景算一步撤销：记在 History 里，Ctrl+Z / 撤销按钮可以回滚尺寸
        if (changed && history) history->addBoardResize(page, before, after);
        refresh();
        return;
    }
    if (isRight) {
        if (deferExitAfterRightUp) {
            deferExitAfterRightUp = false;
            ReleaseCapture();
            close();
        }
        return;
    }
    if (cutMask && cutMask->infoInteracting()) {
        cutMask->onInfoUp();
        ReleaseCapture();
        return;
    }
    if (stage == CapStage::Long && capLong) {
        // 谁抓住的鼠标，抬起就交给谁：裁剪手柄是 CapLong 自己抓的，
        // 必须在这里先收尾 —— 否则会被下面「编辑态标注抬起」截走，
        // 表现就是松手不落点、线继续跟着鼠标走。
        if (capLong->isTrimming()) {
            capLong->onUp(pos);
            return;
        }
        // 同理：预览拖动 / 选区视口拖动也是 CapLong 抓的，抬起先交回给它，
        // 不然编辑态（annotLive）会把抬起截走，拖拽状态残留 = 松手后还跟着鼠标。
        if (capLong->isPreviewPanning()) {
            capLong->onUp(pos);
            return;
        }
        if (capLong->isSelViewportPanning()) {
            capLong->onUp(pos);
            ReleaseCapture();
            return;
        }
        // 未开始滚动：结束选区拖边 / 移动
        if (maskDragging) {
            maskDragging = false;
            isPress = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            if (cutMask) cutMask->endAdjust();
            syncViewportFilters();
            setToolChromeHidden(false);
            capLong->layoutTool();
            refresh();
            return;
        }
        if (capLong->isPreviewPanning()) {
            capLong->onUp(pos);
            return;
        }
        if (annotLive && capLong->isEditMode()) {
            annotUp(pos, isRight);
            return;
        }
        if (capLong->isSelViewportPanning()) {
            capLong->onUp(pos);
            ReleaseCapture();
            return;
        }
        capLong->onUp(pos);
        return;
    }
    // 拖选区收尾：开录后整体挪动时 annotLive 可能还是 false，所以放在标注分支外面
    if (maskDragging) {
        maskDragging = false;
        isPress = false;
        ReleaseCapture();
        if (cutMask) cutMask->endAdjust();
        syncViewportFilters();
        setToolChromeHidden(false);
        refresh();
        return;
    }
    if (annotLive) {
        annotUp(pos, isRight);
        return;
    }
    // 演示画布：没有标注会话时点击已在 onDown 被吃掉，这里不要再走"改选区收尾"
    if (demoMode) return;
    if (stage == CapStage::Select) {
        // 没有按下就来的抬起：托盘菜单项是在 mouse **down** 上触发命令的（Ling::Button::onDown），
        // 菜单随之销毁，用户那一下抬手就落到刚 show() 出来的本窗口上。而"查找元素"悬停
        // 已经把 maskRect 铺好了（CutMask::setHoverTarget / snapHoverTarget），旧代码只看
        // hasRect() 就会把它当成"框选完成"：截图会话直接带着悬停元素的框进 Adjust，
        // 托盘「屏幕录制」更是一路冲进录制 —— 表现就是"没有查找元素和框选，点了就没了"。
        // 所以这里必须要求"这一次确实按下过"。
        if (!isPress) return;
        // 按下时框已经定格；抬起时光标若已不在这个框里（贴边点击、或节流期间又挪了 1~2px），
        // 这次不当成确认，按当前位置立即重查一次 —— 否则会把 1~2px 外的旧元素当成选中结果。
        if (!selectDragging_ && cutMask->hoverPicked()) {
            const auto& mr = cutMask->maskRect;
            if (pos.x < (int)std::floor(mr.left) || pos.x >= (int)std::ceil(mr.right)
                || pos.y < (int)std::floor(mr.top) || pos.y >= (int)std::ceil(mr.bottom)) {
                isPress = false;
                selectDragging_ = false;
                cutMask->highlight(pos, true);
                refresh();
                return;
            }
        }
        // 没有拖拽、悬停停在窗口元素上 → 这次是"点选窗口"，按焦点窗口处理（文件名/历史来源）
        selectionFromElement_ = !selectDragging_ && cutMask->hoverPicked();
        isPress = false;
        selectDragging_ = false;
        if (!cutMask->hasRect()) return;
        // 小于 5×5 物理像素的选区不算截图：直接丢弃，回到查找元素
        if (captureRectTooSmall(cutMask->maskRect)) {
            selectionFromElement_ = false;
            cutMask->clearRect();
            refresh();
            return;
        }
        if (enterByArg()) return;
        if (GetKeyState(VK_CONTROL) & 0x8000) {
            startPin();
            return;
        }
        enterAdjustSelection();
        // 框选定格：立刻扫一遍（不等去抖），有码的话角标几乎立刻浮出来
        scheduleCodeScan(true);
        // 托盘「屏幕录制」进来的一次会话：框完直接进录屏，不再弹截图工具栏
        if (pendingRecord) {
            pendingRecord = false;
            startVideo();
            return;
        }
        makeToolCap();
    }
    else if (stage == CapStage::Adjust) {
        isPress = false;
        ReleaseCapture();
        if (cutMask) cutMask->endAdjust();
        setToolChromeHidden(false);
        syncQrcodePanel();
        // 拖完边角松手：选区定格了，重新扫一遍
        scheduleCodeScan();
        refresh();
    }
    else if (videoCanAdjust()) {
        isPress = false;
        ReleaseCapture();
        if (cutMask) cutMask->endAdjust();
        setToolChromeHidden(false);
        syncQrcodePanel();
        refresh();
    }
}

// close() 里 DestroyWindow 之后同步触发 onDestroy，而这条路径通常是从某个工具条的按钮
// 回调里一路进来的（工具条是 WinCap / CapLong / CapVideo 的成员）。在这里直接
// winCap.reset() 就是 use-after-free，所以窗口句柄立即销毁，C++ 对象的释放推迟到下一轮消息循环。
void WinCap::onClosed()
{
    if (isClosed) return;
    isClosed = true;
    const bool effectsMouse = winCapEffects.get() == this;
    const bool effectsKey = winCapEffectsKey.get() == this;
    const bool effectsLayer = effectsMouse || effectsKey;
    // 立刻废掉所有在途录屏回调：它们之后只能清理临时文件，不能再碰已关闭的会话。
    const uint64_t closedToken = sessionToken_;
    sessionToken_ = 0;
    demoRecFinishing_ = false;
    if (effectsLayer) {
        // 功能演示效果宿主只回收自己这一层的资源。普通 F1/F2/F3 会话此时可能还开着，
        // 不能替它们撤全局键、还输入法、释放 OCR/翻译引擎或销毁工具栏。
        RemoveWindowSubclass(hwnd, &WinCap::keySubclassProc, 1);
        CaptureEsc::release(hwnd);
        killTimer(recCursorTimerId);
        killTimer(demoMagnifierTimerId);
        killTimer(demoRecTickTimerId);
        killTimer(keyOverlayTimerId);
        if (effectsMouse) {
            ensureMagHook(false);
            MagLens::get().hide();
            restoreZoomCursor();
            KeySimManager::get().setSceneActive(false);
            // 主录制收尾阶段不再重画已经消失的效果层。
            FeatureDemoOverlay::publish({});
            mouseTrail_ = {};
            mouseClicks_.clear();
            mouseBtnDown_[0] = mouseBtnDown_[1] = mouseBtnDown_[2] = false;
        }
        stopKeyOverlay();
        Ling::App::get()->dq.TryEnqueue([this, closedToken, effectsMouse, effectsKey]() {
            // 地址可能被下一轮立即新建的效果宿主复用，必须连会话令牌一起比对。
            if (effectsMouse && winCapEffects.get() == this
                && winCapEffects->sessionToken_ == closedToken)
                winCapEffects.reset();
            if (effectsKey && winCapEffectsKey.get() == this
                && winCapEffectsKey->sessionToken_ == closedToken)
                winCapEffectsKey.reset();
        });
        return;
    }
    // 会话收工：把输入法还回窗口（不能走"进入文字编辑"那一支，那会把窗口标成编辑态）
    restoreAnnotTextIme();
    captureTrailSessionClosed();
    RemoveWindowSubclass(hwnd, &WinCap::keySubclassProc, 1);
    deferExitAfterRightUp = false;
    CaptureEsc::release(hwnd);
    killTimer(recCursorTimerId);
    killTimer(demoMagnifierTimerId);
    killTimer(demoRecTickTimerId);
    killTimer(codeScanTimerId);
    KeySimManager::get().setSceneActive(false);
    ensureMagHook(false);
    demoMagnifierTemp_ = false;
    magnifierOverride_ = -1;
    magnifierZoom_ = 1.5f;
    MagLens::get().setZoom(1.5f);
    MagLens::get().hide();
    restoreZoomCursor();
    if (capVideo) capVideo->setCursorHidden(false);
    MagLens::get().hide();
    demoRecRunning_ = false;
    demoRecPaused_ = false;
    annotLive = false;
    // 选框层先收：它每帧都要读 cutMask，必须赶在 cutMask 释放/停绘之前销毁
    chrome_.reset();
    // 截图会话结束：把离线翻译引擎（模型几百 MB）还回去。它平时按语言对常驻换速度，
    // 但这一次截图已经收工，没有继续留着的理由 —— 下次要用再重新加载。
    // release() 内部加锁：若还有后台翻译在跑会等它收尾，不会把正在用的引擎抽掉。
    BergamotEngine::release();
    // 同理把离线识别引擎（PP-OCRv6，常驻约 100MB）还回去：一次截图已经收工，
    // 没有继续留着的理由 —— lw_ocr_free 会把引擎内存真正交还，下次要用再重建。
    // releaseIfIdle：贴图那边的后台识别可能正跑着，UI 线程不能在这里等它收尾。
    LwPpOcrEngine::releaseIfIdle();
    // 会话结束：把那几条临时全局键从钩子上撤掉（幂等，本来没挂也安全）
    syncGlobalCommandKeys(0);
    stopKeyOverlay();
    if (capVideo) capVideo->dispose();
    if (capLong) capLong->dispose();
    closeQrcodeCard();
    if (toolCap) toolCap->close();
    if (toolSub) toolSub->close();
    // OCR/翻译结果面板也一起收掉：它跟其它子工具一样挂在会话上，之前漏了这一句，
    // 面板要等下面延迟队列里的 winCap.reset() 才销毁 —— 期间它的选区像素（srcImage_）
    // 和自绘 D2D 资源还挂着，占用看着就"降不下去"。
    if (toolOcr) { toolOcr->close(); toolOcr.reset(); }
    WinCap* const closedLayer = effectsLayer ? this : nullptr;
    Ling::App::get()->dq.TryEnqueue([effectsLayer, closedLayer]() {
        // 只释放本轮会话：关闭后立刻重新开启演示会先建好新对象，旧会话的延迟任务不能误删它。
        if (effectsLayer) {
            if (winCapEffects.get() == closedLayer) winCapEffects.reset();
        }
        else winCap.reset();
        // 会话彻底收工（窗口对象全销毁、图形设备按需 dispose）之后，主动把工作集里的闲页换出去：
        // 图形设备/COM 那些常驻页不会自己还给系统，任务管理器里就一直挂着二十几 MB 不回落。
        // 代价是下次开截图的第一帧要把页换回来，多几十毫秒。
        if (!effectsLayer)
            SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
        if (!effectsLayer && !WinPin::hasWindow()) {
            if (Ling::App::get()->args[L"--auto-quit"] == L"true") {
                Ling::App::get()->quit(0);
            }
            else {
                Update::checkLater();
            }
        }
    });
}

void WinCap::stopIfRecording()
{
    if (!winCap || !winCap->capVideo) return;
    // 正在录制：先停止编码线程，避免退出时线程与设备卡死。
    // 退出时没有人会再点 ✓，这份半成品不保留（不落盘、不留临时文件）
    winCap->capVideo->discard();
}

void WinCap::makeToolCap()
{
    if (toolCap) {
        layoutTool(toolCap.get());
        toolCap->show();
        return;
    }
    clearMainToolUserPlaced();
    toolCap = std::make_unique<ToolCap>(this);
    toolCap->createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP);
    toolCap->bindOwner(hwnd);
    layoutTool(toolCap.get());
    // 查找元素阶段还没有工具栏：此时用快捷键切换「显示光标」只会更新 showCursor 状态。
    // 框选完成首次建栏时必须从宿主状态回灌选中态/提示，否则功能已开但按钮仍是普通态。
    toolCap->syncActionStates();
}

bool WinCap::enterByArg()
{
    // 命令行入口是一次性的：值已在 init 里从 args 取走并只带进本次会话（见 init）。
    // 先拷一份再清空 —— startPin() 会直接关闭本会话（this 随后销毁），不能再用成员。
    if (enterArg_.empty()) return false;
    const std::wstring val = enterArg_;
	enterArg_.clear();
	enterAdjustSelection();
	if (val == L"long") startLong();
    else if (val == L"video") startVideo();
    else if (val == L"ocr") startOcr();
    else if (val == L"pin") startPin();
    else return false;
    return true;
}

void WinCap::relayoutTool()
{
    if (capLong) capLong->layoutTool();
    else if (capVideo) capVideo->layoutTool();
    else if (toolCap) layoutTool(toolCap.get());
}

bool WinCap::computeToolbarDefaultPosition(ToolbarWindow* tool, int& outX, int& outY, int alignOverride) const
{
    if (!tool || !cutMask) return false;
    int toolW = (int)(tool->w + 0.5f);
    const int toolH = (int)(tool->h + 0.5f);
    const int pad = (int)(ToolbarTheme::shadowPad * tool->dpi + 0.5f);
    const int visualH = (std::max)(1, toolH - pad * 2);
    const int visualW = (std::max)(1, toolW - pad * 2);
    const int maskLeftScr = x + (int)cutMask->maskRect.left;
    const int maskTopScr = y + (int)cutMask->maskRect.top;
    const int maskRightScr = x + (int)cutMask->maskRect.right;
    const int maskBottomScr = y + (int)cutMask->maskRect.bottom;
    RECT maskScrRect{ maskLeftScr, maskTopScr, maskRightScr, maskBottomScr };
    MONITORINFO mi{ sizeof(MONITORINFO) };
    HMONITOR hMon = MonitorFromRect(&maskScrRect, MONITOR_DEFAULTTONEAREST);
    if (!hMon || !GetMonitorInfoW(hMon, &mi)) return false;
    const int gap = (int)(cutMask->strokeWidth + 2.f * tool->dpi + 0.5f);
    const bool fitBelow = (maskBottomScr + gap + visualH) <= mi.rcWork.bottom;
    const bool fitAbove = (maskTopScr - gap - visualH) >= mi.rcWork.top;
    const int align = (alignOverride >= 0)
        ? alignOverride
        : (Setting::get() ? Setting::get()->getCaptureToolbarAlign() : 0);
    int toolX = maskLeftScr - pad;
    if (align == 1) toolX = maskRightScr - visualW - pad;
    else if (align == 2) toolX = maskLeftScr + (maskRightScr - maskLeftScr - visualW) / 2 - pad;
    int toolY = 0;
    if (fitBelow) toolY = maskBottomScr + gap - pad;
    else if (fitAbove) toolY = maskTopScr - gap - toolH + pad;
    else {
        const int inset = (int)(15.f * tool->dpi + 0.5f);
        toolX = maskLeftScr + (maskRightScr - maskLeftScr - visualW) / 2 - pad;
        toolY = maskBottomScr - inset - visualH - pad;
        const int maxY = mi.rcWork.bottom - inset - visualH - pad;
        if (toolY > maxY) toolY = maxY;
        if (toolY < mi.rcWork.top) toolY = mi.rcWork.top;
    }
    if (toolX < mi.rcWork.left) toolX = mi.rcWork.left;
    if (toolX + toolW > mi.rcWork.right) toolX = mi.rcWork.right - toolW;
    outX = toolX;
    outY = toolY;
    return true;
}

void WinCap::layoutTool(ToolbarWindow* tool, int alignOverride)
{
    if (!tool) return;
    if (isMainToolUserPlaced()) {
        // 用户手动摆过：不动位置，但仍按它落点所在显示器校正缩放。
        tool->adoptMonitorDpi();
        return;
    }
    int toolW = (int)(tool->w + 0.5f);
    const int toolH = (int)(tool->h + 0.5f);
    // 演示模式：全屏画布铺满**整个虚拟桌面**，它的 x/w 是「所有显示器拼起来」的坐标系，
    // 用它的中线居中会正好落到两块屏的接缝上。工具栏默认锚定**主屏**工作区顶部居中；
    // 用户拖到别的显示器后就按拖放位置停（isMainToolUserPlaced 已在上面挡掉）。
    if (demoMode) {
        auto placeOnPrimary = [&]() {
            MONITORINFO mi{ sizeof(MONITORINFO) };
            if (!GetMonitorInfoW(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi)) {
                mi.rcWork = RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
            }
            const int gap = (int)(12.f * tool->dpi + 0.5f);
            int toolX = (int)mi.rcWork.left + ((int)(mi.rcWork.right - mi.rcWork.left) - toolW) / 2;
            const int maxX = (std::max)((int)mi.rcWork.left, (int)mi.rcWork.right - toolW);
            if (toolX > maxX) toolX = maxX;
            const int toolY = (int)mi.rcWork.top + gap;
            if (tool->x != toolX || tool->y != toolY) tool->setPosition(toolX, toolY);
        };
        placeOnPrimary();
        // 落到主屏之后按**这块屏**的缩放校正一次：演示画布的宿主窗口铺满所有显示器，
        // 它的 dpi 只代表其中一块屏，照抄会让整条栏偏大/偏小（属性栏也会跟着对不齐）。
        // 尺寸变了就按新宽度再居中一次。
        if (tool->adoptMonitorDpi()) {
            toolW = (int)(tool->w + 0.5f);
            placeOnPrimary();
        }
        return;
    }
    // shadowPad 曾为投影透明边；现为 0，工具窗即可视栏面
    const int pad = (int)(ToolbarTheme::shadowPad * tool->dpi + 0.5f);
    const int visualH = (std::max)(1, toolH - pad * 2);
    const int visualW = (std::max)(1, toolW - pad * 2);

    const int maskLeftScr = x + (int)cutMask->maskRect.left;
    const int maskTopScr = y + (int)cutMask->maskRect.top;
    const int maskRightScr = x + (int)cutMask->maskRect.right;
    const int maskBottomScr = y + (int)cutMask->maskRect.bottom;

    RECT maskScrRect{ maskLeftScr, maskTopScr, maskRightScr, maskBottomScr };
    HMONITOR hMon = MonitorFromRect(&maskScrRect, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(MONITORINFO) };
    GetMonitorInfo(hMon, &mi);

    const int gap = (int)(cutMask->strokeWidth + 2.f * tool->dpi + 0.5f);
    const bool fitBelow = (maskBottomScr + gap + visualH) <= mi.rcWork.bottom;
    const bool fitAbove = (maskTopScr - gap - visualH) >= mi.rcWork.top;

    // 可视栏横向对齐：按「功能设置 → 其他功能 → 工具栏对齐」贴选区左缘 / 右缘 / 中线
    //（默认左对齐，与左上角信息栏同侧）
    const int align = (alignOverride >= 0)
        ? alignOverride
        : (Setting::get() ? Setting::get()->getCaptureToolbarAlign() : 0);
    int toolX = maskLeftScr - pad;
    if (align == 1) {
        // 右对齐：可视栏右缘贴选区右缘
        toolX = maskRightScr - visualW - pad;
    }
    else if (align == 2) {
        // 居中：可视栏中线与选区中线重合
        toolX = maskLeftScr + (maskRightScr - maskLeftScr - visualW) / 2 - pad;
    }
    int toolY = 0;
    if (fitBelow) {
        toolY = maskBottomScr + gap - pad;
    }
    else if (fitAbove) {
        toolY = maskTopScr - gap - toolH + pad;
    }
    else {
        // 选区外上下都放不下（典型：全屏录制）→ 放进选区内部时用"下中"：
        // 水平居中到选区中线，纵向离选区底 15 逻辑像素（不贴着屏幕/选区底边）。
        // 选区铺到屏幕底（全屏）时再按工作区夹一次，免得压在任务栏上。
        const int inset = (int)(15.f * tool->dpi + 0.5f);
        toolX = maskLeftScr + (maskRightScr - maskLeftScr - visualW) / 2 - pad;
        toolY = maskBottomScr - inset - visualH - pad;
        const int maxY = mi.rcWork.bottom - inset - visualH - pad;
        if (toolY > maxY) toolY = maxY;
        if (toolY < mi.rcWork.top) toolY = mi.rcWork.top;
    }

    if (toolX < mi.rcWork.left) toolX = mi.rcWork.left;
    if (toolX + toolW > mi.rcWork.right) toolX = mi.rcWork.right - toolW;
    if (tool->x == toolX && tool->y == toolY) return;
    tool->setPosition(toolX, toolY);
    // 落到目标屏后按这块屏的缩放校正一次；尺寸变了就按新宽度重新贴边。
    if (tool->adoptMonitorDpi()) layoutTool(tool, alignOverride);
}

void WinCap::enterLiveStage()
{
    // 底图是拖框那一刻的静态截图，自本阶段起不再绘制 ——
    // 否则录屏与滚动截图取到的都是这张静态底图。只保留遮罩，选区内部为透明区域。
    hideScreenImg = true;
    // 尺寸标签放不下时会折回选区内部（全屏必然如此），那就会被录进去 / 滚进长图。
    // 选区这时已经定死了，标签也没什么可看的，直接不画 —— 这样选区内就真的什么都不画了，
    // 不必再拿 WDA_EXCLUDEFROMCAPTURE 去摘整块屏幕大小的宿主窗口
    cutMask->hideLabel = true;
    // 进录屏/长图：角标和卡片都得走 —— 它们会被录进视频 / 拼进长图（录制侧还可能被排除捕获，
    // 那就会出现"屏幕上有点，录出来没有"的怪异感）
    if (qrCardOpen()) closeQrcodeCard();
    cutMask->clearCodeBadges();
    killTimer(codeScanTimerId);
    if (toolCap) toolCap->hide();
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    refresh();
}

bool WinCap::videoCanAdjust() const
{
	return stage == CapStage::Video && capVideo && !capVideo->isRecording() && !isMouseTransparent;
}

bool WinCap::maskSizeLocked() const
{
	// 录屏已开录：画幅定死
	if (stage == CapStage::Video && !videoCanAdjust()) return true;
	// 长图已开始滚动（含暂停 / 编辑态）：画幅同样定死
	if (stage == CapStage::Long && capLong && capLong->capturing()) return true;
	return false;
}

bool WinCap::maskMoveLocked() const
{
	// 录屏开录后选区完全钉死：不再允许拖边框或拖内部平移，鼠标事件留给标注层。
	if (stage == CapStage::Video && capVideo && capVideo->isRecording()) return true;
	// 长图由同一块选区逐帧拼接，滚动中挪动会使已拼部分与新帧错位，故连整体挪动也禁止
	return stage == CapStage::Long && capLong && capLong->capturing();
}

// 「选框鼠标跟随」(视频录制)：录制中且处于穿透态时，光标贴近选区边缘就自动平移选区，
// 让操作始终留在录制画面内。穿透后本窗口收不到鼠标移动事件，只能按固定间隔轮询光标位置。
// 平移只改位置、不改画幅（与 maskSizeLocked 的"录制中不许改大小"一致）。
bool WinCap::updateSelFollowCursor()
{
	if (stage != CapStage::Video) { killTimer(recCursorTimerId); return false; }
	if (!cutMask || !cutMask->hasRect()) return false;
	if (!capVideo || !capVideo->isRecording()) return false;
	if (!isMouseTransparent) return false;   // 只在穿透模式下跟随
	if (!Setting::get() || !Setting::get()->getSelFollowMouse()) return false;

	POINT cur{};
	if (!GetCursorPos(&cur)) return false;
	// 光标停在录屏工具栏 / 属性栏上时不做跟随：那是在操作本软件，不是在操作被录程序。
	// 不加这条，点一下穿透按钮，选区就被光标拖着往工具栏方向跑（实测会一路跟到工具栏上）。
	if (HWND under = WindowFromPoint(cur)) {
		if ((capVideo && under == capVideo->toolHwnd())
			|| (toolSub && under == toolSub->hwnd))
			return false;
	}
	ScreenToClient(hwnd, &cur);        // 选区是客户区坐标（窗口铺满整个虚拟桌面）

	const auto& r = cutMask->maskRect;
	// 触发带：默认 24 逻辑像素；选区较大时取边长的 1/5 —— 鼠标移到"边框 1/5 处"就开始跟随，
	// 不用贴到最边上才动。
	const float bw = r.right - r.left;
	const float bh = r.bottom - r.top;
	const float mx = std::max(selFollowMargin * dpi, bw * 0.2f);
	const float my = std::max(selFollowMargin * dpi, bh * 0.2f);
	float dx = 0.f, dy = 0.f;
	if (cur.x < r.left + mx)        dx = (float)cur.x - (r.left + mx);
	else if (cur.x > r.right - mx)  dx = (float)cur.x - (r.right - mx);
	if (cur.y < r.top + my)         dy = (float)cur.y - (r.top + my);
	else if (cur.y > r.bottom - my) dy = (float)cur.y - (r.bottom - my);
	if (dx == 0.f && dy == 0.f) return false;
	// 平滑：每帧只走剩余越界距离的一部分（指数缓动）并限制单帧最大位移。
	// 原来一帧就挪到"光标刚好回到线内"，看起来是整块瞬移，现在变成连续跟手。
	const float maxStep = selFollowMaxStep * dpi;
	dx = std::clamp(dx * selFollowEase, -maxStep, maxStep);
	dy = std::clamp(dy * selFollowEase, -maxStep, maxStep);
	// 浮点步长可能小于 1px 被取整吃掉 → 按方向给最小 1px，避免越靠近边界越"爬不动"
	if (dx > 0.f && dx < 1.f) dx = 1.f;
	else if (dx < 0.f && dx > -1.f) dx = -1.f;
	if (dy > 0.f && dy < 1.f) dy = 1.f;
	else if (dy < 0.f && dy > -1.f) dy = -1.f;
	// 传光标作为"定屏依据"：鼠标一进另一块显示器，选区就整块贴过去（录制侧同步换采集目标），
	// 否则光标只是越出选区、选区却卡在原屏边缘不动
	if (!cutMask->translateBy(dx, dy, &cur)) return false;   // 已贴到桌面边缘、挪不动了

	if (annotLive) syncViewportFilters();
	if (annotLive) layoutTools();
	else if (capVideo) capVideo->layoutTool();
	syncQrcodePanel();
	syncOcrPanel();
	// 探针：每 5 秒汇报一次跟随触发频率与耗时，用来判断选框鼠标跟随本身是不是热点
	static ULONGLONG s_lastFollowLog = 0;
	static unsigned s_followMoves = 0;
	++s_followMoves;
	const ULONGLONG now = GetTickCount64();
	if (s_lastFollowLog == 0) s_lastFollowLog = now;
	if (now - s_lastFollowLog >= 5000) {
		RunLog::info(wfmt(L"record: ui-follow moves=%u in %llums rect=%.0f,%.0f %.0fx%.0f",
			s_followMoves, now - s_lastFollowLog,
			cutMask->maskRect.left, cutMask->maskRect.top,
			cutMask->maskRect.right - cutMask->maskRect.left,
			cutMask->maskRect.bottom - cutMask->maskRect.top));
		s_lastFollowLog = now;
		s_followMoves = 0;
	}
	return true;
}

// 「鼠标轨迹效果」/「鼠标单击效果」：录制中按 16ms 轮询光标，推进轨迹与单击动画。
// 高亮圆只看"动没动"；线条/波纹/光标放大是时间动画，即使光标停住也要继续重画。
bool WinCap::localMagnifierOn() const
{
	auto* s = Setting::get();
	if (!s) return false;
	// 本次会话里用快捷键临时开/关过，就以它为准：
	// 演示画布里设置默认开了「局部放大」时，也能用快捷键临时取消（不改设置）。
	if (magnifierOverride_ >= 0) return magnifierOverride_ != 0;
	const bool settingOn = s->getMouseTrailEffect() == Setting::kMouseTrailMagnifier;
	// 普通演示画布仍只在内部录制时出现镜头；功能演示的效果宿主按设置常显。
	if (demoMode) return (demoRecRunning_ || effectsHostMode_) && settingOn;
	return settingOn;
}

void WinCap::onTrailEffectChanged()
{
	magnifierOverride_ = -1;
	if (capVideo && capVideo->isRecording()) capVideo->setLocalMagnifier(localMagnifierOn());
	// 功能演示的效果宿主不在 CapVideo 里：设置一改就立刻重算镜头/轨迹，
	// 不依赖用户再双击 Ctrl，也不会出现“选了局部放大但镜头还停在上一次的手动关闭状态”。
	if (effectsHostMode_) updateDemoMagnifier();
}

bool WinCap::magnifierActive() const
{
	if (demoMode) return localMagnifierOn();
	return stage == CapStage::Video && capVideo && capVideo->isRecording()
		&& localMagnifierOn();
}

bool WinCap::magnifierModifierDown() const
{
	UINT vk = VK_CONTROL;
	const std::wstring chord = CommandKeys::binding(L"cmd_toggle_magnifier");
	if (!chord.empty()) {
		for (auto part : Ling::Util::splitStr(chord, L'+')) {
			std::transform(part.begin(), part.end(), part.begin(), ::towlower);
			if (part == L"ctrl") { vk = VK_CONTROL; break; }
			if (part == L"alt") { vk = VK_MENU; break; }
			if (part == L"shift") { vk = VK_SHIFT; break; }
		}
	}
	return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

bool WinCap::adjustMagnifierZoom(int wheelDelta)
{
	if (!magnifierActive() || !magnifierModifierDown()) return false;

	const float step = wheelDelta > 0 ? 1.1f : 1.f / 1.1f;
	magnifierZoom_ = std::clamp(magnifierZoom_ * step, 1.2f, 4.f);
	MagLens::get().setZoom(magnifierZoom_);
	if (capVideo) capVideo->setLocalMagnifierZoom(magnifierZoom_);
	return true;
}

void WinCap::updateDemoClickFx()
{
	if (!demoMode || (!demoRecRunning_ && !effectsHostMode_)) return;
	// 功能演示已经有统一的全屏效果宿主，普通 F1/F2/F3 会话不再重复画一层。
	if (WinCap::effectsHost() && !effectsHostMode_) return;
	auto* s = Setting::get();
	if (!s) return;
	const int clickMode = s->getMouseClickEffect();
	const ULONGLONG now = GetTickCount64();
	bool dirty = false;

	POINT cur{};
	if (!GetCursorPos(&cur)) return;
	const POINT screenCur = cur;
	ScreenToClient(hwnd, &cur);

	// 高亮/线条：演示画布录制里同样生效；渐隐画笔在手时线条让位（画笔优先）
	const int trailMode = s->getMouseTrailEffect();
	const bool lineAllowed = !(toolCap && toolCap->curId == L"laser");
	if (updateTrailFx(screenCur, true, trailMode, lineAllowed, (int64_t)now)) dirty = true;

	if (clickMode != Setting::kMouseClickNone) {
		const int vks[3]{ VK_LBUTTON, VK_RBUTTON, VK_MBUTTON };
		const UINT32 baseColor = s->getMouseHighlightColor();
		for (int i = 0; i < 3; ++i) {
			const bool down = (GetAsyncKeyState(vks[i]) & 0x8000) != 0;
			if (down && !mouseBtnDown_[i]) {
				// 开启「鼠标模拟」时，右键波纹使用和鼠标图标一致的红色；
				// 左键/中键仍沿用设置里的单色波纹颜色。
				const UINT32 color = (i == 1 && s->getKeySimulationMode() != Setting::kKeySimOff)
					? MouseFx::rightClickColor : baseColor;
				mouseClicks_.push_back({ cur, now, i, color });
				if (mouseClicks_.size() > 8) mouseClicks_.erase(mouseClicks_.begin());
				dirty = true;
			}
			mouseBtnDown_[i] = down;
		}
	}

	const ULONGLONG clickLife = (std::max)(clickRippleLifeMs, clickZoomLifeMs);
	while (!mouseClicks_.empty() && now - mouseClicks_.front().t > clickLife) {
		mouseClicks_.erase(mouseClicks_.begin());
		dirty = true;
	}
	if (clickMode == Setting::kMouseClickNone && !mouseClicks_.empty()) {
		mouseClicks_.clear();
		dirty = true;
	}
	if (!mouseClicks_.empty()) dirty = true;

	const bool zoomFx = clickMode == Setting::kMouseClickZoom
		|| clickMode == Setting::kMouseClickCombo;
	const bool zoomActive = zoomFx && !mouseClicks_.empty()
		&& now - mouseClicks_.back().t < clickZoomLifeMs;
	if (zoomActive) {
		if (!zoomCursorHidden_) {
			// 功能演示宿主没有会话开始时的底图/光标快照，放大动画开始时抓当前光标
			// （箭头/手型/工字随控件变化），并据此绘制放大的实时位图；否则宿主没有
			// cursorBmp，动画什么都不画，表现为「光标缩放无效」。
			if (effectsHostMode_) captureCursorSnapshot();
			hideZoomCursor();
		}
		if (capVideo) capVideo->setCursorHidden(true);
		dirty = true;
	}
	else if (zoomCursorHidden_) {
		restoreZoomCursor();
		if (capVideo) capVideo->setCursorHidden(false);
	}
	if (capVideo) capVideo->syncClickOverlay();
	if (dirty) refresh();
	// 功能演示主录制不在屏幕上抓轨迹/单击/镜头，而是由宿主在底图之后按同一份状态重画。
	// 这里把本拍的状态发布给录制线程（UI 线程调用；快照内部加锁拷贝）。
	if (effectsHostMode_) publishDemoOverlaySnapshot();
}

void WinCap::publishDemoOverlaySnapshot()
{
	FeatureDemoOverlay::Snapshot snap;
	auto* s = Setting::get();
	if (!s || !demoMode || !effectsHostMode_) {
		FeatureDemoOverlay::publish(std::move(snap));
		return;
	}
	snap.mouseFxEnabled = true;
	snap.color = s->getMouseHighlightColor();
	snap.dpi = dpi > 0.f ? dpi : 1.f;
	const int trailMode = s->getMouseTrailEffect();
	snap.highlight = trailMode == Setting::kMouseTrailHighlight;
	snap.trail = trailMode == Setting::kMouseTrailLine;
	POINT cur{};
	if (GetCursorPos(&cur)) {
		float ox = 0.f, oy = 0.f;
		Util::cursorBodyOffset(ox, oy);
		snap.highlightCenter = POINT{ cur.x + (LONG)ox, cur.y + (LONG)oy };
	}
	if (snap.trail && mouseTrail_.points.size() >= 1) {
		snap.trailWidth = mouseTrail_.width;
		snap.trailLifeMs = mouseTrail_.lifeMs;
		snap.trailPoints.reserve(mouseTrail_.points.size());
		for (const auto& p : mouseTrail_.points)
			snap.trailPoints.push_back({ p.x + (float)x, p.y + (float)y, p.t, p.connected });
	}
	const int clickMode = s->getMouseClickEffect();
	snap.ripple = clickMode == Setting::kMouseClickRipple || clickMode == Setting::kMouseClickCombo;
	snap.zoom = clickMode == Setting::kMouseClickZoom || clickMode == Setting::kMouseClickCombo;
	snap.hideCursor = zoomCursorHidden_;
	if (snap.hideCursor && cursorValid && cursorW > 0 && cursorH > 0
		&& cursorPix.size() >= (size_t)cursorW * (size_t)cursorH * 4u) {
		snap.cursorValid = true;
		snap.cursorW = cursorW;
		snap.cursorH = cursorH;
		snap.cursorHotspot = cursorHotspot;
		snap.cursorPixels = cursorPix;
	}
	for (const auto& c : mouseClicks_) {
		POINT p = c.pt;
		ClientToScreen(hwnd, &p);
		snap.clicks.push_back({ p, c.t, c.color });
	}
	// 镜头：和 updateDemoMagnifier 同一口径（圆心=光标+本体偏移，直径=230 逻辑像素按 DPI 换算）。
	snap.lensVisible = localMagnifierOn();
	if (snap.lensVisible && GetCursorPos(&cur)) {
		snap.lensCenter = POINT{ cur.x + magBodyOffset_.x, cur.y + magBodyOffset_.y };
		snap.lensSize = (std::max)(32, (int)std::lround(230.f * snap.dpi));
		snap.lensZoom = magnifierZoom_;
	}
	POINT badgePos{};
	int badgeW = 0, badgeH = 0;
	std::vector<BYTE> badgePix;
	if (KeySimManager::get().currentBadgeOverlay(badgePos, badgeW, badgeH, badgePix)) {
		snap.badgeValid = true;
		snap.badgePos = badgePos;
		snap.badgeW = badgeW;
		snap.badgeH = badgeH;
		snap.badgePixels = std::move(badgePix);
	}
	FeatureDemoOverlay::publish(std::move(snap));
}

void WinCap::updateDemoMagnifier()
{
	if (WinCap::effectsHost() && !effectsHostMode_) {
		MagLens::get().hide();
		return;
	}
	updateDemoClickFx();
	const bool active = demoMode && localMagnifierOn();
	ensureMagHook(active && magnifierModifierDown());
	if (capVideo && demoRecRunning_) capVideo->setLocalMagnifier(active);
	if (!active) {
		MagLens::get().hide();
		return;
	}
	POINT cur{};
	if (!GetCursorPos(&cur)) return;
	// 与 updateMouseFx 同一套：单击放大藏起系统光标时沿用上一次的本体偏移，镜头不跟着放大移位
	if (!zoomCursorHidden_) {
		float ox = 0.f, oy = 0.f;
		Util::cursorBodyOffset(ox, oy);
		magBodyOffset_ = POINT{ (LONG)ox, (LONG)oy };
	}
	cur.x += magBodyOffset_.x;
	cur.y += magBodyOffset_.y;
	// 录制时单击层压在镜头上；未录制仍沿用演示工具栏的层级。
	if (demoRecRunning_ && chrome_) MagLens::get().setBelow(chrome_->hwnd);
	else if (toolCap && toolCap->hwnd) MagLens::get().setBelow(toolCap->hwnd);
	// 功能演示：效果层（轨迹/高亮/单击/按键提示）统一画在本窗口上，本窗口在 TOPMOST 带里
	// 必须位于镜头之上 —— 桌面/标注 < 镜头 < 轨迹/高亮 < 光标 < 单击波纹。
	else if (effectsHostMode_) MagLens::get().setBelow(hwnd);
	else MagLens::get().raiseTop();
	MagLens::get().showAt(cur, dpi);
}

// 高亮提醒 / 线条跟随的状态推进。普通录屏与演示画布录制共用这一份：
//  · lineAllowed=false 表示当前拿的是「渐隐画笔」，它自己就会跟着笔迹渐隐，
//    线条跟随必须让位（渐隐画笔优先级更高），否则会出现两条拖尾；
//  · 返回 true 表示这一帧有变化，需要重画覆盖层（高亮圆 / 线条会随时间淡出）。
bool WinCap::updateTrailFx(POINT screenCur, bool haveCursor, int trailMode, bool lineAllowed, int64_t nowMs)
{
	bool dirty = false;
	POINT c{};
	if (haveCursor) {
		POINT client = screenCur;
		ScreenToClient(hwnd, &client);
		// 圆心取光标本体中心而非热点（热点在指针尖角上，见 Util::cursorBodyOffset）
		float ox = 0.f, oy = 0.f;
		Util::cursorBodyOffset(ox, oy);
		c = POINT{ client.x + (LONG)ox, client.y + (LONG)oy };
		if (trailMode == Setting::kMouseTrailHighlight) {
			if (c.x != mouseHlPos_.x || c.y != mouseHlPos_.y) {
				mouseHlPos_ = c;
				dirty = true;
			}
		}
	}

	if (trailMode == Setting::kMouseTrailLine && lineAllowed) {
		// 只有在"整条轨迹都已过期"时才清空；刚采到 1 个点时 LaserStroke::visible 仍是 false，
		// 若在这里按 visible 清掉，就永远攒不到第 2 个点 —— 线条就完全不出现了。
		const int64_t life = std::max<int64_t>(1, mouseTrail_.lifeMs);
		if (!mouseTrail_.points.empty() && nowMs - mouseTrail_.points.back().t >= life) {
			mouseTrail_ = {};
			dirty = true;   // 让最后一帧把已经消失的旧轨迹擦掉
		}
		if (haveCursor) {
			// 新轨迹（含模式重开/DPI 变化）按当前缩放定笔宽。Trail 默认 width 是 4，
			// 不能只判 <=0。寿命取演示画布渐隐画笔的一半：同样收尖收细，但拖尾短一半。
			if (mouseTrail_.points.empty()) {
				mouseTrail_.width = mouseTrailWidth * dpi;
				mouseTrail_.lifeMs = 240;   // 比渐隐画笔(600ms)短很多，避免拖尾过长
			}
			// 渐隐画笔自己按点龄收细、按寿命淘汰；同位置重复采样会被它过滤。
			LaserStroke::addPoint(mouseTrail_, (float)c.x, (float)c.y, nowMs);
		}
		// 笔迹粗细随点龄连续变化，即使光标停住也必须每帧重画才能看到渐隐
		if (LaserStroke::visible(mouseTrail_, nowMs)) dirty = true;
	}
	else if (!mouseTrail_.points.empty()) {
		mouseTrail_ = {};
		dirty = true;
	}
	return dirty;
}

bool WinCap::updateMouseFx()
{
	if (WinCap::effectsHost() && !effectsHostMode_) return false;
	if (stage != CapStage::Video) {
		killTimer(recCursorTimerId);
		mouseTrail_ = {};
		mouseClicks_.clear();
		return false;
	}
	if (!capVideo || !capVideo->isRecording()) return false;
	auto* s = Setting::get();
	if (!s) return false;

	const int trailMode = s->getMouseTrailEffect();
	const int clickMode = s->getMouseClickEffect();
	const ULONGLONG now = GetTickCount64();
	const int64_t nowMs = (int64_t)now;
	bool dirty = false;

	POINT cur{};
	const bool haveCursor = GetCursorPos(&cur) != FALSE;
	const POINT screenCur = cur;

	// 单击检测：16ms 轮询按键沿，不依赖全局鼠标钩子。钩子在某些环境（权限/远程桌面/
	// 已运行实例残留）可能装不上，那种情况下波纹和光标放大都会完全没反应。
	if (haveCursor) {
		const int vks[3]{ VK_LBUTTON, VK_RBUTTON, VK_MBUTTON };
		const WPARAM msgs[3]{ WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN };
		for (int i = 0; i < 3; ++i) {
			const bool down = (GetAsyncKeyState(vks[i]) & 0x8000) != 0;
			if (down && !mouseBtnDown_[i] && clickMode != Setting::kMouseClickNone)
				onGlobalMouseDown(msgs[i], screenCur);
			mouseBtnDown_[i] = down;
		}
	}

	// 高亮/线条：渐隐画笔在手时让位（它本身就是一条跟随笔迹的线）
	const bool lineAllowed = !(toolCap && toolCap->curId == L"laser");
	if (updateTrailFx(screenCur, haveCursor, trailMode, lineAllowed, nowMs)) dirty = true;

	// 单击动画按最长的那条寿命统一清理
	const ULONGLONG clickLife = (std::max)(clickRippleLifeMs, clickZoomLifeMs);
	while (!mouseClicks_.empty() && now - mouseClicks_.front().t > clickLife) {
		mouseClicks_.erase(mouseClicks_.begin());
		dirty = true;
	}
	if (clickMode == Setting::kMouseClickNone && !mouseClicks_.empty()) {
		mouseClicks_.clear();
		dirty = true;
	}
	if (!mouseClicks_.empty()) dirty = true;   // 动画还在走，每帧都要重画

	// 「鼠标轨迹效果 → 局部放大」：独立圆形放大镜窗口跟着光标（屏幕与录制都可见）。
	// 圆心取光标本体中心，不是热点（热点在指针尖角上）。
	// 单击放大期间系统光标被临时藏起，本体偏移沿用上一次可见时的值 ——
	// 否则镜头圆心会跟着放大动画跳到热点，看起来就是"放大镜随着光标放大移位"。
	if (!zoomCursorHidden_) {
		float ox = 0.f, oy = 0.f;
		Util::cursorBodyOffset(ox, oy);
		magBodyOffset_ = POINT{ (LONG)ox, (LONG)oy };
	}
	if (localMagnifierOn() && haveCursor) {
		POINT lensCenter{ screenCur.x + magBodyOffset_.x, screenCur.y + magBodyOffset_.y };
		MagLens::get().showAt(lensCenter, dpi);
	}
	else {
		MagLens::get().hide();
	}
	// 只在真正按住调倍率修饰键时才挂鼠标钩子：常驻钩子会拖慢鼠标/合成，录制时表现为抖动
	ensureMagHook(localMagnifierOn() && capVideo
		&& capVideo->isRecording() && magnifierModifierDown());

	// 「光标放大」：动画的 320ms 内由主覆盖层自己画放大的实时光标（屏幕/视频里都只有这一份），
	// 同时让采集侧暂时不画光标，避免视频里出现"系统光标 + 放大光标"两个。
	const bool zoomFx = clickMode == Setting::kMouseClickZoom
		|| clickMode == Setting::kMouseClickCombo;
	const bool zoomActive = zoomFx && !mouseClicks_.empty()
		&& now - mouseClicks_.back().t < clickZoomLifeMs;
	if (zoomActive) {
		if (!zoomCursorHidden_) {
			// 光标位图用会话开始时抓到的那张（primeCursorForCapture 拿到的真实窗口光标），
			// 不要在这里重新抓：此刻 GetCursorInfo 很可能已经是我们覆盖层自己的十字/箭头。
			hideZoomCursor();
		}
		if (capVideo) capVideo->setCursorHidden(true);
		dirty = true;
	}
	else if (zoomCursorHidden_) {
		restoreZoomCursor();
		if (capVideo) capVideo->setCursorHidden(false);
	}
	if (capVideo) capVideo->syncClickOverlay();

	return dirty;
}

// 「鼠标单击效果」：全局鼠标钩子把按键按下转进来。单击点用屏幕坐标传入，
// 这里换算成客户区坐标；点在本软件自己的工具栏/属性栏上不算（那是在操作录制器）。
void WinCap::onGlobalMouseDown(WPARAM msg, POINT screenPt)
{
	if (msg != WM_LBUTTONDOWN && msg != WM_RBUTTONDOWN && msg != WM_MBUTTONDOWN) return;
	if (stage != CapStage::Video || !capVideo || !capVideo->isRecording()) return;
	auto* s = Setting::get();
	if (!s || s->getMouseClickEffect() == Setting::kMouseClickNone) return;
	if (HWND under = WindowFromPoint(screenPt)) {
		if ((capVideo && under == capVideo->toolHwnd())
			|| (toolSub && under == toolSub->hwnd))
			return;
	}
	POINT p = screenPt;
	ScreenToClient(hwnd, &p);
	const int button = (msg == WM_LBUTTONDOWN) ? 0 : (msg == WM_RBUTTONDOWN ? 1 : 2);
	const UINT32 color = (button == 1 && s->getKeySimulationMode() != Setting::kKeySimOff)
		? MouseFx::rightClickColor : s->getMouseHighlightColor();
	mouseClicks_.push_back({ p, GetTickCount64(), button, color });
	if (mouseClicks_.size() > 8) mouseClicks_.erase(mouseClicks_.begin());
	refresh();
}

// 「全屏参考线」：框选阶段在系统十字光标后画贯穿整个覆盖窗的十字参考线，
// 十字光标本身始终显示（不再用线代替光标）；Adjust 阶段只在拖边/拖角时
// 贴着被拖的边绘制，整体拖动不画。长截图、录屏、演示画布一律不画。
// 线宽 1 逻辑像素 + 半像素偏移，100% 缩放下是清晰的 1px 线。
void WinCap::paintGuideLines(ID2D1DeviceContext* ctx)
{
	if (!ctx) return;
	auto* s = Setting::get();
	if (!s || !s->getCaptureGuideLines() || demoMode) return;

	bool vertical = false;
	bool horizontal = false;
	float gx = 0.f;
	float gy = 0.f;
	if (stage == CapStage::Select) {
		// 框选中：两条线都画，交点就是正在拖的那个角
		POINT cur{};
		if (!GetCursorPos(&cur)) return;
		ScreenToClient(hwnd, &cur);
		if (cur.x < 0 || cur.y < 0 || cur.x >(int)w || cur.y >(int)h) return;
		vertical = horizontal = true;
		gx = (float)cur.x + 0.5f;
		gy = (float)cur.y + 0.5f;
	}
	else if (stage == CapStage::Adjust && isPress && cutMask && cutMask->isResizingEdge()) {
		// 框选完成后：只在拖边/拖角时画，并且线要**贴在那条边/那个角上**，
		// 不是跟着光标走 —— 命中带有十几像素宽，按下去时光标可能离边还有几个像素。
		const auto& r = cutMask->maskRect;
		const float left = std::floor(r.left) + 0.5f;
		const float right = std::floor(r.right) + 0.5f;
		const float top = std::floor(r.top) + 0.5f;
		const float bottom = std::floor(r.bottom) + 0.5f;
		switch (cutMask->adjustingHit()) {
		case MaskHit::Left:
			vertical = true; gx = left;
			break;
		case MaskHit::Right:
			vertical = true; gx = right;
			break;
		case MaskHit::Top:
			horizontal = true; gy = top;
			break;
		case MaskHit::Bottom:
			horizontal = true; gy = bottom;
			break;
		case MaskHit::TopLeft:
			vertical = horizontal = true; gx = left; gy = top;
			break;
		case MaskHit::TopRight:
			vertical = horizontal = true; gx = right; gy = top;
			break;
		case MaskHit::BottomLeft:
			vertical = horizontal = true; gx = left; gy = bottom;
			break;
		case MaskHit::BottomRight:
			vertical = horizontal = true; gx = right; gy = bottom;
			break;
		default:
			break;
		}
	}
	if (!vertical && !horizontal) return;

	if (!guideBrush_) {
		auto* d2d = Ling::D2D::get();
		if (!d2d || !d2d->deviceContext) return;
		d2d->deviceContext->CreateSolidColorBrush(
			Ling::Color(ToolbarTheme::selection).getD2DColor(), guideBrush_.GetAddressOf());
		if (!guideBrush_) return;
		// 比选区描边淡一些：细线是辅助，不该抢画面
		guideBrush_->SetOpacity(0.8f);
	}
	const float d = dpi > 0.f ? dpi : 1.f;
	const float lineW = d;
	if (vertical)
		ctx->DrawLine(D2D1::Point2F(gx, 0.f), D2D1::Point2F(gx, (float)h), guideBrush_.Get(), lineW);
	if (horizontal)
		ctx->DrawLine(D2D1::Point2F(0.f, gy), D2D1::Point2F((float)w, gy), guideBrush_.Get(), lineW);
}

// 轨迹/波纹共用一支笔刷：色号只在设置里改，颜色变了才重建。
ID2D1SolidColorBrush* WinCap::ensureMouseFxBrush()
{
	auto* s = Setting::get();
	if (!s) return nullptr;
	const UINT32 rgba = s->getMouseHighlightColor();
	if (!mouseFxBrush_ || mouseFxColor_ != rgba) {
		mouseFxBrush_.Reset();
		auto* d2d = Ling::D2D::get();
		if (!d2d || !d2d->deviceContext) return nullptr;
		d2d->deviceContext->CreateSolidColorBrush(
			D2D1::ColorF(((rgba >> 24) & 0xFFu) / 255.f, ((rgba >> 16) & 0xFFu) / 255.f,
				((rgba >> 8) & 0xFFu) / 255.f, 1.f),
			mouseFxBrush_.GetAddressOf());
		mouseFxColor_ = rgba;
	}
	return mouseFxBrush_.Get();
}

// 「鼠标轨迹效果」→ 高亮提醒：在光标下垫一个半透明圆形色块。调用点在 paintCursor 之前 ——
// 视觉上位于系统光标之下，符合"色块叠在鼠标后面"。录制结束后残留的刷新不会画它（条件已不成立）。
void WinCap::paintMouseHighlight(ID2D1DeviceContext* ctx)
{
	if (!ctx) return;
	// 功能演示的视觉辅助统一由效果宿主绘制，普通会话层不再重复画一份。
	if (WinCap::effectsHost() && !effectsHostMode_) return;
	// 普通录屏与演示画布录制都支持（演示的录制同样经过采集侧合成）
	if (!(stage == CapStage::Video || demoMode)) return;
	if (!effectsHostMode_ && (!capVideo || !capVideo->isRecording())) return;
	if (!Setting::get() || Setting::get()->getMouseTrailEffect() != Setting::kMouseTrailHighlight) return;

	POINT cur{};
	if (!GetCursorPos(&cur)) return;
	ScreenToClient(hwnd, &cur);
	const UINT32 rgba = Setting::get()->getMouseHighlightColor();
	// 颜色可改：变了就换笔刷（色号只存 RGB，A 固定 FF；这里按固定透明度画半透明色块）
	if (!mouseHlBrush_ || mouseHlColor_ != rgba) {
		mouseHlBrush_.Reset();
		Ling::D2D::get()->deviceContext->CreateSolidColorBrush(
			D2D1::ColorF(((rgba >> 24) & 0xFFu) / 255.f, ((rgba >> 16) & 0xFFu) / 255.f,
				((rgba >> 8) & 0xFFu) / 255.f, kMouseHlAlpha),
			mouseHlBrush_.GetAddressOf());
		mouseHlColor_ = rgba;
	}
	if (!mouseHlBrush_) return;
	// 圆心 = 热点 + 光标本体偏移（物理像素，与下面的半径同口径）
	float ox = 0.f, oy = 0.f;
	Util::cursorBodyOffset(ox, oy);
	const float r = mouseHlRadius * dpi;
	ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F((float)cur.x + ox, (float)cur.y + oy), r, r),
		mouseHlBrush_.Get());
}

// 「鼠标轨迹效果」→ 线条跟随：复用演示画布里的「渐隐画笔」LaserStroke ——
// 每个点带时间戳，笔宽随点龄收细、队尾锥形收尖，整条轨迹一次填充。
// 这样光标拖出去的就是一条会自己变短、收尖消失的笔刷，而不是一根等宽的折线。
void WinCap::paintMouseTrail(ID2D1DeviceContext* ctx)
{
	if (!ctx) return;
	if (WinCap::effectsHost() && !effectsHostMode_) return;
	// 普通录屏与演示画布录制都支持；渐隐画笔在手时 updateTrailFx 不会采样，这里自然没有轨迹
	if (!(stage == CapStage::Video || demoMode)) return;
	if (!effectsHostMode_ && (!capVideo || !capVideo->isRecording())) return;
	auto* s = Setting::get();
	if (!s || s->getMouseTrailEffect() != Setting::kMouseTrailLine) return;

	const int64_t nowMs = (int64_t)GetTickCount64();
	if (!LaserStroke::visible(mouseTrail_, nowMs)) return;
	auto* brush = ensureMouseFxBrush();
	if (!brush) return;
	brush->SetOpacity(MouseFx::trailOpacity);   // 与演示画布渐隐画笔同形，整体半透明
	LaserStroke::paint(ctx, brush, mouseTrail_, nowMs);
	brush->SetOpacity(1.f);
}

// 「鼠标单击效果」→ 单色波纹：从单击点向外扩散一圈同色圆环，边走边淡出。
void WinCap::paintClickRipple(ID2D1DeviceContext* ctx)
{
	if (!ctx) return;
	if (WinCap::effectsHost() && !effectsHostMode_) return;
	const bool recordingSurface = (stage == CapStage::Video && capVideo && capVideo->isRecording())
		|| (demoMode && demoRecRunning_) || effectsHostMode_;
	if (!recordingSurface) return;
	auto* s = Setting::get();
	if (!s) return;
	const int clickMode = s->getMouseClickEffect();
	if (clickMode != Setting::kMouseClickRipple && clickMode != Setting::kMouseClickCombo) return;
	if (mouseClicks_.empty()) return;
	auto* brush = ensureMouseFxBrush();
	if (!brush) return;

	const UINT32 baseColor = s->getMouseHighlightColor();
	auto setBrushColor = [&](UINT32 rgba) {
		brush->SetColor(D2D1::ColorF(
			((rgba >> 24) & 0xFFu) / 255.f, ((rgba >> 16) & 0xFFu) / 255.f,
			((rgba >> 8) & 0xFFu) / 255.f, 1.f));
	};
	UINT32 brushColor = baseColor;
	const ULONGLONG now = GetTickCount64();
	for (const auto& fx : mouseClicks_) {
		const ULONGLONG age = now - fx.t;
		if (age >= MouseFx::rippleLifeMs) continue;
		const float k = (float)age / (float)MouseFx::rippleLifeMs;
		const float r = MouseFx::rippleRadius(k) * dpi;
		const UINT32 color = fx.color ? fx.color : baseColor;
		if (color != brushColor) {
			setBrushColor(color);
			brushColor = color;
		}
		brush->SetOpacity(MouseFx::rippleAlpha(k));
		ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F((float)fx.pt.x, (float)fx.pt.y), r, r),
			brush, MouseFx::rippleWidth(k) * dpi);
	}
	brush->SetOpacity(1.f);
	// ensureMouseFxBrush() 的缓存色仍是 baseColor；用过右键红色后必须把实际笔刷调回来，
	// 否则下一帧轨迹/左键波纹会沿用上一个右键留下的颜色。
	if (brushColor != baseColor) setBrushColor(baseColor);
}

// 选区被挪动（拖拽 / 鼠标跟随 / 方向键 / 滚轮）后由 CutMask 回调。
// 录制中把平移同步给采集线程，否则屏幕上选区已经挪走、录出来的画面还是原来那一块。
void WinCap::onMaskRectChanged()
{
	if (stage == CapStage::Video && capVideo && capVideo->isRecording())
		capVideo->syncCaptureMove();
	// 长图未开始时允许二次调整选区：工具条跟着新选区重新贴边
	if (stage == CapStage::Long && capLong)
		capLong->layoutTool();
	// 识别/翻译浮层是按**旧选区**裁出来的：选区只要动了（挪位置或改大小），
	// 旧结果就和当前画面/选区对不上，继续跟着走只会让文字错位。直接收起，要看得重新识别。
	// 选区内部整体拖动已在 onDown 里挡住；拖边/方向键/滚轮改到这里时一并作废。
	if (toolOcr) clearOcrPanel();
	// 码卡片和角标同理：都是按旧选区里的码摆的，选区一变就撤掉，等停稳后重扫
	if (qrCardOpen()) {
		closeQrcodeCard();
		refresh();
	}
	scheduleCodeScan();
}

bool WinCap::annotRightClick()
{
	if (handleLayerCancel(false))
		requestExitAfterRightUp();
	return true;
}

bool WinCap::annotSkipHitSelect() const
{
	// 录屏/长图编辑且已选标注工具（含橡皮）：不点选已有标注
	if (stage == CapStage::Video && !getCurToolId().empty()) return true;
	if (stage == CapStage::Long && capLong && capLong->isEditMode() && !getCurToolId().empty()) return true;
	// 演示画布：选了工具就只画新图形。弯曲的画笔以前会把包围盒内部都当成"可拖动"，
	// 于是图形内部/交叉处没法再画；想二次编辑旧标注，先再点一次当前工具取消选中。
	if (demoMode && !getCurToolId().empty()) return true;
	return false;
}

bool WinCap::annotEmptyToolDrag(POINT pos)
{
	if (stage != CapStage::Long || !capLong || !capLong->isEditMode()) return false;
	if (!capLong->isSelViewportPanning()) {
		if (!capLong->beginSelViewportPan(annotPressPos)) return false;
	}
	capLong->onMove(pos);
	return true;
}

void WinCap::annotAfterEmptyToolUp()
{
	if (capLong && capLong->isSelViewportPanning()) {
		POINT pos{};
		GetCursorPos(&pos);
		ScreenToClient(hwnd, &pos);
		capLong->onUp(pos);
	}
}

void WinCap::requestExitAfterRightUp()
{
	deferExitAfterRightUp = true;
	if (hwnd) SetCapture(hwnd);
}

bool WinCap::handleLayerCancel(bool fromToolbar)
{
	// 右键分层取消（Esc 另走直接退出）
	// 返回 true = 应退出截图（由 onUp 再 close，避免桌面吃到右键抬起）
	if (stage == CapStage::Long) {
		if (capLong && capLong->isEditMode()) {
			if (editingText) {
				editingText->finishEdit();
				return false;
			}
			if (annotMouseDown && newShape && history) {
					discardDraft();
					return false;
			}
			if (shapeHover) {
				clearAnnotSelection();
				return false;
			}
			// 属性开关层级：虚线 / 填充 / 圆头 / 圆角开启时，先关闭这些开关，再退出工具
			if (toolSub && toolSub->hasActiveStyleOption() && toolSub->resetStyleOptions()) {
				refresh();
				return false;
			}
			if (!getCurToolId().empty()) {
				if (capLong) capLong->cancelAnnotSelect();
				else clearLongAnnotTool();
				return false;
			}
			// 退出编辑栏，回到长截图栏
			toggleLongEdit();
			return false;
		}
		return true;
	}
	// 录屏：先退标注层，再退选区拖动；开录之后右键不再退出录制
	if (stage == CapStage::Video) {
		if (editingText) {
			editingText->finishEdit();
			return false;
		}
		if (annotMouseDown && newShape && history) {
				discardDraft();
				return false;
		}
		if (shapeHover) {
			clearAnnotSelection();
			return false;
		}
		if (toolSub && toolSub->hasActiveStyleOption() && toolSub->resetStyleOptions()) {
			refresh();
			return false;
		}
		if (!getCurToolId().empty()) {
			if (capVideo) capVideo->cancelAnnotSelect();
			else clearVideoAnnotTool();
			return false;
		}
		if (isPress && cutMask) {
			cutMask->cancelAdjust();
			isPress = false;
			ReleaseCapture();
			setToolChromeHidden(false);
			return false;
		}
		// 已开录：右键最多退到「取消工具选择」，不能再一路退到退出录制。
		// 录制中右键是用户给**被录程序**的操作（右键菜单 / 取消输入…），把它当成退出键，
		// 轻轻一下就把整段录制丢掉，代价完全不对等。退出录制请走 Esc（会先确认）或工具栏 ✕/✓。
		// 鼠标穿透时本窗口根本收不到右键（RightUp/Down 直接归下层窗口），走不到这里。
		if (capVideo && capVideo->isRecording()) return false;
		return true;
	}
	// 识别/翻译结果面板：右键先收起结果，选区保持不变；再按一次才回查找元素
	if (toolOcr) {
		clearOcrPanel();
		return false;
	}
	// 1) 文字编辑 → 完成并保留已输入
	if (editingText) {
		editingText->finishEdit();
		return false;
	}
	// 2) 落笔草稿未抬起 → 丢掉
	if (annotMouseDown && newShape && history) {
			discardDraft();
			return false;
	}
	// 3) 选中标注 → 取消选中（先于取消工具）
	if (shapeHover) {
		clearAnnotSelection();
		return false;
	}
	// 4) 属性开关层级：虚线 / 填充 / 圆头 / 圆角 / 粗斜体开启时，先关闭这些开关，再退出工具
	if (toolSub && toolSub->hasActiveStyleOption() && toolSub->resetStyleOptions()) {
		refresh();
		return false;
	}
	// 5) 有标注工具 → 取消工具
	if (toolCap && !toolCap->curId.empty()) {
		// 水印输入过文字：右键只收属性栏，水印保留在画面上
		const bool keepWm = toolCap->curId == L"watermark" && watermarkHasText();
		toolCap->cancelSelect(!keepWm);   // 白板属性栏会保留，等后面的层级再收
		refresh();
		return false;
	}
	// 5) 白板：取消「编辑背景」
	if (demoMode && demoBoardActive() && demoBoard_.adjust) {
		demoBoard_.adjust = false;
		demoBoard_.dragging = false;
		if (shapeHover && shapeHover->backgroundLayer) clearAnnotSelection();
		if (toolSub && toolSub->boardToolsVisible()) toolSub->refreshBoardState();
		refresh();
		return false;
	}
	// 6) 白板：收起属性栏
	if (demoMode && demoBoardActive() && toolSub && toolSub->boardToolsVisible()) {
		toolSub->hideTools();
		demoBoardBarOpen_ = false;
		restoreTemporaryLaser();
		return false;
	}
	// 7) 演示画布：退出选中的快照（属性栏保留），再右键一次才收快照属性栏
	if (demoMode && demoSnapshotActive()) {
		demoSnapshotReturnToLive();
		if (toolSub && toolSub->demoSnapToolsBuilt()) toolSub->refreshDemoSnapshot();
		return false;
	}
	if (demoMode && demoSnapBarOpen_) {
		closeDemoSnapBar();
		return false;
	}
	// 工具栏上右键：最多退到未选工具，不重框选、不退出
	if (fromToolbar) return false;
	// 5) 改选区拖拽中 → 恢复原选区
	if (isPress && (stage == CapStage::Adjust || videoCanAdjust()) && cutMask) {
		cutMask->cancelAdjust();
		isPress = false;
		ReleaseCapture();
		setToolChromeHidden(false);
		return false;
	}
	// 演示画布：右键最多退到"取消选中/取消工具"（上面 1–5 层），
	// 不能再往下走 enterReselect —— 那会把全屏画布拆回"查找元素"框选态
	if (demoMode) return false;
	// 6) 已框选（Adjust/标注）→ 回到查找元素
	if (stage == CapStage::Adjust || annotLive) {
		enterReselect();
		return false;
	}
	// 7) 查找元素态 → 退出截图
	return true;
}

void WinCap::enterReselect()
{
	// 回到查找元素：清标注与选区
	annotLive = false;
	clearMainToolUserPlaced();
	clearAllShapes();
	if (toolCap) {
		toolCap->cancelSelect();
		toolCap->hide();
	}
	if (toolSub) toolSub->hideTools();
	if (cutMask) cutMask->clearRect();
	stage = CapStage::Select;
	isPress = false;
	selectDragging_ = false;
	selectionFromElement_ = false;
	refresh();
}

void WinCap::startAnnotate(const std::wstring& toolId)
{
	if (!cutMask->hasRect()) return;
	ensureHistory();
	// 选绘图工具会顶掉录屏属性栏：没在录时把「屏幕录制」按钮恢复常态；
	// 录制中则保持选中（按钮同时表示"正在录制"）
	if (demoMode && demoRecBarOpen_ && !demoRecRunning_) {
		demoRecBarOpen_ = false;
		if (toolCap) toolCap->setDemoRecordState(false);
	}
	// 选标注工具会顶掉快照属性栏（只收栏，不改变"当前选中了哪张快照"）
	if (demoMode && demoSnapBarOpen_) {
		demoSnapBarOpen_ = false;
		refreshDemoSnapshotButton();
	}
	// 没开"编辑背景"时，选标注工具就是收起白板属性栏（工具属性栏接管）；
	// 开了编辑背景才把它当成临时替换，取消工具后恢复（见 restoreDemoBoardBar）。
	if (demoMode && demoBoardActive() && !demoBoard_.adjust) demoBoardBarOpen_ = false;
	// 用户主动选了别的工具：不再在收起白板属性栏时还原渐隐画笔
	restoreLaserOnBoardBarClose_ = false;
	if (toolSub) toolSub->bindOwner(hwnd);
	annotLive = true;
	// 换工具不等于画了东西：角标由 onHistoryChanged 按"有没有标注"来收放，这里只把结果卡收掉
	if (qrCardOpen()) {
		closeQrcodeCard();
		refresh();
	}
	// 标注阶段仍显示选区尺寸信息栏；长图/录屏才在 enterLiveStage 里隐藏
	cutMask->hideLabel = false;
	// 全屏同表面：不挖洞、不建选区 Pin；只换笔；保留已选标注
	if (toolCap) toolCap->selectAnnotTool(toolId);
	presentSelectedAnnotStyle();
	layoutTools();
	refresh();
}

// 「快速贴屏」热键在截图会话里按下：直接贴当前选区，而不是读剪贴板里的旧内容。
// 这正是「在哪儿截图，就在哪儿显示贴图」的行为——坐标与普通贴图完全一致。
bool WinCap::canPinSelection() const
{
	if (!cutMask || !cutMask->hasRect() || demoMode) return false;
	return stage != CapStage::Long && stage != CapStage::Video;
}

void WinCap::startPin(const std::wstring& /*toolId*/)
{
	if (!cutMask->hasRect()) return;
	if (editingText) editingText->finishEdit();   // 正在输入的文字先提交到 history，才能一起交给贴图
	// 点按落笔的箭头/线段还没右键收笔时点「贴图」：只提交已经落下的锚点，
	// 不能把跟随光标的预览尾巴一起克隆进贴图（那会变成一条无限延长的末段）。
	if (pendingPen) finalizePendingPen();
	std::vector<BYTE> pixels;
	int cw = 0, ch = 0;
	bool editableSource = false;
	bool hasExportedContent = false;
	ImageTransform::PixelRect exportedContent{};
	// 「以图片复制」同样作用于翻译后的贴图：贴的是译文画面，不是原图
	const bool translateImage = toolOcr && toolOcr->translateMode()
		&& Setting::get() && Setting::get()->getTranslateCopyImage();
	if (translateImage) {
		if (!captureTranslatedView(pixels, cw, ch)) {
			// 抓图失败退回原始底板 + 矢量标注；成功时已是译文画面，不能再叠一层标注。
			if (!exportSelection(pixels, cw, ch, false, true, &exportedContent)) return;
			editableSource = true;
			hasExportedContent = true;
		}
	}
	else {
		if (!exportSelection(pixels, cw, ch, false, true, &exportedContent)) return;
		editableSource = true;
		hasExportedContent = true;
	}
	const D2D1_RECT_U pr = pixelAlignedRect(cutMask->maskRect);
	int px = x + (int)pr.left;
	int py = y + (int)pr.top;
	// 截图转贴图：预留悬停投影的透明边，底图本身不带投影。
	// 只有无边框贴图在悬停时才显示投影；有边框时不画投影，窗口尺寸/内容位置保持一致。
	if (hasExportedContent) {
		const int contentW = exportedContent.width();
		const int contentH = exportedContent.height();
		const float contentRadius = exportedContent.cornerRadius;
		const int originalPad = exportedContent.left;
		const int shadowWidth = exportedContent.shadowWidth > 0
			? exportedContent.shadowWidth : PinShadow::kHoverShadowWidth;
		const uint32_t shadowColor = exportedContent.shadowWidth > 0
			? exportedContent.shadowColor : PinShadow::kHoverShadowColor;
		ImageTransform::PixelRect shadowMeta = exportedContent;
		shadowMeta.shadowWidth = shadowWidth;
		shadowMeta.shadowColor = shadowColor;
		auto rest = PinShadow::rebuild(pixels, cw, ch, shadowMeta, contentRadius, false);
		if (!rest.pixels.empty()) {
			px += originalPad - rest.pad;
			py += exportedContent.top - rest.pad;
			cw = rest.width;
			ch = rest.height;
			pixels = std::move(rest.pixels);
			exportedContent = { rest.pad, rest.pad, rest.pad + contentW, rest.pad + contentH,
				contentRadius, shadowWidth, shadowColor };
		}
	}
	// 正常截图转贴图时，底图不含标注（includeAnnot=false），标注以矢量克隆另行接管。
	annotLive = false;
	WinPin* pin = WinPin::initFromData(px, py, cw, ch, pixels);
	if (pin && hasExportedContent) {
		// 先按源截图原貌落图，再由贴图按自己真实的边框状态和 DPI 决定是否重建阴影。
		// 创建入口不重复算圆角/DPI，避免两边条件分叉。
		pin->setBakedContent(exportedContent);
		pin->setPinShadowSource(pixels, cw, ch, exportedContent);
		pin->applyPinShadowAppearance();
	}
	if (pin && editableSource && history) {
		// 截图标注坐标以整屏客户区为原点；贴图坐标以带装饰的底图像素为原点。
		// 差值由贴图真实内容矩形给出（内容左缘 = 阴影留白），不是猜固定的 20px。
		auto shapes = cloneShapesForHost(pin, history->shapes);
		const D2D1_RECT_F content = pin->annotContentRect();
		pin->adoptShapes(std::move(shapes), content.left - (float)pr.left, content.top - (float)pr.top);
	}
	// 「贴图并复制文字」：识别/翻译面板已出结果时，贴图同时把文字放进剪贴板
	if (pin && Setting::get() && Setting::get()->getPinCopyOcrText()
		&& toolOcr && toolOcr->result().ok && !toolOcr->result().text.empty()) {
		Ling::Util::setTextToClipboard(toolOcr->result().text);
	}
	close();
}

void WinCap::syncInfoBarAvoidRects()
{
	if (!cutMask) return;
	std::vector<D2D1_RECT_F> obstacles;
	auto add = [&](HWND hwnd) {
		if (!hwnd || !IsWindowVisible(hwnd)) return;
		RECT rc{};
		if (!GetWindowRect(hwnd, &rc)) return;
		obstacles.push_back(D2D1::RectF(
			(float)(rc.left - x), (float)(rc.top - y),
			(float)(rc.right - x), (float)(rc.bottom - y)));
	};
	// 主栏：录屏/长图使用各自的独立工具栏，普通截图才是 toolCap。
	if (stage == CapStage::Video && capVideo) add(capVideo->toolHwnd());
	else if (stage == CapStage::Long && capLong) add(capLong->toolHwnd());
	else if (toolCap) add(toolCap->hwnd);
	if (toolSub) add(toolSub->hwnd);
	cutMask->setInfoBarAvoidRects(std::move(obstacles));
}

void WinCap::layoutTools()
{
	// 所有会改工具栏可见状态/面板状态的路径最后都会走到这里：
	// 按钮选中态在这一处统一从状态推导，点按钮和按快捷键就不会再分叉。
	if (toolCap) toolCap->syncActionStates();
	if (stage == CapStage::Video && capVideo) {
		capVideo->layoutTool();
	}
	else if (stage == CapStage::Long && capLong) {
		capLong->layoutTool();
	}
	else if (toolCap) {
		layoutTool(toolCap.get());
	}
	if (!toolSub) { syncInfoBarAvoidRects(); return; }
	// 工具栏整体隐藏时，属性栏也一起收着；期间任何重排版都不能把它又摆出来
	if (toolHidden) { toolSub->suspendChrome(); syncInfoBarAvoidRects(); return; }
	// 白板属性栏不依赖当前绘图工具：即使用户已经取消选中工具（curId 为空），
	// 点白板也要能把属性栏摆出来。演示录屏/快照属性栏同理。
	const bool boardBar = toolSub->boardToolsBuilt();
	const bool recBar = toolSub->demoRecToolsBuilt();
	const bool snapBar = toolSub->demoSnapToolsBuilt();
	const bool translateBar = toolSub->translateToolsBuilt();
	if (!boardBar && !recBar && !snapBar && !translateBar
		&& (!annotLive || !toolSub->hasContent() || getCurToolId().empty())) {
		if (getCurToolId().empty()) toolSub->hideTools();
		syncInfoBarAvoidRects();
		return;
	}
	RECT winRect{ x, y, x + (int)w, y + (int)h };
	const RECT wa = ToolbarChrome::workAreaNear(winRect);
	// 演示模式同样跟着触发工具锚定（居中于按钮 + 箭头指向它）：先按主栏居中再改窗口 x
	// 会把 updatePosition 算好的 arrowX 甩掉，表现为「属性栏既不对准工具、箭头也乱指」
	toolSub->updatePosition(wa);
	HWND bar = nullptr;
	if (stage == CapStage::Video && capVideo)
		bar = capVideo->toolHwnd();
	else if (stage == CapStage::Long && capLong)
		bar = capLong->toolHwnd();
	else if (toolCap) bar = toolCap->hwnd;
	if (bar && toolSub->hwnd) {
		SetWindowPos(toolSub->hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		SetWindowPos(bar, toolSub->hwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
	syncInfoBarAvoidRects();
}

void WinCap::onToolChanged()
{
	// 属性栏内部重建（如序号 Emoji ↔ 数字形态切换）会先 hide() + pendingShow_，
	// 这里统一触发 layout 让 updatePosition 消费 pendingShow_，把属性栏重新摆出来。
	layoutTools();
}

void WinCap::onHistoryChanged()
{
	AnnotHost::onHistoryChanged();
	// 水印图标跟着"画面上有没有水印"走：撤销 / 删除 / 清空之后它可能刚熄灭或刚亮起
	if (toolCap) toolCap->syncActionStates();
	if (capVideo) capVideo->notifyHistoryChanged();
	if (capLong) capLong->notifyHistoryChanged();
	// 停在某张快照上时的标注改动（新增/擦除/撤销…）都算这张快照有未保存修改
	if (demoMode && demoSnapshotActive()) demoSnapsDirty_ = true;
	// 角标只在"选区里没有标注"时存在：画上第一笔就退场，全部撤销/删除后要自己回来。
	// 这条规则只看"有没有标注"，不看有没有选中画笔 —— 否则选过一次工具就再也回不来了。
	if (stage != CapStage::Adjust) return;
	if (hasAnnotShapes()) {
		clearCodeBadges();
		if (qrCardOpen()) { closeQrcodeCard(); refresh(); }
		return;
	}
	// 标注被清空：让"同一选区不重扫"的短路失效，然后立刻重扫一次
	codeScanRect_ = D2D1::RectF(-1.f, -1.f, -1.f, -1.f);
	scheduleCodeScan(true);
}

bool WinCap::queryMainBarAnchor(MainBarAnchor& out) const
{
	if (stage == CapStage::Video && capVideo) {
		return capVideo->queryBarAnchor(out.x, out.y, out.w, out.h, out.btnCenterX, out.dpi);
	}
	if (stage == CapStage::Long && capLong) {
		return capLong->queryBarAnchor(out.x, out.y, out.w, out.h, out.btnCenterX, out.dpi);
	}
	return AnnotHost::queryMainBarAnchor(out);
}

void WinCap::showAnnotToolBar(const std::wstring& toolId)
{
	if (!toolSub) return;
	// 属性栏内容只由 AnnotHost 那一份映射决定（截图栏 / 录屏栏 / 长图栏共用）
	showToolPanel(toolId);
	presentSelectedAnnotStyle();
	layoutTools();
	refresh();
}

bool WinCap::startVideoAnnotate(const std::wstring& toolId)
{
	if (stage != CapStage::Video || toolId.empty()) return false;
	setMouseTransparent(false);
	ensureHistory();
	if (toolSub) toolSub->bindOwner(hwnd);
	// 属性栏是独立顶层窗：录制中才创建/显示时也要排除，否则会出现在录制画面里
	if (toolSub && toolSub->hwnd) App::excludeFromCapture(toolSub->hwnd);
	annotLive = true;
	// 保留已选标注：点所属工具应出属性栏，不应取消选中
	setForcedToolId(toolId);
	showAnnotToolBar(toolId);
	// 自检：属性栏必须真的换成了这个工具。漏换时的界面症状就是
	// "点亮的按钮是箭头、属性栏却还是标注" —— 至少让运行日志能直接看出来
	if (toolSub && toolSub->currentToolId() != toolId)
		RunLog::warn(L"video: property bar shows " + toolSub->currentToolId() + L", expected " + toolId);
	return true;
}

void WinCap::clearVideoAnnotTool()
{
	clearForcedToolId();
	if (toolSub) toolSub->hideTools();
	// 取消工具后仍保留选中，方便继续改属性（点空白再清）
	refresh();
}

void WinCap::toggleLongEdit()
{
	if (stage != CapStage::Long || !capLong) return;
	const bool next = !capLong->isEditMode();
	if (next) {
		ensureHistory();
		if (toolSub) toolSub->bindOwner(hwnd);
	}
	else {
		clearLongAnnotTool();
		annotLive = false;
	}
	capLong->setEditMode(next);
	if (next) {
		// 进入编辑态先不选工具，点画笔等再 startLongAnnotate
		annotLive = true;
	}
	layoutTools();
	refresh();
}

bool WinCap::startLongAnnotate(const std::wstring& toolId)
{
	if (stage != CapStage::Long || !capLong || toolId.empty()) return false;
	if (!capLong->isEditMode()) capLong->setEditMode(true);
	ensureHistory();
	if (toolSub) toolSub->bindOwner(hwnd);
	annotLive = true;
	setForcedToolId(toolId);
	showAnnotToolBar(toolId);
	if (toolSub && toolSub->currentToolId() != toolId)
		RunLog::warn(L"long: property bar shows " + toolSub->currentToolId() + L", expected " + toolId);
	return true;
}

void WinCap::clearLongAnnotTool()
{
	clearForcedToolId();
	if (toolSub) toolSub->hideTools();
	refresh();
}

// 录屏收工（✓ / 保存）时先隐藏屏幕上的选框层和覆盖窗：编码收尾要 join 采集线程，
// 那几百毫秒里不该让用户还看着边框和遮罩。明确的会话销毁仍由 close() 完成。
void WinCap::hideRecordOverlay()
{
    setSelChrome(SelChrome::InHost);
    KeySimManager::get().setSceneActive(false);
    hide();
}

void WinCap::setRecordPaused(bool on)
{
	if (capVideo) capVideo->setPaused(on);
}

void WinCap::beginVideoCapture()
{
	hideScreenImg = true;
	// 录制期不再绘制开场那一帧整屏静帧：把 D2D 位图释放掉，省一份全屏显存/工作集。
	// （录制中的 OCR/导出都走采集侧 / 选区像素，不再读 screenImg；放大镜也只在框选/调边时用）
	if (screenImg) screenImg.Reset();
	if (cutMask) cutMask->hideLabel = true;
	// 开录：把选框 chrome 挪到独立的"排除捕获"层（屏幕上还在，视频里没有）。
	// 主窗口从此不再画描边/控点（见 layout），只保留标注、鼠标高亮、按键浮层。
	setSelChrome(SelChrome::Separate);
	// 压在主窗口正上方；工具栏/属性栏再依次抬到它上面（它们本身也已排除捕获）
	if (chrome_ && chrome_->hwnd && capVideo && capVideo->toolHwnd())
		SetWindowPos(capVideo->toolHwnd(), chrome_->hwnd, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	// 与演示录制同层级：主覆盖层 < 放大镜 < 单击层。
	// 不再把镜头压到高频重画的主覆盖层下面，避免开录后 DWM 合成时镜头内容抖动。
	MagLens::get().setBelow(chrome_ && chrome_->hwnd ? chrome_->hwnd : hwnd);
	lensAboveOverlay_ = false;
	// 属性栏是独立顶层窗：不排除的话，它出现在选区里就会被录进去
	if (toolSub && toolSub->hwnd) App::excludeFromCapture(toolSub->hwnd);
	// 录制期间轮询光标：选框跟随 / 鼠标轨迹 / 单击效果，以及录制中临时按快捷键叠加的局部放大，
	// 都靠这条 16ms 节拍推进 —— 所以无条件开启（空转一次只是取一次光标，成本可以忽略）。
	RunLog::info(wfmt(L"record: ui-start selFollow=%d pierce=%d size=%.0fx%.0f",
		Setting::get() && Setting::get()->getSelFollowMouse() ? 1 : 0,
		isMouseTransparent ? 1 : 0,
		cutMask ? cutMask->maskRect.right - cutMask->maskRect.left : 0.f,
		cutMask ? cutMask->maskRect.bottom - cutMask->maskRect.top : 0.f));
	setTimer(recCursorTickMs, recCursorTimerId);
	mouseTrail_ = {};
	mouseClicks_.clear();
	restoreZoomCursor();
	if (capVideo) capVideo->setCursorHidden(false);
	MagLens::get().hide();
	// 开始录制这一下本身是鼠标点击：先把当前按键状态记成"已按下"，
	// 避免轮询把这次点击当成单击效果的第一下。
	{
		const int vks[3]{ VK_LBUTTON, VK_RBUTTON, VK_MBUTTON };
		for (int i = 0; i < 3; ++i)
			mouseBtnDown_[i] = (GetAsyncKeyState(vks[i]) & 0x8000) != 0;
	}
	if (capVideo) capVideo->setCursorZoom(1.f);
	// 「录屏默认开启鼠标穿透」：开录即穿；录制中可用 ` 或工具条按钮临时开关
	if (Setting::get()->getRecordDefaultPierce()) setMouseTransparent(true);
	// 默认不穿透，便于边录边标；穿透按钮后续再开
	syncVideoOverlay();
}

// 开录前把「选框已搬到排除捕获层」这一帧真正提交给合成器。
// 动图采集线程启动后会立刻抓第一帧：主窗若还留着旧的选框描边（已经画进半透明层），
// 第一帧就会把它录进去，后面帧才消失。这里同步重绘 + DwmFlush，保证线程开抓时屏幕
// 已经是排除后的样子。
void WinCap::syncVideoOverlay()
{
	if (!hwnd) return;
	refresh();
	UpdateWindow(hwnd);
	if (chrome_ && chrome_->hwnd) {
		chrome_->refresh();
		UpdateWindow(chrome_->hwnd);
	}
	DwmFlush();
}

void WinCap::startLong()
{
    if (stage != CapStage::Adjust || !cutMask->hasRect()) return;
    captureTrailAbandon();
    stage = CapStage::Long;
    enterLiveStage();
    ensureNoMousePierce(); // 长截图全程不允许鼠标穿透
    // 真正开始滚动前仍可二次调整选区：把尺寸标签放出来（开始滚动时再隐藏）
    if (cutMask) {
        cutMask->hideLabel = false;
        cutMask->refreshLabel();
    }
    capLong = std::make_unique<CapLong>(this);
    capLong->makeTool();
    // 滚动会话期间「开始/暂停滚动」是临时全局键：挖洞后焦点可能在页面侧
    syncGlobalCommandKeys(CommandKeys::SurfaceCapture, true);
    refresh();
}

void WinCap::startVideo()
{
    if (stage != CapStage::Adjust || !cutMask || !cutMask->hasRect()) return;
    captureTrailAbandon();

    if (annotLive) {
        annotLive = false;
        clearAnnotSelection();
        if (toolSub) toolSub->hideTools();
        if (toolCap) toolCap->cancelSelect();
    }

    stage = CapStage::Video;
    // 每次进入录屏阶段：局部放大先跟随设置，录制中的快捷键只在本次会话里叠加
    magnifierOverride_ = -1;
    // 录制只能针对**单块显示器**采集（采集链路按屏建复制纹理，跨屏录不全）：
    // 先把现有选区收进单块屏（跨屏框取的选区在此被收小），之后拖边 / 整体平移同样受该约束
    if (cutMask) {
        cutMask->setSingleMonitorMode(true);
        cutMask->snapToSingleMonitor();   // 跨屏框取的选区在这里收进单块屏
    }
    // 与 startLong 同路径：收起截图栏 + live 遮罩；开录前不穿透，选区仍可调
    enterLiveStage();
    if (cutMask) cutMask->hideLabel = false;
    clearMainToolUserPlaced();
    capVideo = std::make_unique<CapVideo>(this);
    capVideo->makeTool();
    // 选区能否移到某块屏，交由录制侧判定（不同显卡的屏切换不过去 → 选区停留在原屏边缘）；
    // 采集侧切换失败后也会把该屏排除，见 CapVideo::canSwitchToMonitor。生命周期随本会话。
    if (cutMask) {
        cutMask->canSwitchToMonitor = [this](const RECT& m) {
            return capVideo && capVideo->canSwitchToMonitor(m);
        };
    }
    // 进入录屏阶段的这一刻即把「系统按键」中 Scope::Global 的命令镜像到键盘钩子，**不等到开录**：
    // 录制时焦点通常在被录的程序上，而「开始/暂停录制」是同一条命令键 —— 若只挂"开录之后"，
    // 用该键开始录制这一步永远无法命中（键位那时尚未上钩子）。会话结束时统一撤销（见 dtor）。
    syncGlobalCommandKeys(CommandKeys::SurfaceRecord);
    // 进入录屏模式（查找元素/框选不算）即通知鼠标模拟；不要求已经按下开始录制。
    KeySimManager::get().setSceneActive(true);
}

bool WinCap::startMp4(bool useSpeaker, bool useMic)
{
	if (!capVideo || CapVideo::hasActiveRecording()) {
		RunLog::info(L"record: ignored (another recording is finishing)");
		return false;
	}
    beginVideoCapture();
    if (!capVideo->startMp4(useSpeaker, useMic)) return false;
    MagLens::get().setBelow(chrome_ && chrome_->hwnd ? chrome_->hwnd : hwnd);
    lensAboveOverlay_ = false;
    if (Setting::get()->getKeyOverlayPos() != Setting::kKeyOverlayNone)
        startKeyOverlay();
    return true;
}

bool WinCap::startGif()
{
	if (!capVideo || CapVideo::hasActiveRecording()) {
		RunLog::info(L"record: ignored (another recording is finishing)");
		return false;
	}
    beginVideoCapture();
    if (!capVideo->startGif()) return false;
    MagLens::get().setBelow(chrome_ && chrome_->hwnd ? chrome_->hwnd : hwnd);
    lensAboveOverlay_ = false;
    if (Setting::get()->getKeyOverlayPos() != Setting::kKeyOverlayNone)
        startKeyOverlay();
    return true;
}

bool WinCap::shouldShowRecordSaveProgress(int durationSeconds) const
{
	return capVideo && capVideo->shouldShowSaveProgress(durationSeconds);
}

void WinCap::stopRecordAsync(RecordFinishCallback cb, bool userAbort)
{
	RunLog::info(wfmt(L"record: ui-stop userAbort=%d", userAbort ? 1 : 0));
	// 工具栏已先 hide；属性栏是独立顶层窗，立刻收掉，随后全部 UI 状态同步复位
	if (toolSub) toolSub->hideTools();
	clearForcedToolId();
	annotLive = false;
	stopKeyOverlay();
	killTimer(recCursorTimerId);
	KeySimManager::get().setSceneActive(false);
	restoreZoomCursor();
	if (capVideo) capVideo->setCursorHidden(false);
	ensureMagHook(false);
	magnifierZoom_ = 1.5f;
	magnifierOverride_ = -1;
	MagLens::get().setZoom(1.5f);
	MagLens::get().hide();
	MagLens::get().setBelow(nullptr);
	mouseTrail_ = {};
	mouseClicks_.clear();
	mouseHlPos_ = POINT{ -1, -1 };
	if (!capVideo) {
		RecordFinishResult empty{};
		if (cb) cb(empty);
		return;
	}
	// 异步结果回来时窗口可能已关闭，甚至地址已被下一次 WinCap 复用。
	// 在 UI 回调入口再核对对象和会话身份，旧回调只能清理自己的临时文件。
	const uint64_t token = sessionToken_;
	WinCap* w = this;
	capVideo->stopAsync([w, token, cb = std::move(cb)](const RecordFinishResult& r) {
		if (WinCap::get() != w || !w->isRecordSessionCurrent(token)) {
			if (!r.path.empty()) DeleteFileW(r.path.c_str());
			return;
		}
		if (cb) cb(r);
		else if (!r.path.empty()) DeleteFileW(r.path.c_str());
	}, true, userAbort);
}

void WinCap::requestStopRecord()
{
	if (capVideo) capVideo->requestStop();
}

void WinCap::layoutLongTool()
{
    if (capLong) capLong->layoutTool();
}

void WinCap::longToggle()
{
    if (capLong) capLong->toggleCapture();
}

void WinCap::toggleLongOffset()
{
    if (capLong) capLong->toggleOffsetMode();
}

bool WinCap::longSaveToFile()
{
    return capLong ? capLong->saveToFile() : false;
}

bool WinCap::longCopyToClipboard()
{
    if (!capLong) return false;
    // 先记下长图选区：截图完成后再按「快速贴屏」时，贴图才会回到这块屏/这个位置。
    rememberLastRegion();
    return capLong->copyToClipboard();
}

bool WinCap::longPinToScreen()
{
    if (!capLong) return false;
    return capLong->pin();
}

void WinCap::hollowWin()
{
    HRGN rgn1 = CreateRectRgn(0, 0, (int)w, (int)h);
    auto& r = cutMask->maskRect;
    // 滚动时挖掉**完整矩形选区**（不内缩放描边、不做圆角）：采集区域里不能残留任何遮罩像素，
    // 否则绿框/圆角会被拼进长图。代价是滚动期间看不到选框，暂停/结束后 restoreWin 恢复。
    HRGN rgn2 = CreateRectRgn((int)r.left, (int)r.top, (int)r.right, (int)r.bottom);
    CombineRgn(rgn1, rgn1, rgn2, RGN_DIFF);
    DeleteObject(rgn2);
    if (SetWindowRgn(hwnd, rgn1, TRUE) == 0) {
        DeleteObject(rgn1);
    }
}

void WinCap::restoreWin()
{
    SetWindowRgn(hwnd, NULL, TRUE);
}

void WinCap::ensureNoMousePierce()
{
	if (!hwnd) return;
	restoreWin();
	if (isMouseTransparent) setMouseTransparent(false);
	else {
		LONG_PTR ex = GetWindowLongPtr(hwnd, GWL_EXSTYLE);
		if (ex & WS_EX_TRANSPARENT) {
			ex &= ~WS_EX_TRANSPARENT;
			SetWindowLongPtr(hwnd, GWL_EXSTYLE, ex);
			SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
		}
	}
}

void WinCap::setMouseTransparent(bool transparent)
{
    isMouseTransparent = transparent;
    if (!hwnd) return;
    // 穿透 = 把键盘也交还给下层应用：ESC 不再由本软件全局持有，否则用户在别的
    // 程序里按 Esc（关对话框/取消输入）会把正在进行的录屏关掉。
    // 「开始/暂停录制」「鼠标穿透」这些临时全局键走低级钩子，不受这里影响。
    if (transparent) CaptureEsc::release(hwnd);
    else CaptureEsc::claim(hwnd);
    // 白板：按点穿透。WS_EX_TRANSPARENT 一旦加上，本窗口就收不到鼠标消息了，
    // 所以不能靠 onHitTest 实时判断（HTTRANSPARENT 也过不到别的进程），
    // 改成定时器轮询光标位置，只在"未覆盖处"临时给窗口加穿透样式。
    if (demoMode && demoBoardActive()) {
        killTimer(boardPierceTimerId);
        if (transparent) {
            if (GetCapture() == hwnd) ReleaseCapture();
            isPress = false;
            setTimer(boardPierceTickMs, boardPierceTimerId);
        }
        demoBoardApplyPierce();
        refresh();
        return;
    }
    killTimer(boardPierceTimerId);
    LONG_PTR exStyle = GetWindowLongPtr(hwnd, GWL_EXSTYLE);
    if (transparent) {
        exStyle |= WS_EX_LAYERED;
        exStyle |= WS_EX_TRANSPARENT;
        if (GetCapture() == hwnd) {
            ReleaseCapture();
        }
        isPress = false;
        SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
        // 穿透后焦点已不在本软件：`` ` ``（鼠标穿透）由会话期间镜像到低级键盘钩子的绑定收回
        //（见 syncGlobalCommandKeys），此处不再额外注册热键。
    }
    else {
        exStyle &= ~WS_EX_TRANSPARENT;
        exStyle &= ~WS_EX_LAYERED;
    }
    SetWindowLongPtr(hwnd, GWL_EXSTYLE, exStyle);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    if (capVideo) capVideo->syncPierceBtn(transparent);
}

void WinCap::onTextInputEditingChanged(bool editing)
{
	if (!hwnd || isClosed) return;
	if (editing) {
		// 输入框里的 Esc 要先给输入法取消组字/候选，不能被会话的全局 Esc 截走。
		if (CaptureEsc::isOwner(hwnd)) CaptureEsc::release(hwnd);
	}
	else if (!isMouseTransparent && !SettingUi::ConfirmDialog::isOpen()) {
		CaptureEsc::claim(hwnd);
	}
}

void WinCap::onEyedropperPicking(bool on)
{
	if (!hwnd) return;
	// 吸色时把整个截图覆盖层临时排除出屏幕捕获：取色/放大镜读到屏幕原始亮度，
	// 不再被选区外的压暗遮罩污染；屏幕上的显示不变。
	if (on) {
		App::excludeFromCapture(hwnd);
		if (App::supportsCaptureExclusion()) DwmFlush();
	}
	else {
		App::clearCaptureExclusion(hwnd);
	}
}

// 白板按点穿透：光标当前没落在背景上时才让窗口整窗穿透。
// 只在状态切换时改 ex-style，避免每帧 SetWindowPos 造成闪烁。
void WinCap::demoBoardApplyPierce()
{
    if (!hwnd) return;
    POINT p{};
    GetCursorPos(&p);
    ScreenToClient(hwnd, &p);
    const bool passThrough = demoMode && demoBoardActive() && isMouseTransparent
        && !demoBoardContains(p);
    LONG_PTR ex = GetWindowLongPtr(hwnd, GWL_EXSTYLE);
    const bool now = (ex & WS_EX_TRANSPARENT) != 0;
    if (passThrough == now) return;
    if (passThrough) {
        ex |= WS_EX_LAYERED | WS_EX_TRANSPARENT;
        SetWindowLongPtr(hwnd, GWL_EXSTYLE, ex);
        SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    }
    else {
        ex &= ~(WS_EX_LAYERED | WS_EX_TRANSPARENT);
        SetWindowLongPtr(hwnd, GWL_EXSTYLE, ex);
    }
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

// 文字识别：进程内 OcrService + 选区浮层
void WinCap::startOcr()
{
	// 再次点击同一按钮会取消操作：收起识别面板。结果保留在临时缓存中，
	// 下次选择同一选区时可直接显示，无需等待重新识别。
	// 若当前开的是「翻译」面板则不收起，直接切到文字识别。
	if (toolOcr && !toolOcr->translateMode()) {
		clearOcrPanel();
		if (toolCap) { toolCap->cancelSelect(); toolCap->syncActionStates(); }
		return;
	}
	startOcrInternal(false);
	// 与点按钮一致：开面板时释放当前绘图工具的选中态（属性栏也一起收）
	if (toolCap) { toolCap->cancelSelect(); toolCap->syncActionStates(); }
}

void WinCap::startTranslate()
{
	// 与识别按钮一致：再点一次 = 收起翻译面板；当前开的是识别面板则直接切到翻译。
	if (toolOcr && toolOcr->translateMode()) {
		clearOcrPanel();
		if (toolCap) { toolCap->cancelSelect(); toolCap->syncActionStates(); }
		return;
	}
	startOcrInternal(true);
	if (toolCap) { toolCap->cancelSelect(); toolCap->syncActionStates(); }
	if (isTranslatePanel()) showTranslateLangBar();
}

void WinCap::retranslateSelection()
{
	if (!toolOcr || !toolOcr->translateMode() || !cutMask || !cutMask->hasRect()) return;
	startOcrInternal(true);
	if (isTranslatePanel() && (!toolSub || !toolSub->translateToolsBuilt()))
		showTranslateLangBar();
}

void WinCap::showTranslateLangBar()
{
	if (!toolSub || !toolCap || !isTranslatePanel()) return;
	toolSub->showTranslateTools();
	setMainBarAnchorId(L"translate");
	layoutTools();
	refresh();
}

void WinCap::hideTranslateLangBar()
{
	if (toolSub && toolSub->translateToolsBuilt()) {
		toolSub->hideTools();
		layoutTools();
		refresh();
	}
}

bool WinCap::isTranslatePanel() const { return toolOcr && toolOcr->translateMode(); }
bool WinCap::isOcrPanel() const { return toolOcr && !toolOcr->translateMode(); }

namespace {
	// —— 翻译前把 OCR 碎片并成整行 ——
	// OCR 有时把一行切成好几个框（按词/短语），逐框送去翻译会得到"逐词直译 + 按原框摆放"的散句。
	// 这里把纵向重叠的碎片按视觉行合并：翻译和展示都用合并后的区域；识别面板的原始分块不受影响
	// （缓存里仍是原始区域，翻译只作用在这一次的展示上）。
	bool isCjkW(wchar_t c)
	{
		return (c >= 0x3000 && c <= 0x303F) || (c >= 0x3040 && c <= 0x30FF)
			|| (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF)
			|| (c >= 0xFF00 && c <= 0xFFEF);
	}

	// 拼接两段：两侧都不是 CJK 才补一个空格（"open"+"source"→"open source"，"手绘的"+"风格"→不加）
	void appendFragment(std::wstring& dst, const std::wstring& add)
	{
		if (add.empty()) return;
		// 行末连字符断词（"informa-" + "tion"）：连字符是排版断词，不是原文内容
		if (!dst.empty() && dst.back() == L'-' && dst.size() >= 2 && add.front() >= L'a'
			&& add.front() <= L'z' && dst[dst.size() - 2] >= L'a' && dst[dst.size() - 2] <= L'z') {
			dst.pop_back();
			dst += add;
			return;
		}
		if (!dst.empty() && !isCjkW(dst.back()) && !isCjkW(add.front())) dst += L' ';
		dst += add;
	}

	// 行尾是否一句话收尾（句号/叹号/问号/分号/冒号，含全角；跳过尾随的引号、括号）
	bool lineClosesSentence(const std::wstring& t)
	{
		for (size_t k = t.size(); k > 0;) {
			const wchar_t c = t[--k];
			if (c == L' ' || c == L'\t') continue;
			if (c == L'"' || c == L'\'' || c == L')' || c == L']' || c == L'}' ||
				c == L'\u201D' || c == L'\u2019') continue;
			return c == L'.' || c == L'!' || c == L'?' || c == L';' || c == L':' ||
				c == L'\u3002' || c == L'\uFF01' || c == L'\uFF1F' || c == L'\uFF1B' ||
				c == L'\uFF1A';
		}
		return false;
	}

	// 行首是否是西文大写字母（跳过前置的引号、括号）
	bool beginsWithCapital(const std::wstring& t)
	{
		for (wchar_t c : t) {
			if (c == L' ' || c == L'\t') continue;
			if (c == L'"' || c == L'\'' || c == L'(' || c == L'[' || c == L'{' ||
				c == L'\u201C' || c == L'\u2018') continue;
			return c >= L'A' && c <= L'Z';
		}
		return false;
	}

	// 单独摆着的控件/短标签（"F1"、"Ctrl+S"、"OK"）：不和正文并段
	bool isDetachedLabel(const std::wstring& t, float w, float h)
	{
		size_t b = 0, e = t.size();
		while (b < e && (t[b] == L' ' || t[b] == L'\t')) ++b;
		while (e > b && (t[e - 1] == L' ' || t[e - 1] == L'\t')) --e;
		if (e <= b || e - b > 12) return false;                 // 一行字太多 = 正文
		for (size_t k = b; k < e; ++k) if (t[k] == L' ' || t[k] == L'\t') return false;
		if (h <= 0.f || w / h > 6.0f) return false;             // 太宽 = 一整句
		return !lineClosesSentence(t.substr(b, e - b));
	}

	float middleValue(std::vector<float> v)
	{
		if (v.empty()) return 0.f;
		std::sort(v.begin(), v.end());
		return v[v.size() / 2];
	}

	OcrResult ocrResultMergedToLines(const OcrResult& in,
		const std::vector<BYTE>& px, int pxW, int pxH)
	{
		OcrResult out = in;
		if (out.regions.empty()) return out;
		// 选区边缘被裁掉大半的残缺文字行：OCR 偶尔会把剩下的一点笔画猜成几个字母
		// （如 tmg）。这类行行高远小于正常行、贴着图像上下边界、内容只有少量字母，
		// 直接丢弃，不参与翻译与复制。
		if (pxH > 0) {
			std::vector<float> hs;
			for (const auto& r : out.regions)
				if (!r.vertical && !r.rotated && r.h > 0.f) hs.push_back(r.h);
			if (!hs.empty()) {
				std::sort(hs.begin(), hs.end());
				const float medianH = hs[hs.size() / 2];
				if (medianH >= 4.f) {
					auto clippedNoise = [&](const OcrRegion& r) {
						if (r.vertical || r.rotated) return false;
						if (r.h >= medianH * 0.5f) return false;
						const bool edge = r.y <= 1.5f || r.y + r.h >= (float)pxH - 1.5f;
						if (!edge) return false;
						int letters = 0;
						for (wchar_t c : r.text) {
							if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z')) ++letters;
							else if (!iswspace(c)) return false;
						}
						return letters > 0 && letters <= 4;
					};
					out.regions.erase(
						std::remove_if(out.regions.begin(), out.regions.end(), clippedNoise),
						out.regions.end());
					out.text.clear();
					for (const auto& r : out.regions) {
						if (!out.text.empty()) out.text += L'\n';
						out.text += r.text;
					}
				}
			}
		}
		if (out.regions.size() < 2) return out;   // 本来就一行一块：不动

		struct Line { float x0, y0, x1, y1; std::vector<size_t> idx; bool vertical; bool rotated; };
		std::vector<Line> lines;
		// 判"同一视觉行"：纵向重叠超过较矮一方的一半；或几乎不重叠、但两条中线挨得够近
		// （同一行里基线轻微上下漂移的情况也算）。否则一行会被拆成好几块。
		auto overlaps = [](const Line& ln, const OcrRegion& r) {
			const float lh = ln.y1 - ln.y0;
			const float m = std::min(lh, r.h);
			const float ov = std::min(ln.y1, r.y + r.h) - std::max(ln.y0, r.y);
			if (ov > 0.5f * m) return true;
			const float d = (r.y + r.h * 0.5f) - (ln.y0 + lh * 0.5f);
			return d <= 0.5f * m && -d <= 0.5f * m;
		};
		// 横向还必须"挨着"：OCR 把一行切成几块时，块与块之间只有字间距；而两栏/左右对齐的
		// 不同元素能隔出几十上百像素（左栏"外观设置"与右栏"屏幕录制"、行末的"F1"）。
		// 只按纵向重叠合并会把整屏同高度的文字并成一行 —— 文字顺序、合并后的框宽高全都乱掉，
		// 下游按框高定字号就会把一整行放大成"大标题"（实测把图标、标题、按钮并成一行）。
		auto sideBySide = [](const Line& ln, const OcrRegion& r) {
			const float lh = ln.y1 - ln.y0;
			const float gap = std::max(0.f, std::max(ln.x0 - (r.x + r.w), r.x - ln.x1));
			// 放大后再识别时同行的 "(Recommended)" 等括号片段可能隔 0.3 个行高，0.25 会拆成两行；
			// 放到 0.4 仍远小于两栏/按钮之间的间距，不会把并排控件并成一句。
			return gap <= std::max(2.5f, std::min(lh, r.h) * 0.4f);
		};
		for (size_t i = 0; i < in.regions.size(); i++) {
			const auto& r = in.regions[i];
			Line* hit = nullptr;
			// 斜排行不并框：包围盒被角度撑高，按纵向量重叠判"同一行"会把上下相邻的
			// 斜排文字并成一整段（文字被拉直后与原位对不上）。引擎给的就是逐行框。
			if (r.rotated) {
				lines.push_back({ r.x, r.y, r.x + r.w, r.y + r.h, { i }, r.vertical, true });
				continue;
			}
			for (auto& ln : lines) {
				// 横排与竖排绝不合并：两条管线的"同一行"判据完全不同
				if (ln.vertical != r.vertical) continue;
				if (ln.rotated) continue;   // 斜排行逐行独立处理，不再并入横排碎片
				if (r.vertical) {
					// 竖排只在**同一列**内合并（横向高度重合 + 纵向缝隙很小）。
					// 不同列绝不并：竖排各列的 y 区间完全重叠，按横排规则会把整页
					// 竖排并成一个整页框（实测 12 列日文被并成 1 行 162 字）。
					const float w = std::min(ln.x1 - ln.x0, r.w);
					if (w <= 0.f) continue;
					const float ox = std::min(ln.x1, r.x + r.w) - std::max(ln.x0, r.x);
					const float gap = std::max(0.f, std::max(ln.y0 - (r.y + r.h), r.y - ln.y1));
					if (ox >= 0.6f * w && gap <= std::max(4.f, w * 0.5f)) { hit = &ln; break; }
				}
				else if (overlaps(ln, r) && sideBySide(ln, r)) {
					hit = &ln;
					break;
				}
			}
			if (!hit) {
				lines.push_back({ r.x, r.y, r.x + r.w, r.y + r.h, { i }, r.vertical, false });
			}
			else {
				hit->x0 = std::min(hit->x0, r.x);
				hit->y0 = std::min(hit->y0, r.y);
				hit->x1 = std::max(hit->x1, r.x + r.w);
				hit->y1 = std::max(hit->y1, r.y + r.h);
				hit->idx.push_back(i);
			}
		}

		std::vector<OcrRegion> merged;
		for (auto& ln : lines) {
			// 竖排按 y（从上到下）、横排按 x（从左到右）拼同行碎片
			std::sort(ln.idx.begin(), ln.idx.end(),
				[&](size_t a, size_t b) {
					return ln.vertical ? (in.regions[a].y < in.regions[b].y)
						: (in.regions[a].x < in.regions[b].x);
				});
			std::wstring text;
			for (size_t k : ln.idx) appendFragment(text, in.regions[k].text);
			OcrRegion reg;
			reg.text = text;
			reg.displayText = text;
			reg.vertical = ln.vertical;
			reg.x = ln.x0;
			reg.y = ln.y0;
			reg.w = std::max(2.f, ln.x1 - ln.x0);
			reg.h = std::max(2.f, ln.y1 - ln.y0);
			// 斜排行是逐行单框（上面不参与合并），把旋转信息原样带下去，
			// 叠加层要靠它把背景与文字转回原位。
			if (ln.idx.size() == 1) {
				const OcrRegion& src = in.regions[ln.idx.front()];
				if (src.rotated) {
					reg.rotated = true;
					reg.angle = src.angle;
					for (int k = 0; k < 4; ++k) {
						reg.quadX[k] = src.quadX[k];
						reg.quadY[k] = src.quadY[k];
					}
				}
			}
			merged.push_back(reg);
		}

		// 以竖排为主（日文/中文竖写）：阅读顺序是**从右往左的列序**，按 x 降序重排；
		// 引擎给的是检测顺序（从左到右），直接用会得到"从最后一列读起"的乱序文本。
		int verticalCount = 0;
		for (const auto& r : merged) if (r.vertical) ++verticalCount;
		if (verticalCount * 2 > (int)merged.size()) {
			std::stable_sort(merged.begin(), merged.end(),
				[](const OcrRegion& a, const OcrRegion& b) { return a.x > b.x; });
		}
		else if (merged.size() >= 3) {
			// 多栏版面：检测器的返回顺序通常是「逐行」（左栏一行、中栏一行、右栏一行…），
			// 而段落归并/翻译都是按相邻元素做的 —— 行序交错会把每一行都当成独立段落。
			// 用一个小型 XY-cut 求阅读顺序：先找**竖向空白带**把真正并排的正文栏分开
			// （每组至少两行、行距紧凑、上下范围重叠，避免把表格/工具栏/单列页面误切），
			// 左右各组内部上→下；没有合格的多栏再按横向空白带分带。竖向/斜排行保持原序。
			bool anyRot = false;
			for (const auto& r : merged) if (r.rotated || r.vertical) { anyRot = true; break; }
			if (!anyRot) {
				std::vector<size_t> ids(merged.size());
				for (size_t i = 0; i < ids.size(); ++i) ids[i] = i;
				auto medianF = [](std::vector<float> v) {
					if (v.empty()) return 0.f;
					std::sort(v.begin(), v.end());
					return v[v.size() / 2];
				};
				auto order = [&](auto&& self, std::vector<size_t> g) -> std::vector<size_t> {
					if (g.size() < 2) return g;
					const std::vector<size_t> orig = g;
					// 1) 按 x 合并区间找竖向空白带；只有每组都是「成栏的密排多行、上下重叠」才采用
					std::sort(g.begin(), g.end(), [&](size_t a, size_t b) {
						if (merged[a].x != merged[b].x) return merged[a].x < merged[b].x;
						return merged[a].y < merged[b].y;
					});
					std::vector<std::vector<size_t>> cols;
					float rightEnd = -1e9f;
					for (size_t id : g) {
						const auto& r = merged[id];
						if (cols.empty() || r.x > rightEnd + std::max(3.f, r.h * 0.35f)) {
							cols.push_back({ id });
							rightEnd = r.x + r.w;
						}
						else {
							cols.back().push_back(id);
							rightEnd = std::max(rightEnd, r.x + r.w);
						}
					}
					bool denseCols = cols.size() >= 2;
					float maxMinY = -1e9f, minMaxY = 1e9f, maxH = 1.f;
					for (auto& c : cols) {
						if (!denseCols) break;
						if (c.size() < 2) { denseCols = false; break; }
						std::sort(c.begin(), c.end(), [&](size_t a, size_t b) {
							return merged[a].y < merged[b].y;
						});
						std::vector<float> gaps, hs;
						for (size_t k = 0; k < c.size(); ++k) {
							const auto& r = merged[c[k]];
							hs.push_back(r.h);
							maxH = std::max(maxH, r.h);
							if (k) {
								const auto& pr = merged[c[k - 1]];
								gaps.push_back(std::max(0.f, r.y - (pr.y + pr.h)));
							}
						}
						const float medH = medianF(hs), medGap = medianF(gaps);
						if (!(medH > 0.f && medGap <= medH * 0.95f)) { denseCols = false; break; }
						const auto& top = merged[c.front()];
						const auto& bot = merged[c.back()];
						maxMinY = std::max(maxMinY, top.y);
						minMaxY = std::min(minMaxY, bot.y + bot.h);
					}
					if (denseCols && (minMaxY - maxMinY) > maxH * 0.5f) {
						std::vector<size_t> out;
						for (auto& c : cols) {
							auto o = self(self, c);
							out.insert(out.end(), o.begin(), o.end());
						}
						return out;
					}
					// 2) 没有多栏：按横向空白带分带（带内元素保持原相对顺序，递归处理）
					g = orig;
					std::sort(g.begin(), g.end(), [&](size_t a, size_t b) {
						if (merged[a].y != merged[b].y) return merged[a].y < merged[b].y;
						return merged[a].x < merged[b].x;
					});
					std::vector<float> bandHs;
					for (size_t id : g) bandHs.push_back(merged[id].h);
					// 只有明显大于普通行距的空白才作为分带依据；否则多栏正文的每一行都会被切成独立
					// 的「带」，每个带仅包含各栏一行，竖向分栏无法满足「每组多行」的条件。
					const float bandSplitGap = std::max(4.f, medianF(bandHs) * 0.65f);
					std::vector<std::vector<size_t>> bands;
					float bandBottom = -1e9f;
					for (size_t id : g) {
						const auto& r = merged[id];
						if (bands.empty() || r.y > bandBottom + bandSplitGap) {
							bands.push_back({ id });
							bandBottom = r.y + r.h;
						}
						else {
							bands.back().push_back(id);
							bandBottom = std::max(bandBottom, r.y + r.h);
						}
					}
					if (bands.size() >= 2) {
						std::vector<size_t> out;
						for (auto& b : bands) {
							auto o = self(self, b);
							out.insert(out.end(), o.begin(), o.end());
						}
						return out;
					}
					return orig;
				};
				const std::vector<size_t> ord = order(order, ids);
				std::vector<OcrRegion> sorted;
				sorted.reserve(ord.size());
				for (size_t id : ord) sorted.push_back(std::move(merged[id]));
				merged = std::move(sorted);
			}
		}

		// 段落归并：上一步只合并了"同一视觉行里的碎片"；这里把**折行**并回同一段 ——
		// 译文按段下发/排版，才不会出现"一行缩进一行不缩进"，句子也不会被行边界切断。
		// 判据：紧接上一行（行距之内）、起点没有更靠左、并且自己不是新的圆点开头。
		auto hasRealText = [](const std::wstring& t) {
			for (wchar_t c : t) {
				if ((c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z'))
					return true;
				if ((c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) ||
					(c >= 0x3040 && c <= 0x30FF) || (c >= 0xAC00 && c <= 0xD7AF) ||
					(c >= 0xFF10 && c <= 0xFF19) || (c >= 0xFF21 && c <= 0xFF3A) ||
					(c >= 0xFF41 && c <= 0xFF5A))
					return true;
			}
			return false;
		};
		auto startsWithBullet = [](const std::wstring& t) {
			size_t k = 0;
			while (k < t.size() && (t[k] == L' ' || t[k] == L'\t')) ++k;
			if (k >= t.size()) return false;
			switch (t[k]) {
			case L'•': case L'·': case L'●': case L'○': case L'▪': case L'◦':
			case L'※': case L'◆': case L'◇': case L'■': case L'□':
				return true;
			default:
				return false;
			}
		};
		// 编号条目（1) / 1. / (1) …）：整行是一个独立选项/步骤，不应该和上一行并段。
		// 否则 4 行的终端菜单会被当成一整段送翻，回填时只能按整块折行 —— #250 的「重排」。
		auto startsWithNumberedItem = [](const std::wstring& t) {
			size_t k = 0;
			while (k < t.size() && (t[k] == L' ' || t[k] == L'\t')) ++k;
			if (k >= t.size()) return false;
			bool paren = false;
			if (t[k] == L'(' || t[k] == L'（') { paren = true; ++k; }
			const size_t digits = k;
			while (k < t.size() && t[k] >= L'0' && t[k] <= L'9' && k - digits < 3) ++k;
			if (k == digits) return false;
			if (paren) return k < t.size() && (t[k] == L')' || t[k] == L'）');
			if (k >= t.size()) return false;
			if (t[k] != L')' && t[k] != L'）' && t[k] != L'.' && t[k] != L'．'
				&& t[k] != L'、' && t[k] != L':' && t[k] != L'：') return false;
			++k;
			// 编号标点后面必须是空白或行尾，避免把 "12:30" 这样的时间当条目。
			return k >= t.size() || t[k] == L' ' || t[k] == L'\t';
		};
		{
			// 文档级"正常行距"：先取所有相邻行的竖直间隙，只用偏小的那一半求中位
			//（段间距会把整体中位抬高；这里要的是"同一段里折行之间通常隔多远"）。
			float lineStep = 0.f;
			{
				std::vector<float> tightGaps, allGaps;
				for (size_t i = 1; i < merged.size(); ++i) {
					const auto& a = merged[i - 1];
					const auto& b = merged[i];
					const float mh = std::max(1.f, std::min(a.h, b.h));
					const float ov = std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y);
					if (ov > 0.25f * mh) continue;   // 同一视觉行
					const float g = std::max(0.f, b.y - (a.y + a.h));
					allGaps.push_back(g);
					if (g <= mh * 0.65f) tightGaps.push_back(g);
				}
				if (!tightGaps.empty()) lineStep = middleValue(tightGaps);
				else if (!allGaps.empty()) {
					std::sort(allGaps.begin(), allGaps.end());
					allGaps.resize(std::max<size_t>(1, allGaps.size() / 2));
					lineStep = middleValue(allGaps);
				}
			}
			int para = 0;
			float headX = merged.empty() ? 0.f : merged[0].x;
			// 本段续行起点的中位（= 正文列），判"首行缩进"用；首行可能是圆点或缩进
			std::vector<float> columnXs;
			float columnX = headX;
			// 这一行是不是列表条目的第一行：文本里带圆点，或原图像素上有一颗条目圆点
			auto isListHead = [&](size_t i) {
				return startsWithBullet(merged[i].text)
					|| startsWithNumberedItem(merged[i].text)
					|| ocr::leadingBulletDotX(px, pxW, pxH, merged[i].x, merged[i].y, merged[i].h) >= 0.f;
			};
			// 当前段落是列表条目：圆点占了行首一截，续行会比首行多缩进 1~2 个字宽
			bool onList = !merged.empty() && isListHead(0);
			if (!merged.empty()) merged[0].para = 0;
			for (size_t i = 1; i < merged.size(); ++i) {
				const auto& prev = merged[i - 1];
				const float lineH = std::max(1.f, std::min(prev.h, merged[i].h));
				const float gap = std::max(0.f, merged[i].y - (prev.y + prev.h));
				// 起点要贴着本段首行，否则是另一栏；列表条目的续行多缩进一个圆点位置，容差放开
				const float startTol = lineH * (onList ? 3.0f : 1.0f);
				const bool inSameColumn = std::fabs(merged[i].x - headX) <= startTol;
				// 两行之间明显大于本文档的正常行距时，才可能是新段
				const float paraGap = std::max(lineH * 0.75f,
					std::min(lineStep, lineH * 0.4f) + lineH * 0.5f);
				// 字号差一大截时，只有"上一行又短又像标题"或"本来隔着段落间距"才断段。
				// 检测框高度会随字母升降部/括号抖动（同一段里能差 1.5 倍），只看字号会误拆折行。
				const bool fontJump =
					std::max(prev.h, merged[i].h) > std::min(prev.h, merged[i].h) * 1.35f;
				const bool prevLooksLikeHeading = prev.w <= merged[i].w * 0.6f;
				const bool lineStartsItem = isListHead(i);
				bool keepInPara = !prev.vertical && !merged[i].vertical
					&& !prev.rotated && !merged[i].rotated   // 斜排行包围盒相互重叠，按包围盒并段会把整页并成一段
					&& gap <= lineH * 1.2f
					&& inSameColumn
					&& !(fontJump && (gap > paraGap || prevLooksLikeHeading))
					&& merged[i].x >= prev.x - lineH   // 折行起点允许一个字宽内的左偏（检测框抖动）
					&& !lineStartsItem;
				// 列表项/编号项的续行通常有悬挂缩进；下一行回到同一左边界，多半是列表结束后的新段落。
				// （4 行终端菜单里 "Enter choice [1-2]:" 就靠这一条从 "2) Build…" 中拆出来。）
				if (keepInPara && onList
					&& merged[i].x < prev.x + lineH * 0.4f
					&& (beginsWithCapital(merged[i].text) || lineClosesSentence(prev.text)))
					keepInPara = false;
				// 段落切分：首行缩进 / 句末收尾 / 新句大写 / 短行回左。
				// 只对非列表段落启用 —— 列表续行本来靠起点容差合并，这些规则会把条目拆碎。
				if (keepInPara && !onList) {
					const float sharedX = std::min(prev.x + prev.w, merged[i].x + merged[i].w)
						- std::max(prev.x, merged[i].x);
					const float overlapRatio = sharedX / std::max(1.f, std::min(prev.w, merged[i].w));
					const float startOffset = merged[i].x - columnX;
					const bool flushWithColumn = std::fabs(startOffset) <= lineH * 0.85f;
					const bool indentedStart = startOffset >= lineH * 0.6f && startOffset <= lineH * 2.4f;
					const bool prevFlush = prev.x <= columnX + lineH * 0.5f;
					const bool prevLineShort = prev.w <= merged[i].w * 0.8f;
					auto breaksNewParagraph = [&]() {
						if (prevLineShort && prevFlush && indentedStart && overlapRatio >= 0.4f)
							return true;                        // 上一段已收尾，这一行是缩进起头的新段
						// 句末收尾与行距无关：行距紧的终端菜单/列表行也该各自成段；
						// 以前先看 gap 再看标点，紧贴的独立行会被并成一段，再整块重排（#250）。
						// 上一行句子收尾：只有「下一行缩进起头」或「上一行本身是没铺满的短行」
						// 才算真正的新段。满行正文恰好在一句的句号处折行很常见（尤其中文：
						// “……越来越小。”下一行仍从同一列继续），不能因此把一段拆成两段——
						// 拆开后第一句会被当成单行段，为了挤进一行被单独缩到很小，和后面的
						// 译文形成明显的一大一小。紧贴的终端菜单首行仍是短行，照样各自成段。
						if (lineClosesSentence(prev.text) && (indentedStart || prevLineShort))
							return true;                        // 上一行句子收尾
						if (gap <= paraGap) return false;
						if (beginsWithCapital(merged[i].text) && (flushWithColumn || indentedStart))
							return true;                        // 新句子以西文大写起头
						return prevLineShort && merged[i].x <= prev.x + lineH * 0.4f && overlapRatio >= 0.45f;
					};
					if (breaksNewParagraph()) keepInPara = false;
					// 单独摆着的控件/短标签不和上下文并段（按钮、快捷键、表格里的单词）
					if (keepInPara && (isDetachedLabel(prev.text, prev.w, prev.h) ||
						isDetachedLabel(merged[i].text, merged[i].w, merged[i].h)))
						keepInPara = false;
				}
				if (!keepInPara) {
					++para;
					headX = merged[i].x;
					onList = lineStartsItem;
					columnXs.clear();
					columnX = merged[i].x;
				}
				else {
					columnXs.push_back(merged[i].x);
					columnX = middleValue(columnXs);
				}
				merged[i].para = para;
			}
		}

		// —— 斜排行：按旋转坐标排成阅读顺序 ——
		// 轴对齐段落归并会被斜排的包围盒骗到（角度一撑，上下相邻的行也"重叠"），所以上面
		// 刻意让斜排逐行独立。这里只按（法线 v、基线 u）排序，每行仍各自成段；不做并段，
		// 否则一行一段的译文会被合成一长句、行宽重新计算后反而对不上原文。
		{
			struct RotLine {
				size_t idx{ 0 };
				float u0{ 0.f }, v{ 0.f };
			};
			auto geomOf = [](const OcrRegion& r, RotLine& g) {
				float px[4], py[4];
				for (int k = 0; k < 4; ++k) { px[k] = r.quadX[k]; py[k] = r.quadY[k]; }
				const float dx = (px[1] - px[0]) + (px[2] - px[3]);
				const float dy = (py[1] - py[0]) + (py[2] - py[3]);
				const float rad = std::atan2(dy, dx);
				const float cs = std::cos(rad), sn = std::sin(rad);
				float minU = 1e9f, minV = 1e9f, maxV = -1e9f;
				for (int k = 0; k < 4; ++k) {
					const float u = px[k] * cs + py[k] * sn;
					const float v = -px[k] * sn + py[k] * cs;
					minU = std::min(minU, u);
					minV = std::min(minV, v); maxV = std::max(maxV, v);
				}
				g.u0 = minU; g.v = (minV + maxV) * 0.5f;
			};
			size_t run = 0;
			while (run < merged.size()) {
				if (!merged[run].rotated || merged[run].vertical) { ++run; continue; }
				size_t end = run + 1;
				while (end < merged.size() && merged[end].rotated && !merged[end].vertical) ++end;
				std::vector<RotLine> rows;
				rows.reserve(end - run);
				for (size_t k = run; k < end; ++k) {
					RotLine g;
					g.idx = k;
					geomOf(merged[k], g);
					rows.push_back(g);
				}
				std::stable_sort(rows.begin(), rows.end(), [](const RotLine& a, const RotLine& b) {
					if (std::fabs(a.v - b.v) > 0.01f) return a.v < b.v;
					return a.u0 < b.u0;
				});
				// 斜排按 **OCR 行** 一行一块：保留识别出来的换行，不把相邻两行并成一句。
				// 排序只为了阅读顺序（法线 v、基线 u），段号逐个独立。
				std::vector<OcrRegion> sorted;
				sorted.reserve(rows.size());
				for (size_t k = 0; k < rows.size(); ++k) {
					OcrRegion& r = merged[rows[k].idx];
					r.para = -(int)(k + 1);   // 临时键：负值不和横排段号冲突
					sorted.push_back(std::move(r));
				}
				for (size_t k = 0; k < sorted.size(); ++k) merged[run + k] = std::move(sorted[k]);
				run = end;
			}
			// 按最终顺序重排段号：横排沿用原段号，斜排用上面的临时键
			int para = -1;
			int lastKey = -1000000000;
			for (auto& r : merged) {
				if (r.para != lastKey) { ++para; lastKey = r.para; }
				r.para = para;
			}
		}
		// 段首圆点标记：翻译时把它从文本里摘掉，排版时再统一补 —— 否则有的条目
		// 被引擎保留、有的被吞掉，译文左端就参差（用户看到的就是这个）
		for (size_t i = 0; i < merged.size(); ++i) {
			const bool head = (i == 0) || merged[i].para != merged[i - 1].para;
			merged[i].bullet = head && startsWithBullet(merged[i].text);
		}

		// 忽略纯符号/图标：整行没有一个字母、数字或方块字（只有 • → × □ ★ 这类）就不是文字，
		// 画在原图上只会盖住图标本身，翻译也没有可翻的内容。
		{
			std::vector<OcrRegion> keep;
			keep.reserve(merged.size());
			for (auto& r : merged) {
				if (hasRealText(r.text)) keep.push_back(std::move(r));
			}
			merged.swap(keep);
			// 段号重新编号：过滤掉某些行后原段号可能不再连续
			int para = -1, last = -1;
			for (auto& r : merged) {
				if (r.para != last) { ++para; last = r.para; }
				r.para = para;
			}
		}

		out.regions = std::move(merged);
		out.text.clear();
		for (const auto& r : out.regions) {
			if (!out.text.empty()) out.text += L'\n';
			out.text += r.text;
		}
		return out;
	}
}

// 用「字身」再切一次段：OCR 给标题和正文的框高常常一样，光看框高分不出来，
// 但笔画高度差很多（标题 20px vs 正文 16px）。归并之后再按字身断一次。
// 判据必须和"全块正文基准"比、并且要求是短行：正文行之间有没有升/降部（p、y、g、括号、数字）
// 本身就会差 1.3 倍，拿相邻两行直接比会把同一段拆回逐行，译文又变回逐行断句。
OcrResult splitParagraphsByInk(OcrResult r, const std::vector<BYTE>& px, int w, int h)
{
	const size_t n = r.regions.size();
	if (n < 2 || px.empty() || w <= 0 || h <= 0) return r;
	std::vector<float> ink(n, 0.f);
	float minL = 1e9f, maxR = -1e9f;
	for (size_t i = 0; i < n; ++i) {
		const auto& rr = r.regions[i];
		if (rr.rotated) {
			// 斜排的包围盒被角度撑高，按它量"墨迹高"会把正文误判成标题；
			// 用四点里的真实行厚换算（与叠加层同一口径）。
			const float h1 = std::hypot(rr.quadX[3] - rr.quadX[0], rr.quadY[3] - rr.quadY[0]);
			const float h2 = std::hypot(rr.quadX[2] - rr.quadX[1], rr.quadY[2] - rr.quadY[1]);
			const float thick = (h1 + h2) * 0.5f;
			ink[i] = (std::isfinite(thick) && thick > 1.f) ? thick * 0.72f : 0.f;
		}
		else {
			ink[i] = ocr::ocrInkHeight(px, w, h, rr.x, rr.y, rr.w, rr.h);
		}
		minL = std::min(minL, rr.x);
		maxR = std::max(maxR, rr.x + rr.w);
	}
	const float blockW = std::max(1.f, maxR - minL);
	// 正文基准取偏低分位：标题是少数，不能让它把基准抬上去。
	// **不能**拿相邻两行直接比 —— 正文行有没有升/降部（p、y、g、括号、数字）本身就会差 1.3 倍，
	// 那样同一段里带降部的行会被判成"标题"，整段又被拆回逐行译文。
	std::vector<float> sorted = ink;
	std::sort(sorted.begin(), sorted.end());
	const float bodyInk = sorted[n / 4];
	// 标题：字身明显高于正文基准、本身是短行，而且**是段首行**。
	// 最后那条短行（"…发行说明"这类）常带括号/降部、墨迹略高，不是标题；
	// 不限制"段首"的话它会被拆成单独一段，译文又出现一句变两截。
	// 段首按**归并结果原值**判（下面的重编号会覆盖 para，必须先把标记算完）。
	std::vector<char> heading(n, 0);
	for (size_t i = 0; i < n; ++i) {
		const bool head = (i == 0) || r.regions[i].para != r.regions[i - 1].para;
		const bool inkHeading = ink[i] >= 3.f && bodyInk >= 3.f
			&& ink[i] >= bodyInk * 1.35f && r.regions[i].w <= blockW * 0.7f;
		heading[i] = head && inkHeading;
	}
	// 重编号前先把原段号留一份：下面会就地改写 para，用改写后的值比较会让
	// "一次拆分"级联成"后面每行都拆"（诗的每一行都被拆成独立段，译文互相压住）。
	std::vector<int> origPara(n);
	for (size_t i = 0; i < n; ++i) origPara[i] = r.regions[i].para;
	int para = 0;
	for (size_t i = 0; i < n; ++i) {
		if (i > 0) {
			bool same = origPara[i] == origPara[i - 1];
			if (same && heading[i] != heading[i - 1]) same = false;   // 字身突变 = 标题/正文交界
			if (!same) ++para;
		}
		r.regions[i].para = para;
	}
	return r;
}
void WinCap::startOcrInternal(bool translateMode)
{
	if (!cutMask || !cutMask->hasRect()) return;
	// 用户要看/翻译文字：角标先退场，否则会被镜像到识别浮层上（见 setAnnotPainter）；
	// 已经开着的码卡片也一起收掉 —— 两块浮层不该同时挂在屏幕上
	clearCodeBadges();
	closeQrcodeCard();
	const D2D1_RECT_F sel = cutMask->maskRect;

	std::vector<BYTE> pixels;
	int cw{ 0 }, ch{ 0 };
	// 识别/翻译只看**原始截图内容**：不带上用户画的标注（会盖住原文字、干扰识别），
	// 也不要导出效果（阴影加边会让图比选区大，叠加层会整缩一圈、对不上原文）
	if (!exportSelection(pixels, cw, ch, false, false)) return;
	const uint64_t runId = ++ocrRunId_;
	if (!translateMode) hideTranslateLangBar();

	// 建面板（含建窗、标注镜像、对齐选区）；翻译模式会先建一次空壳，识别完再填内容
	auto makePanel = [&](OcrResult res, std::vector<BYTE> px, bool animate = true) {
		closeQrcodeCard();   // 与识别面板互斥
		toolOcr = std::make_unique<ToolOcr>(this, std::move(res), translateMode, std::move(px), cw, ch);
		// 缓存命中的结果直接摆出来，不再播扫框/淡入
		if (!animate) toolOcr->suppressReveal();
		toolOcr->setElementBlock(selectionFromElement_);
		toolOcr->createNativeWindow(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, WS_POPUP);
		SetWindowLongPtr(toolOcr->hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(hwnd));
		// 点浮层文字会让它激活、顶到工具栏上面；获得焦点后立刻把工具栏/属性栏提回来。
		{
			HWND h = hwnd;
			toolOcr->onFocus.add([h]() {
				auto* cap = WinCap::get();
				if (!cap || cap->hwnd != h) return;
				cap->raiseToolsAboveOcr();
			});
		}
		// 双击译文/识别文字 = 「完成」；拖选后 Ctrl+C = 只复制选中片段并退出。
		// 浮层是独立置顶窗口，这两下本来只会被它吃成选区，截图窗永远收不到 —— 表现为"双击后没法粘贴"。
		// 回调只投递到 UI 队列（收工会销毁本会话），返回后不再碰 this。
		{
			HWND h = hwnd;
			toolOcr->setOnConfirm([h](const std::wstring& text) {
				Ling::App::get()->dq.TryEnqueue([h, text]() {
					auto* cap = WinCap::get();
					if (!cap || cap->hwnd != h || !IsWindow(h)) return;
					if (text.empty()) { cap->copyToClipboard(); return; }   // 双击：走「完成」原逻辑
					Ling::Util::setTextToClipboard(text);                    // 拖选 Ctrl+C：只复制选中片段
					cap->close();
				});
			});
			// 右键落在浮层上：先收起结果面板（右键的第一层），保留选区
			toolOcr->setOnDismiss([h]() {
				Ling::App::get()->dq.TryEnqueue([h]() {
					auto* cap = WinCap::get();
					if (!cap || cap->hwnd != h || !IsWindow(h)) return;
					cap->clearOcrPanel();
				});
			});
		}
		// 标注要盖在识别结果上：浮层是独立置顶窗口，标注画在本窗口里，两个窗口没法互相穿插 ——
		// 把本窗口的标注"镜像"到浮层顶层，视觉上就等于"后画的标注盖在识别结果上面"。
		// 之后再叠一次选框（边框/控点/尺寸标签）：选框必须始终压在最上层，否则会被标注或识别结果盖住。
		{
			WinCap* self = this;
			toolOcr->setAnnotPainter([self](ID2D1DeviceContext* ctx) {
				self->paintShapes(ctx, false);
				if (self->selChrome_ == SelChrome::InHost && self->cutMask) self->cutMask->paint(ctx);
			});
		}
		syncOcrPanel();
		// 这里**不能**给结果面板加「排除出捕获」：用户常要用别的截图/录屏工具把这个识别结果
		// 拍下来（反馈问题、分享），一旦排除掉，对方的截图里就只剩"被盖住的底图"，看着就像结果没了。
		// 面板随截图会话结束而销毁，不会残留到下一次截图里，所以不排除不会造成"拍到上次结果"。
	};

	// 缓存复用：原始识别结果也要走和首次完全一样的后处理（并行 → 按字身再切段），
	// 少了这一步，段边界和首次不一致，译文行就对不上段、看起来"丢了一部分"。
	auto cachedToMerged = [&](const OcrResult& raw) {
		const std::vector<BYTE> px = toolOcr ? toolOcr->srcImage() : std::vector<BYTE>{};
		return splitParagraphsByInk(ocrResultMergedToLines(raw, px, cw, ch), px, cw, ch);
	};

	// 翻译模式：**识别与翻译全部放后台** —— 面板先摆出「正在翻译…」，从点击到出结果提示一直都在，
	// 中途不再有任何一步去动这个面板（识别结果也不摆到前台），就不会出现"提示没了、结果还没来"。
	// 顺带好处：识别（首次可能一两秒）不再卡住界面。
	if (translateMode) {
		OcrResult pending;
		pending.ok = true;   // ok=true 才不会由 rebuildEditors 判成「识别失败」
		makePanel(std::move(pending), std::move(pixels));
		// 点下去立刻出扫描线：识别/翻译都可能要等。整条缓存命中的情况在下面提前返回，
		// 那里不走这句，结果直接摆出来
		refresh();
		const bool cached = g_ocrCacheValid && sameOcrRect(g_ocrCacheRect, sel);
		const OcrResult cachedResult = cached ? g_ocrCache : OcrResult{};
		const std::vector<BYTE> ocrPixels = toolOcr ? toolOcr->srcImage() : std::vector<BYTE>{};

		TranslateRequest req;
		req.provider = Setting::get()->getTranslateProvider();
		req.sourceLang = Setting::get()->getTranslateSourceLang();
		req.targetLang = Setting::get()->getCapTranslateTargetLang();
		// 「自动」走原来的语言检测 + 自动选方向；用户选了具体语言就锁死目标，
		// 即使检测出源语与目标相同（中翻中/英译英）也不擅自换到对侧。
		req.lockTarget = !req.targetLang.empty()
			&& _wcsicmp(req.targetLang.c_str(), L"auto") != 0;
		const std::wstring trKey = translateCacheKey(req);
		// 选区没动 + 识别出来的文字一致 + 服务/方向一致 → 直接复用上次译文：
		// 识别与翻译请求都省掉（框选没动，结果必然一样）。这种情况不播任何动效，直接出结果。
		if (cached) {
			const OcrResult mergedNow = cachedToMerged(cachedResult);
			if (g_trCacheValid && sameOcrRect(g_trCacheRect, sel)
				&& g_trCacheKey == trKey && g_trCacheText == mergedNow.text) {
				const TranslateResult tr = g_trCache;
				if (toolOcr) toolOcr->suppressReveal();
				HWND h = hwnd;
				Ling::App::get()->dq.TryEnqueue([h, mergedNow, tr, runId]() {
					auto* cap = WinCap::get();
					if (!cap || cap->hwnd != h || cap->ocrRunId_ != runId) return;
					cap->finishOcrTranslate(mergedNow, tr);
				});
				return;
			}
		}

		// 要真跑识别/翻译：这时才起扫描线（缓存命中的情况上面已经返回了）
		if (toolOcr) toolOcr->startScanPending();

		// 识别还要跑一段（首次还要加载模型）：扫描线已经在上面开始了。
		HWND host = hwnd;
		std::thread([host, sel, cached, cachedResult, ocrPixels, cw, ch, req, trKey, runId]() {
			// 后台线程里会碰 WinRT（系统 OCR），先初始化 apartment；已初始化会抛，忽略即可
			try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
			// 关窗时 onClosed 的 releaseIfIdle/release 可能赶在后台任务之前：
			// 如果任务还没开始，直接放弃并补一次空闲回收。
			if (!IsWindow(host)) {
				App::scheduleIdleRelease();
				return;
			}

			// 回 UI 线程干活（截图会话可能已经结束 → 用 host 校验；识别缓存只在这边写，避免跨线程）
			auto toUi = [host, runId](std::function<void(WinCap&)> fn) {
				Ling::App::get()->dq.TryEnqueue([host, fn, runId]() {
					auto* cap = WinCap::get();
					if (!cap || cap->hwnd != host || cap->ocrRunId_ != runId) return;
					fn(*cap);
				});
			};

			const OcrResult raw = cached ? cachedResult
				: OcrService::instance().recognize(cw, ch, ocrPixels.data());
			// 识别期间用户可能已经关掉截图：不继续翻译；onClosed 当时可能在等 OCR 的锁而跳过释放，
			// 这里等任务真正结束后补一次空闲回收。
			if (!IsWindow(host)) {
				App::scheduleIdleRelease();
				return;
			}
			const OcrResult merged = splitParagraphsByInk(
				ocrResultMergedToLines(raw, ocrPixels, cw, ch), ocrPixels, cw, ch);

			std::vector<std::wstring> segments;
			segments.reserve(merged.regions.size());
			// 按**段**下发翻译：同一段的折行先拼起来（两侧都不是 CJK 才补空格）。
			// 段首圆点不交给引擎（见 OcrRegion::bullet）：统一在排版时补，左右才齐。
			for (size_t i = 0; i < merged.regions.size(); ++i) {
				const auto& reg = merged.regions[i];
				if (i == 0 || reg.para != merged.regions[i - 1].para) {
					std::wstring head = reg.text;
					if (reg.bullet) {
						size_t k = 0;
						while (k < head.size() && (head[k] == L' ' || head[k] == L'\t')) ++k;
						if (k < head.size()) {
							head.erase(0, k + 1);   // 去掉圆点本身
							while (!head.empty() && (head.front() == L' ' || head.front() == L'\t')) head.erase(0, 1);
						}
					}
					segments.push_back(head);
				}
				else appendFragment(segments.back(), reg.text);
			}

			// 识别一完成就先按识别到的行循环扫框（不显示文字/译文）：翻译可能要等几秒，
			// 这段时间不能空着 —— 扫框就是等待提示；译文到了由扫框接内容淡入（finishOcrTranslate）。
			if (merged.ok && !segments.empty()) {
				toUi([merged](WinCap& cap) {
					if (cap.toolOcr) cap.toolOcr->startScanWait(merged);
				});
			}

			if (!merged.ok || segments.empty()) {
				toUi([raw, merged, sel](WinCap& cap) {
					cap.storeOcrCache(raw, sel);
					if (!cap.toolOcr) return;
					cap.toolOcr->stopScanWait();
					const std::wstring msg = (merged.ok || merged.error.empty())
						? Lang::get(L"ocr.fail") : merged.error;
					cap.toolOcr->showBanner(msg, true);
					cap.toolOcr->repaint();
				});
				if (!IsWindow(host)) App::scheduleIdleRelease();
				return;
			}

			TranslateService::instance().translateSegments(segments, req,
				[raw, merged, sel, trKey, toUi, host](const TranslateResult& tr) {
					toUi([raw, merged, sel, trKey, tr](WinCap& cap) {
						cap.storeOcrCache(raw, sel);
						cap.storeTranslateCache(merged, sel, trKey, tr);
						cap.finishOcrTranslate(merged, tr);
					});
					// 翻译线程可能在截图关闭后才加载/跑完离线模型：结束时再确认一次。
					if (!IsWindow(host)) App::scheduleIdleRelease();
				});
		}).detach();
		return;
	}

	// —— 识别（非翻译）模式：识别放后台，面板先摆"正在识别…" ——
	// 第一次识别含模型加载（约 135ms）+ 推理（约 250ms），同步跑会把界面冻住；
	// 与翻译模式一样先建空壳面板、置忙，识别完成后再回 UI 线程填结果。
	if (g_ocrCacheValid && sameOcrRect(g_ocrCacheRect, sel)) {
		// 同一块选区：识别结果直接用临时缓存（省掉识别那几百毫秒）。
		// 已经有结果了就不再播动效，直接摆出来
		const OcrResult merged = cachedToMerged(g_ocrCache);
		makePanel(merged, std::move(pixels), false);
		if (Setting::get() && Setting::get()->getOcrAutoCopyResult()
			&& merged.ok && !merged.text.empty()) {
			Ling::Util::setTextToClipboard(merged.text);
		}
		refresh();
		return;
	}

	{
		OcrResult pending;
		pending.ok = true;   // ok=true 才不会由 rebuildEditors 判成「识别失败」
		makePanel(std::move(pending), std::move(pixels));
		// 识别在后台运行：先给出一条扫描线，结果到达后替换为逐行识别框并淡入文字
		if (toolOcr) toolOcr->startScanPending();
		refresh();
	}

	HWND host = hwnd;
	const std::vector<BYTE> ocrPixels = toolOcr ? toolOcr->srcImage() : std::vector<BYTE>{};
	std::thread([host, sel, ocrPixels, cw, ch, runId]() {
		// 后台线程里会碰 WinRT（系统 OCR 兜底），先初始化 apartment；已初始化会抛，忽略即可
		try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
		if (!IsWindow(host)) {
			App::scheduleIdleRelease();
			return;
		}

		const OcrResult raw = OcrService::instance().recognize(cw, ch, ocrPixels.data());
		if (!IsWindow(host)) {
			// onClosed 时 OCR 还持着引擎锁，releaseIfIdle 被跳过；识别已结束，补收。
			App::scheduleIdleRelease();
			return;
		}
		const OcrResult merged = splitParagraphsByInk(
			ocrResultMergedToLines(raw, ocrPixels, cw, ch), ocrPixels, cw, ch);

		Ling::App::get()->dq.TryEnqueue([host, sel, raw, merged, runId]() {
			auto* cap = WinCap::get();
			if (!cap || cap->hwnd != host || cap->ocrRunId_ != runId) return;   // 会话已结束或请求已过期
			cap->storeOcrCache(raw, sel);
			if (cap->toolOcr) {
				cap->toolOcr->setResult(merged);
				cap->toolOcr->repaint();
			}
			if (Setting::get() && Setting::get()->getOcrAutoCopyResult()
				&& merged.ok && !merged.text.empty()) {
				Ling::Util::setTextToClipboard(merged.text);
			}
			cap->refresh();
		});
	}).detach();
}

void WinCap::storeOcrCache(const OcrResult& r, const D2D1_RECT_F& rect)
{
	g_ocrCache = r;
	g_ocrCacheRect = rect;
	g_ocrCacheValid = true;
}

void WinCap::storeTranslateCache(const OcrResult& merged, const D2D1_RECT_F& rect,
	const std::wstring& key, const TranslateResult& tr)
{
	if (!tr.ok || tr.partial) return;   // 失败/部分失败的结果不缓存，下一次仍要重试
	g_trCache = tr;
	g_trCacheRect = rect;
	g_trCacheKey = key;
	g_trCacheText = merged.text;
	g_trCacheValid = true;
}

void WinCap::finishOcrTranslate(const OcrResult& merged, const TranslateResult& tr)
{
	if (!toolOcr) return;
	std::vector<std::wstring> lines;
	if (tr.ok) {
		std::wistringstream ss(tr.text);
		std::wstring line;
		while (std::getline(ss, line)) lines.push_back(line);
		if (lines.empty()) lines.push_back(tr.text);
	}
	if (!tr.ok || lines.empty()) {
		// 翻译失败：退而显示识别出来的原文，至少让用户拿到 OCR 结果
		toolOcr->setResult(merged);
		toolOcr->showBanner(
			std::wstring(L"翻译失败：") + (tr.error.empty() ? L"未知错误" : tr.error), true);
		toolOcr->repaint();
		return;
	}
	// 开启「自动复制结果」时照旧先写剪贴板：它最多重试 ~100ms，夹在"收提示条"和"出结果"
	// 之间只会拉长空档。关闭时不能在这里抢写：完成动作应把截图本身放进剪贴板。
	if (Setting::get() && Setting::get()->getOcrAutoCopyResult())
		Ling::Util::setTextToClipboard(tr.text);
	// 装译文（重建编辑框）与"收条"在同一次调用里完成，中间不留空档
	toolOcr->setTranslatedResult(merged, lines);
	// 部分行失败：结果照常输出（失败行保留原文），单独给出一条提示，避免用户误以为全部翻译成功
	// 只是提醒：短停后自动收起，不能长期压在译文上挡住内容
	if (tr.partial) toolOcr->showBanner(Lang::get(L"ocr.partial"), false, ToolOcr::kPartialBannerHintMs);
	else toolOcr->clearBanner();
	toolOcr->repaint();   // 译文与"收提示条"一次刷出来
}

void WinCap::syncOcrPanel()
{
	if (!toolOcr || !cutMask || !cutMask->hasRect() || !toolOcr->hwnd) return;
	toolOcr->syncToMask(cutMask->maskRect, x, y);
	// 浮层每次贴回选区后都重新压到工具栏下面（Windows 的 TOPMOST 顺序会随激活变化）
	raiseToolsAboveOcr();
}

void WinCap::raiseToolsAboveOcr()
{
	// 浮层与本窗口、工具栏都是 TOPMOST；浮层后建，默认会压在工具栏上。
	// 这里把工具栏/属性栏重新提到 TOPMOST 最前：点浮层里的文字后会触发一次
	// （见 makePanel 的 onFocus），拖选区/重排属性栏时也会走 syncOcrPanel。
	auto bring = [](HWND h) {
		if (h && IsWindow(h) && IsWindowVisible(h))
			SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	};
	if (toolSub) bring(toolSub->hwnd);
	if (toolCap) bring(toolCap->hwnd);
}

void WinCap::clearOcrPanel()
{
	++ocrRunId_;
	if (toolSub && toolSub->translateToolsBuilt()) {
		toolSub->hideTools();
		layoutTools();
	}
	toolOcr.reset();
	// 面板被收起（改选区 / 用户再点一次 / 换模式）后，工具栏的「识别 / 翻译」选中态
	// 必须跟着回到常态。否则按钮还亮着绿，但功能已经不在，用户得再按一次才恢复。
	if (toolCap) toolCap->syncOcrTranslateButtons();
	refresh();
}

// 两个矩形是不是"同一块选区"（亚像素抖动不算变）
static bool rectNearlyEqual(const D2D1_RECT_F& a, const D2D1_RECT_F& b)
{
	return std::fabs(a.left - b.left) < 0.5f && std::fabs(a.top - b.top) < 0.5f
		&& std::fabs(a.right - b.right) < 0.5f && std::fabs(a.bottom - b.bottom) < 0.5f;
}

// 网址判定：整体是一个 http(s) URL，不是"正文里含链接"
static bool isHttpUrl(const std::wstring& text)
{
	if (text.size() >= 8 && _wcsnicmp(text.c_str(), L"https://", 8) == 0) return true;
	if (text.size() >= 7 && _wcsnicmp(text.c_str(), L"http://", 7) == 0) return true;
	return false;
}

bool WinCap::qrCardOpen() const
{
	return toolQrcode != nullptr;
}

void WinCap::syncQrcodePanel()
{
	// 卡片是按"当时那个码的位置"摆的，选区一动它就和画面脱节 —— 收掉。
	// 但拖动选区时光标每动一下都会走到这里：选区真的变了才收，
	// 否则刚点开的卡片会在抬手那一下被自己收掉。
	if (!toolQrcode) return;
	if (!cutMask || !rectNearlyEqual(codeCardRect_, cutMask->maskRect)) closeQrcodeCard();
}

// 手动入口（快捷键 Q）：完整的一遍（tryHarder + tryRotate），
// 识别不到就摆一张"未识别到二维码"的空卡，不要静默失败。
void WinCap::startQrcode()
{
	std::vector<BYTE> pixels;
	int cw{ 0 }, ch{ 0 };
	if (!exportSelection(pixels, cw, ch, false, false)) return;
	if (!cutMask || !cutMask->hasRect()) { close(); return; }

	const D2D1_RECT_U crop = pixelAlignedRect(cutMask->maskRect);
	auto hits = Util::readCodes(cw, ch, pixels.data(), true);

	// 选一个主码：优先最大的那个（用户框了一片时，最大的最像他想要的）
	int best = -1;
	long long bestArea = -1;
	for (size_t i = 0; i < hits.size(); ++i) {
		const auto& r = hits[i].rect;
		const long long area = (long long)(r.right - r.left) * (r.bottom - r.top);
		if (area > bestArea) { bestArea = area; best = (int)i; }
	}

	closeQrcodeCard();
	D2D1_RECT_F anchor{};
	std::wstring text;
	bool url = false;
	if (best >= 0) {
		const auto& h = hits[(size_t)best];
		anchor = D2D1::RectF((float)(crop.left + h.rect.left), (float)(crop.top + h.rect.top),
			(float)(crop.left + h.rect.right), (float)(crop.top + h.rect.bottom));
		text = h.text;
		url = isHttpUrl(h.text);
	}
	else {
		const auto& m = cutMask->maskRect;
		anchor = D2D1::RectF((m.left + m.right) * 0.5f - 1.f, (m.top + m.bottom) * 0.5f - 1.f,
			(m.left + m.right) * 0.5f + 1.f, (m.top + m.bottom) * 0.5f + 1.f);
	}
	showQrCardAt(anchor, text, url);
	qrCardBadge_ = -1;   // 手动入口：不对应任何角标
	codeCardRect_ = cutMask->maskRect;
	refresh();
}

// 建卡片窗口。WS_EX_NOACTIVATE：点它不会抢焦点，键盘始终留在截图窗口，
// 也就不存在"卡片收到按键再转给截图窗口"这条会误触发命令的路。
void WinCap::showQrCardAt(const D2D1_RECT_F& anchor, const std::wstring& text, bool url)
{
	toolQrcode = std::make_unique<ToolQrcode>(this, text, url, anchor);
	toolQrcode->applyGeometry();
	// 网址卡：不抢焦点（点正文直接开链接，键盘始终在截图窗）。
	// 文本卡：允许激活 —— 拖选 / Ctrl+C 才能走 TextBox 自己那套，和文字识别浮层一致。
	DWORD ex = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
	if (url) ex |= WS_EX_NOACTIVATE;
	toolQrcode->createNativeWindow(ex, WS_POPUP);
	SetWindowLongPtr(toolQrcode->hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(hwnd));
}

void WinCap::closeQrcodeCard()
{
	qrCardBadge_ = -1;
	if (!toolQrcode) return;
	toolQrcode->close();
	toolQrcode.reset();
}

void WinCap::openCodeCard(int badgeIndex)
{
	if (!cutMask) return;
	const auto& badges = cutMask->codeBadges();
	if (badgeIndex < 0 || badgeIndex >= (int)badges.size()) return;
	// 结果卡和识别面板都挂在同一块选区上，同时出现只会互相打架 —— 开卡前把识别面板收掉
	if (toolOcr) clearOcrPanel();
	const CodeBadge badge = badges[(size_t)badgeIndex];
	closeQrcodeCard();
	// 左对齐按钮、尖角对准它中心
	showQrCardAt(badge.rect, badge.text, isHttpUrl(badge.text));
	// 卡片开着时角标保持在停悬态，一眼能看出"这张卡是哪个码的"
	cutMask->setCodeHover(badgeIndex);
	qrCardBadge_ = badgeIndex;
	codeCardRect_ = cutMask->maskRect;
	refresh();
}

// 「完成 / 复制 / Enter / Ctrl+C」：卡开着时这几个动作都是"复制二维码结果并收工"
void WinCap::finishWithQrCard()
{
	if (!toolQrcode) return;
	const std::wstring text = toolQrcode->text();
	if (!text.empty()) Ling::Util::setTextToClipboard(text);
	closeQrcodeCard();
	close();
}

// 卡片正文（网址）被单击：先把网址写进剪贴板，再关会话，最后交给浏览器。
// 这个顺序是有意的 —— 写剪贴板是本地操作，关窗立刻生效，
// 启动浏览器最慢、放在最后，观感上就是"点了就没了"。
void WinCap::openQrCardLink()
{
	if (!toolQrcode) return;
	const std::wstring url = toolQrcode->text();
	if (!url.empty()) Ling::Util::setTextToClipboard(url);
	close();
	ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}
// 把一个码的包围盒换算成盖在它**中心**的小按钮：位置不随画面边缘漂，
// 用户一眼就知道"这个码可以点"。尺寸固定 —— 这个按钮是"提示"不是"主角"，
// 跟着码放大反而会盖住码本身。
static D2D1_RECT_F codeBadgeRect(const D2D1_RECT_F& symbol, float dpi, float hostW, float hostH)
{
	const float size = 36.f * dpi;
	const float margin = 2.f * dpi;
	const float cx = (symbol.left + symbol.right) * 0.5f;
	const float cy = (symbol.top + symbol.bottom) * 0.5f;
	float x = std::clamp(cx - size * 0.5f, margin, (std::max)(margin, hostW - size - margin));
	float y = std::clamp(cy - size * 0.5f, margin, (std::max)(margin, hostH - size - margin));
	return D2D1::RectF(x, y, x + size, y + size);
}

void WinCap::clearCodeBadges()
{
	// 代际号自增：在途的扫码结果回来时会被丢掉
	++codeScanGen_;
	// 记住的选区一并作废：下次 scheduleCodeScan 才会重新扫（不然"选区没动"那条会把它挡掉）
	codeScanRect_ = D2D1::RectF(-1.f, -1.f, -1.f, -1.f);
	if (!cutMask) return;
	if (!cutMask->hasCodeBadges()) return;
	cutMask->clearCodeBadges();
	refresh();
}

// 选区变了/刚框完：撤掉旧角标，等停稳再扫。
// 录屏、长图、演示画布都不做 —— 那些场景里画面是"要录/要拼"的，浮按钮只会碍事。
void WinCap::scheduleCodeScan(bool immediate)
{
	if (!cutMask || !hwnd) return;
	// 录屏、长图、演示画布都不做 —— 那些场景里画面是要录/要拼的，浮按钮只会碍事
	if (demoMode || stage == CapStage::Video || stage == CapStage::Long) {
		return;
	}
	if (!cutMask->hasRect() || hasAnnotShapes()) {
		clearCodeBadges();
		return;
	}
	// 选区没动（例如只是点了一下）：既不用重扫，也不用把角标刷掉
	if (rectNearlyEqual(codeScanRect_, cutMask->maskRect)) {
		return;
	}
	++codeScanGen_;          // 选区变了：在途结果作废
	codeScanRect_ = cutMask->maskRect;
	if (cutMask->hasCodeBadges()) {
		cutMask->clearCodeBadges();
		refresh();
	}
	// 框选定格那一下不去抖：用户这时候已经在盯着屏幕等结果了。
	// 只有"拖边改大小 / 挪选区"这种连续动作才走定时器。
	if (immediate) startCodeScan();
	else setTimer(codeScanDelayMs, codeScanTimerId);
}

void WinCap::startCodeScan()
{
	if (!cutMask || !cutMask->hasRect() || !hwnd) return;
	if (demoMode || stage != CapStage::Adjust || hasAnnotShapes()) {
		return;
	}

	std::vector<BYTE> pixels;
	int cw{ 0 }, ch{ 0 };
	// 只要原始像素：不带标注（会把码盖掉）、不要导出效果（阴影加边会偏移坐标）
	if (!exportSelection(pixels, cw, ch, false, false)) {
		return;
	}
	if (cw < 8 || ch < 8) return;
	const uint64_t gen = ++codeScanGen_;
	const D2D1_RECT_F crop = cutMask->maskRect;
	const int cropL = (int)std::floor(crop.left);
	const int cropT = (int)std::floor(crop.top);
	const float dpiNow = dpi;
	const float hostW = w;
	const float hostH = h;
	HWND host = hwnd;

	// 手动入口的缓存：解码在后台线程，抓好的像素直接搬家过去
	std::shared_ptr<std::vector<BYTE>> px = std::make_shared<std::vector<BYTE>>(std::move(pixels));
	std::thread([host, gen, cw, ch, cropL, cropT, dpiNow, hostW, hostH, px]() {
		// 两遍：先只扫二维码（快），一个都没找到才补一遍带一维码的。
		// 一维码是逐行扫的，混在同一次里会让"屏幕上就一个二维码"这种最常见的情况白付那份钱。
		auto hits = Util::readCodes(cw, ch, px->data(), false, true);
		if (hits.empty()) hits = Util::readCodes(cw, ch, px->data(), false, false);
		std::vector<CodeBadge> badges;
		badges.reserve(hits.size());
		for (auto& h : hits) {
			CodeBadge badge;
			badge.text = std::move(h.text);
			badge.symbol = D2D1::RectF((float)(cropL + h.rect.left), (float)(cropT + h.rect.top),
				(float)(cropL + h.rect.right), (float)(cropT + h.rect.bottom));
			badge.rect = codeBadgeRect(badge.symbol, dpiNow, hostW, hostH);
			badges.push_back(std::move(badge));
		}
		Ling::App::get()->dq.TryEnqueue([host, gen, badges = std::move(badges)]() {
			auto* cap = WinCap::get();
			if (!cap || cap->hwnd != host) return;   // 会话已结束
			cap->applyCodeScan(gen, badges);
		});
	}).detach();
}

void WinCap::applyCodeScan(uint64_t gen, std::vector<CodeBadge> badges)
{
	// 结果过期（选区又动了 / 又开始画标注了）：直接丢
	if (gen != codeScanGen_) return;
	if (!cutMask || demoMode || stage != CapStage::Adjust || hasAnnotShapes()) return;
	// 同内容的多个码只留一个（重复水印 / 九宫格海报），否则会摆一排一模一样的按钮
	std::vector<CodeBadge> unique;
	unique.reserve(badges.size());
	for (auto& b : badges) {
		bool dup = false;
		for (const auto& u : unique) {
			if (u.text == b.text) { dup = true; break; }
		}
		if (!dup) unique.push_back(std::move(b));
	}
	if (unique.empty()) return;
	cutMask->setCodeBadges(std::move(unique));
	refresh();
}


// 记住本次选区（屏幕坐标）→ 全局热键「重复截图」据此再抓一块。
// 只在真正的截图收工时调用（keepOpen 的预览 / 演示画布不算）。
void WinCap::rememberLastRegion()
{
    if (!cutMask || !cutMask->hasRect()) return;
    const int rx = x + (int)std::lround(cutMask->maskRect.left);
    const int ry = y + (int)std::lround(cutMask->maskRect.top);
    const int rw = (int)std::lround(cutMask->maskRect.right - cutMask->maskRect.left);
    const int rh = (int)std::lround(cutMask->maskRect.bottom - cutMask->maskRect.top);
    Setting::get()->setLastCaptureRect(rx, ry, rw, rh);
}

bool WinCap::useFocusedWindowSaveName() const
{
    auto* s = Setting::get();
    return focusWindowCapture_ && s && s->getSaveWindowName();
}

void WinCap::saveToFile(bool keepOpen)
{
    const ULONGLONG probeStart = GetTickCount64();
    std::vector<BYTE> pixels;
    int cw{ 0 }, ch{ 0 };
    if (!exportSelection(pixels, cw, ch)) return;
    if (!keepOpen) rememberLastRegion();
    auto setToolTopmost = [this](bool topmost) {
        if (!toolCap || !toolCap->hwnd) return;
        SetWindowPos(toolCap->hwnd, topmost ? HWND_TOPMOST : HWND_NOTOPMOST,
            0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    };
    setToolTopmost(false);
    // 「保存格式」决定对话框里默认选中的类型（换类型就地改文件名扩展名）；
    // 「截取焦点窗口」且开着「保存窗口名」时会话固定「焦点窗口_<时间>」，其余一律走
    // 「手动保存文件名格式」的末段 —— 点选窗口元素也算普通框选（历史上的「焦点窗口」
    // 只留给全局热键那条路径）。
    // 起始目录固定「桌面」——手动保存与「截图文件路径」解耦，后者只作用于自动/静默落盘
    const bool useFocusName = useFocusedWindowSaveName();
    const std::wstring saveExt = Util::extensionFromSaveFormat(Setting::get()->getSaveFormat());
    const std::wstring defFmt = useFocusName ? Setting::focusedWindowSaveFormat()
                                             : Setting::get()->getManualSaveFormat();
    const std::wstring defFallback = useFocusName ? defFmt : Setting::defaultManualSaveFormat();
    std::wstring defName = Util::previewFileName(defFmt, defFallback, focusAppName_);
    if (auto slash = defName.find_last_of(L'/'); slash != std::wstring::npos) defName = defName.substr(slash + 1);
    auto path = Util::getImageSaveFilePath(hwnd, saveExt, defName, Util::lastSaveDir(false));
    if (path.empty()) {
        setToolTopmost(true);
        return;
    }
    if (simulatedSession_) {
        // 目录选择框正常出现并可操作；最终“保存”只模拟成功，不写磁盘、不改历史/目录记忆。
        setToolTopmost(true);
        if (!keepOpen) close();
        return;
    }
    if (Util::saveToFile(path, cw, ch, pixels.data(), 0, true)) {
        const ULONGLONG savedAt = GetTickCount64();
        Util::rememberSaveDir(false, path);
        Setting::get()->addHistoryFile(path, cw, ch, L"capture", &pixels, true);
        RunLog::info(wfmt(L"output: manual save size=%dx%d save=%llu history=%llums total=%llums",
            cw, ch, (unsigned long long)(savedAt - probeStart),
            (unsigned long long)(GetTickCount64() - savedAt),
            (unsigned long long)(GetTickCount64() - probeStart)));
        commitCaptureTrail();
        if (!keepOpen) close();
    }
    else {
        setToolTopmost(true);
    }
}

void WinCap::copyToClipboard(bool keepOpen)
{
    if (simulatedSession_) {
        // 演示期间完成/复制只收起界面：不读识别文本到剪贴板，不保存、不记历史、不更新回溯。
        if (!keepOpen) close();
        return;
    }
    const ULONGLONG actionStart = GetTickCount64();
    // 「自动复制结果」总开关：开（默认）才在完成时把 OCR / 翻译结果放进剪贴板；
    // 关掉后完成/回车/双击空白/Ctrl+C 只复制截图本身。结果面板右上角的复制按钮
    // 走 ToolOcr::copyAll()，不经过这里，所以始终仍然复制结果文字。
    const bool autoCopyResult = Setting::get() && Setting::get()->getOcrAutoCopyResult();
    // 「以图片复制」：翻译面板开着且开了此项时，复制翻译后的实时画面，而不是文字
    if (autoCopyResult && toolOcr && toolOcr->translateMode() && Setting::get()
        && Setting::get()->getTranslateCopyImage()) {
        std::vector<BYTE> pixels;
        int cw{ 0 }, ch{ 0 };
        if (captureTranslatedView(pixels, cw, ch)) {
            finishImageCopy(pixels, cw, ch, keepOpen, true, actionStart);
            return;
        }
        // 抓图失败时退回原来的文字复制，至少不让「完成」变成没反应
    }
    // 文字识别面板开着时，「复制 / 完成」复制的是识别出来的文字，而不是截图图片
    if (autoCopyResult && toolOcr && toolOcr->result().ok && !toolOcr->result().text.empty()) {
        Ling::Util::setTextToClipboard(toolOcr->result().text);
        if (!keepOpen) close();
        return;
    }
    std::vector<BYTE> pixels;
    int cw{ 0 }, ch{ 0 };
    if (!exportSelection(pixels, cw, ch)) return;
    RunLog::info(wfmt(L"output: image prepared size=%dx%d ms=%llums",
        cw, ch, (unsigned long long)(GetTickCount64() - actionStart)));
    finishImageCopy(pixels, cw, ch, keepOpen, false, actionStart);
}

bool WinCap::captureTranslatedView(std::vector<BYTE>& pixels, int& cw, int& ch)
{
    if (!toolOcr || !cutMask || !cutMask->hasRect()) return false;
    const D2D1_RECT_U rect = pixelAlignedRect(cutMask->maskRect);
    const int sw = (int)(rect.right - rect.left);
    const int sh = (int)(rect.bottom - rect.top);
    if (sw <= 0 || sh <= 0) return false;
    const int sx = (int)std::lround(x) + (int)rect.left;
    const int sy = (int)std::lround(y) + (int)rect.top;

    // 1) 收掉会进图的选框 chrome / 工具栏 / 浮层按钮，等一帧真正合成后再抓屏。
    //    底图、译文浮层和标注此时都已经在屏幕上，抓屏拿到的就是用户看到的实时画面。
    SelChromeSuppressGuard selChromeGuard(this);
    toolOcr->setExporting(true);
    const bool capVisible = toolCap && toolCap->body && toolCap->body->visual.IsVisible();
    const bool subVisible = toolSub && toolSub->body && toolSub->body->visual.IsVisible();
    if (capVisible) toolCap->body->setVisible(false);
    if (subVisible) toolSub->body->setVisible(false);
    refresh();
    UpdateWindow(hwnd);
    if (toolOcr->hwnd) UpdateWindow(toolOcr->hwnd);
    DwmFlush();

    // 2) 抓屏：选区的屏幕坐标 = 窗口原点 + 客户区选区矩形
    bool ok = false;
    HDC screen = GetDC(nullptr);
    if (screen) {
        HDC mem = CreateCompatibleDC(screen);
        if (mem) {
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = sw;
            bmi.bmiHeader.biHeight = -sh;   // top-down，和项目里其它 BGRA 一致
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            HBITMAP dib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (dib && bits) {
                HGDIOBJ old = SelectObject(mem, dib);
                if (BitBlt(mem, 0, 0, sw, sh, screen, sx, sy, SRCCOPY)) {
                    pixels.resize((size_t)sw * (size_t)sh * 4u);
                    CopyMemory(pixels.data(), bits, pixels.size());
                    for (size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 255;
                    cw = sw;
                    ch = sh;
                    ok = true;
                }
                SelectObject(mem, old);
                DeleteObject(dib);
            }
            DeleteDC(mem);
        }
        ReleaseDC(nullptr, screen);
    }

    // 3) 成功抓到就直接交给调用方收工（复制/贴图都会关会话），不再把 chrome 恢复出来
    //    造成"边框/按钮闪一下再关"；只有失败退回原路径时才需要还原界面。
    if (!ok) {
        toolOcr->setExporting(false);
        if (capVisible) toolCap->body->setVisible(true);
        if (subVisible) toolSub->body->setVisible(true);
        refresh();
    }
    return ok;
}

void WinCap::finishImageCopy(std::vector<BYTE>& pixels, int cw, int ch, bool keepOpen,
    bool forceImageClipboard, ULONGLONG actionStart)
{
    if (simulatedSession_) {
        if (!keepOpen) close();
        return;
    }
    const ULONGLONG t0 = GetTickCount64();
    const ULONGLONG totalStart = actionStart ? actionStart : t0;
    // 先把整个截图界面收掉，再做保存 / 剪贴板 / 历史。
    // 大图 PNG 编码、写盘、生成历史缩略图都可能要几十到几百毫秒，不能把这些
    // 耗时留在窗口上 —— 用户点「完成」应当立刻看到界面消失，而不是卡在原地。
    if (!keepOpen) {
        if (tip) tip->hide();
        if (toolOcr && toolOcr->hwnd) ShowWindow(toolOcr->hwnd, SW_HIDE);
        if (toolCap) { toolCap->hideHoverTip(); if (toolCap->hwnd) ShowWindow(toolCap->hwnd, SW_HIDE); }
        if (toolSub && toolSub->hwnd) ShowWindow(toolSub->hwnd, SW_HIDE);
        ShowWindow(hwnd, SW_HIDE);
    }
    if (!keepOpen) rememberLastRegion();
    // 完成动作四档：保存并复制图片 / 保存并复制文件 / 保存并剪切文件 / 仅复制图片（不落盘、不进历史）
    auto* st = Setting::get();
    const int action = st ? st->getCaptureFinishAction() : 0;
    RunLog::info(wfmt(L"output: image action=%d keepOpen=%d forceImage=%d size=%dx%d",
        action, keepOpen ? 1 : 0, forceImageClipboard ? 1 : 0, cw, ch));
    const bool saveFile = !keepOpen && action != 3;
    // 「以图片复制」的语义就是剪贴板拿图片：即使设置为复制/剪切文件也放进图片本身
    const bool copyAsFile = !forceImageClipboard && action == 1;
    const bool cutFile = !forceImageClipboard && action == 2;
    // 剪贴板优先：默认档和「以图片复制」先把图放进剪贴板，落盘交给后台线程。
    // 只有「保存并复制/剪切文件」必须等文件真正写出来才能放文件到剪贴板。
    if (forceImageClipboard || action == 0 || action == 3) {
        const ULONGLONG clipStart = GetTickCount64();
        Util::saveToClipboard(cw, ch, pixels.data(), false, true);
        const ULONGLONG clipDone = GetTickCount64();
        RunLog::info(wfmt(L"output: clipboard ready size=%dx%d kind=image ms=%llums sinceAction=%llums",
            cw, ch, (unsigned long long)(clipDone - clipStart),
            (unsigned long long)(clipDone - totalStart)));
        if (saveFile)
            saveImageInBackground(std::move(pixels), cw, ch, useFocusedWindowSaveName(), totalStart);
        else if (!keepOpen)
            TrayIcon::flashSuccess();
        commitCaptureTrail();
        if (!keepOpen) close();
        return;
    }
    std::wstring saved;
    const ULONGLONG saveStart = GetTickCount64();
    if (saveFile)
        saved = useFocusedWindowSaveName() ? Util::saveFocusedWindowCapture(pixels, cw, ch, true)
                                           : Util::saveCompletedCapture(pixels, cw, ch, focusAppName_, true);
    const ULONGLONG savedAt = GetTickCount64();
    const ULONGLONG clipStart = savedAt;
    if (!saved.empty() && copyAsFile) Util::addFileToClipboard(saved);
    else if (!saved.empty() && cutFile) Util::addFileToClipboardCut(saved);
    else Util::saveToClipboard(cw, ch, pixels.data(), false, true);
    const ULONGLONG clipDone = GetTickCount64();
    if (!saved.empty()) st->addHistoryFile(saved, cw, ch, L"capture", &pixels, true);
    const ULONGLONG historyDone = GetTickCount64();
    RunLog::info(wfmt(L"output: file ready size=%dx%d save=%llu clipboard=%llu history=%llu total=%llums",
        cw, ch, (unsigned long long)(savedAt - saveStart),
        (unsigned long long)(clipDone - clipStart),
        (unsigned long long)(historyDone - clipDone),
        (unsigned long long)(historyDone - totalStart)));
    if (!saved.empty()) TrayIcon::flashSuccess();
    commitCaptureTrail();
    if (!keepOpen) close();
}

void WinCap::saveImageInBackground(std::vector<BYTE> pixels, int cw, int ch, bool focusedName,
    ULONGLONG actionStart)
{
    if (simulatedSession_) return;
    if (cw <= 0 || ch <= 0 || pixels.empty()) return;
    auto* st = Setting::get();
    if (!st) return;
    // 路径/格式/目录必须在 UI 线程读，工作线程只做纯编码 + 写盘
    const std::wstring ext = Util::extensionFromSaveFormat(st->getSaveFormat());
    std::wstring fmt, fallback;
    if (focusedName) {
        fmt = Setting::focusedWindowSaveFormat();
        fallback = fmt;
    }
    else {
        fmt = st->getManualSaveFormat();
        fallback = Setting::defaultManualSaveFormat();
    }
    const std::wstring path = Util::buildSavePath(fmt, fallback, ext, focusAppName_);
    if (path.empty()) return;
    auto px = std::make_shared<std::vector<BYTE>>(std::move(pixels));
    std::thread([path, cw, ch, px, actionStart]() {
        const ULONGLONG workerStart = GetTickCount64();
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hr)) return;
        const bool ok = Util::saveToFile(path, cw, ch, px->data(), 0, true);
        const ULONGLONG savedAt = GetTickCount64();
        CoUninitialize();
        RunLog::info(wfmt(L"output: background save %s %s encodeWrite=%llums sinceAction=%llums",
            ok ? L"ok" : L"failed",
            std::filesystem::path(path).filename().wstring().c_str(),
            (unsigned long long)(savedAt - workerStart),
            (unsigned long long)(savedAt - (actionStart ? actionStart : workerStart))));
        if (!ok) return;
        auto* app = Ling::App::get();
        if (!app) return;
        app->dq.TryEnqueue([path, cw, ch, px, savedAt, actionStart]() {
            const ULONGLONG historyStart = GetTickCount64();
            if (auto* s = Setting::get())
                s->addHistoryFile(path, cw, ch, L"capture", px.get(), true);
            const ULONGLONG historyDone = GetTickCount64();
            RunLog::info(wfmt(L"output: background ready size=%dx%d queue=%llums history=%llums total=%llums",
                cw, ch, (unsigned long long)(historyStart - savedAt),
                (unsigned long long)(historyDone - historyStart),
                (unsigned long long)(historyDone - (actionStart ? actionStart : historyStart))));
            TrayIcon::flashSuccess();
        });
    }).detach();
}

// 录屏中（未穿透）按 Esc：先弹确认框。确认后走 closeByUser()（放弃本次录制），
// 取消则继续录制。确认框本身已从屏幕捕获里排除（见 SettingUi::ConfirmDialog::ask）。
void WinCap::confirmExitRecording()
{
    if (SettingUi::ConfirmDialog::isOpen()) return;
    // 弹框期间把全局 ESC 让出来：再按一次 Esc 落到确认框上 = 取消，而不是反复弹框
    CaptureEsc::release(hwnd);
    SettingUi::ConfirmDialog::ask(this,
        Lang::get(L"video.exitRecordingConfirm"),
        [this](bool yes) {
            if (yes) closeByUser();
            else CaptureEsc::claim(hwnd);   // 取消：恢复 Esc 的"弹确认"职责
        },
        Lang::get(L"setting.confirm"), Lang::get(L"setting.cancel"));
}

// 用户主动退出截图（Esc / 关闭按钮）：开启「截图自动保存」时，把当前选区 + 标注静默落盘。
// 只落盘、不进剪贴板；落盘成功就登记进历史。
// 录屏阶段则是"放弃本次录制"：停掉编码并删掉临时文件（按 ✓ 存文件/剪贴板另走 ToolVideo）。
void WinCap::closeByUser()
{
    if (stage == CapStage::Video && capVideo && capVideo->isRecording()) {
        capVideo->discard();
    }
    auto* s = Setting::get();
    bool savedOk = false;
    if (s && s->getAutoSaveAfterCapture() && !demoMode && stage == CapStage::Adjust
        && !simulatedSession_) {
        std::vector<BYTE> pixels;
        int cw{ 0 }, ch{ 0 };
        if (exportSelection(pixels, cw, ch)) {
            // 「仅复制图片」时，ESC/关闭也把图放进剪贴板（不落盘）；其余档照旧静默存盘
            if (s->getCaptureFinishAction() == 3) {
                Util::saveToClipboard(cw, ch, pixels.data(), false, true);
                savedOk = true;
            }
            else {
                // 焦点窗口会话 + 开着「保存窗口名」：固定「焦点窗口_<时间>」；
                // 否则照旧走「自动保存文件名格式」
                const auto path = useFocusedWindowSaveName()
                    ? Util::saveFocusedWindowCapture(pixels, cw, ch, true)
                    : Util::quietSaveCapture(pixels, cw, ch, focusAppName_, true);
                if (!path.empty()) {
                    s->addHistoryFile(path, cw, ch, L"autosave", &pixels, true);
                    savedOk = true;
                }
            }
        }
    }
    if (savedOk) commitCaptureTrail();
    close();
}

void WinCap::abortForFeatureDemo()
{
    // 只收掉功能演示的模拟会话；演示期间用托盘/菜单打开的真实会话不能被误杀。
    if (!simulatedSession_) return;
    if (capVideo) capVideo->discard();
    close();
}

bool WinCap::exportSelection(std::vector<BYTE>& pixels, int& cw, int& ch, bool includeAnnot,
    bool applyEffects, ImageTransform::PixelRect* exportedContent)
{
    if (!cutMask->hasRect() || !screenImg) return false;
    // 小于 5×5 物理像素的选区不产生截图
    if (captureRectTooSmall(cutMask->maskRect)) return false;
    // 选框与导出共用同一份像素矩形，光标合成也按它的原点算，避免亚像素误差
    const D2D1_RECT_U cropRect = pixelAlignedRect(cutMask->maskRect);
    D2D1_SIZE_U size{};
    if (includeAnnot && annotLive && history && !history->shapes.empty()) {
        if (!getAnnotPixels(pixels, size, &cutMask->maskRect)) return false;
        // 合成结果可能带预乘 alpha，导出当不透明图
        for (size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 255;
    }
    else {
        // 与屏幕上的选框同一口径：向外对齐到整像素再裁
        const D2D1_RECT_U rect = cropRect;
        const UINT32 cutW = rect.right - rect.left;
        const UINT32 cutH = rect.bottom - rect.top;
        if (cutW == 0 || cutH == 0) return false;
        D2D1_BITMAP_PROPERTIES1 prop{
            .pixelFormat{ screenImg->GetPixelFormat() },
            .dpiX{ 96.0f }, .dpiY{ 96.0f },
            .bitmapOptions{ D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW }
        };
        ComPtr<ID2D1Bitmap1> cpuBmp;
        auto hr = Ling::D2D::get()->deviceContext->CreateBitmap(D2D1::SizeU(cutW, cutH), nullptr, 0, &prop, cpuBmp.GetAddressOf());
        if (FAILED(hr)) return false;
        auto start = D2D1::Point2U(0, 0);
        if (FAILED(cpuBmp->CopyFromBitmap(&start, screenImg.Get(), &rect))) return false;
        D2D1_MAPPED_RECT mapped{};
        if (FAILED(cpuBmp->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return false;
        const UINT32 rowBytes = cutW * 4;
        pixels.resize((size_t)rowBytes * cutH);
        for (UINT32 row = 0; row < cutH; row++) {
            auto dst = pixels.data() + (size_t)row * rowBytes;
            CopyMemory(dst, mapped.bits + (size_t)row * mapped.pitch, rowBytes);
            for (UINT32 i = 3; i < rowBytes; i += 4) dst[i] = 255;
        }
        cpuBmp->Unmap();
        size = D2D1::SizeU(cutW, cutH);
    }
    cw = (int)size.width;
    ch = (int)size.height;
    if (exportedContent) *exportedContent = { 0, 0, cw, ch, 0.f };
    if (showCursor && cursorValid && cursorW > 0 && cursorH > 0 && cw > 0 && ch > 0)
        compositeCursor(pixels, cw, ch, (int)cropRect.left, (int)cropRect.top);
    // 导出效果（圆角/阴影）只属于「存盘 / 复制」：阴影会在图四周加边、圆角把四角涂透明，
    // 图尺寸就和选区不相等了。OCR 的叠加层按「面板尺寸（=选区尺寸）/ 图尺寸」换算坐标，
    // 一旦不等，整层文字会按比例缩小并贴左上角 —— 表现为字盖不住原文、看着像乱码。
    if (!applyEffects) return true;
    return cutMask->applyExportEffects(pixels, cw, ch, exportedContent);
}

// 「显示光标」：会话开始抓一次真实系统光标（见 primeCursorForCapture）。
// 取像素走 CursorImage::Extract（直接读 ICONINFO 位图，单色/彩色/带 alpha 都能解），
// 不再依赖 DrawIconEx 往 32bpp DIB 上画 —— 那条路对单色光标会得到 alpha 全 0，
// 于是"看起来没显示光标"。
void WinCap::captureCursorSnapshot()
{
    cursorValid = false;
    cursorBmp.Reset();
    cursorPix.clear();
    cursorW = cursorH = 0;

    CURSORINFO ci{ sizeof(CURSORINFO) };
    const bool haveInfo = GetCursorInfo(&ci) != FALSE;

    // 会话开始前抓到的真实光标优先；没有再退回"当前全局光标"
    HCURSOR useCur = g_cursorForCapture;
    g_cursorForCapture = nullptr;
    if (!useCur) useCur = haveInfo ? ci.hCursor : nullptr;
    if (!useCur) return;

    ICONINFO ii{};
    if (!GetIconInfo(useCur, &ii)) {
        // 主句柄画不出来（跨进程销毁 / 自定义光标已释放）：用全局光标再试一次
        if (!haveInfo || !ci.hCursor || ci.hCursor == useCur || !GetIconInfo(ci.hCursor, &ii)) return;
        useCur = ci.hCursor;
    }
    auto cleanup = [&] {
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        ii.hbmColor = ii.hbmMask = nullptr;
    };

    int width = 0, height = 0;
    if (!CursorImage::ChooseSize(ii, &width, &height)) {
        cleanup();
        return;
    }
    cursorScreenPos = haveInfo ? ci.ptScreenPos : g_cursorPosForCapture;

    HDC screenDc = GetDC(nullptr);
    HDC memDc = screenDc ? CreateCompatibleDC(screenDc) : nullptr;
    if (memDc) {
        std::vector<BYTE> px, xorMask;
        if (CursorImage::Extract(memDc, ii, width, height, px, &xorMask)
            && px.size() == (size_t)width * height * 4) {
            cursorPix.swap(px);
            cursorValid = true;
            // 单色光标的"反色"像素（工字光标就是这种）用底图里的真实背景取反：
            // 白底编辑器里画成黑线、黑底里画成白线，才不会出现"白线白底 = 看不见光标"。
            if (!xorMask.empty()) invertCursorXorPixels(xorMask, width, height);
        }
    }

    // 兜底：Extract 解不出来时仍按老办法画一次，只是改成就"有 RGB 的地方就不透明"，
    // 保证至少能看见光标，而不是整块消失
    if (!cursorValid && memDc) {
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = width;
        bmi.bmiHeader.biHeight = -height;   // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP dib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (dib && bits) {
            HGDIOBJ old = SelectObject(memDc, dib);
            const size_t bytes = (size_t)width * height * 4;
            memset(bits, 0, bytes);
            DrawIconEx(memDc, 0, 0, useCur, width, height, 0, nullptr, DI_NORMAL);
            cursorPix.assign((const BYTE*)bits, (const BYTE*)bits + bytes);
            for (size_t i = 0; i < cursorPix.size(); i += 4) {
                const bool ink = (cursorPix[i] | cursorPix[i + 1] | cursorPix[i + 2]) != 0;
                cursorPix[i + 3] = ink ? 255 : 0;
                if (ink) cursorValid = true;
            }
            SelectObject(memDc, old);
        }
        if (dib) DeleteObject(dib);
    }
    if (memDc) DeleteDC(memDc);
    if (screenDc) ReleaseDC(nullptr, screenDc);
    cleanup();
    if (!cursorValid) return;

    cursorW = width;
    cursorH = height;
    cursorHotspot = POINT{ (LONG)ii.xHotspot, (LONG)ii.yHotspot };
}

// 单色光标里 AND=1、XOR=1 的像素是"把屏幕反色"画出来的（工字光标整条都在这一类）。
// 用截图底图里光标位置的真实背景取反，结果就和屏幕上看到的一致。
void WinCap::invertCursorXorPixels(const std::vector<BYTE>& xorMask, int cw, int ch)
{
    if (!screenImg || cw <= 0 || ch <= 0 || xorMask.size() != (size_t)cw * ch) return;

    POINT tl = cursorScreenPos;
    ScreenToClient(hwnd, &tl);            // 光标位图左上角（客户区坐标）
    tl.x -= cursorHotspot.x;
    tl.y -= cursorHotspot.y;

    const LONG left = (std::max)(0L, tl.x);
    const LONG top = (std::max)(0L, tl.y);
    const LONG right = (std::min)((LONG)std::lround(w), tl.x + cw);
    const LONG bottom = (std::min)((LONG)std::lround(h), tl.y + ch);
    if (right <= left || bottom <= top) return;

    auto d2d = Ling::D2D::get();
    if (!d2d || !d2d->deviceContext) return;
    D2D1_BITMAP_PROPERTIES1 prop{};
    prop.pixelFormat = screenImg->GetPixelFormat();
    prop.bitmapOptions = D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
    screenImg->GetDpi(&prop.dpiX, &prop.dpiY);
    ComPtr<ID2D1Bitmap1> cpu;
    if (FAILED(d2d->deviceContext->CreateBitmap(
        D2D1::SizeU((UINT32)(right - left), (UINT32)(bottom - top)), nullptr, 0, &prop, cpu.GetAddressOf())))
        return;
    const D2D1_POINT_2U dest{ 0, 0 };
    const D2D1_RECT_U src{ (UINT32)left, (UINT32)top, (UINT32)right, (UINT32)bottom };
    if (FAILED(cpu->CopyFromBitmap(&dest, screenImg.Get(), &src))) return;
    D2D1_MAPPED_RECT mapped{};
    if (FAILED(cpu->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return;
    for (int y = 0; y < ch; ++y) {
        const LONG py = tl.y + y;
        if (py < top || py >= bottom) continue;
        for (int x = 0; x < cw; ++x) {
            if (!xorMask[(size_t)y * cw + x]) continue;
            const LONG px = tl.x + x;
            if (px < left || px >= right) continue;
            const BYTE* bg = mapped.bits + (size_t)(py - top) * mapped.pitch + (size_t)(px - left) * 4;
            BYTE* p = cursorPix.data() + ((size_t)y * cw + x) * 4;
            p[0] = (BYTE)(255 - bg[0]);
            p[1] = (BYTE)(255 - bg[1]);
            p[2] = (BYTE)(255 - bg[2]);
            p[3] = 255;
        }
    }
    cpu->Unmap();
}

void WinCap::toggleShowCursor()
{
    showCursor = !showCursor;
    // 光标快照只在会话开始时抓一次（那时鼠标下面是真实窗口，见 primeCursorForCapture）。
    // 这里**不**补抓 —— 此刻鼠标下的已经是我们自己的覆盖窗，补抓只会抓到"我们的框选光标"。
    // 按钮的亮灭与提示文字只由这个状态推出来：点按钮和按系统按键走同一条路，
    // 以前点按钮时手工改样式，用快捷键就只改状态不改样式（图标不亮但功能已生效）。
    if (toolCap) toolCap->syncActionStates();
    refresh();
}

// 光标位图按需建一次：paintCursor 与「光标放大」共用。D2D 用预乘 alpha，
// 所以从 straight BGRA 转一份出来再建。
ID2D1Bitmap1* WinCap::ensureCursorBitmap()
{
    if (cursorBmp) return cursorBmp.Get();
    if (!cursorValid || cursorW <= 0 || cursorH <= 0) return nullptr;
    auto* d2d = Ling::D2D::get();
    if (!d2d || !d2d->deviceContext) return nullptr;
    std::vector<BYTE> pm(cursorPix.size());
    for (size_t i = 0; i + 3 < pm.size(); i += 4) {
        const BYTE a = cursorPix[i + 3];
        pm[i] = (BYTE)(cursorPix[i] * a / 255);
        pm[i + 1] = (BYTE)(cursorPix[i + 1] * a / 255);
        pm[i + 2] = (BYTE)(cursorPix[i + 2] * a / 255);
        pm[i + 3] = a;
    }
    D2D1_BITMAP_PROPERTIES1 prop{
        .pixelFormat{ DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED },
        .dpiX{ 96.0f }, .dpiY{ 96.0f },
        .bitmapOptions{ D2D1_BITMAP_OPTIONS_NONE }
    };
    d2d->deviceContext->CreateBitmap(
        D2D1::SizeU((UINT32)cursorW, (UINT32)cursorH), pm.data(),
        (UINT32)cursorW * 4, &prop, cursorBmp.GetAddressOf());
    return cursorBmp.Get();
}

void WinCap::paintCursor(ID2D1DeviceContext* ctx)
{
    if (!showCursor || !ctx) return;
    auto* bmp = ensureCursorBitmap();
    if (!bmp) return;
    POINT local = cursorScreenPos;
    ScreenToClient(hwnd, &local);
    const float l = (float)(local.x - cursorHotspot.x);
    const float t = (float)(local.y - cursorHotspot.y);
    ctx->DrawBitmap(bmp, D2D1::RectF(l, t, l + cursorW, t + cursorH),
        1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

// 「光标放大」动画期间：系统光标已被临时藏起，由覆盖层在这里画放大的实时光标。
// 覆盖层会被录进视频，同时采集侧关了光标，所以屏幕/视频里都只有这一份，不会叠影。
void WinCap::paintZoomCursor(ID2D1DeviceContext* ctx)
{
	if (!ctx || !zoomCursorHidden_) return;
	if (WinCap::effectsHost() && !effectsHostMode_) return;
	const bool recordingSurface = (stage == CapStage::Video && capVideo && capVideo->isRecording())
		|| (demoMode && demoRecRunning_) || effectsHostMode_;
	if (!recordingSurface) return;
	auto* s = Setting::get();
	if (!s) return;
	const int mode = s->getMouseClickEffect();
	if (mode != Setting::kMouseClickZoom && mode != Setting::kMouseClickCombo) return;
	if (mouseClicks_.empty()) return;
	const ULONGLONG age = GetTickCount64() - mouseClicks_.back().t;
	if (age >= clickZoomLifeMs) return;
	auto* bmp = ensureCursorBitmap();
	if (!bmp) return;

	const float k = (float)age / (float)clickZoomLifeMs;
	const float scale = 1.f + (clickZoomScale - 1.f) * std::sin(k * 3.14159265f);
	POINT p{};
	if (!GetCursorPos(&p)) return;
	ScreenToClient(hwnd, &p);
	const float l = (float)p.x - cursorHotspot.x * scale;
	const float t = (float)p.y - cursorHotspot.y * scale;
	ctx->DrawBitmap(bmp, D2D1::RectF(l, t, l + cursorW * scale, t + cursorH * scale),
		1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

// ---- 「录制中显示按键」----
void WinCap::startKeyOverlay()
{
	// 功能演示期间按键提示由按键提示宿主统一承载，普通会话不再重复挂同一组全局钩子。
	if (WinCap::effectsKeyHost() && !effectsKeyHostMode_) return;
	auto mod = GetModuleHandleW(nullptr);
	auto* s = Setting::get();
	if (!s) return;
	const bool keyOverlay = s->getKeyOverlayPos() != Setting::kKeyOverlayNone;
	// WH_KEYBOARD_LL / WH_MOUSE_LL 的钩子过程在本进程、装它的线程（UI 线程）上执行，不需要注入 DLL。
	// 鼠标单击效果改由 updateMouseFx 轮询，不再需要鼠标钩子。
	if (keyOverlay && !g_keyHook) {
		// 新会话从"没有键按着"开始，避免上一轮遗留的按下状态把连击算错
		memset(g_keyIsDown, 0, sizeof(g_keyIsDown));
		g_keyHook = SetWindowsHookExW(WH_KEYBOARD_LL, keyHookProc, mod, 0);
	}
	if (keyOverlay && !g_mouseHook)
		g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, mouseHookProc, mod, 0);
}

void WinCap::stopKeyOverlay()
{
	if (WinCap::effectsKeyHost() && !effectsKeyHostMode_) return;
	if (g_keyHook) {
		UnhookWindowsHookEx(g_keyHook);
		g_keyHook = nullptr;
	}
	if (g_mouseHook) {
		UnhookWindowsHookEx(g_mouseHook);
		g_mouseHook = nullptr;
	}
	keyOverlayRows_.clear();
	keyOverlayComboRestart_ = false;
	keyOverlayTick_ = 0;
	memset(g_keyIsDown, 0, sizeof(g_keyIsDown));
	keyOverlayUntil_ = 0;
	killTimer(keyOverlayTimerId);
}

void WinCap::onGlobalKeyCombo(const std::wstring& text, bool plainKey)
{
	if (text.empty()) return;
	// 调用方只放行录屏期间的按键（临时全局键已在键盘钩子里排除）；
	// 鼠标操作仍由鼠标钩子按鼠标穿透状态过滤。
	const ULONGLONG now = GetTickCount64();
	// 滚轮会连发一串，修饰键本身也不是「一次操作」：这两类只显示、不累计数量
	const bool wheel = text.rfind(L"滚轮", 0) == 0;
	const bool modifierPrefix = text.size() >= 3
		&& text.compare(text.size() - 3, 3, L" + ") == 0;
	const bool withinBurst = now - keyOverlayTick_ <= kKeyOverlayBurstMs;

	auto pushRow = [this](const std::wstring& line, bool plain)
	{
		KeyOverlayRow row;
		row.plainKeys = plain;
		row.tokens.push_back({ line, 1 });
		keyOverlayRows_.push_back(std::move(row));
		if (keyOverlayRows_.size() > 3)
			keyOverlayRows_.erase(keyOverlayRows_.begin());
	};

	if (plainKey)
	{
		// 普通单键：极短间隔内的连续键入并到上一行的行尾，每个键仍是独立气泡。
		// 稍一停顿或本行气泡数到上限就另起一行，既避免打字瞬间挤掉前面的内容，
		// 也不会让提示行横向无限变长。
		bool joined = false;
		if (!keyOverlayRows_.empty() && keyOverlayRows_.back().plainKeys
			&& now - keyOverlayTick_ <= kKeyOverlayPlainBurstMs)
		{
			auto& row = keyOverlayRows_.back();
			if (row.tokens.size() < kKeyOverlayPlainMaxKeys)
			{
				row.tokens.push_back({ text, 1 });
				joined = true;
			}
		}
		if (!joined) pushRow(text, true);
		keyOverlayComboRestart_ = false;
	}
	else
	{
		if (keyOverlayRows_.empty())
		{
			pushRow(text, false);
			keyOverlayComboRestart_ = false;
		}
		// 普通单键行不参与组合键/鼠标动作的连击计数或前缀补全；
		// 非普通动作（组合键、鼠标、滚轮）一律另起一行。
		else if (keyOverlayRows_.back().plainKeys)
		{
			pushRow(text, false);
			keyOverlayComboRestart_ = false;
		}
		else
		{
			KeyOverlayToken& prev = keyOverlayRows_.back().tokens.back();
			if (prev.text == text)
			{
				// 1) 同一个动作又来了：数量 +1；间隔太久 / 滚轮 / 纯修饰键则重新从 1 计数
				if (!wheel && !modifierPrefix && withinBurst) ++prev.count;
				else prev.count = 1;
				keyOverlayComboRestart_ = false;
			}
			else if (modifierPrefix && prev.text.size() > text.size()
				&& prev.text.compare(0, text.size(), text) == 0)
			{
				// 2) 组键回到前缀（"Ctrl + C" → "Ctrl + "）：退回前缀形态，数量保留，
				//    等下面补全成完整组合时再 +1
				prev.text = text;
				keyOverlayComboRestart_ = true;
			}
			else if (prev.text.size() < text.size() && text.compare(0, prev.text.size(), prev.text) == 0)
			{
				// 3) 前缀补全（"Ctrl + " → "Ctrl + C"）：替换成完整组合
				prev.text = text;
				if (keyOverlayComboRestart_ && !wheel) ++prev.count;
				keyOverlayComboRestart_ = false;
			}
			else
			{
				// 4) 换成别的动作：新起一行
				pushRow(text, false);
				keyOverlayComboRestart_ = false;
			}
		}
	}
	keyOverlayTick_ = now;
	keyOverlayUntil_ = now + 1500;
	setTimer(1500, keyOverlayTimerId);   // 每来一个键就续期，停手 1.5s 后消失
	refresh();
}

void WinCap::showDoubleModifierGesture(const std::wstring& label)
{
	if (label.empty()) return;
	KeyOverlayRow row;
	row.plainKeys = true;
	row.tokens.push_back({ label, 2 });
	keyOverlayRows_.push_back(std::move(row));
	if (keyOverlayRows_.size() > 3) keyOverlayRows_.erase(keyOverlayRows_.begin());
	keyOverlayComboRestart_ = false;
	const ULONGLONG now = GetTickCount64();
	keyOverlayTick_ = now;
	keyOverlayUntil_ = now + 1500;
	setTimer(1500, keyOverlayTimerId);
	refresh();
}

void WinCap::onKeyOverlayTimer()
{
	killTimer(keyOverlayTimerId);
	keyOverlayUntil_ = 0;
	keyOverlayRows_.clear();
	keyOverlayComboRestart_ = false;
	refresh();
}

void WinCap::paintKeyOverlay(ID2D1DeviceContext* ctx)
{
	if (!ctx || keyOverlayRows_.empty() || GetTickCount64() > keyOverlayUntil_) return;
	auto* st = Setting::get();
	const int pos = st ? st->getKeyOverlayPos() : Setting::kKeyOverlayNone;
	if (pos == Setting::kKeyOverlayNone) return;

	// 按键提示是自绘浮层：窗口铺满所有显示器，自己那点 dpi 只代表其中一块屏，
	// 提示文字要按选区所在屏缩放，否则高 DPI 屏上字会偏小。
	float d = dpi;
	if (cutMask && cutMask->hasRect()) {
		const RECT scr{
			(LONG)std::lround((float)x + cutMask->maskRect.left),
			(LONG)std::lround((float)y + cutMask->maskRect.top),
			(LONG)std::lround((float)x + cutMask->maskRect.right),
			(LONG)std::lround((float)y + cutMask->maskRect.bottom)
		};
		d = DpiUtil::dpiForRect(scr);
	}

	const float fontH = 18.f * d;
	const float padX = 14.f * d, padY = 9.f * d;
	const float gap = 6.f * d;
	const float radius = 8.f * d;

	// 每个按键单独一个圆角框（分体式），同一行的多个框横向并排；
	// 整摞贴选区左侧、右侧或底部居中（视窗中心），没有选区时用屏幕（窗口）范围。
	float areaLeft = 20.f * d, areaRight = w - 20.f * d, areaBottom = h - 20.f * d;
	if (cutMask && cutMask->hasRect()) {
		areaLeft = cutMask->maskRect.left + 14.f * d;
		areaRight = cutMask->maskRect.right - 14.f * d;
		areaBottom = cutMask->maskRect.bottom - 14.f * d;
	}

	// 先量一遍所有气泡：按行从下往上排（最新的行在最下面），整摞底边对齐 areaBottom。
	// 普通字符键行里每个键都是一个独立气泡，横向并排；行内气泡高度取最大值，矮的垂直居中。
	struct Box {
		ComPtr<IDWriteTextLayout> layout;
		DWRITE_TEXT_METRICS m;
		float w{ 0.f };
		float h{ 0.f };
	};
	struct Row {
		std::vector<Box> boxes;
		float w{ 0.f };
		float h{ 0.f };
	};
	std::vector<Row> rows;
	rows.reserve(keyOverlayRows_.size());
	float totalH = 0.f;
	for (const auto& overlayRow : keyOverlayRows_) {
		Row row;
		for (const auto& token : overlayRow.tokens) {
			// 同一动作连续出现时带上次数（"鼠标左键 ×3"），让观众看清点了几下
			std::wstring shown = token.text;
			if (token.count > 1) shown += L" ×" + std::to_wstring(token.count);
			auto layout = Ling::D2D::makeTextLayout(shown, fontH);
			if (!layout) continue;
			DWRITE_TEXT_METRICS tm{};
			if (FAILED(layout->GetMetrics(&tm))) continue;
			if (tm.width <= 0.f || tm.height <= 0.f) continue;
			const float boxW = tm.width + padX * 2.f;
			const float boxH = tm.height + padY * 2.f;
			if (!row.boxes.empty()) row.w += gap;
			row.w += boxW;
			row.h = (std::max)(row.h, boxH);
			row.boxes.push_back({ layout, tm, boxW, boxH });
		}
		if (row.boxes.empty()) continue;
		if (!rows.empty()) totalH += gap;
		totalH += row.h;
		rows.push_back(std::move(row));
	}
	if (rows.empty()) return;

	float y = areaBottom - totalH;
	for (auto& row : rows) {
		float x = areaLeft;
		if (pos == Setting::kKeyOverlayRight) x = areaRight - row.w;
		else if (pos == Setting::kKeyOverlayCenter)
			x = (std::max)(areaLeft, (areaLeft + areaRight - row.w) * 0.5f);
		for (auto& box : row.boxes) {
			const float boxY = y + (row.h - box.h) * 0.5f;
			const D2D1_RECT_F rect{ x, boxY, x + box.w, boxY + box.h };
			ctx->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brushBg.Get());
			ctx->DrawTextLayout(D2D1::Point2F(rect.left + padX, rect.top + padY), box.layout.Get(), brushText.Get());
			x += box.w + gap;
		}
		y += row.h + gap;
	}
}

void WinCap::compositeCursor(std::vector<BYTE>& pixels, int w, int h, int originX, int originY)
{
    if (!cursorValid || cursorW <= 0 || cursorH <= 0) return;
    POINT local = cursorScreenPos;
    ScreenToClient(hwnd, &local);
    const int x0 = local.x - cursorHotspot.x - originX;
    const int y0 = local.y - cursorHotspot.y - originY;
    for (int y = 0; y < cursorH; ++y) {
        const int dy = y0 + y;
        if (dy < 0 || dy >= h) continue;
        for (int x = 0; x < cursorW; ++x) {
            const int dx = x0 + x;
            if (dx < 0 || dx >= w) continue;
            const BYTE* s = cursorPix.data() + ((size_t)y * cursorW + x) * 4;
            const BYTE a = s[3];
            if (a == 0) continue;
            BYTE* d = pixels.data() + ((size_t)dy * w + dx) * 4;
            if (a == 255) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255; continue; }
            const int inv = 255 - a;
            d[0] = (BYTE)((s[0] * a + d[0] * inv) / 255);
            d[1] = (BYTE)((s[1] * a + d[1] * inv) / 255);
            d[2] = (BYTE)((s[2] * a + d[2] * inv) / 255);
            d[3] = 255;
        }
    }
}

// --selftest 用：OCR 行合并 / 分段（#250 的「英译英、只翻两句、整段重排」根因）。
// 只走纯几何+文本逻辑，px 用全零图（没有图标圆点），不加载 OCR 引擎。
int RunOcrTextLayoutSelfTest(FILE* log)
{
	int fail = 0;
	auto check = [&](bool ok, const wchar_t* name) {
		if (!ok) ++fail;
		if (log) fwprintf(log, L"[%s] %s\n", ok ? L"PASS" : L"FAIL", name);
	};
	std::vector<BYTE> zero((size_t)960 * 107 * 4, 0);
	auto region = [](const wchar_t* text, float x, float y, float w, float h) {
		OcrRegion r;
		r.text = text; r.displayText = text;
		r.x = x; r.y = y; r.w = w; r.h = h;
		return r;
	};

	// 1) 放大后轻量/标准模型把同一行拆成基句 + 括号片段：间隔 0.34 行高，要能并回一行。
	{
		OcrResult in;
		in.ok = true;
		in.regions.push_back(region(L"1) Run using Pre-built Image", 8.f, 27.f, 427.f, 27.f));
		in.regions.push_back(region(L"(Recommended)", 443.6f, 27.f, 195.f, 25.f));
		const OcrResult out = ocrResultMergedToLines(in, zero, 960, 107);
		check(out.regions.size() == 1
			&& out.regions[0].text == L"1) Run using Pre-built Image (Recommended)"
			&& out.regions[0].para == 0,
			L"OCR合并：同行的括号碎片（0.34 行高间隙）并回一行，文字顺序正确");
	}
	// 2) 两栏/按钮之间的大间隔（50px）不能被误并。
	{
		OcrResult in;
		in.ok = true;
		in.regions.push_back(region(L"Left column label", 0.f, 4.f, 100.f, 14.f));
		in.regions.push_back(region(L"Right column label", 150.f, 4.f, 100.f, 14.f));
		const OcrResult out = ocrResultMergedToLines(in, zero, 960, 107);
		check(out.regions.size() == 2, L"OCR合并：间距 50px 的两栏文字保持两行，不并为一句");
	}

	OcrResult s;
	s.ok = true;
	s.regions.push_back(region(L"Please select an option:", 4.f, 0.f, 192.f, 15.f));
	s.regions.push_back(region(L"1) Run using Pre-built Image (Recommended)", 4.f, 15.f, 337.f, 14.f));
	s.regions.push_back(region(L"2) Build from Source and Run (For Developers)", 4.f, 29.f, 360.f, 14.f));
	s.regions.push_back(region(L"Enter choice [1-2]:", 4.f, 43.f, 153.f, 14.f));
	{
		const OcrResult out = ocrResultMergedToLines(s, zero, 960, 107);
		const bool four = out.regions.size() == 4;
		check(four, L"OCR分段：513×57 终端菜单 4 行在当前算法下仍是 4 行");
		if (four) {
			check(out.regions[0].para == 0 && out.regions[1].para == 1
				&& out.regions[2].para == 2 && out.regions[3].para == 3,
				L"OCR分段：句末冒号 + 1)/2) 编号条目 + 列表后的大写新行各自成段（不整块重排）");
		}
		else check(false, L"OCR分段：513×57 终端菜单行数不为 4（分段断言跳过）");
	}
	// 3) 正常英文软折行不能拆开：下一行小写续写应保持同一段。
	{
		OcrResult in;
		in.ok = true;
		in.regions.push_back(region(L"This is a long wrapped sentence that", 0.f, 0.f, 200.f, 14.f));
		in.regions.push_back(region(L"continues on the next line.", 0.f, 14.f, 180.f, 14.f));
		const OcrResult out = ocrResultMergedToLines(in, zero, 960, 107);
		check(out.regions.size() == 2 && out.regions[0].para == out.regions[1].para,
			L"OCR分段：普通正文的软折行（小写续行）仍并成同一段，不逐行碎译");
	}
	// 4) 编号列表的缩进续行（悬挂缩进）不能被当成新段。
	{
		OcrResult in;
		in.ok = true;
		in.regions.push_back(region(L"1) This is a numbered item that", 10.f, 0.f, 200.f, 14.f));
		in.regions.push_back(region(L"wraps onto the next line.", 24.f, 14.f, 180.f, 14.f));
		const OcrResult out = ocrResultMergedToLines(in, zero, 960, 107);
		check(out.regions.size() == 2 && out.regions[0].para == out.regions[1].para,
			L"OCR分段：编号条目的缩进续行仍属同一段，不把一句话拦腰切成两行");
	}
	// 5) 满行正文恰好在句号处折行：下一行同列续写仍是同一段，不能拆成两段
	//    （拆开后前一句会为了挤进单行被单独缩小，出现一行的字比其余正文小一截）。
	{
		OcrResult in;
		in.ok = true;
		in.regions.push_back(region(L"当译文比原文长时，如果仍然坚持把每一个词都塞进原来的行宽里。", 0.f, 0.f, 300.f, 16.f));
		in.regions.push_back(region(L"用户首先看到的是密密麻麻的小字，而不是清晰易读的信息。", 0.f, 16.f, 300.f, 16.f));
		const OcrResult out = ocrResultMergedToLines(in, zero, 960, 107);
		check(out.regions.size() == 2 && out.regions[0].para == out.regions[1].para,
			L"OCR分段：满行正文在句号处折行仍属同一段（不会拆出单独缩小的第一行）");
	}
	// 6) 上一行是没铺满的短句、下一行回到同列：仍是新段（保留终端菜单/短句的行分段）。
	{
		OcrResult in;
		in.ok = true;
		in.regions.push_back(region(L"请选择一项。", 0.f, 0.f, 100.f, 16.f));
		in.regions.push_back(region(L"这是一段从同一列开始的新内容。", 0.f, 16.f, 300.f, 16.f));
		const OcrResult out = ocrResultMergedToLines(in, zero, 960, 107);
		check(out.regions.size() == 2 && out.regions[0].para != out.regions[1].para,
			L"OCR分段：短句收尾后同列起头的新行仍各自成段");
	}
	return fail;
}
