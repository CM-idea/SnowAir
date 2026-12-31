#include "pch.h"
#include "../Win/WinCap.h"
#include "../Lang.h"
#include "../Setting.h"
#include "../Util.h"
#include "../Tip.h"
#include "../Ocr/OcrInk.h"
#include "ToolOcr.h"
#include "ToolOcrCompare.h"
#include "IconCodes.h"
#include "ToolbarTheme.h"
#include "DpiUtil.h"
#include <timeapi.h>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <d2d1helper.h>
#include <dwrite.h>
#pragma comment(lib, "winmm.lib")

namespace {


	// 去掉段首圆点（• · ● …）及其后的空白：翻译前后都自己管圆点，左右才齐
	void stripLeadingBullet(std::wstring& t)
	{
		size_t k = 0;
		while (k < t.size() && (t[k] == L' ' || t[k] == L'\t')) ++k;
		if (k >= t.size()) return;
		switch (t[k]) {
		case L'•': case L'·': case L'●': case L'○': case L'▪': case L'◦':
		case L'※': case L'◆': case L'◇': case L'■': case L'□':
			t.erase(0, k + 1);
			while (!t.empty() && (t.front() == L' ' || t.front() == L'\t')) t.erase(0, 1);
			break;
		default:
			break;
		}
	}

	// 取出段首圆点字符（没有就返回 0）：文本重排时统计哪种圆点用得最多
	wchar_t leadingBulletChar(const std::wstring& t)
	{
		size_t k = 0;
		while (k < t.size() && (t[k] == L' ' || t[k] == L'\t')) ++k;
		if (k >= t.size()) return 0;
		switch (t[k]) {
		case L'•': case L'·': case L'●': case L'○': case L'▪': case L'◦':
		case L'※': case L'◆': case L'◇': case L'■': case L'□':
			return t[k];
		default:
			return 0;
		}
	}

	// Microsoft YaHei 的西文墨迹高 / 字号实测约 0.85，用它把字号和实际占高互相换算。
	constexpr float kYaheiInkRatio = 0.8f;
	// 收框时文字纵向允许占到的框高比例。识别框本身就是贴着文字的，取 1.0 才等于"还原原来的大小"，
	// 留白（如 0.9）会把紧框的字又压小一圈。
	constexpr float kBoxHeightFill = 1.0f;
	// 墨迹高 → 字号 的换算系数（见 kYaheiInkRatio）。
	constexpr float kInkToFont = 1.f / kYaheiInkRatio;
	// 方块字在 Microsoft YaHei 下实测墨迹高 / 字号 ≈ 0.96，并不占满整个 em。
	// 之前按 1.0 换算会把字号算小，中文重绘明显比原文小一圈。
	constexpr float kCjkInkRatio = 0.96f;
	// 识别框本身贴着文字，留 2% 余量防止贴边行被面板裁掉。
	constexpr float kCjkVFill = 0.98f;
	constexpr float kPi = 3.14159265358979323846f;

	// 是否含"方块字"（汉字/假名/谚文/全角标点）——决定用哪个墨迹比
	bool hasWideGlyph(const std::wstring& s)
	{
		for (wchar_t c : s) {
			if ((c >= 0x3000 && c <= 0x303F) || (c >= 0x3040 && c <= 0x30FF)
				|| (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF)
				|| (c >= 0xFF00 && c <= 0xFFEF)) return true;
		}
		return false;
	}

	// 叠加用文字块：把文字**按真实排版尺寸**等比缩放并居中到识别框。
	// TextBox 没有字间距接口，用横向缩放代替（效果等同把单行文字左右拉满）。
	// 注意：缩放只改视觉，控件自身的命中矩形还是未缩放的位置 —— 这会让"点到的位置"和
	// 眼睛看到的文字对不上。所以缩放后把节点几何一并改写成**视觉矩形**，命中测试才落在
	// 真正看得见的文字上；ToolOcr 的跨行选区也直接读这个矩形做坐标映射。
	struct OcrText : Ling::TextBox
	{
	// 类型掩码：/GR- 下没有 RTTI，类型分派靠这个位（供 castAs<> 用）。
	public:
	static constexpr uint64_t kTag = 1ull << 9;
	virtual uint64_t typeMask() const override { return kTag | Ling::TextBox::kTag; }
		explicit OcrText(Ling::WinBase* win) : Ling::TextBox(win) {}
		float fitW{ 0.f };   // 识别框宽（物理像素）
		float fitH{ 0.f };   // 识别框高（物理像素）
		float boxL{ 0.f };   // 识别框左上角 X（父视觉坐标，物理像素）
		float boxT{ 0.f };   // 识别框左上角 Y
		float inkH{ 0.f };   // 当前字号下的字形高度（物理像素；竖排时是整列墨迹高）
		float vFill{ 1.f };  // 纵向允许占到的框高比例（CJK 留余量，防上下两行叠字）
		float scale_{ 1.f }; // 本次布局的视觉缩放比（命中测试用）
		// 译文行：宽度必须压在识别行内（最多 1~2px 抗锯齿余量），不能为了不缩字号
		// 横向溢出到旁边的图形/图标上。OCR 原位覆盖仍保留原来的 20% 容忍。
		bool strictWidth{ false };
		int align{ 0 };      // 原文对齐：0=居左 1=居中 2=居右（译文比原文短时才有区别）
		// 竖排：控件里的文本是"每字一行"（用换行符堆叠），logical 才是真正要复制/选区的串。
		bool vertical{ false };
		std::wstring logical;
		// 贴图透明文本层：文字不可见，只有选区高亮可见。这里不按墨迹缩放，
		// 而是让排版框（字号 / 行距）正好铺满识别框 —— 选区矩形 = 识别框，
		// 不再被"先按框定字号、再缩到墨迹高"这一步二次缩小。
		bool exactBox{ false };
		// 上一次下发的选区范围：拖选时几十行里通常只有一两行在变，
		// 没变就不要重复 setSelectionRange（每调一次都会重建布局、触发重绘）。
		int lastSelA{ -1 }, lastSelB{ -1 };
		// 斜排原位覆盖：文字框绕识别框中心旋转回原文角度（度，屏幕坐标顺时针为正）。
		// 斜排文字用包围盒排版会"拉平"，只有连同背景块一起旋转才能贴住原文。
		bool rotated{ false };
		float rotDeg{ 0.f };
		float rotCx{ 0.f };   // 识别框中心 X（父视觉坐标，物理像素）
		float rotCy{ 0.f };   // 识别框中心 Y
	protected:
		// layout() 里把节点几何改成了视觉矩形，命中测试要按同一比例换算回布局坐标
		float hitTestScale() const override { return scale_; }
		void layout() override
		{
			Ling::TextBox::layout();
			// 贴图透明层：节点几何就是识别框，字号按框宽标定、行距按框高标定，
			// 选区 HitTestTextRange 的线框因而正好等于识别框；不再做二次缩放。
			if (exactBox) return;
			if (fitW <= 0.f || fitH <= 0.f || !(inkH > 0.f) || !std::isfinite(inkH)
				|| w <= 0.f || h <= 0.f) return;
			// 字号已经在建框时按识别框适配过（见 rebuildEditors 里的 measureTextSize）；
			// 这里只做最后兜底，并且**只缩不放**：放大等于把文字画布整体拉伸，边缘会发虚。
			// 竖排是"每字一行"的多行文本，行距由排版决定、不能再用 inkH 估算，直接按整列自然高度缩放。
			const float widthScale = strictWidth
				? std::min(1.f, fitW / w)
				// OCR 原位覆盖：允许 20% 以内的横向溢出，不为了几像素再缩一次
				: (w > fitW * 1.20f ? fitW / w : 1.f);
			const float s = vertical
				? std::min(std::min(fitW / w, fitH * 0.98f / h), 1.f)
				: std::min(std::min(widthScale, fitH * vFill / inkH), 1.f);
			scale_ = s;
			const float d = (win && win->dpi > 0.f) ? win->dpi : 1.f;
			auto snap = [d](float v) { return std::round(v * d) / d; };
			if (rotated) {
				// 斜排：文字整体绕识别框中心旋转。先按未旋转坐标系把文字缩放到
				// 「基线长 × 行厚」，再以识别框中心为锚摆放，最后让视觉层绕自身中心
				// 旋转到原文角度 —— 文字基线与原文字平行、字身盖住原字形。
				const float rad = rotDeg * kPi / 180.f;
				const float cosR = std::cos(rad), sinR = std::sin(rad);
				const float visW = w * s;
				// 对齐位移要沿**基线方向**走：只挪 X 的话，倾斜时文字会被推向基线的
				// 一侧（居中/居右、或文字比框短时明显），在原位覆盖里就看不齐。
				float along = -1.f;                                  // 居左
				if (align == 1) along = 0.f;                          // 居中
				else if (align == 2) along = 1.f;                     // 居右
				const float t = along * (fitW - visW) * 0.5f;
				const float cx = rotCx + t * cosR, cy = rotCy + t * sinR;
				const float ox = snap(cx - w * 0.5f);
				const float oy = snap(cy - h * 0.5f);
				visual.CenterPoint({ w * 0.5f, h * 0.5f, 0.f });
				visual.Scale({ s, s, 1.f });
				visual.RotationAngleInDegrees(rotDeg);
				visual.Offset({ ox, oy, 0.f });
				// 命中/选区映射按旋转后的轴对齐包围盒回写（节点几何是屏幕坐标）。
				const float ca = std::fabs(cosR), sa = std::fabs(sinR);
				const float ex = visW * 0.5f * ca + h * s * 0.5f * sa;
				const float ey = visW * 0.5f * sa + h * s * 0.5f * ca;
				x = cx - ex;
				y = cy - ey;
				w = ex * 2.f;
				h = ey * 2.f;
				return;
			}
			// 水平按原文对齐摆放：译文比原文短、装不满框时，居左/居中/居右的差别才看得出来。
			// 居左 = 和原文一样从同一列起排；居中/居右照原样还原。
			const float visW = w * s;
			float visX = boxL;                                     // 居左
			if (align == 1) visX = boxL + (fitW - visW) * 0.5f;     // 居中
			else if (align == 2) visX = boxL + (fitW - visW);       // 居右
			// 位置对齐到物理像素：合成层按小数坐标摆放时会把文字画布重采样一遍，边缘也会发虚。
			// ox 是"未缩放节点"的偏移：缩放绕节点自身中心，故视觉左边缘 = ox + (w - visW)/2
			const float ox = snap(visX - (w - visW) * 0.5f);
			// 纵向仍居中：文字块的墨迹落在识别框中间，和原文的墨迹位置对齐。
			const float oy = snap(boxT + (fitH - h) * 0.5f);
			visual.CenterPoint({ w * 0.5f, h * 0.5f, 0.f });
			visual.Scale({ s, s, 1.f });
			visual.Offset({ ox, oy, 0.f });
			// 以中心为锚缩放后的可见矩形，回写成节点几何（命中测试/选区映射都用它）。
			x = ox + w * 0.5f - w * s * 0.5f;
			y = oy + h * 0.5f - h * s * 0.5f;
			w = w * s;
			h = h * s;
		}
	};

	// 只在范围真变了才下发选区：拖选一次会遍历全部行，绝大多数行范围没变，
	// 每行都 setSelectionRange 会重建布局 + InvalidateRect，鼠标就发滞。
	void setEditorSelection(Ling::TextBox* e, int a, int b)
	{
		if (!e) return;
		auto* ot = castAs<OcrText>(e);
		if (!ot) { e->setSelectionRange(a, b); return; }
		if (ot->lastSelA == a && ot->lastSelB == b) return;
		ot->lastSelA = a;
		ot->lastSelB = b;
		e->setSelectionRange(a, b);
	}

	// 斜排整段译文：固定尺寸、按宽度折行，整体绕段落块中心旋转。
	// 与 OcrText 的逐行旋转不同，这里不缩放文字 —— 字号在外部按整块大小算好，
	// 同一段里每一行都同一个字号（逐行各自缩放正是"同页字大小不一"的来源）。
	struct OcrBlockText : Ling::TextBox
	{
		explicit OcrBlockText(Ling::WinBase* win) : Ling::TextBox(win) {}
		float blockDeg{ 0.f };
	protected:
		void layout() override
		{
			Ling::TextBox::layout();
			if (w <= 0.f || h <= 0.f) return;
			// Node::layout 已按当前节点位置设好 visual.Offset/Size；这里只加绕自身中心的
			// 旋转，**不再改写 Offset** —— 否则滚轮滚动（改节点 Top）会被固定中心覆盖。
			visual.CenterPoint({ w * 0.5f, h * 0.5f, 0.f });
			visual.RotationAngleInDegrees(blockDeg);
			// 命中/选区用旋转后的轴对齐包围盒（x/y 此时已是屏幕坐标）。
			const float cx = x + w * 0.5f, cy = y + h * 0.5f;
			const float rad = blockDeg * kPi / 180.f;
			const float ca = std::fabs(std::cos(rad)), sa = std::fabs(std::sin(rad));
			const float ex = w * 0.5f * ca + h * 0.5f * sa;
			const float ey = w * 0.5f * sa + h * 0.5f * ca;
			x = cx - ex;
			y = cy - ey;
			w = ex * 2.f;
			h = ey * 2.f;
		}
	};

	// 斜排识别框在面板上的几何（物理像素）：中心、基线长度、行厚与旋转角。
	// 斜排框的要素都在四点里，包围盒（x/y/w/h）只用于取色和命中。
	struct RotatedRegion {
		bool valid{ false };
		float cx{ 0.f }, cy{ 0.f };
		float len{ 0.f }, thick{ 0.f };
		float deg{ 0.f };
	};
	RotatedRegion rotatedRegionGeometry(const OcrRegion& reg, float scaleX, float scaleY)
	{
		RotatedRegion g;
		if (!reg.rotated) return g;
		float px[4], py[4];
		for (int k = 0; k < 4; ++k) {
			px[k] = reg.quadX[k] * scaleX;
			py[k] = reg.quadY[k] * scaleY;
		}
		g.cx = (px[0] + px[1] + px[2] + px[3]) * 0.25f;
		g.cy = (py[0] + py[1] + py[2] + py[3]) * 0.25f;
		const float dx = (px[1] - px[0]) + (px[2] - px[3]);
		const float dy = (py[1] - py[0]) + (py[2] - py[3]);
		g.deg = std::atan2(dy, dx) * (180.f / kPi);
		g.len = 0.5f * (std::hypot(px[1] - px[0], py[1] - py[0])
			+ std::hypot(px[2] - px[3], py[2] - py[3]));
		g.thick = 0.5f * (std::hypot(px[3] - px[0], py[3] - py[0])
			+ std::hypot(px[2] - px[1], py[2] - py[1]));
		// 角度太接近 0 说明实际是横排（引擎抖出来的假斜排），超过 60° 多半是竖排/误检
		g.valid = g.len > 1.f && g.thick > 1.f
			&& std::fabs(g.deg) > 1.f && std::fabs(g.deg) < 60.f;
		return g;
	}

	// 斜排段落块：把同一段里各行的四点并到同一个旋转坐标系，得到整块的
	// 基线长 / 法线方向长度 / 中心 / 角度。翻译整段折行时用它当排版框
	// （逐行槽位做不到折行，长译文只能缩到很小或截断）。
	struct RotatedBlock {
		bool valid{ false };
		float deg{ 0.f };
		float cx{ 0.f }, cy{ 0.f };   // 块中心（面板物理像素）
		float w{ 0.f }, h{ 0.f };     // 局部坐标系里的宽 / 高
		float u0{ 0.f }, v0{ 0.f };   // 局部左上角
		float thick{ 0.f };           // 段内平均行厚
	};
	RotatedBlock rotatedParagraphGeometry(const std::vector<OcrRegion>& regions,
		size_t begin, size_t end, float scaleX, float scaleY)
	{
		RotatedBlock b;
		if (begin >= end) return b;
		const RotatedRegion first = rotatedRegionGeometry(regions[begin], scaleX, scaleY);
		if (!first.valid) return b;
		const float rad = first.deg * kPi / 180.f;
		const float cs = std::cos(rad), sn = std::sin(rad);
		float minU = 1e9f, maxU = -1e9f, minV = 1e9f, maxV = -1e9f;
		float thickSum = 0.f;
		for (size_t k = begin; k < end; ++k) {
			const RotatedRegion g = rotatedRegionGeometry(regions[k], scaleX, scaleY);
			if (!g.valid) return b;
			for (int c = 0; c < 4; ++c) {
				const float x = regions[k].quadX[c] * scaleX;
				const float y = regions[k].quadY[c] * scaleY;
				const float u = x * cs + y * sn;
				const float v = -x * sn + y * cs;
				minU = std::min(minU, u); maxU = std::max(maxU, u);
				minV = std::min(minV, v); maxV = std::max(maxV, v);
			}
			thickSum += g.thick;
		}
		const float uC = (minU + maxU) * 0.5f;
		const float vC = (minV + maxV) * 0.5f;
		b.deg = first.deg;
		b.cx = uC * cs - vC * sn;
		b.cy = uC * sn + vC * cs;
		b.w = maxU - minU;
		b.h = maxV - minV;
		b.u0 = minU;
		b.v0 = minV;
		b.thick = thickSum / (float)(end - begin);
		b.valid = b.w > 1.f && b.h > 1.f && b.thick > 1.f;
		return b;
	}

	// 量一段文本按指定宽度折行后的总高度，设备像素。
	// 折行方式必须与 Ling::TextBox 一致（EMERGENCY_BREAK：超长无空格串也按宽度断开）；
	// 用 WRAP 会把长 URL 当成一行，量出来的高度偏小、最后一行被裁。
	float measureTextHeight(const std::wstring& s, float fontSizeLogical, float maxWidthLogical, float dpi,
		bool bold = false, const wchar_t* family = nullptr)
	{
		auto* d2d = Ling::D2D::get();
		if (!d2d || !d2d->dwriteFactory || s.empty() || maxWidthLogical <= 0.f) return 0.f;
		auto fmt = family ? d2d->getTextFormat(family) : d2d->getTextFormat(L"");
		if (!fmt) return 0.f;
		Microsoft::WRL::ComPtr<IDWriteTextLayout> tl;
		if (FAILED(d2d->dwriteFactory->CreateTextLayout(s.c_str(), (UINT32)s.size(),
			fmt, maxWidthLogical * dpi, FLT_MAX, tl.GetAddressOf())) || !tl)
			return 0.f;
		tl->SetFontSize(fontSizeLogical * dpi, { 0, INT_MAX });
		tl->SetFontWeight(bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL, { 0, INT_MAX });
		tl->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
		DWRITE_TEXT_METRICS m{};
		if (FAILED(tl->GetMetrics(&m))) return 0.f;
		return m.height;
	}

	// 不折行时文字的自然宽高（设备像素）：OCR 叠加层用它在建框前算字号，让文字按**字号**
	// 缩放到识别框，而不是绘完再拉伸位图（拉伸会糊，重排字号不会）。
	bool measureTextSize(const std::wstring& s, float fontSizeLogical, float dpi, bool bold,
		float& outW, float& outH, const wchar_t* family = nullptr)
	{
		auto* d2d = Ling::D2D::get();
		if (!d2d || !d2d->dwriteFactory || s.empty()) return false;
		auto fmt = family ? d2d->getTextFormat(family) : d2d->getTextFormat(L"");
		if (!fmt) return false;
		Microsoft::WRL::ComPtr<IDWriteTextLayout> tl;
		if (FAILED(d2d->dwriteFactory->CreateTextLayout(s.c_str(), (UINT32)s.size(),
			fmt, FLT_MAX, FLT_MAX, tl.GetAddressOf())) || !tl)
			return false;
		tl->SetFontSize(fontSizeLogical * dpi, { 0, INT_MAX });
		tl->SetFontWeight(bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL, { 0, INT_MAX });
		tl->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
		DWRITE_TEXT_METRICS m{};
		if (FAILED(tl->GetMetrics(&m))) return false;
		outW = m.widthIncludingTrailingWhitespace;
		outH = m.height;
		return outW > 0.f && outH > 0.f;
	}

	// 字形实际墨迹包围盒：和按行高/墨迹比估算不同，这里直接量出每个 glyph 的轮廓边界，
	// 中英文、粗体、混排都按同一把尺子算字号与落点。
	class InkBoundsRenderer final : public IDWriteTextRenderer
	{
	public:
		explicit InkBoundsRenderer(ID2D1Factory1* factory) : factory_(factory) {}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
		{
			if (!ppv) return E_POINTER;
			if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteTextRenderer)) {
				*ppv = this;
				AddRef();
				return S_OK;
			}
			*ppv = nullptr;
			return E_NOINTERFACE;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); }
		ULONG STDMETHODCALLTYPE Release() override
		{
			const ULONG n = InterlockedDecrement(&ref_);
			if (n == 0) delete this;
			return n;
		}

		HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* disabled) override
		{
			if (!disabled) return E_POINTER;
			*disabled = TRUE;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* transform) override
		{
			if (!transform) return E_POINTER;
			*transform = DWRITE_MATRIX{ 1.f, 0.f, 0.f, 1.f, 0.f, 0.f };
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* pixelsPerDip) override
		{
			if (!pixelsPerDip) return E_POINTER;
			*pixelsPerDip = 1.f;
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT baselineX, FLOAT baselineY,
			DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN* run,
			const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown*) override
		{
			if (!run || !run->fontFace || run->glyphCount == 0 || !factory_) return S_OK;
			Microsoft::WRL::ComPtr<ID2D1PathGeometry> path;
			if (FAILED(factory_->CreatePathGeometry(path.GetAddressOf())) || !path) return S_OK;
			Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
			if (FAILED(path->Open(sink.GetAddressOf())) || !sink) return S_OK;
			run->fontFace->GetGlyphRunOutline(run->fontEmSize, run->glyphIndices,
				run->glyphAdvances, run->glyphOffsets, run->glyphCount, run->isSideways,
				run->bidiLevel % 2 != 0, sink.Get());
			sink->Close();
			D2D1_RECT_F box{};
			if (FAILED(path->GetBounds(nullptr, &box))) return S_OK;
			// 空白（行尾空格）的 glyph run 没有轮廓：空几何的 GetBounds 会给出
			// FLT_MAX 级别的倒置矩形。直接并进 bounds_ 会把墨迹高污染成 FLT_MAX，
			// 下游 OcrText 的 fitH/inkH 缩放比因此变成 0 —— 整行译文（长句按行宽切分后
			// 常以空格收尾）就被缩成看不见。空/非有限的包围盒一律跳过。
			if (!std::isfinite(box.left) || !std::isfinite(box.top)
				|| !std::isfinite(box.right) || !std::isfinite(box.bottom)
				|| box.right <= box.left || box.bottom <= box.top)
				return S_OK;
			box.left += baselineX;
			box.right += baselineX;
			box.top += baselineY;
			box.bottom += baselineY;
			if (!has_) {
				bounds_ = box;
				has_ = true;
			}
			else {
				bounds_.left = std::min(bounds_.left, box.left);
				bounds_.top = std::min(bounds_.top, box.top);
				bounds_.right = std::max(bounds_.right, box.right);
				bounds_.bottom = std::max(bounds_.bottom, box.bottom);
			}
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT,
			const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT,
			const DWRITE_STRIKETHROUGH*, IUnknown*) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT,
			IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }

		bool valid() const { return has_; }
		D2D1_RECT_F bounds() const { return bounds_; }

	private:
		LONG ref_{ 1 };
		ID2D1Factory1* factory_{ nullptr };
		bool has_{ false };
		D2D1_RECT_F bounds_{};
	};

	bool measureTextInk(const std::wstring& s, float fontSizeLogical, float dpi, bool bold,
		float& left, float& top, float& width, float& height, const wchar_t* family = nullptr)
	{
		auto* d2d = Ling::D2D::get();
		if (!d2d || !d2d->dwriteFactory || !d2d->d2dFactory || s.empty()) return false;
		auto fmt = family ? d2d->getTextFormat(family) : d2d->getTextFormat(L"");
		if (!fmt) return false;
		Microsoft::WRL::ComPtr<IDWriteTextLayout> tl;
		if (FAILED(d2d->dwriteFactory->CreateTextLayout(s.c_str(), (UINT32)s.size(),
			fmt, FLT_MAX, FLT_MAX, tl.GetAddressOf())) || !tl)
			return false;
		tl->SetFontSize(fontSizeLogical * dpi, { 0, INT_MAX });
		tl->SetFontWeight(bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL, { 0, INT_MAX });
		tl->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
		InkBoundsRenderer renderer(d2d->d2dFactory.Get());
		if (FAILED(tl->Draw(nullptr, &renderer, 0.f, 0.f)) || !renderer.valid()) return false;
		const D2D1_RECT_F b = renderer.bounds();
		left = b.left;
		top = b.top;
		width = b.right - b.left;
		height = b.bottom - b.top;
		return width > 0.f && height > 0.f && std::isfinite(width) && std::isfinite(height);
	}

	// 字号探测使用 32 px 测量字形轮廓，大字号可降低 hinting 与取整影响；
	// 随后按目标文字自身的墨迹高反推实际字号。
	constexpr float kOcrFontProbe = 32.f;
	struct TranslationFontFit {
		float fontSize{ 0.f };
		float probeInkW{ 0.f };
	};
	TranslationFontFit fitTranslationFontToInk(const std::wstring& text, float desiredInkPx,
		float dpi, bool bold, const wchar_t* family)
	{
		TranslationFontFit fit;
		if (text.empty() || desiredInkPx <= 0.f || dpi <= 0.f) return fit;
		float l = 0.f, t = 0.f, w = 0.f, h = 0.f;
		if (!measureTextInk(text, kOcrFontProbe, dpi, bold, l, t, w, h, family)
			|| w <= 0.f || h <= 0.f)
			return fit;
		fit.fontSize = std::clamp(kOcrFontProbe * desiredInkPx / h, 7.f / dpi, 300.f / dpi);
		fit.probeInkW = w;
		return fit;
	}


	// 比较"是不是同一句话"用的规范化：空白和大小写差异不算改写（换行、全半角空格、
	// 引擎把句首改成大写都属于这类抖动）。
	std::wstring comparableText(const std::wstring& s)
	{
		std::wstring out;
		out.reserve(s.size());
		for (wchar_t c : s) {
			if (iswspace(c)) continue;
			out.push_back((wchar_t)towlower(c));
		}
		return out;
	}

	// 逐通道中位数
	int medianOf(std::vector<int>& v)
	{
		const size_t mid = v.size() / 2;
		std::nth_element(v.begin(), v.begin() + mid, v.end());
		return v[mid];
	}

	// 单个识别框的背景色：只采「贴着框边的几圈」像素，再逐通道取中位数。
	// 框内是「文字 + 背景」混在一起，取平均会随文字覆盖率变化（纯色背景也会一块深一块浅）；
	// 边缘一圈基本是纯背景，中位数又对少数属于文字的像素天然免疫。
	bool regionBg(const std::vector<BYTE>& px, int W, int H,
		float fx, float fy, float fw, float fh, int& outR, int& outG, int& outB)
	{
		const int left = std::max(0, (int)std::floor(fx));
		const int top = std::max(0, (int)std::floor(fy));
		const int right = std::min(W, (int)std::ceil(fx + fw));
		const int bottom = std::min(H, (int)std::ceil(fy + fh));
		if (right - left < 1 || bottom - top < 1) return false;
		const int band = std::max(1, std::min(2, (bottom - top) / 4));
		std::vector<int> rs, gs, bs;
		auto push = [&](int x, int y) {
			if (x < 0 || y < 0 || x >= W || y >= H) return;
			const BYTE* p = px.data() + ((size_t)y * W + x) * 4;   // BGRA
			if (p[3] < 32) return;
			rs.push_back(p[2]); gs.push_back(p[1]); bs.push_back(p[0]);
		};
		for (int b = 0; b < band; ++b) {
			const int yT = top + b, yB = bottom - 1 - b;
			for (int x = left; x < right; ++x) { push(x, yT); push(x, yB); }
			const int xL = left + b, xR = right - 1 - b;
			for (int y = top; y < bottom; ++y) { push(xL, y); push(xR, y); }
		}
		if (rs.size() < 2) return false;
		int r = medianOf(rs), g = medianOf(gs), b = medianOf(bs);
		// 外圈不一定全是底色：贴着截图下边缘的行会把窗口边框/高亮线裹进外圈，或小图放大后
		// 上下边距被挤到只剩一行、正好压在字形的抗锯齿上。此时外圈中位数会变成「别的颜色」，
		// 重绘底色和墨迹高都跟着错。外圈不够统一时退回「整个框内像素的中位数」——
		// 文字笔画只占框面积的一小部分，底色仍是多数。
		size_t close = 0;
		for (size_t k = 0; k < rs.size(); ++k) {
			if (std::abs(rs[k] - r) + std::abs(gs[k] - g) + std::abs(bs[k] - b) <= 60)
				++close;
		}
		if (close * 2 < rs.size()) {
			rs.clear(); gs.clear(); bs.clear();
			const int area = (right - left) * (bottom - top);
			const int step = std::max(1, (int)std::sqrt((double)area / 4096.0));
			for (int y = top; y < bottom; y += step)
				for (int x = left; x < right; x += step) push(x, y);
			if (rs.size() < 2) return false;
			r = medianOf(rs); g = medianOf(gs); b = medianOf(bs);
		}
		outR = r; outG = g; outB = b;
		return true;
	}

	// 点是否落在识别框的四点四边形内（斜排取色/分段共用）
	bool pointInQuad(const OcrRegion& r, float x, float y)
	{
		bool inside = false;
		for (int k = 0, j = 3; k < 4; j = k++) {
			const float xk = r.quadX[k], yk = r.quadY[k];
			const float xj = r.quadX[j], yj = r.quadY[j];
			if (((yk > y) != (yj > y))
				&& (x < (xj - xk) * (y - yk) / (yj - yk) + xk))
				inside = !inside;
		}
		return inside;
	}

	// 从原图像素里取这段文字的"主色"：以框外圈中位色为底，取与底色差得最远的那批像素
	// 的中位色。紫标题、蓝链接、深色正文都能跟着原文走；取不到/对比度不够时返回 false，
	// 调用方继续用按底色亮度反相的默认色。
	bool sampleTextColor(const std::vector<BYTE>& px, int W, int H,
		const OcrRegion& r, uint32_t& out)
	{
		if (px.empty() || W <= 0 || H <= 0 || (size_t)W * (size_t)H * 4 > px.size()) return false;
		int br = 0, bg = 0, bb = 0;
		if (!regionBg(px, W, H, r.x, r.y, r.w, r.h, br, bg, bb)) return false;
		const int left = std::clamp((int)std::floor(r.x), 0, W - 1);
		const int top = std::clamp((int)std::floor(r.y), 0, H - 1);
		const int right = std::clamp((int)std::ceil(r.x + r.w), left + 1, W);
		const int bottom = std::clamp((int)std::ceil(r.y + r.h), top + 1, H);
		struct Pix { int d; BYTE r, g, b; };
		std::vector<Pix> cand;
		int maxD = 0;
		for (int y = top; y < bottom; ++y) {
			const BYTE* row = px.data() + (size_t)y * W * 4;
			for (int x = left; x < right; ++x) {
				if (r.rotated && !pointInQuad(r, (float)x + 0.5f, (float)y + 0.5f)) continue;
				const BYTE* p = row + (size_t)x * 4;
				if (p[3] < 32) continue;
				const int d = std::abs((int)p[2] - br) + std::abs((int)p[1] - bg) + std::abs((int)p[0] - bb);
				if (d > maxD) maxD = d;
				if (d >= 60) cand.push_back({ d, p[2], p[1], p[0] });
			}
		}
		if (maxD < 60 || cand.size() < 8) return false;
		// 只看"字形核心"（距离达到最大差的 40%），不要只取最亮的一小撮：
		// 蓝链接最亮的是抗锯齿边缘（偏白、低饱和），只取 75% 以上会把整行蓝链采成白色；
		// 反过来，白字边缘的 ClearType 彩边又不能当成字色。这里先统计核心像素里
		// 彩色像素占多少：绝大多数是彩色 → 按彩色字处理；否则一律按明暗取近白/近黑。
		const int thr = std::max(60, (int)(maxD * 0.40f));
		std::vector<int> cr, cg, cb;
		int core = 0, chrom = 0;
		for (const auto& c : cand) {
			if (c.d < thr) continue;
			++core;
			const int mx = (std::max)({ (int)c.r, (int)c.g, (int)c.b });
			const int mn = (std::min)({ (int)c.r, (int)c.g, (int)c.b });
			if (mx <= 0 || mx - mn < 40 || (float)(mx - mn) / (float)mx < 0.30f) continue;
			++chrom;
			cr.push_back(c.r); cg.push_back(c.g); cb.push_back(c.b);
		}
		if (core < 6) return false;
		if (chrom >= 8 && chrom * 100 >= core * 80) {
			const int mr = medianOf(cr), mg = medianOf(cg), mb = medianOf(cb);
			const int mx = (std::max)({ mr, mg, mb }), mn = (std::min)({ mr, mg, mb });
			// 白字的 ClearType 彩边饱和度只有 0.3 左右（蓝灰），成片出现时也会被算成
			// "彩色核心"。真正的蓝链接/彩色标题饱和度一般在 0.55 以上，用饱和度再挡一道。
			if (mx > 0 && (float)(mx - mn) / (float)mx >= 0.50f) {
				out = ((uint32_t)mr << 24) | ((uint32_t)mg << 16) | ((uint32_t)mb << 8) | 0xFFu;
				return true;
			}
		}
		// 中性字（白/灰/黑）：不保留 ClearType 彩边，直接按底色亮度取近白/近黑。
		const int bgLum = (br * 299 + bg * 587 + bb * 114) / 1000;
		out = (bgLum > 150) ? 0x14181CFF : 0xF8FBFBFF;
		return true;
	}

	// 一段彩色文字的范围（相对整行宽度的 0~1）：用于"黑正文 + 蓝链接"这种一行里
	// 多色的情况。OCR 层按源文字下标着色，翻译层按相同相对位置近似映射到译文。
	struct TextColorRun {
		float a{ 0.f }, b{ 1.f };
		uint32_t color{ 0 };
	};

	// 把"行内相对 x（0~1）"映射到文字下标。不能直接用 a*字符数：
	// 中文字宽约等于 1em，西文只有 0.55em，"简体中文|English"会从 E 后面才开始着色。
	int colorIndexAt(const std::wstring& text, float frac)
	{
		if (text.empty()) return 0;
		auto charW = [](wchar_t c) -> float {
			if ((c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF)
				|| (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFF00 && c <= 0xFFEF)) return 1.f;
			if (c == L' ' || c == L'\t') return 0.30f;
			if (c == L'.' || c == L',' || c == L':' || c == L';' || c == L'|' || c == L'/'
				|| c == L'\\' || c == L'-' || c == L'_' || c == L'(' || c == L')'
				|| c == L'[' || c == L']') return 0.35f;
			return 0.55f;
		};
		float total = 0.f;
		for (wchar_t c : text) total += charW(c);
		if (total <= 0.f) return 0;
		float cum = 0.f, best = 1e9f;
		int bestK = 0;
		for (int k = 0; k <= (int)text.size(); ++k) {
			const float d = std::fabs(cum / total - frac);
			if (d < best) { best = d; bestK = k; }
			if (k < (int)text.size()) cum += charW(text[k]);
		}
		return bestK;
	}
	bool sampleColorRuns(const std::vector<BYTE>& px, int W, int H,
		const OcrRegion& r, uint32_t baseColor, std::vector<TextColorRun>& out)
	{
		out.clear();
		if (px.empty() || W <= 0 || H <= 0 || r.text.size() < 2) return false;
		// 整行本身就是彩色（紫标题/纯蓝链接）：不需要再拆 run。
		const int baseR = (int)((baseColor >> 24) & 0xFF);
		const int baseG = (int)((baseColor >> 16) & 0xFF);
		const int baseB = (int)((baseColor >> 8) & 0xFF);
		if ((std::max)({ baseR, baseG, baseB }) - (std::min)({ baseR, baseG, baseB }) >= 28)
			return false;
		int br = 0, bg = 0, bb = 0;
		if (!regionBg(px, W, H, r.x, r.y, r.w, r.h, br, bg, bb)) return false;
		const float rad = r.rotated ? r.angle : 0.f;
		const float cs = std::cos(rad), sn = std::sin(rad);
		float u0 = 0.f, u1 = 1.f;
		if (r.rotated) {
			u0 = 1e9f; u1 = -1e9f;
			for (int k = 0; k < 4; ++k) {
				const float u = r.quadX[k] * cs + r.quadY[k] * sn;
				u0 = std::min(u0, u); u1 = std::max(u1, u);
			}
		}
		else {
			u0 = r.x; u1 = r.x + r.w;
		}
		const float span = std::max(1.f, u1 - u0);
		const int left = std::clamp((int)std::floor(r.x), 0, W - 1);
		const int top = std::clamp((int)std::floor(r.y), 0, H - 1);
		const int right = std::clamp((int)std::ceil(r.x + r.w), left + 1, W);
		const int bottom = std::clamp((int)std::ceil(r.y + r.h), top + 1, H);
		constexpr int Bins = 64;
		struct Bin { int n{ 0 }; int r{ 0 }, g{ 0 }, b{ 0 }; };
		std::vector<Bin> bins(Bins);
		for (int y = top; y < bottom; ++y) {
			const BYTE* row = px.data() + (size_t)y * W * 4;
			for (int x = left; x < right; ++x) {
				if (r.rotated && !pointInQuad(r, (float)x + 0.5f, (float)y + 0.5f)) continue;
				const BYTE* p = row + (size_t)x * 4;
				if (p[3] < 32) continue;
				const int dr = std::abs((int)p[2] - br);
				const int dg = std::abs((int)p[1] - bg);
				const int db = std::abs((int)p[0] - bb);
				if ((std::max)({ dr, dg, db }) < 50) continue;
				const int pmax = (std::max)({ (int)p[2], (int)p[1], (int)p[0] });
				const int pmin = (std::min)({ (int)p[2], (int)p[1], (int)p[0] });
				// 只用相对饱和度：抗锯齿灰边的绝对差可能也有 30~60，但不是彩色。
				if (pmax <= 0 || (float)(pmax - pmin) / (float)pmax < 0.35f) continue;
				const int cd = std::abs((int)p[2] - baseR) + std::abs((int)p[1] - baseG)
					+ std::abs((int)p[0] - baseB);
				if (cd < 45) continue;
				const float u = r.rotated ? ((float)x + 0.5f) * cs + ((float)y + 0.5f) * sn
					: (float)x + 0.5f;
				const int bin = std::clamp((int)((u - u0) / span * Bins), 0, Bins - 1);
				Bin& bn = bins[bin];
				++bn.n; bn.r += p[2]; bn.g += p[1]; bn.b += p[0];
			}
		}
		int runStart = -1;
		for (int i = 0; i <= Bins; ++i) {
			const bool on = i < Bins && bins[i].n >= 1;
			if (on && runStart < 0) runStart = i;
			if ((!on || i == Bins) && runStart >= 0) {
				const int runEnd = i;   // exclusive
				const int len = runEnd - runStart;
				// 彩色段至少占 4 个 bin（约 6% 行宽）、12 个像素、平均每列 2 个像素。
				// 白字边缘的 ClearType 彩边是零散 1~2px，达不到这个密度，不会再把
				// 本来纯白的正文/标题染成蓝紫；真正的蓝链接/彩色标题是成片笔画，能过。
				if (len >= 4) {
					int rr = 0, gg = 0, bb2 = 0, n = 0;
					for (int k = runStart; k < runEnd; ++k) {
						rr += bins[k].r; gg += bins[k].g; bb2 += bins[k].b; n += bins[k].n;
					}
					if (n >= 12 && n >= len * 2) {
						const int cr = rr / n, cg = gg / n, cb = bb2 / n;
						const int cmax = (std::max)({ cr, cg, cb });
						const int cmin = (std::min)({ cr, cg, cb });
						// 聚出来的颜色本身必须明显有彩色，否则就是白字的 ClearType 彩边
						// （饱和度约 0.3）。真正的蓝链接/彩色字饱和度通常 > 0.6。
						if (cmax > 0 && (float)(cmax - cmin) / (float)cmax >= 0.55f) {
							TextColorRun run;
							run.a = (float)runStart / Bins;
							run.b = (float)runEnd / Bins;
							// 彩色段（蓝链接等）同样要过对比度关：底色相近时提亮/压暗，别让它消失
							const uint32_t regionBgColor = ((uint32_t)br << 24)
								| ((uint32_t)bg << 16) | ((uint32_t)bb << 8) | 0xFFu;
							const uint32_t rawColor = ((uint32_t)cr << 24) | ((uint32_t)cg << 16)
								| ((uint32_t)cb << 8) | 0xFFu;
							run.color = Util::readableTextColor(regionBgColor, rawColor);
							out.push_back(run);
						}
					}
				}
				runStart = -1;
			}
		}
		// 合并相邻/重叠的 run，避免同一段文字拆成很多小段。
		std::sort(out.begin(), out.end(), [](const TextColorRun& a, const TextColorRun& b) {
			return a.a < b.a;
		});
		return !out.empty();
	}

	// 整层底色：对各框背景色再取中位数（纯色背景下每个框结果一致 → 整层同色，不会一块深一块浅）；
	// 文字色按底色亮度反相（亮底近黑 / 暗底近白），保证任何主题、任何截图上都读得清。
	void sampleLayerPalette(const std::vector<BYTE>& px, int W, int H,
		const std::vector<OcrRegion>& regions, uint32_t& outBg, uint32_t& outFg)
	{
		outBg = 0xFFFFFFF2;   // 兜底：浅底深字（采样不到时也不给空值）
		outFg = 0x14181CFF;
		if (px.empty() || W <= 0 || H <= 0 || regions.empty()) return;
		if ((size_t)W * (size_t)H * 4 > px.size()) return;
		std::vector<int> rs, gs, bs;
		for (const auto& reg : regions) {
			int r = 0, g = 0, b = 0;
			if (regionBg(px, W, H, reg.x, reg.y, reg.w, reg.h, r, g, b)) {
				rs.push_back(r); gs.push_back(g); bs.push_back(b);
			}
		}
		if (rs.empty()) return;
		const int r = medianOf(rs), g = medianOf(gs), b = medianOf(bs);
		// 底色不透明：盖死原字，不留半透明叠影
		outBg = ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | 0xFFu;
		const int lum = (r * 299 + g * 587 + b * 114) / 1000;
		outFg = (lum > 150) ? 0x14181CFF : 0xF8FBFBFF;
	}

	// 框内文字的"墨迹高度"（image 像素）：先取框最外一圈的中位亮度当背景，再逐行数前景像素，
	// 掐掉上下零星的抗锯齿/标点尾巴，得到真实字身高度。
	// 它与检测框松紧无关 —— 系统 OCR 的框紧贴字身、PP-OCR 的框带边距，同一个字量出的墨迹高一致，
	// 所以能拿它当跨引擎的统一标尺，避免"同一个字、不同引擎给出不同字号"。
	// outTop（可空）：墨迹第一行相对识别框顶的行号（image 像素）—— 翻译排版用它把译文墨迹顶
	// 对齐到原文墨迹顶。框自带留白，且不同引擎留白不一定对称，所以不能用"框高 - 墨迹高"来估。
	float estimateInkHeight(const std::vector<BYTE>& px, int W, int H,
		float fx, float fy, float fw, float fh, float* outTop = nullptr)
	{
		if (outTop) *outTop = 0.f;
		if (px.empty() || W <= 0 || H <= 0 || (size_t)W * (size_t)H * 4 > px.size()) return 0.f;
		const int x0 = std::clamp((int)std::floor(fx), 0, W - 1);
		const int y0 = std::clamp((int)std::floor(fy), 0, H - 1);
		const int x1 = std::clamp((int)std::ceil(fx + fw), x0 + 1, W);
		const int y1 = std::clamp((int)std::ceil(fy + fh), y0 + 1, H);
		const int bw = x1 - x0, bh = y1 - y0;
		if (bw < 4 || bh < 4) return 0.f;

		auto gray = [&](int x, int y) -> int {
			const BYTE* p = px.data() + ((size_t)y * W + x) * 4;   // BGRA
			return (p[2] * 299 + p[1] * 587 + p[0] * 114) / 1000;
		};
		std::vector<int> border;
		border.reserve((size_t)(bw + bh) * 2);
		for (int x = x0; x < x1; ++x) { border.push_back(gray(x, y0)); border.push_back(gray(x, y1 - 1)); }
		for (int y = y0; y < y1; ++y) { border.push_back(gray(x0, y)); border.push_back(gray(x1 - 1, y)); }
		if (border.size() < 4) return 0.f;
		const int bgLum = medianOf(border);
		const bool darkText = bgLum > 128;   // 浅底深字 / 深底浅字

		std::vector<int> counts(bh, 0);
		int maxCount = 0;
		for (int y = 0; y < bh; ++y) {
			int n = 0;
			for (int x = 0; x < bw; ++x) {
				const int g = gray(x0 + x, y0 + y);
				if (darkText ? (g < bgLum - 40) : (g > bgLum + 40)) ++n;
			}
			counts[y] = n;
			maxCount = std::max(maxCount, n);
		}
		if (maxCount < std::max(2, bw / 40)) return 0.f;   // 几乎无前景：纯色块 / 对比度不足

		const int thr = std::max(1, (int)(maxCount * 0.10f));
		int first = -1, last = -1;
		for (int y = 0; y < bh; ++y) {
			if (counts[y] >= thr) { if (first < 0) first = y; last = y; }
		}
		if (first < 0 || last < first) return 0.f;
		if (outTop) *outTop = (float)first;
		return (float)(last - first + 1);
	}

	// 去掉首尾空白：OCR 行偶尔带前导空格（图标被抹掉后留下的），叠回原位会把整行推右。
	std::wstring trimSpaces(const std::wstring& s)
	{
		const size_t b = s.find_first_not_of(L" \t\r\n");
		if (b == std::wstring::npos) return {};
		const size_t e = s.find_last_not_of(L" \t\r\n");
		return s.substr(b, e - b + 1);
	}

	// 一行文字折合成多少个「全角字宽」（用于估平均字宽，与颜色段映射同一套比例）。
	// 字高相同的行，字号越大平均字宽也越大 —— 两个独立信号一起用，标题判断更稳。
	float textAdvanceUnits(const std::wstring& s)
	{
		float total = 0.f;
		for (wchar_t c : s) {
			if ((c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF)
				|| (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFF00 && c <= 0xFFEF)) total += 1.f;
			else if (c == L' ' || c == L'\t') total += 0.30f;
			else if (c == L'.' || c == L',' || c == L':' || c == L';' || c == L'|' || c == L'/'
				|| c == L'\\' || c == L'-' || c == L'_' || c == L'(' || c == L')'
				|| c == L'[' || c == L']') total += 0.35f;
			else total += 0.55f;
		}
		return total;
	}

	// 行首是否已经有编号（1. / 1) / (1) / 1、 / 1:）——已有编号的行不能再补圆点。
	bool startsWithOrderedMarker(const std::wstring& t)
	{
		size_t k = 0;
		while (k < t.size() && (t[k] == L' ' || t[k] == L'\t')) ++k;
		if (k >= t.size()) return false;
		bool paren = false;
		if (t[k] == L'(' || t[k] == L'（') { paren = true; ++k; }
		const size_t d = k;
		while (k < t.size() && t[k] >= L'0' && t[k] <= L'9' && k - d < 3) ++k;
		if (k == d) return false;
		if (paren) return k < t.size() && (t[k] == L')' || t[k] == L'）');
		if (k >= t.size()) return false;
		if (t[k] != L')' && t[k] != L'）' && t[k] != L'.' && t[k] != L'．'
			&& t[k] != L'、' && t[k] != L':' && t[k] != L'：') return false;
		++k;
		// OCR 可能丢失编号后的空格（"1.按下…"）；但 "12.30" / "12:30" 这种数字开头不算编号。
		return k >= t.size() || t[k] < L'0' || t[k] > L'9';
	}

	// 行首图标被 OCR 当成文字时，文本开头多出来的那 1~2 个「假字」有多少个字符。
	// 只有识别结果真的带了这段前缀（后面会从 text 里删掉），才允许把 iconStartX 当作
	// 文字起点去裁背景：否则会出现「背景从第一个字后面开始，旧字露出来 + 新字整段又画一遍」
	// —— 实测把「用 Go 掌控桌面。」识别成「用 用 Go 掌控桌面。」就是这个原因。
	size_t iconPrefixChars(const std::wstring& raw)
	{
		const std::wstring text = trimSpaces(raw);
		if (text.size() < 2) return 0;
		size_t k = 0;
		while (k < text.size() && k <= 2 && !hasWideGlyph(std::wstring(1, text[k]))) ++k;
		if (k >= 1 && k <= 2 && k < text.size()) return k;
		if (k == 0) {
			// 图标被认成汉字（聊天图标→口、钥匙→必…）：仅这几个容易和图标混淆的方框/符号字可删。
			switch (text[0]) {
			case L'\u53E3': case L'\u5FC5': case L'\u2460':
			case L'\u4E1D': case L'\u3007': case L'\u56D7':
				return 1;
			default: break;
			}
		}
		return 0;
	}

	// 一行文字右侧真正还能排字的空白边界（image 像素）。
	// limitX 是「其它识别文字」给出的右界；这里再用原图像素确认这段空白里没有图形/图标
	// （红圆、图片、色块等没有 OCR 框的东西）。碰到第一个非底色像素就停在它左边，
	// 译文借空白时既不会压到图形，也不会因为右侧明明空着还被一个字的槽宽硬缩字号。
	float blankRightLimit(const std::vector<BYTE>& px, int W, int H,
		float fx, float fy, float fw, float fh, float limitX)
	{
		if (px.empty() || W <= 0 || H <= 0 || (size_t)W * (size_t)H * 4 > px.size()) return limitX;
		int br = 0, bg = 0, bb = 0;
		if (!regionBg(px, W, H, fx, fy, fw, fh, br, bg, bb)) return limitX;
		const int y0 = std::clamp((int)std::floor(fy), 0, H - 1);
		const int y1 = std::clamp((int)std::ceil(fy + fh), y0 + 1, H);
		const int xs = std::clamp((int)std::ceil(fx + fw), 0, W);
		const int xe = std::clamp((int)std::ceil(limitX), xs, W);
		for (int x = xs; x < xe; ++x) {
			for (int y = y0; y < y1; ++y) {
				const BYTE* p = px.data() + ((size_t)y * W + x) * 4;   // BGRA
				if ((std::max)({ std::abs((int)p[2] - br), std::abs((int)p[1] - bg),
					std::abs((int)p[0] - bb) }) > 40) {
					// 给图形留 2px 安全边；但不超过识别框自身的右沿（文字本身已在这条线内）。
					return std::max(fx + fw, (float)x - 2.f);
				}
			}
		}
		return limitX;
	}

	// 一行文字在原图里的墨迹范围（相对识别框，image 像素）。
	// 纵向只统计框宽 35%~85% 的「中间带」：侧栏条目的图标、徽章边框往往比正文高，
	// 整框统计会把 14px 正文量成 21px、误判成标题后放大一圈。中间带基本只剩字形。
	// 另外用列方向的大空隙找「行首图标」：图标没被识别成字符、框却从图标开始时，
	// 文字起点要跳过图标，否则会拿图标高度定字号、把文字画到图标上。
	struct LineInk {
		bool ok{ false };
		float left{ 0 }, right{ 0 }, top{ 0 }, bottom{ 0 }; // 整框墨迹左右/纵向范围（相对框）
		float coreTop{ 0 }, coreH{ 0 };         // 中间带墨迹顶 / 高（相对框）
		int iconStart{ -1 };                    // 行首图标后的文字起点（相对框）
	};

	LineInk estimateLineInk(const std::vector<BYTE>& px, int W, int H,
		float fx, float fy, float fw, float fh)
	{
		LineInk out;
		if (px.empty() || W <= 0 || H <= 0 || (size_t)W * (size_t)H * 4 > px.size()) return out;
		const int x0 = std::clamp((int)std::floor(fx), 0, W - 1);
		const int y0 = std::clamp((int)std::floor(fy), 0, H - 1);
		const int x1 = std::clamp((int)std::ceil(fx + fw), x0 + 1, W);
		const int y1 = std::clamp((int)std::ceil(fy + fh), y0 + 1, H);
		const int bw = x1 - x0, bh = y1 - y0;
		if (bw < 4 || bh < 4) return out;

		auto gray = [&](int x, int y) -> int {
			const BYTE* p = px.data() + ((size_t)y * W + x) * 4;   // BGRA
			return (p[2] * 299 + p[1] * 587 + p[0] * 114) / 1000;
		};
		int br = 0, bgR = 0, bb = 0;
		if (!regionBg(px, W, H, fx, fy, fw, fh, br, bgR, bb)) return out;
		const int bg = (br * 299 + bgR * 587 + bb * 114) / 1000;

		// 逐列前景像素数（阈值与引擎的图标检测同口径，抗锯齿边缘不算墨迹）
		std::vector<int> cols((size_t)bw, 0);
		int maxCol = 0;
		for (int y = y0; y < y1; ++y) {
			for (int x = x0; x < x1; ++x) {
				if (std::abs(gray(x, y) - bg) > 40) {
					const int c = x - x0;
					++cols[(size_t)c];
					maxCol = std::max(maxCol, cols[(size_t)c]);
				}
			}
		}
		if (maxCol < 2) return out;
		// 起止列取「有一定墨迹量」的列：徽章 1px 上/下边框会让每一列都有 1~2 个像素，
		// 只用 >0 会把边框当成文字、左右各多出一圈。
		const int colThr = std::max(1, maxCol / 10);
		int first = -1, last = -1;
		for (int c = 0; c < bw; ++c) {
			if (cols[(size_t)c] >= colThr) { if (first < 0) first = c; last = c; }
		}
		if (first < 0 || last <= first) return out;

		// 整框纵向范围
		std::vector<int> rows((size_t)bh, 0);
		int maxRow = 0;
		for (int y = 0; y < bh; ++y) {
			for (int c = first; c <= last; ++c) {
				if (std::abs(gray(x0 + c, y0 + y) - bg) > 40) ++rows[(size_t)y];
			}
			maxRow = std::max(maxRow, rows[(size_t)y]);
		}
		if (maxRow < 2) return out;
		const int rowThr = std::max(1, (int)(maxRow * 0.10f));
		// 取"最像一行文字"的连续前景行段，而不是第一个到最后一个前景行：贴着图片
		// 下边缘的白色高亮线、分隔线也会在 rows 里冒出一整行，但它和文字之间隔着空白行。
		// 旧逻辑从首行取到末行，会把这条底边算进字高，小字被放大到两倍后上下叠字。
		auto bestRun = [&](const std::vector<int>& counts, int thr, int& a, int& b) {
			a = b = -1;
			long long bestScore = -1;
			int s = -1, last = -1;
			auto consider = [&](int x, int y) {
				if (x < 0 || y < x) return;
				long long sum = 0;
				for (int k = x; k <= y; ++k) sum += counts[(size_t)k];
				const long long score = sum * (long long)(y - x + 1);
				if (score > bestScore) { bestScore = score; a = x; b = y; }
			};
			for (int i = 0; i < (int)counts.size(); ++i) {
				if (counts[(size_t)i] >= thr) {
					if (s < 0) s = i;
					else if (i - last > 2) { consider(s, last); s = i; }   // 跨过 >=2 个空白行 = 另一条线
					last = i;
				}
				else if (s >= 0 && i - last > 2) { consider(s, last); s = -1; }
			}
			consider(s, last);
		};
		int r0 = -1, r1 = -1;
		bestRun(rows, rowThr, r0, r1);
		if (r0 < 0 || r1 < r0) return out;
		out.left = (float)first;
		out.right = (float)(last + 1);
		out.top = (float)r0;
		out.bottom = (float)(r1 + 1);

		// 中间带纵向范围：避开左侧图标 / 右侧徽标
		const int span = last - first + 1;
		const int c0 = first + (span * 35) / 100;
		const int c1 = std::max(c0 + 1, first + (span * 85) / 100);
		std::vector<int> crows((size_t)bh, 0);
		int cmax = 0;
		for (int y = 0; y < bh; ++y) {
			for (int c = c0; c < c1; ++c) {
				if (std::abs(gray(x0 + c, y0 + y) - bg) > 40) ++crows[(size_t)y];
			}
			cmax = std::max(cmax, crows[(size_t)y]);
		}
		if (cmax >= 2) {
			const int cthr = std::max(1, (int)(cmax * 0.10f));
			int q0 = -1, q1 = -1;
			bestRun(crows, cthr, q0, q1);
			if (q0 >= 0 && q1 >= q0 && q1 - q0 + 1 >= 3) {
				out.coreTop = (float)q0;
				out.coreH = (float)(q1 - q0 + 1);
			}
		}
		if (out.coreH <= 0.f) {
			out.coreTop = out.top;
			out.coreH = out.bottom - out.top;
		}
		// 行首图标：在左侧 45% 里找最宽的空白。首簇宽度要像图标（0.55~1.35 行高），
		// 右侧还要接着足够长的正文。普通汉字/西文的字间距只有 1~3px，不会误判；
		// 图标即使是齿轮这种多缺口图形，也会被"最宽空白"整段跳过。
		const int fullH = (int)(out.bottom - out.top);
		if (fullH >= 8) {
			const int searchEnd = std::min(last, first + (int)std::lround((last - first + 1) * 0.45f));
			int gapStart = -1, gapLen = 0;
			for (int c = first; c <= searchEnd; ++c) {
				if (cols[(size_t)c] > 0) continue;
				const int s = c;
				while (c <= last && cols[(size_t)c] == 0) ++c;
				if (c - s > gapLen) { gapLen = c - s; gapStart = s; }
			}
			if (gapStart >= 0 && gapLen >= (int)std::lround(fullH * 0.36f)) {
				const int clusterW = gapStart - first;
				int n = gapStart;
				while (n <= last && cols[(size_t)n] == 0) ++n;
				if (n <= last
					&& last - n + 1 >= (int)std::lround(fullH * 1.2f)
					&& clusterW >= (int)std::lround(fullH * 0.55f)
					&& clusterW <= (int)std::lround(fullH * 1.35f)) {
					out.iconStart = n;
				}
			}
		}
		out.ok = true;
		return out;
	}

	// 单行笔画宽度（image 像素）：框内按背景色二值化，再逐行取前景游程的 25 分位。
	// 取 25 分位是为了避开中文长横（长横的游程接近整字宽），留下竖笔/短笔的真实粗细。
	float estimateStrokeWidth(const std::vector<BYTE>& px, int W, int H, const OcrRegion& reg)
	{
		if (px.empty() || W <= 0 || H <= 0) return 0.f;
		const int x0 = std::clamp((int)std::floor(reg.x), 0, W - 1);
		const int y0 = std::clamp((int)std::floor(reg.y), 0, H - 1);
		const int x1 = std::clamp((int)std::ceil(reg.x + reg.w), x0 + 1, W);
		const int y1 = std::clamp((int)std::ceil(reg.y + reg.h), y0 + 1, H);
		if (x1 - x0 < 4 || y1 - y0 < 4) return 0.f;
		int br = 0, bg = 0, bb = 0;
		if (!regionBg(px, W, H, reg.x, reg.y, reg.w, reg.h, br, bg, bb)) return 0.f;

		std::vector<int> runs;
		runs.reserve((size_t)(y1 - y0) * 2);
		for (int y = y0; y < y1; ++y) {
			const BYTE* p = px.data() + ((size_t)y * W + x0) * 4;
			int run = 0;
			for (int x = x0; x < x1; ++x, p += 4) {
				const int dr = std::abs((int)p[2] - br);
				const int dg = std::abs((int)p[1] - bg);
				const int db = std::abs((int)p[0] - bb);
				const bool fg = (std::max)({ dr, dg, db }) > 48;
				if (fg) ++run;
				else if (run > 0) { runs.push_back(run); run = 0; }
			}
			if (run > 0) runs.push_back(run);
		}
		if (runs.size() < 8) return 0.f;
		std::sort(runs.begin(), runs.end());
		return (float)runs[runs.size() / 4];
	}

	// 大字号粗体估测：只对明显大于正文的框（>=24px × dpi）做，且必须比正文笔画中位数
	// 明显更粗（>=1.25 倍）。小字（1~2px 笔画）量化误差比粗体差异还大，一律不猜。
	// 默认 OCR 和翻译都会重绘文字，才需要判断；文本重排是整段一个框，不做逐行加粗。
	void estimateBoldRegions(const std::vector<BYTE>& px, int W, int H,
		std::vector<OcrRegion>& regions, float dpi)
	{
		if (px.empty() || W <= 0 || H <= 0 || regions.empty()) return;
		if ((size_t)W * (size_t)H * 4 > px.size()) return;
		const float large = 24.f * (dpi > 0.f ? dpi : 1.f);
		std::vector<float> ratio(regions.size(), 0.f);
		std::vector<float> body;
		for (size_t i = 0; i < regions.size(); ++i) {
			auto& reg = regions[i];
			reg.bold = false;
			if (reg.text.empty() || reg.h < 2.f) continue;
			const float sw = estimateStrokeWidth(px, W, H, reg);
			if (sw <= 0.f) continue;
			ratio[i] = sw / (std::max)(1.f, reg.h);
			if (reg.h < large) body.push_back(ratio[i]);
		}
		if (body.empty()) return;   // 没有正文基线：不猜
		std::sort(body.begin(), body.end());
		const float bodyMed = body[body.size() / 2];
		for (size_t i = 0; i < regions.size(); ++i) {
			auto& reg = regions[i];
			if (reg.text.empty() || reg.h < large || ratio[i] <= 0.f) continue;
			if (ratio[i] >= (std::max)(0.12f, bodyMed * 1.25f))
				reg.bold = true;
		}
	}


}

// --selftest 用的纯算法检查：合成小图背景/墨迹行段 + 真实 DirectWrite 字形度量。
// 不建窗口；D2D 只在 getNoDevice()（工厂 + 字体）范围，不进显卡设备。
int RunOcrOverlaySelfTest(FILE* log)
{
	int fail = 0;
	auto check = [&](bool ok, const wchar_t* name) {
		if (!ok) ++fail;
		if (log) fwprintf(log, L"[%s] %s\n", ok ? L"PASS" : L"FAIL", name);
	};
	auto makeImage = [](int w, int h, int bg) {
		std::vector<BYTE> px((size_t)w * h * 4);
		for (size_t i = 0; i < px.size(); i += 4) {
			px[i] = (BYTE)bg; px[i + 1] = (BYTE)bg; px[i + 2] = (BYTE)bg; px[i + 3] = 255;
		}
		return px;
	};
	auto fillRect = [](std::vector<BYTE>& px, int W, int H,
		int x0, int y0, int x1, int y1, BYTE value) {
		for (int y = std::max(0, y0); y < std::min(H, y1); ++y)
			for (int x = std::max(0, x0); x < std::min(W, x1); ++x) {
				BYTE* p = px.data() + ((size_t)y * W + x) * 4;
				p[0] = p[1] = p[2] = value; p[3] = 255;
			}
	};

	// 1) 纯色底：正常外圈中位数。
	{
		auto px = makeImage(80, 24, 51);
		int r = 0, g = 0, b = 0;
		check(regionBg(px, 80, 24, 2, 2, 76, 20, r, g, b)
			&& r == 51 && g == 51 && b == 51,
			L"OCR叠加底色：纯色平底取到原底色 51（不是白/灰）");
	}
	// 2) 外圈被多色/文字污染：整框中位数兜底仍取到 51。
	{
		auto px = makeImage(100, 20, 51);
		const int palette[4]{ 51, 120, 200, 240 };
		for (int y = 0; y < 20; ++y)
			for (int x = 0; x < 100; ++x)
				if (x < 2 || x >= 98 || y < 2 || y >= 18) {
					BYTE* p = px.data() + ((size_t)y * 100 + x) * 4;
					p[0] = p[1] = p[2] = (BYTE)palette[(x * 7 + y * 13) & 3];
				}
		for (int y = 6; y < 14; ++y)
			for (int x = 15; x < 85; x += 5)
				fillRect(px, 100, 20, x, y, x + 2, y + 1, 235);
		int r = 0, g = 0, b = 0;
		check(regionBg(px, 100, 20, 0, 0, 100, 20, r, g, b)
			&& r == 51 && g == 51 && b == 51,
			L"OCR叠加底色：外圈被文字/多色线污染时回退整框中位数，仍是纯色底");
	}
	// 3) 文字块 10 行 + 底部独立高亮线：墨迹只算文字那一段，不能把亮线算进字高。
	{
		// 行首「图标被认成字」的前缀：只有真实存在可删前缀时才把它当图标分界。
		// 正常首字 + 宽空格（用 Go…）不是图标，否则旧字没盖住、新字重画 → 首字重复。
		check(iconPrefixChars(L"用 Go 掌控桌面。") == 0
			&& iconPrefixChars(L"SnowAir 设置中心") == 0
			&& iconPrefixChars(L"8 外观设置") == 2
			&& iconPrefixChars(L"Q 功能设置") == 2
			&& iconPrefixChars(L"口 功能设置") == 1,
			L"OCR行首图标：只认真正可删的假字前缀，正常首字+空格不当图标");
		check(startsWithOrderedMarker(L"1. 按下快捷键") && startsWithOrderedMarker(L"1.按下快捷键")
			&& startsWithOrderedMarker(L"(2) 选择区域")
			&& !startsWithOrderedMarker(L"今天开始") && !startsWithOrderedMarker(L"2026 年")
			&& !startsWithOrderedMarker(L"12.30 开始"),
			L"OCR编号条目：1. / (2) 已有编号时不再用像素圆点补出第二个标记");
		// 右侧空白边界：像素级检查停在未参与 OCR 的图形之前（红圆/图片），不压上去。
		auto px = makeImage(80, 20, 40);
		fillRect(px, 80, 20, 50, 0, 60, 20, 200);
		const float stop = blankRightLimit(px, 80, 20, 0, 0, 10, 20, 80);
		auto plain = makeImage(80, 20, 40);
		const float open = blankRightLimit(plain, 80, 20, 0, 0, 10, 20, 80);
		check(std::fabs(stop - 48.f) <= 0.01f && std::fabs(open - 80.f) <= 0.01f,
			L"OCR译文借空白：像素级确认空白边界，遇到图形停在它左侧 2px，纯空白借到边界");
		// 编号 "1." 的句点紧贴着数字，不是孤立圆点；真正的行首圆点仍能被找回。
		{
			auto numbered = makeImage(120, 24, 20);
			fillRect(numbered, 120, 24, 10, 6, 13, 16, 230);   // 数字 1 的竖笔
			fillRect(numbered, 120, 24, 14, 12, 17, 15, 230);  // 紧贴数字的句点
			fillRect(numbered, 120, 24, 30, 5, 110, 16, 230);  // 正文
			auto isolated = makeImage(120, 24, 20);
			fillRect(isolated, 120, 24, 10, 11, 14, 15, 230);  // 孤立的条目圆点
			fillRect(isolated, 120, 24, 26, 5, 110, 16, 230);  // 正文
			auto distant = makeImage(160, 24, 20);
			fillRect(distant, 160, 24, 6, 11, 11, 16, 230);     // 离正文很远的小点（前一个控件）
			fillRect(distant, 160, 24, 46, 5, 150, 16, 230);    // 正文（fx=40，x1≈54）
			check(ocr::leadingBulletDotX(numbered, 120, 24, 20, 4, 18) < 0.f
				&& ocr::leadingBulletDotX(isolated, 120, 24, 20, 4, 18) > 0.f
				&& ocr::leadingBulletDotX(distant, 160, 24, 40, 4, 18) < 0.f,
				L"OCR条目圆点：1. 的句点/远处控件小点不算圆点，紧挨正文的孤立圆点仍能找回");
		}
	}
	// 4) 文字块 10 行 + 底部独立高亮线：墨迹只算文字那一段，不能把亮线算进字高。
	{
		auto px = makeImage(120, 30, 51);
		fillRect(px, 120, 30, 10, 4, 110, 14, 235);
		fillRect(px, 120, 30, 0, 29, 120, 30, 240);
		const LineInk li = estimateLineInk(px, 120, 30, 0, 0, 120, 30);
		check(li.ok && std::fabs(li.coreH - 10.f) <= 0.01f && std::fabs(li.coreTop - 4.f) <= 0.01f,
			L"OCR行字高：底部白色高亮线是孤立前景，不并入字身高度（coreH=10）");
	}
	// 4) 当前行框下沿包含了下一行的上半截：只取最长连续的前景行段（当前行），不被邻行拉高。
	{
		auto px = makeImage(120, 24, 51);
		fillRect(px, 120, 24, 10, 2, 110, 12, 235);
		fillRect(px, 120, 24, 20, 15, 100, 24, 235);
		const LineInk li = estimateLineInk(px, 120, 24, 0, 0, 120, 24);
		check(li.ok && std::fabs(li.coreH - 10.f) <= 0.01f,
			L"OCR行字高：框里混入下一行时只取本行连续 10 行，不把两行并成一个字");
	}
	// 5) 译文定字号：用目标文字自己的真实墨迹高反推，probe=32px，中文行 13.5px。
	{
		const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		Ling::D2D* d2d = Ling::D2D::getNoDevice();
		const bool ready = d2d && d2d->dwriteFactory && d2d->d2dFactory;
		check(ready, L"OCR译文定字号：D2D 工厂（getNoDevice，无显卡设备）可用");
		if (ready) {
			const wchar_t* zh = L"请选择一个选项：";
			const TranslationFontFit fz = fitTranslationFontToInk(zh, 13.5f, 1.f, false,
				L"Microsoft YaHei UI");
			float l = 0.f, t = 0.f, w = 0.f, h = 0.f;
			const bool m = fz.fontSize > 0.f && measureTextInk(zh, fz.fontSize, 1.f, false,
				l, t, w, h, L"Microsoft YaHei UI");
			wchar_t name[256]{};
			swprintf_s(name, L"OCR译文定字号：目标字墨迹高 13.5px → 字号 %.2f，回测墨迹高 %.2f",
				fz.fontSize, h);
			check(m && std::fabs(h - 13.5f) <= 1.0f, name);

			// DPI 回归：同样的逻辑字号（墨迹高 13.5×dpi 物理像素）在 125%/150%/200% 下
			// 应反推出同一个逻辑字号，回测的物理墨迹高按 dpi 等比放大；宽度也按 dpi 等比。
			for (const float testDpi : { 1.25f, 1.5f, 2.0f }) {
				const TranslationFontFit fd = fitTranslationFontToInk(zh, 13.5f * testDpi, testDpi,
					false, L"Microsoft YaHei UI");
				float dl = 0.f, dt = 0.f, dw = 0.f, dh = 0.f;
				const bool dm = fd.fontSize > 0.f && measureTextInk(zh, fd.fontSize, testDpi, false,
					dl, dt, dw, dh, L"Microsoft YaHei UI");
				const float widthRatio = fz.probeInkW > 0.f ? fd.probeInkW / fz.probeInkW : 0.f;
				const bool dpiOk = dm
					&& std::fabs(fd.fontSize - fz.fontSize) <= 0.25f
					&& std::fabs(dh - 13.5f * testDpi) <= 1.0f * testDpi
					&& std::fabs(widthRatio - testDpi) <= 0.04f * testDpi;
				swprintf_s(name, L"OCR译文DPI：dpi=%.2f 沿用逻辑字号 %.2f，回测物理墨迹高 %.2fpx，宽比 %.2f",
					testDpi, fd.fontSize, dh, widthRatio);
				check(dpiOk, name);
			}

			float wf = 13.5f / kYaheiInkRatio;
			float wl = 0.f, wt = 0.f, ww = 0.f, wh = 0.f;
			if (measureTextInk(zh, wf, 1.f, false, wl, wt, ww, wh, L"Microsoft YaHei UI")) {
				swprintf_s(name, L"OCR译文定字号：中文若沿用西文 0.8 墨迹比会量成 %.2fpx（明显偏大）", wh);
				check(wh > h + 1.5f, name);
			}
			else check(false, L"OCR译文定字号：反证旧西文系数（measureTextInk 失败）");

			const wchar_t* en = L"Run using Pre-built Image";
			const TranslationFontFit fe = fitTranslationFontToInk(en, 13.5f, 1.f, false,
				L"Segoe UI");
			float el = 0.f, et = 0.f, ew = 0.f, eh = 0.f;
			const bool me = fe.fontSize > 0.f && measureTextInk(en, fe.fontSize, 1.f, false,
				el, et, ew, eh, L"Segoe UI");
			check(me && std::fabs(eh - 13.5f) <= 1.0f,
				L"OCR译文定字号：英文目标同样按 Segoe UI 实际墨迹高反推（回测≈13.5px）");

			// 行尾空格没有字形轮廓：D2D 对空白 glyph run 的 GetBounds 是倒置的极大矩形，
			// 不能把它并进墨迹包围盒（否则墨迹高=FLT_MAX，按行宽切出来的长译文行会被缩成 0）。
			const std::wstring trail = L"A framework for building desktop apps with Go, with native UI or web "
				L"frontend options. On macOS, Windows, ";
			std::wstring trimmed = trail;
			while (!trimmed.empty() && trimmed.back() == L' ') trimmed.pop_back();
			float al = 0.f, at = 0.f, aw = 0.f, ah = 0.f;
			float bl = 0.f, bt = 0.f, bw = 0.f, bh = 0.f;
			const bool trailMeasured = measureTextInk(trail, 13.28f, 1.f, false, al, at, aw, ah, L"Segoe UI");
			const bool trimMeasured = measureTextInk(trimmed, 13.28f, 1.f, false, bl, bt, bw, bh, L"Segoe UI");
			check(trailMeasured && trimMeasured && std::isfinite(ah) && ah > 0.f && ah < 40.f
				&& std::fabs(ah - bh) <= 0.5f,
				L"OCR译文墨迹：行尾空格的空轮廓不污染墨迹高（仍是正常字高，不是 FLT_MAX）");
		}
		Ling::D2D::dispose();
		if (SUCCEEDED(hr)) CoUninitialize();
	}
	return fail;
}

ToolOcr::ToolOcr(Ling::WinBase* host, OcrResult result, bool translateMode,
	std::vector<BYTE> image, int imageW, int imageH)
	: Ling::WinBase(), host(host), result_(std::move(result)), translateMode_(translateMode),
	  imgW(std::max(1, imageW)), imgH(std::max(1, imageH)), srcImage_(std::move(image))
{
	dpi = host ? host->dpi : 1.f;
	sampleLayerPalette(srcImage_, imgW, imgH, result_.regions, palBg_, palFg_);
	// 每行是独立控件，跨行选中由本类统一接管（见 hitSelPoint/applySelection）：禁用各行
	// 自身的鼠标选区，避免"点到的位置"和"眼睛看到的文字"各算各的。
	onMouseDown.add([this](POINT pos, bool isRight) {
		if (isRight) {
			// 贴图上的文字层只负责拖选/复制，不能吞掉贴图自己的右键菜单（#309：
			// 小贴图被识别文本铺满后，整张图都弹不出菜单）。识别层的窗口与贴图同位置、
			// 同尺寸，直接把客户区坐标交还给宿主即可复用原有菜单的定位与行为。
			// 截图宿主维持原逻辑：右键先收起结果面板，选区保留。
			if (pinOverlay_) {
				if (this->host) this->host->onMouseDown(pos, true);
			}
			else if (onDismiss_) {
				onDismiss_();
			}
			return;
		}
		// 贴图上方的宿主控件（锁定/编辑/关闭）：压在浮层最上面，点击要先交给它
		if (pinOverlay_ && chromeDown_ && chromeDown_(pos)) return;
		// 点在上方悬浮按钮上：交给按钮自己处理，不参与"双击复制结果"，
		// 否则双击「对比」会直接复制并退出截图，而不是切换原图浮窗。
		// 必须放在最前面：文本重排分支里也有双击判定，会把它盖掉。
		if (buttonsShown_ && ((copyBtn && copyBtn->isPosIn(pos)) || (compareBtn && compareBtn->isPosIn(pos))))
			return;
		// 结果栏长按看原图：先记录按下，超过阈值且没拖动才隐藏结果层
		if (!pinOverlay_) {
			mouseDown_ = true;
			longPressArmed_ = true;
			longPressPos_ = pos;
			setTimer(kLongPressMs, kLongPressTimerId);
		}
		// 文本重排：单击/拖选交给普通 TextBox；双击仍然是「完成」。
		if (reflow_) {
			if (!pinOverlay_ && onConfirm_) {
				const auto now = GetTickCount64();
				const bool dbl = (now - lastDownTick_ <= GetDoubleClickTime())
					&& std::abs(pos.x - lastDownPt_.x) <= GetSystemMetrics(SM_CXDOUBLECLK)
					&& std::abs(pos.y - lastDownPt_.y) <= GetSystemMetrics(SM_CYDOUBLECLK);
				lastDownTick_ = now;
				lastDownPt_ = pos;
				if (dbl) { onConfirm_(L""); return; }
			}
			return;
		}
		// 以文字为起点 = 原来的文字拖选；从空白处起手 = 矩形框选整行文字。
		// 两种交互并存：框选不会抢文字上的按下，文字拖选也不会在空白处误触发。
		const int hitLine = textLineAt(pos);
		if (hitLine < 0) {
			if (pinOverlay_) {
				// 贴图要留空白给拖动/缩放，只有 Ctrl 或贴着文字行才起手框选
				const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
				if (ctrl || nearTextBand(pos)) beginBoxSelection(pos);
				return;
			}
			// 截图宿主：结果面板铺满整个选区，框选内任意空白都能起手拖选文字
			if (onConfirm_) {
				const auto now = GetTickCount64();
				const bool dbl = (now - lastDownTick_ <= GetDoubleClickTime())
					&& std::abs(pos.x - lastDownPt_.x) <= GetSystemMetrics(SM_CXDOUBLECLK)
					&& std::abs(pos.y - lastDownPt_.y) <= GetSystemMetrics(SM_CYDOUBLECLK);
				lastDownTick_ = now;
				lastDownPt_ = pos;
				if (dbl) { onConfirm_(L""); return; }
			}
			beginBoxSelection(pos);
			return;
		}
		// 截图宿主：双击译文/识别文字 = 「完成」（复制整段并退出）。
		// 必须抢在选区逻辑之前返回 —— 否则第二下会被当成又一次落点，
		// 双击就变成了"选中一个字符/整块"，而不是完成。
		if (!pinOverlay_ && onConfirm_) {
			const auto now = GetTickCount64();
			const bool dbl = (now - lastDownTick_ <= GetDoubleClickTime())
				&& std::abs(pos.x - lastDownPt_.x) <= GetSystemMetrics(SM_CXDOUBLECLK)
				&& std::abs(pos.y - lastDownPt_.y) <= GetSystemMetrics(SM_CYDOUBLECLK);
			lastDownTick_ = now;
			lastDownPt_ = pos;
			if (dbl) { onConfirm_(L""); return; }
		}
		const SelPoint sp = hitSelPoint(pos);
		if (sp.line < 0) return;
		boxSparseSelection_ = false;
		selDragging_ = true;
		selSpatial_ = true;
		selAnchor_ = selCurrent_ = pos;
		selALine_ = selBLine_ = sp.line;
		selAIdx_ = selBIdx_ = sp.index;
		SetFocus(hwnd);
		SetCapture(hwnd);
		applySelection();
	});
	onMouseMove.add([this](POINT pos) {
		// 一旦开始拖动（拖选文字/框选），就取消长按并恢复原图；
		// 松手之前不再触发，避免把"按住拖选"误判成"长按看原图"。
		if ((longPressArmed_ || showingOriginal_)
			&& std::abs(pos.x - longPressPos_.x) + std::abs(pos.y - longPressPos_.y) > 6)
			resetLongPress();
		if (boxSelecting_) {
			updateBoxSelection(pos);
			return;
		}
		if (!selDragging_) return;
		const SelPoint sp = hitSelPoint(pos);
		if (sp.line < 0) return;
		selCurrent_ = pos;
		selBLine_ = sp.line;
		selBIdx_ = sp.index;
		applySelection();
	});
	onMouseUp.add([this](POINT, bool) {
		const bool wasShowingOriginal = showingOriginal_;
		resetLongPress();
		if (wasShowingOriginal) {
			// 长按只是看原图：不要把这次按下当成文本点选/框选/完成
			boxSelecting_ = false;
			boxMoved_ = false;
			selDragging_ = false;
			ReleaseCapture();
			return;
		}
		if (boxSelecting_) {
			finishBoxSelection(boxMoved_);
			return;
		}
		if (!selDragging_) return;
		selDragging_ = false;
		ReleaseCapture();
		applySelection();
	});
	// 丢捕获 / 窗口失焦：长按状态要收掉，否则结果层会一直透明
	onCaptureLost.add([this]() { resetLongPress(); });
	onBlur.add([this]() { resetLongPress(); });
	onKeyDown.add([this](UINT key) {
		const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
		const bool autoCopyResult = Setting::get() && Setting::get()->getOcrAutoCopyResult();
		// 「以图片复制」：没有选中文字时，译文区 Ctrl+C 等同「完成」，复制译文画面。
		// 有选中文字时仍走下面的文本复制；重排模式下选区在 TextBox 自己身上，单独查。
		if (autoCopyResult && ctrl && key == 'C' && !pinOverlay_ && translateMode_ && onConfirm_
			&& Setting::get() && Setting::get()->getTranslateCopyImage()) {
			bool hasSelection = !selectedText().empty();
			if (reflow_ && !editors.empty() && editors[0] && editors[0]->isFocused())
				hasSelection = editors[0]->hasTextSelection();
			if (!hasSelection) {
				onConfirm_(L"");
				return;
			}
		}
		// 文本重排且文本框已聚焦：编辑键、Ctrl+A/C/V 全归 TextBox，只把 Esc 透给宿主。
		// 「自动复制结果」关闭时，没有选中文字的 Ctrl+C 不再归 TextBox（否则可能复制文本），
		// 而是交回宿主，按「完成」路径只复制截图本身。
		if (reflow_ && !editors.empty() && editors[0] && editors[0]->isFocused()) {
			if (!autoCopyResult && ctrl && key == 'C' && !editors[0]->hasTextSelection()) {
				if (this->host) this->host->onKeyDown(key);
				return;
			}
			if (key == VK_ESCAPE && this->host) this->host->onKeyDown(key);
			return;
		}
		if (ctrl && key == 'A') {   // 全选（跨行）
			if (!editors.empty()) {
				// 全选不是"正在拖选"：这里只设端点。之前把 selActive_ 也置真，
				// 于是全选后鼠标只是划过文字，onMouseMove 就把终点改到光标处。
				boxSparseSelection_ = false;
				boxSelecting_ = false;
				selDragging_ = false;
				selSpatial_ = false;
				selALine_ = 0; selAIdx_ = 0;
				selBLine_ = (int)editors.size() - 1;
				selBIdx_ = (int)editors.back()->getText().size();
				applySelection();
			}
			return;
		}
		if (ctrl && key == 'C') {
			// 贴图宿主：鼠标在贴图范围内才接管 —— 拖选过只复制选区，没拖选复制整段；
			// 鼠标不在贴图上时不拦 Ctrl+C，留给系统。
			if (pinOverlay_) {
				POINT pt{};
				GetCursorPos(&pt);
				const int r = x + (int)std::lround(w), b = y + (int)std::lround(h);
				if (pt.x < x || pt.x >= r || pt.y < y || pt.y >= b) return;
				copyAll();
				return;
			}
			// 截图宿主：拖选后 Ctrl+C = 复制选中片段并退出截图（等同「完成」，但只复制这段）。
			// 没有选区时保持原行为：复制整段、留在原地面板里。
			const std::wstring sel = onConfirm_ ? selectedText() : std::wstring{};
			if (!sel.empty()) { onConfirm_(sel); return; }
			// 关闭「自动复制结果」：无选区的 Ctrl+C 不复制识别/译文，交回截图宿主走
			// copyCurrentStage → copyToClipboard 的图片分支（并像「完成」一样收工）。
			if (!autoCopyResult) {
				if (this->host) this->host->onKeyDown(key);
				return;
			}
			copyAll();
			return;
		}
		if (ctrl && key == 'X') return;   // 只读展示，剪切忽略
		if (this->host) this->host->onKeyDown(key);
	});
	// 拖选中保持 I 形光标：此时鼠标可能已经离开某些行，各行的 hover 态不生效。
	onCursor.add([this](bool* handled) {
		// 拖选/全选后都保持 I 形光标；全选没有拖选状态，按端点是否有效判断。
		if (selDragging_ || (selALine_ >= 0 && selBLine_ >= 0)) {
			SetCursor(LoadCursor(nullptr, IDC_IBEAM));
			*handled = true;
		}
	});
	// 翻译：译文折行后整段可能超出选区，滚轮上下滚动（不画滚动条）。
	// 贴图宿主不接管 —— 滚轮要留给贴图缩放。
	onMouseWheel.add([this](POINT, float space) {
		if (!translateMode_ || pinOverlay_ || trMaxScroll_ <= 0.f) return;
		trScrollY_ = std::clamp(trScrollY_ - space, 0.f, trMaxScroll_);
		for (size_t i = 0; i < trBoxes_.size() && i < trTops_.size(); ++i)
			trBoxes_[i]->setPosition(Ling::Edge::Top, (trTops_[i] - trScrollY_) / dpi);
		refresh();
	});
	// 跨屏缩放不同：DPI 变了按选区物理尺寸重贴并重排。窗口自己管几何（见 keepGeometryOnDpiChange），
	// 系统不会再套「建议矩形」把它改小/改偏。
	onDpiChanged.add([this]() {
		if (!hasMask_) return;
		applyMaskGeometry();
		rebuildEditors();
		refresh();
	});
	// 右上角按钮的显示/隐藏靠轮询：面板除文字块外全穿透，空白处的悬停事件收不到
	onTimer.add([this](UINT id) {
		if (id == kHoverTimerId) updateButtonsHover();
		else if (id == kHintTimerId) {
			killTimer(kHintTimerId);
			clearBanner();
		}
		else if (id == kLongPressTimerId) {
			killTimer(kLongPressTimerId);
			if (!longPressArmed_ || pinOverlay_ || !mouseDown_) return;
			// 鼠标已经松开但 up 没落到本窗口（切窗/丢捕获）：按松开处理，别把结果层留在透明态
			if ((GetKeyState(VK_LBUTTON) & 0x8000) == 0) { resetLongPress(); return; }
			longPressArmed_ = false;
			if (!body) return;
			try { body->visual.Opacity(0.f); } catch (...) { return; }
			showingOriginal_ = true;
			refresh();
		}
		else if (id == kScanTimerId) {
			// 推进扫描线相位：一轮 kScanSweepMs 扫到底，然后从头再来
			scanPhase_ += (float)kScanTickMs / kScanSweepMs;
			if (scanPhase_ >= 1.f) scanPhase_ -= 1.f;
			layoutScanLine();
			// 结果早到了（识别很快 / 走缓存）：等扫描线走够最短时长再落地，动画才看得见
			if (pendingApply_ && GetTickCount64() - scanStartTick_ >= kScanMinMs) {
				auto apply = std::move(pendingApply_);
				pendingApply_ = nullptr;
				apply();   // 内部会 stopScanLine（杀掉本定时器）并重绘
				return;
			}
			refresh();
		}
	});
}

ToolOcr::~ToolOcr()
{
	// WinBase 的析构不销毁 HWND：不先 close 就 reset，窗口会变成"幽灵窗"，
	// 其 WndProc 仍指向已释放的对象 —— 鼠标划过即重入已释放内存，反复开关几次就闪退。
	if (hwnd) killTimer(kHoverTimerId);
	if (hwnd) killTimer(kScanTimerId);
	if (hwnd) killTimer(kLongPressTimerId);
	if (scanLineOn_) timeEndPeriod(1);   // 关窗前还在扫：把提高过的定时器节拍还回去
	if (hwnd) { close(); hwnd = nullptr; }
}

void ToolOcr::onCreated()
{
	// 面板视觉上保持透明，但不能是 alpha=0：Windows 对分层窗口做命中测试时，
	// 完全透明的像素会把鼠标放回下面的贴图/画布，空白处就永远起不了矩形框选。
	// 铺 1/255 的黑（肉眼不可见），整块面板才都能收到鼠标。
	body->setBg(0x00000002);   // 2/255：Windows 分层窗命中测试的下限，肉眼仍不可见
	body->setBorderRadius(0.f);

	if (!pinOverlay_) {
		// 与工具栏主题联动：底色 / 悬停底 / 描边 / 图标色都取 ToolbarTheme
		ToolbarTheme::refresh();
		// 透明度对齐贴图右上角悬浮按钮：常态 45%、悬停 60%（色相仍跟主题走）
		const uint32_t btnBg = (ToolbarTheme::background & 0xFFFFFF00u) | 0x73u;
		const uint32_t btnHoverBg = (ToolbarTheme::hoverBg & 0xFFFFFF00u) | 0x99u;
		auto styleTopBtn = [btnBg, btnHoverBg](Ling::Button* b) {
			b->setSize(34.f, 34.f);
			b->setPositionType(Ling::Position::Absolute);
			b->setPosition(Ling::Edge::Top, 10.f);
			b->setBg(btnBg);
			b->setHoverBg(btnHoverBg);
			b->setBorder(ToolbarTheme::borderWidth, ToolbarTheme::border);
			b->setBorderRadius(ToolbarTheme::hoverRadius);
			b->setAlignItems(Ling::Align::Center);
			b->setJustifyContent(Ling::Justify::Center);
			b->setFontFamily(Icon::Family);
			b->setFontSize(18.f);
			b->setColor(ToolbarTheme::iconNormal);
			b->setHoverColor(ToolbarTheme::iconNormal);
			};

		copyBtn = body->makeChild<Ling::Button>();
		copyBtn->setText(Icon::Copy);
		copyBtn->setPosition(Ling::Edge::Right, 10.f);
		styleTopBtn(copyBtn);
		copyBtn->onClick.add([this](Ling::Button*) {
			// 「复制」按钮只复制文字；翻译的「完成」才走 onConfirm（工具栏完成 / 双击空白）。
			copyAll();
		});

		// 「对比」：与复制同款，排在它左边
		compareBtn = body->makeChild<Ling::Button>();
		compareBtn->setText(Icon::Compare);
		compareBtn->setPosition(Ling::Edge::Right, 52.f);
		styleTopBtn(compareBtn);
		compareBtn->onClick.add([this](Ling::Button*) { toggleCompare(); });

		// 两个按钮平时隐藏：鼠标悬停到选区范围内才出现
		copyBtn->hide();
		compareBtn->hide();

		// 悬停提示（与其他工具条按钮一致：停悬 1 秒后弹出）
		tip = std::make_unique<Tip>(this);
		tip->bind(copyBtn, Lang::get(L"ocr.copy"));
		tip->bind(compareBtn, Lang::get(L"ocr.compare"));
	}
	// 两种宿主都用同一个轮询：贴图模式在浮层里收不到贴图的鼠标事件，
	// 靠它把光标位置转给宿主更新控件悬停态（见 updateButtonsHover）。
	setTimer(kHoverPollMs, kHoverTimerId);

	bannerNode = body->makeChild<Ling::Node>();
	bannerNode->setPositionType(Ling::Position::Absolute);
	bannerNode->setPosition(Ling::Edge::Left, 8.f);
	bannerNode->setPosition(Ling::Edge::Top, 8.f);
	bannerNode->setPadding(8.f, 6.f, 8.f, 6.f);
	bannerNode->setBorderRadius(4.f);
	bannerNode->hide();
	bannerLabel = bannerNode->makeChild<Ling::Label>();
	bannerLabel->setFontSize(12.f);

	rebuildEditors();
	// 标注镜像层：盖在识别文字之上的透明画布（宿主注入 annotPainter_ 后才有内容）
	annotCanvas_ = body->makeChild<Ling::Canvas>();
	annotCanvas_->enableSwapChain();
	annotCanvas_->setSizePercent(100.f, 100.f);
	// 提示条（"翻译失败：…"之类）必须压在最上面：它建得比识别结果早，不显式提到最前
	// 就会被后建的背景块/文字块盖住。
	if (bannerNode) body->bringToFront(bannerNode);
	// 右上角按钮压在文字块与标注镜像层之上（先建的后移，所以放在最后提）
	if (compareBtn) body->bringToFront(compareBtn);
	if (copyBtn) body->bringToFront(copyBtn);
	show();
	// 贴图的识别结果是一层看不见的文本（见 rebuildEditors）：不给提示的话，用户会以为
	// "识别完了却什么都没发生"。提示几秒后自动收起，不长期挡图。
	if (pinOverlay_ && !translateMode_) {
		showBanner(Lang::get(L"ocr.pinTextLayer"), false, kBannerHintMs);
	}
}

void ToolOcr::cancelLongPress()
{
	longPressArmed_ = false;
	if (hwnd) killTimer(kLongPressTimerId);
}

void ToolOcr::resetLongPress()
{
	cancelLongPress();
	mouseDown_ = false;
	if (!showingOriginal_) return;
	showingOriginal_ = false;
	if (body) {
		try { body->visual.Opacity(1.f); } catch (...) {}
		refresh();
	}
}

void ToolOcr::updateButtonsHover()
{
	if (exporting_) return;
	if (pinOverlay_) {
		// 贴图模式：把光标（换算成宿主客户区坐标）交给宿主，由宿主决定控件显隐与高亮
		if (!hwnd || !chromeHover_) return;
		POINT pt{};
		GetCursorPos(&pt);
		ScreenToClient(hwnd, &pt);
		chromeHover_(pt);
		return;
	}
	if (!hwnd || !copyBtn) return;
	POINT pt{};
	GetCursorPos(&pt);
	// 面板窗口 == 选区矩形：光标落在窗口内就算"悬停在框选范围内"
	const bool in = pt.x >= x && pt.x < x + (int)w && pt.y >= y && pt.y < y + (int)h;
	if (in == buttonsShown_) return;
	buttonsShown_ = in;
	if (in) {
		copyBtn->show();
		if (compareBtn) compareBtn->show();
	}
	else {
		if (tip) tip->hide();
		copyBtn->hide();
		if (compareBtn) compareBtn->hide();
	}
}

void ToolOcr::setExporting(bool on)
{
	if (exporting_ == on) return;
	exporting_ = on;
	if (on) {
		// 抓图前先把长按看原图的状态收掉，避免抓到的是原图
		resetLongPress();
		// 复制的是"实时画面"：按钮、状态提示条、对比浮窗、文字选区/光标都不该进图
		clearSelection();
		for (auto* e : editors) if (e) e->blur();
		for (auto* b : trBoxes_) if (b) b->blur();
		if (tip) tip->hide();
		if (copyBtn) copyBtn->hide();
		if (compareBtn) compareBtn->hide();
		if (bannerNode) bannerNode->hide();
		if (compare_ && compare_->hwnd && IsWindowVisible(compare_->hwnd))
			ShowWindow(compare_->hwnd, SW_HIDE);
	}
	else {
		if (bannerNode) {
			if (banner_.empty()) bannerNode->hide();
			else bannerNode->show();
		}
		if (compare_ && compare_->hwnd)
			ShowWindow(compare_->hwnd, SW_SHOWNOACTIVATE);
		buttonsShown_ = false;
		updateButtonsHover();
	}
	refresh();
}

void ToolOcr::toggleCompare()
{
	if (compare_) { compare_.reset(); refreshCompareBtnState(); return; }
	if (!hwnd || srcImage_.empty()) return;
	compare_ = std::make_unique<ToolOcrCompare>(srcImage_, imgW, imgH, dpi);
	compare_->createNativeWindow(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, WS_POPUP);
	if (compare_->hwnd)
		SetWindowLongPtr(compare_->hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(hwnd));
	compare_->placeNear(RECT{ x, y, x + (int)w, y + (int)h });
	compare_->show();
	refreshCompareBtnState();
}

void ToolOcr::refreshCompareBtnState()
{
	if (!compareBtn) return;
	// 选中态与工具栏开关按钮一致：图标用主题强调色
	const uint32_t color = compare_ ? ToolbarTheme::selection : ToolbarTheme::iconNormal;
	compareBtn->setColor(color);
	compareBtn->setHoverColor(color);
}

void ToolOcr::rebuildEditors()
{
	++buildGen_;
	builtDpi_ = dpi;   // 这一版编辑框是用当前 dpi 排的（换屏后 syncToMask 据此判断要不要重排）
	for (auto* e : editors) {
		if (e) body->removeChild(e);
	}
	editors.clear();
	for (auto* n : bgs_) {
		if (n) body->removeChild(n);
	}
	bgs_.clear();
	for (auto* s : scopes_) {
		if (s) body->removeChild(s);
	}
	scopes_.clear();
	// 扫描线画在独立画布上（铺满面板），不参与这里的重建
	trBoxes_.clear();
	trTops_.clear();
	trScrollY_ = 0.f;
	trMaxScroll_ = 0.f;

	if (!result_.ok) {
		showBanner(result_.error.empty() ? Lang::get(L"ocr.fail") : result_.error, true);
		if (bannerNode) body->bringToFront(bannerNode);
		if (compareBtn) body->bringToFront(compareBtn);
		if (copyBtn) body->bringToFront(copyBtn);
		return;
	}

	// 文本重排也作用于翻译：整块纯色底、左对齐、从上往下铺译文（不再逐行贴回原位）。
	// 「原位覆盖」才保留"译文对齐原文位置"的语义。
	// 贴图叠加不参与重排：贴图的职责是**忠实显示这张图**，重排会整块改版式（议题 #187 的一类）。
	reflow_ = !pinOverlay_ && Setting::get()->getOcrResultMode() == 1;
	// OCR 结果要重绘识别文字：否则用户看不到识别结果，没法核对对错。
	// 字号按识别框适配（见下面的 measureTextSize），不再用 visual.Scale 拉伸位图。
	// 加粗只对大字标题估，小字不猜；文本重排现在也逐行还原粗细，所以两种版式都要估。
	estimateBoldRegions(srcImage_, imgW, imgH, result_.regions, dpi);

	const float scaleX = (imgW > 0) ? (w / (float)imgW) : 1.f;
	const float scaleY = (imgH > 0) ? (h / (float)imgH) : 1.f;

	// 识别 / 翻译共用：建一个 OcrText 并设好两边相同的部分（行框、定位、配色、内边距、命中设置）。
	// 字号 / 墨迹高 / 旋转 / 竖排这些两边的口径不同，由调用方随后补。
	auto newOcrText = [&](float fitW, float fitH, float boxL, float boxT,
		float posX, float posY, uint32_t color, bool bold) {
		auto* box = body->makeChild<OcrText>();
		// OCR 覆盖层统一用 UI 字体：中英文同族、字面更饱满；正文/标题字重仍由 setBold 控制。
		box->setFontFamily(L"Microsoft YaHei UI");
		box->fitW = fitW;
		box->fitH = fitH;
		box->boxL = boxL;
		box->boxT = boxT;
		box->setPositionType(Ling::Position::Absolute);
		// 节点自身几何按识别框摆放（文字命中选择用）；实际绘制位置由 layout() 精确定位。
		box->setPosition(Ling::Edge::Left, posX);
		box->setPosition(Ling::Edge::Top, posY);
		box->setColor(color);
		// 拖选文字的背景色统一 #1890FF（原位覆盖 / 逐行翻译一致）
		box->setSelectionBgColor(0x1890FFFF);
		box->setSelectionTextColor(0xFFFFFFFF);   // 拖选反白
		if (bold) box->setBold(true);             // 大字标题估出的加粗；小字不猜
		// 不能留 TextBox 默认的 6px 内边距：OcrText 的缩放比是按「框宽 / 控件宽」算的，
		// 控件宽含内边距就会被算成"文字比框宽 12px"，文字被整体压小一圈（短行尤其明显），
		// 纵向也会因为多出的上下内边距而偏移。原位覆盖不需要内边距。
		box->setPadding(0.f);
		box->setAutoSize(true);
		box->setScrollBarVisible(false);          // 文字块自身不滚：滚动/缩放由整层负责
		box->setMouseSelectionEnabled(false);     // 选区由 ToolOcr 统一接管
		return box;
	};

	// 面板物理像素的轴对齐底色块
	auto addBgRect = [&](float bx0, float by0, float bx1, float by1, uint32_t color) {
		auto* bgNode = body->makeChild<Ling::Node>();
		bgNode->setPositionType(Ling::Position::Absolute);
		bgNode->setPosition(Ling::Edge::Left, bx0 / dpi);
		bgNode->setPosition(Ling::Edge::Top, by0 / dpi);
		bgNode->setSize(std::max(1.f, bx1 - bx0) / dpi, std::max(1.f, by1 - by0) / dpi);
		bgNode->setBg(color);
		bgNode->setBorderRadius(2.f);
		bgs_.push_back(bgNode);
	};
	// 绕中心旋转的底色块（斜排文字用）：几何按"基线长 × 行厚"，中心与角度跟原文一致
	auto addBgRotated = [&](float cx, float cy, float len, float thick, float deg, uint32_t color) {
		const float bgPad = std::clamp(thick * 0.08f, 2.f, 4.f);   // 物理像素
		const float bgW = len + bgPad * 2.f;
		// 行厚里已经含引擎盖抗锯齿留的 15% 外扩，再按「行厚 + 外扩」铺块就比字高出一圈
		// （实测每边多 6~7px，看着像块比字大一号）。按墨迹实高取块：仍比字形每边多 2px
		// 左右，既盖得住原字，又不会显得比文字高。
		const float bgH = thick * 0.88f;
		auto* bgNode = body->makeChild<Ling::Node>();
		bgNode->setPositionType(Ling::Position::Absolute);
		bgNode->setPosition(Ling::Edge::Left, (cx - bgW * 0.5f) / dpi);
		bgNode->setPosition(Ling::Edge::Top, (cy - bgH * 0.5f) / dpi);
		bgNode->setSize(bgW / dpi, bgH / dpi);
		bgNode->setBg(color);
		bgNode->setBorderRadius(2.f);
		// 旋转绕块中心：节点几何仍是未旋转的矩形，肉眼看到的才是斜排覆盖块。
		bgNode->visual.CenterPoint({ bgW * 0.5f, bgH * 0.5f, 0.f });
		bgNode->visual.RotationAngleInDegrees(deg);
		bgs_.push_back(bgNode);
	};
	// 绕中心旋转的整段底色块：宽高由调用方按"段落四点并集"算好，不再按单行行厚缩高。
	auto addBgRotatedBlock = [&](float cx, float cy, float bw, float bh, float deg, uint32_t color) {
		bw = std::max(1.f, bw);
		bh = std::max(1.f, bh);
		auto* bgNode = body->makeChild<Ling::Node>();
		bgNode->setPositionType(Ling::Position::Absolute);
		bgNode->setPosition(Ling::Edge::Left, (cx - bw * 0.5f) / dpi);
		bgNode->setPosition(Ling::Edge::Top, (cy - bh * 0.5f) / dpi);
		bgNode->setSize(bw / dpi, bh / dpi);
		bgNode->setBg(color);
		bgNode->setBorderRadius(2.f);
		bgNode->visual.CenterPoint({ bw * 0.5f, bh * 0.5f, 0.f });
		bgNode->visual.RotationAngleInDegrees(deg);
		bgs_.push_back(bgNode);
	};
	// 识别 / 翻译共用：一个识别框的底色块。斜排按四点的"基线长 × 行厚"建块并绕中心旋转 ——
	// 直接盖包围盒会把上下相邻的文字也一起盖掉（书页拍照的包围盒被角度撑得很高）；
	// 横排按框外扩 2~4px 盖住抗锯齿外沿。
	auto addOcrBgBlock = [&](const OcrRegion& r, uint32_t color) {
		const RotatedRegion g = rotatedRegionGeometry(r, scaleX, scaleY);
		if (g.valid) {
			addBgRotated(g.cx, g.cy, g.len, g.thick, g.deg, color);
			return;
		}
		const float x = r.x * scaleX, y = r.y * scaleY;
		const float w = std::max(1.f, r.w * scaleX), h = std::max(1.f, r.h * scaleY);
		const float pad = std::clamp(std::min(w, h) * 0.08f, 2.f, 4.f);
		addBgRect(x - pad, y - pad, x + w + pad, y + h + pad, color);
	};

	// 正文统一字号：同一段正文里各框松紧不一（PP-OCR 的框带边距、混排时还会更高），逐框按自身高度
	// 算就会"一行大一行小"。做法：取偏低分位当**正文基准**（大标题会把均值/中位抬高，偏低分位对
	// 少数大框不敏感），正文行一律用正文框高的**平均值**定字号；明显更大的行（标题）保留自身高度。
	std::vector<float> hEff(result_.regions.size(), 0.f);
	// 标题/粗体行不跑"行内多色段"检测：大号白字的 ClearType 彩边容易被聚成
	// 蓝色段，把 "Notes" 这类词染蓝。标题的整行颜色仍由 sampleTextColor 定。
	std::vector<unsigned char> headingFlag(result_.regions.size(), 0);
	// 译文定字号用的「墨迹高」（真实字身高度，物理像素）。
	std::vector<float> inkEff(result_.regions.size(), 0.f);
	// 每行在原图里的墨迹几何（面板物理像素）：重绘文字要按它落位，而不是按检测框
	// 加一圈内边距后"大概居中"。iconStartX >= 0 表示识别框从行首图标开始。
	std::vector<float> inkTopPx(result_.regions.size(), 0.f);
	std::vector<float> inkHeightPx(result_.regions.size(), 0.f);
	std::vector<float> inkLeftPx(result_.regions.size(), 0.f);
	std::vector<float> inkRightPx(result_.regions.size(), 0.f);
	std::vector<float> inkFullTopPx(result_.regions.size(), 0.f);
	std::vector<float> inkFullHeightPx(result_.regions.size(), 0.f);
	std::vector<int> iconStartX(result_.regions.size(), -1);
	{
		const size_t n = result_.regions.size();
		// 一律按墨迹高度定字号，不再用检测框高度：表格单元的框含内边距，框高参差不齐，
		// 用框高会把普通单元格误判成"标题"放大。
		// 像素阈值会漏掉字形最外圈的抗锯齿（实测 14px 中文只量到 12px）；
		// 固定补 1.5px 对大字号不够（40px 标题只补 3.7%，仍会小一圈），
		// 所以补偿量随墨迹高走：max(1.5, 6% 字身)。
		auto inkEdgePad = [](float inkH) { return std::max(1.5f, inkH * 0.08f); };
		std::vector<float> ik(n, 0.f);
		for (size_t i = 0; i < n; i++) {
			const auto& r = result_.regions[i];
			if (r.rotated) {
				// 斜排框的包围盒被角度撑高，按它估墨迹会把正文误判成标题；
				// 用检测框的真实行厚换算（行厚 ≈ 行高 + 两侧取样余量）。
				const RotatedRegion g = rotatedRegionGeometry(r, scaleX, scaleY);
				ik[i] = g.valid ? g.thick * 0.72f : 0.f;
			}
			else if (!r.vertical) {
				const LineInk li = estimateLineInk(srcImage_, imgW, imgH, r.x, r.y, r.w, r.h);
				if (li.ok && li.coreH >= 3.f) {
					// 西文细笔画被 40 灰度阈值吃掉的边缘比中文多（17px 的正文常只量到
					// 13px 墨迹），只补 1.5px 会让英文比原文小一号、字距也跟着紧。
					// 纯西文行额外补 2px；中文行保持原补偿。
					const float scriptPad = hasWideGlyph(r.text) ? 0.f : 2.f;
					inkTopPx[i] = (r.y + li.coreTop) * scaleY;
					inkHeightPx[i] = (li.coreH + inkEdgePad(li.coreH) + scriptPad) * scaleY;
					inkLeftPx[i] = (r.x + li.left) * scaleX;
					inkRightPx[i] = (r.x + li.right) * scaleX;
					inkFullTopPx[i] = (r.y + li.top) * scaleY;
					inkFullHeightPx[i] = (li.bottom - li.top) * scaleY;
					// 只有识别文字里确实带了「图标假字」前缀（之后会被删掉）才认这个分界；
					// 否则「用 Go 掌控桌面。」这类首字+空格的正常文本会被误当图标 → 旧字没盖住、
					// 新字又从分界处整行重画，看起来就是首字重复。
					if (li.iconStart >= 0 && !r.bullet && iconPrefixChars(r.text) > 0)
						iconStartX[i] = (int)std::floor(r.x) + li.iconStart;
					// 复杂背景（图片/彩色横幅上的标题）会把背景像素也算成墨迹，量出的"字高"
					// 比检测框还高。这种不可信的结果不能拿来定字号：按检测框高度估一个保守值，
					// 并把墨迹顶清零，让重绘分支改为在检测框内居中。
					// 注意：PP-OCRv6 的框并不总是带 15% 外扩，实测有 18px 框量出 16px 墨迹
					// （0.89×框高）。之前用 0.77×框高做上限，把这种**正常**测量判成背景，
					// 回退到 0.62×框高，中文就整体小一圈。上限按真实框高给到 1.08×。
					const float rawBoxH = std::max(1.f, r.h * scaleY);
					const bool plausible = inkHeightPx[i] >= rawBoxH * 0.30f
						&& inkHeightPx[i] <= rawBoxH * 1.08f;
					if (plausible) {
						ik[i] = inkHeightPx[i];
					}
					else {
						ik[i] = rawBoxH * 0.90f;
						inkHeightPx[i] = 0.f;
						inkTopPx[i] = 0.f;
					}
				}
				else {
					const float hEst = estimateInkHeight(srcImage_, imgW, imgH, r.x, r.y, r.w, r.h);
					ik[i] = (hEst + inkEdgePad(hEst) + (hasWideGlyph(r.text) ? 0.f : 2.f)) * scaleY;
					inkLeftPx[i] = r.x * scaleX;
					inkRightPx[i] = (r.x + r.w) * scaleX;
					inkFullTopPx[i] = r.y * scaleY;
					inkFullHeightPx[i] = r.h * scaleY;
				}
			}
			else {
				ik[i] = estimateInkHeight(srcImage_, imgW, imgH, r.x, r.y, r.w, r.h) * scaleY;
			}
			if (ik[i] < 3.f) ik[i] = std::max(1.f, r.h * scaleY) * 0.72f;
		}
		std::vector<float> sorted = ik;
		std::sort(sorted.begin(), sorted.end());
		// 标准中位数（偶数个取中间两数的平均）。sorted[n/2] 取偏上的值，
		// 偶数行中只要有一行大字，基准就会被抬高，可能将标题误判为正文。
		const float bodyRef = sorted.empty() ? 0.f
			: (sorted.size() % 2 ? sorted[sorted.size() / 2]
				: (sorted[sorted.size() / 2 - 1] + sorted[sorted.size() / 2]) * 0.5f);
		const float headingThresh = bodyRef * 1.45f;
		// 正文列宽 / 平均字宽的基准（只统计未达到「强标题」阈值的行，标题不会把基准抬高）。
		// 不采用 imgW 的固定比例作为「短行」标准：满宽为 765 的页面中，一个 366 px 的标题
		// 占 48%，会被 45% 的阈值漏掉；相对正文列宽判断才能不受缩放和留白影响。
		float bodyW = 0.f, bodyAdv = 0.f;
		{
			std::vector<float> ws, ads;
			for (size_t i = 0; i < n; ++i) {
				if (ik[i] >= headingThresh) continue;
				ws.push_back(result_.regions[i].w);
				const float em = textAdvanceUnits(result_.regions[i].text);
				if (em > 0.f) ads.push_back(result_.regions[i].w / em);
			}
			if (!ws.empty()) { std::sort(ws.begin(), ws.end()); bodyW = ws[ws.size() / 2]; }
			if (!ads.empty()) { std::sort(ads.begin(), ads.end()); bodyAdv = ads[ads.size() / 2]; }
		}
		// 英文标题常为粗体短行，字身比正文高 1.2~1.4 倍，达不到 1.45 的通用阈值；
		// 仅按该阈值，标题会被归为正文。因此还要求「字身更高」「相对正文列为短行」
		// 「平均字宽按比例变大」三项同时成立。单纯因升部、降部或括号而变高的正文行，
		// 字宽不会同步增大，不会被误判为标题。
		auto isHeading = [&](size_t i) {
			if (ik[i] < bodyRef * 1.18f) return false;
			if (ik[i] >= headingThresh) return true;
			const auto& r = result_.regions[i];
			if (r.text.size() > 40) return false;
			if (r.w > std::max(imgW * 0.45f, bodyW * 0.80f)) return false;
			const float em = textAdvanceUnits(r.text);
			const float adv = (em > 0.f) ? r.w / em : 0.f;
			return bodyAdv <= 0.f || adv >= bodyAdv * 1.15f;
		};
		// 正文基准用中位数而不是平均值：截图里常混着版本号、角标、表格小字，
		// 平均值会被这些小字拉低，导致整屏正文重绘偏小。中位数对少数小字不敏感。
		std::vector<float> bodyVals;
		bodyVals.reserve(n);
		for (size_t i = 0; i < n; i++) if (!isHeading(i)) bodyVals.push_back(ik[i]);
		int bodyN = (int)bodyVals.size();
		float bodyInk = bodyRef;
		if (bodyN > 0) {
			std::sort(bodyVals.begin(), bodyVals.end());
			bodyInk = bodyVals[bodyVals.size() / 2];
		}
		// 可读性下限：正文换算成字号后如果太小，按方块字 13px / 西文 12px 兜底。
		// 例外：整块**确实全是小字**（八成以上的正文行都在下限以下）时就按实际来 ——
		// 那种截图（整页密集小字）强行放大会全部溢出重叠。
		{
			const bool hasCjk = [&] {
				for (const auto& r : result_.regions)
					for (wchar_t c : r.text)
						if (c >= 0x3400 && c <= 0x9FFF) return true;
				return false;
			}();
			const float minReadPx = hasCjk ? 13.f : 12.f;
			const float bodyPx = bodyInk / (kCjkInkRatio * dpi);
			if (bodyPx > 0.f && bodyPx < minReadPx && bodyN > 0) {
				int tiny = 0;
				for (size_t i = 0; i < n; i++) {
					if (isHeading(i)) continue;
					if (ik[i] / (kCjkInkRatio * dpi) < minReadPx) ++tiny;
				}
				// 不到八成的小字 → 说明是"个别行偏小"，抬到可读下限
				if (tiny * 100 < bodyN * 80) bodyInk = minReadPx * kCjkInkRatio * dpi;
			}
		}
		// 每个段落自己的正文基准（同一段多行取中位）。和全局基准接近时仍统一到全局，
		// 保持一段正文一行大一行小的问题不回来；明显更小的独立段落（版本号、按钮等）
		// 保留自己的字身 —— 否则右侧空白一旦借给译文，它们会被全局正文基准放大到正文大小。
		std::vector<float> paraInk(n, bodyInk);
		for (size_t a = 0; a < n;) {
			size_t b = a + 1;
			while (b < n && result_.regions[b].para == result_.regions[a].para) ++b;
			std::vector<float> vals;
			for (size_t k = a; k < b; ++k) {
				const bool bh = result_.regions[k].bold && result_.regions[k].text.size() <= 40;
				if (!isHeading(k) && !bh) vals.push_back(ik[k]);
			}
			if (!vals.empty()) {
				std::sort(vals.begin(), vals.end());
				float med = (vals.size() % 2) ? vals[vals.size() / 2]
					: (vals[vals.size() / 2 - 1] + vals[vals.size() / 2]) * 0.5f;
				if (med >= bodyInk * 0.85f) med = bodyInk;
				for (size_t k = a; k < b; ++k) paraInk[k] = med;
			}
			a = b;
		}
		for (size_t i = 0; i < n; i++) {
			// 短行 + 粗体（Important 这类彩色小标题）也用自己的字身，不压回正文：
			// 原文识别结果是加粗/略大的，译文不该被全局正文基准抹平。
			const bool boldHeading = result_.regions[i].bold
				&& result_.regions[i].text.size() <= 40;
			// 只用实际墨迹高定字号。早先这里还给短行加了一条「框高 × 0.68」的兜底，
			// 检测框本身带 15% 外扩，14px 正文会被抬到 15.6px 以上（整屏字都偏大），
			// 标题框里裹着图标时更会被抬到两三倍。墨迹高已经跨引擎可比，不需要再兜。
			const bool head = isHeading(i) || boldHeading;
			headingFlag[i] = head ? 1 : 0;
			// 标题不补"西文阈值损失"的 2px：标题笔画更粗，阈值没吃那么多，
			// 再补会把 20px 的 Release Notes 画成 26px。
			const float headIk = hasWideGlyph(result_.regions[i].text) ? ik[i] : std::max(1.f, ik[i] - 2.f);
			hEff[i] = head ? headIk : paraInk[i];
			inkEff[i] = hEff[i];
		}
		// 表格里的"高个子"不是标题：标题独占一行，表格一行里有好几个格子。
		// 带图标的格子墨迹会被图标撑高，不压回正文就会比同排其他格子大一圈。
		for (size_t i = 0; i < n; i++) {
			if (!isHeading(i)) continue;
			const auto& a = result_.regions[i];
			// 明显是大标题（高度是正文的两倍以上）不可能和表格单元格同排：
			// 别把"图片横幅上的大标题"误当成表格高个子压回正文。
			if (a.h * scaleY > bodyInk * 2.2f) continue;
			for (size_t j = 0; j < n; j++) {
				if (j == i) continue;
				const auto& b = result_.regions[j];
				const float hh = std::max(1.f, std::min(a.h, b.h));
				if (std::fabs(b.y - a.y) <= hh * 0.5f) {
					hEff[i] = bodyInk;
					inkEff[i] = bodyInk;
					break;
				}
			}
		}
	}
	// 每个识别框的源文字色（取不到则 0）：紫标题、蓝链接、深色正文都按原文画，
	// 不再全用"按底色反相"的黑/白。
	std::vector<uint32_t> textColors(result_.regions.size(), 0);
	std::vector<std::vector<TextColorRun>> colorRuns(result_.regions.size());
	for (size_t i = 0; i < result_.regions.size(); ++i) {
		uint32_t c = 0;
		// 行首图标不参与取色：表格/侧栏的图标本身是彩色（蓝闪电、绿勾），
		// 混进样本会把后面的白字染成图标色。取色范围从文字起点开始。
		OcrRegion colorReg = result_.regions[i];
		if (!colorReg.rotated && i < iconStartX.size() && iconStartX[i] >= 0) {
			const float nr = colorReg.x + colorReg.w;
			const float nx = (float)iconStartX[i];
			if (nr > nx + 1.f) { colorReg.x = nx; colorReg.w = nr - nx; }
		}
		if (sampleTextColor(srcImage_, imgW, imgH, colorReg, c)) textColors[i] = c;
		// 一行里的彩色段（黑正文 + 蓝链接这类）：OCR 按源文字下标着色，
		// 翻译按相同相对位置近似映射。
		if (!headingFlag[i])
			sampleColorRuns(srcImage_, imgW, imgH, colorReg,
				textColors[i] ? textColors[i] : palFg_, colorRuns[i]);
		// 整行基本只有一种彩色（纯蓝链接行等）：把整行主色改成它，
		// 避免主色取样落到抗锯齿灰上导致"只有半行蓝"。
		for (const auto& run : colorRuns[i]) {
			if (run.b - run.a >= 0.55f) {
				textColors[i] = run.color;
				colorRuns[i].clear();
				break;
			}
		}
	}
	// 原文对齐检测：译文比原文短、装不满框时才有观感差别 —— 居中的标题要跟着居中、
	// 右对齐的日期/页码要跟着靠右。判据基于"**行与行之间的共识**"（只看单行的左右留白会被
	// 整段缩进 / 选区没框正带偏）：
	//   ① 整块是否居中：比较左边界/中线/右边界各自"最多有几行共用"，且左右两侧都明显内缩、
	//      内缩量接近 —— 三条都满足才整块居中。
	//   ② 否则逐行：贴"多行共用的左边界"→居左；贴多行共用的右边界、或顶到整块最右且明显短→居右；
	//      **其余一律居左**（不再逐行猜居中：那样一段左对齐的列表很容易被误判成居中）。
	std::vector<int> aligns(result_.regions.size(), 0);
	float blockLeftPx = 0.f;   // 整块的左边界（译文行首齐头用，见下面的翻译排版）
	{
		const size_t n = result_.regions.size();
		if (n > 0) {
			std::vector<float> ls(n), rs(n), cs(n);
			float minL = 1e9f, maxR = -1e9f;
			for (size_t i = 0; i < n; i++) {
				const auto& reg = result_.regions[i];
				ls[i] = reg.x * scaleX;
				rs[i] = (reg.x + reg.w) * scaleX;
				cs[i] = (ls[i] + rs[i]) * 0.5f;
				minL = std::min(minL, ls[i]);
				maxR = std::max(maxR, rs[i]);
			}
			const float blockW = std::max(1.f, maxR - minL);
			const float tol = std::max(2.f, blockW * 0.03f);      // 聚簇容差
			const float tolEdge = std::max(3.f, blockW * 0.05f);  // "同一列"的容差（OCR 框本就有几像素抖动）

			// 聚簇：返回每行所属簇 id；sizes 记录各簇大小（= 有多少行共用这条边）
			auto cluster = [tol](const std::vector<float>& v, std::vector<int>& sizes) {
				std::vector<int> id(v.size(), -1);
				sizes.clear();
				for (size_t i = 0; i < v.size(); i++) {
					if (id[i] >= 0) continue;
					const int cid = (int)sizes.size();
					int cnt = 0;
					for (size_t j = i; j < v.size(); j++) {
						if (id[j] < 0 && v[j] >= v[i] - tol && v[j] <= v[i] + tol) { id[j] = cid; ++cnt; }
					}
					sizes.push_back(cnt);
				}
				return id;
			};
			std::vector<int> szL, szR, szC;
			const auto idL = cluster(ls, szL);
			const auto idR = cluster(rs, szR);
			cluster(cs, szC);   // 中线簇只用于"整块居中"判定
			int bestL = 0, bestR = 0, bestC = 0;
			for (int s : szL) bestL = std::max(bestL, s);
			for (int s : szR) bestR = std::max(bestR, s);
			for (int s : szC) bestC = std::max(bestC, s);
			// ① 整块居中：中线共用的行数严格多于左右、至少两行，**再**加一道几何闸 ——
			//    左右两侧都要明显内缩、且内缩量接近。只靠中线聚簇不够：每行宽度差不多、
			//    左边界又被 OCR 抖成两个簇时，中线会挤成一簇，一整段左对齐的列表就被判成居中，
			//    译文每行都跟着缩进，看着就是"没对齐"（用户反馈的正是这个）。
			std::vector<float> lin(n), rin(n);
			for (size_t i = 0; i < n; i++) { lin[i] = ls[i] - minL; rin[i] = maxR - rs[i]; }
			std::sort(lin.begin(), lin.end());
			std::sort(rin.begin(), rin.end());
			const float medL = lin[n / 2], medR = rin[n / 2];
			const float insetMin = std::max(3.f, blockW * 0.06f);
			const bool symmetric = std::fabs(medL - medR) <= std::max(blockW * 0.10f, 6.f);
			const bool blockCentered = (bestC >= 2 && bestC > bestL && bestC > bestR)
				&& medL > insetMin && medR > insetMin && symmetric;
			// 整块左边界取**偏左分位**：多数行贴在这里；个别行因为圆点没被并进文字会偏右
			// 一两个字符宽，取中位数会被这种行带偏（一半行偏右时基准也跟着偏右）。
			{
				std::vector<float> lsorted = ls;
				std::sort(lsorted.begin(), lsorted.end());
				blockLeftPx = lsorted[n / 4];
			}

			for (size_t i = 0; i < n; i++) {
				if (blockCentered) { aligns[i] = 1; continue; }
				const float lineW = rs[i] - ls[i];
				const bool multiLeft = idL[i] >= 0 && szL[idL[i]] >= 2;
				const bool multiRight = idR[i] >= 0 && szR[idR[i]] >= 2;
				if (multiLeft) {
					aligns[i] = 0;                                   // 贴着多行共用的左边界
				}
				else if (multiRight || (maxR - rs[i] <= tolEdge && lineW < blockW * 0.85f)) {
					aligns[i] = 2;                                   // 多行共用右边界 / 顶右且不是满行
				}
				else {
					aligns[i] = 0;                                   // 其余一律居左，不再逐行猜居中
				}
			}
		}
	}

	// 翻译：文本仍按**段**翻（同一段的折行先拼起来，句子不会被切碎），排到画面上时**逐行落位** ——
	// 按原文每一行的宽度把整段译文切开，一行一段塞进各自的识别框，和识别模式看起来一模一样。
	// 斜排 / 竖排没有"行槽位"，退回整段一个可滚动文本框。
	if (translateMode_ && !reflow_ && !result_.regions.empty()) {
		// 面板整体保持透明（onCreated 里 setBg(0)）：只盖「原文文字所占的位置 ∪ 译文」，
		// 其余像素仍然露出原图。早先是把整层刷成采样纯色 —— 译文确实看得清了，可原图的
		// 图片、图标、表格线、留白全被抹平，用户没法拿译文和原图对照（反馈的正是这一点）。
		float pushDown = 0.f;        // 物理像素：同一栏里前面段落放不下时，后续段落整体下移的量
		float prevParaBottom = 0.f;  // 上一段原文的下沿（判断下一段是不是换了栏/区块）
		float maxBottom = 0.f;       // 物理像素：所有段落的最下沿（用于滚动范围）
		const size_t n = result_.regions.size();
		// 全块字身中位：判断"这段是不是大字标题"用
		float bodyInkAll = 0.f;
		{
			std::vector<float> vs;
			for (float v : inkEff) if (v >= 3.f) vs.push_back(v);
			std::sort(vs.begin(), vs.end());
			if (!vs.empty()) bodyInkAll = vs[vs.size() / 2];
		}
		std::vector<size_t> paras;   // 每段的段首 region 下标
		for (size_t k = 0; k < n; ++k)
			if (k == 0 || result_.regions[k].para != result_.regions[k - 1].para) paras.push_back(k);
		// —— 斜排的通用排版参数 ——
		// 每个 OCR 行是一个独立布局单元（保留识别出来的换行）。先为每行算：
		//   fSrc：原文这行的字号；
		//   s：译文要在"本行到下一行之间"放下，需要缩到原文的几成；
		// 再按原文字号把行分成"同字号组"，组内取统一缩放比。这样：
		//   · 同字号的 OCR 行译文大小一致（不会有的 16px、有的 33px）；
		//   · 标题/正文/照片角落的小字仍按各自原文大小分组，不会被拉平；
		//   · 缩放比按"到下一行的行距"算，译文优先缩，不靠占下一行的位置。
		struct RotLineFit {
			bool ok{ false };
			RotatedBlock block;
			float fSrc{ 0.f };     // 原文行厚换算出的字号（逻辑像素）
			float s{ 1.f };        // 为放进本行行距需要缩到的比例
			float pad{ 0.f };
			float fitW{ 0.f };
			float fitLimit{ 0.f };
		};
		std::vector<RotLineFit> rotFits(n);
		auto fitRotLine = [&](size_t k) -> RotLineFit {
			RotLineFit fit;
			const auto& r = result_.regions[k];
			if (!r.rotated || r.vertical) return fit;
			std::wstring t = r.displayText;
			if (t.empty()) return fit;
			if (r.bullet) { stripLeadingBullet(t); t = std::wstring(L"\u2022  ") + t; }
			fit.block = rotatedParagraphGeometry(result_.regions, k, k + 1, scaleX, scaleY);
			if (!fit.block.valid) return fit;
			const RotatedBlock& b = fit.block;
			fit.pad = std::clamp(b.thick * 0.12f, 1.5f, 6.f);
			fit.fitW = std::max(4.f, b.w - fit.pad * 2.f);
			const float fitH0 = std::max(4.f, b.h - fit.pad * 2.f);
			const float rad = b.deg * kPi / 180.f;
			const float cs = std::cos(rad), sn = std::sin(rad);
			// 借右侧空白：同一视觉行上、本行右边最近的文字块决定可用宽度；
			// 诗词/手写这种"一行后面大片留白"的版面，英文不用为了行宽硬缩成小字。
			float rightLimit = 1e9f;
			{
				const float curV = b.v0 + b.h * 0.5f;
				for (size_t q = 0; q < n; ++q) {
					if (q == k || !result_.regions[q].rotated || result_.regions[q].vertical) continue;
					float qMinU = 1e9f, qMaxU = -1e9f, qMinV = 1e9f, qMaxV = -1e9f;
					for (int c = 0; c < 4; ++c) {
						const float qx = result_.regions[q].quadX[c] * scaleX;
						const float qy = result_.regions[q].quadY[c] * scaleY;
						const float qu = qx * cs + qy * sn;
						const float qv = -qx * sn + qy * cs;
						qMinU = std::min(qMinU, qu); qMaxU = std::max(qMaxU, qu);
						qMinV = std::min(qMinV, qv); qMaxV = std::max(qMaxV, qv);
					}
					if (std::fabs((qMinV + qMaxV) * 0.5f - curV)
						> 0.5f * (b.h + (qMaxV - qMinV))) continue;
					if (qMinU > b.u0 + 1.f) rightLimit = std::min(rightLimit, qMinU);
				}
				// 面板右边界：按本行的 v 中心/上下沿反算 u 上限，保证旋转后的
				// 块 AABB 不越出面板（不能用 u 支撑点，那样斜排会在右下角戳出去）。
				const float margin = 14.f;
				const float vX = b.v0 + (sn < 0.f ? b.h : 0.f);
				const float vY = b.v0 + (cs > 0.f ? b.h : 0.f);
				float panelRightU = 1e9f;
				if (cs > 0.2f) panelRightU = std::min(panelRightU, (w - margin + vX * sn) / cs);
				if (sn > 0.2f) panelRightU = std::min(panelRightU, (h - margin - vY * cs) / sn);
				rightLimit = std::min(rightLimit, panelRightU);
			}
			fit.fitW = std::max(fit.fitW,
				std::min(rightLimit - b.u0 - fit.pad * 2.f - 4.f, 4000.f));
			// 本行到下一行顶的法线距离（没有下一行/下一行不是斜排时放开）
			float availH = 1e9f;
			if (k + 1 < n && result_.regions[k + 1].rotated && !result_.regions[k + 1].vertical) {
				float nextTop = 1e9f;
				for (int c = 0; c < 4; ++c) {
					const float nx = result_.regions[k + 1].quadX[c] * scaleX;
					const float ny = result_.regions[k + 1].quadY[c] * scaleY;
					nextTop = std::min(nextTop, -nx * sn + ny * cs);
				}
				if (nextTop > b.v0) availH = nextTop - b.v0;
			}
			fit.fitLimit = std::max(fitH0, availH - fit.pad * 2.f - 3.f);
			const float srcInk = std::max(3.f, b.thick * 0.72f);
			const bool srcWide = hasWideGlyph(r.text);
			const float srcRatio = srcWide ? kCjkInkRatio : kYaheiInkRatio;
			const bool trWide = hasWideGlyph(t);
			// 译文只缩不放：OCR 多大就最多多大，不为了"看着饱满"把字号加上去。
			const float scriptAdj = (!trWide && srcWide) ? 0.95f : 1.f;
			fit.fSrc = std::clamp(srcInk / (srcRatio * dpi) * scriptAdj, 6.f / dpi, 300.f / dpi);
			auto hAt = [&](float s) {
				const float measureW = std::max(4.f, fit.fitW - 8.f);
				const float hgt = measureTextHeight(t, fit.fSrc * s, measureW / dpi, dpi, r.bold);
				return hgt > 0.f ? hgt : 0.f;
			};
			// 可读下限：字号不低于 8 逻辑像素；比例不低于 0.40。
			const float sMin = std::clamp(8.f / std::max(1.f, fit.fSrc), 0.40f, 1.f);
			float s = 1.f;
			if (hAt(1.f) > fit.fitLimit) {
				float lo = sMin, hi = 1.f;
				for (int it = 0; it < 18; ++it) {
					const float mid = (lo + hi) * 0.5f;
					if (hAt(mid) <= fit.fitLimit) { lo = mid; s = mid; }
					else hi = mid;
				}
				s = std::max(sMin, lo);
			}
			fit.s = s;
			fit.ok = true;
			return fit;
		};
		for (size_t k = 0; k < n; ++k) rotFits[k] = fitRotLine(k);
		// 同字号组：组内取最小缩放比（能放下最长的那行），整组用同一个字号。
		std::vector<float> rotScale(n, 0.f);
		for (size_t k = 0; k < n; ++k) {
			if (!rotFits[k].ok) continue;
			float s = rotFits[k].s;
			for (size_t q = 0; q < n; ++q) {
				if (!rotFits[q].ok) continue;
				if (std::fabs(rotFits[q].fSrc - rotFits[k].fSrc)
					> std::max(1.2f, rotFits[k].fSrc * 0.18f)) continue;
				s = std::min(s, rotFits[q].s);
			}
			rotScale[k] = s;
		}
		size_t paraIdx = 0;
		while (paraIdx < paras.size()) {
			// 本段范围 [i, j)：同 para 的行算一段（段落归并在 ocrResultMergedToLines 里做）
			size_t i = paras[paraIdx];
			size_t j = (paraIdx + 1 < paras.size()) ? paras[paraIdx + 1] : n;
			const auto& reg = result_.regions[i];
			// 竖排：连续的几列在语义上是"一块竖排文字"，一列一个框会互相压住 —— 合并成一块，
			// 一列一行。横排段落不受影响。
			std::vector<std::pair<size_t, size_t>> vcols;
			if (reg.vertical) {
				vcols.emplace_back(i, j);
				while (paraIdx + 1 < paras.size() && result_.regions[paras[paraIdx + 1]].vertical) {
					++paraIdx;
					const size_t ni = paras[paraIdx];
					const size_t nj = (paraIdx + 1 < paras.size()) ? paras[paraIdx + 1] : n;
					vcols.emplace_back(ni, nj);
					j = nj;
				}
			}
			++paraIdx;
			// 圆点：引擎识别到的直接用，漏掉的从原图像素里找回
			bool bullet = reg.bullet;
			float bulletX = -1.f;   // 像素里找到的圆点左边界（image 像素）：排版按它左对齐
			// 编号条目（1. / 2) …）的编号后面常有一个句点——像素找圆点会把它误认成条目圆点，
			// 再在译文前补一个「•」，变成「1. • …」。已有编号的行不做像素补圆点。
			if (!bullet && !reg.rotated && !reg.vertical && !startsWithOrderedMarker(reg.text))
				bulletX = ocr::leadingBulletDotX(srcImage_, imgW, imgH, reg.x, reg.y, reg.h);
			if (bulletX >= 0.f) bullet = true;
			std::wstring text;
			if (!vcols.empty()) {
				// 竖排块：一列一行
				for (const auto& col : vcols) {
					std::wstring line = result_.regions[col.first].displayText;
					if (line.empty()) {
						for (size_t k = col.first; k < col.second; ++k) line += result_.regions[k].text;
					}
					if (line.empty()) continue;
					if (!text.empty()) text += L'\n';
					text += line;
				}
			}
			else {
				text = reg.displayText;
				// 没有译文（目标语言与原文相同，或这一行没翻回来）：保持截图原样，不重绘原文，
				// 免得和原图叠成重影。
				if (text.empty()) continue;
				if (bullet) {
					// 圆点自己补：引擎对“•”保留/丢弃不一致，补上后所有条目左端才在同一列
					stripLeadingBullet(text);
					text = std::wstring(L"\u2022  ") + text;   // 圆点后留两个空格：和正文拉开一点
				}
			}
			const float py = reg.y * scaleY;
			const float ph = (hEff[i] > 0.f) ? hEff[i] : std::max(1.f, reg.h * scaleY);
			float rightMost = (reg.x + reg.w) * scaleX;   // 段内最右（段宽按它算）
			float bottomMost = (reg.y + reg.h) * scaleY;  // 段内最下（可用高度按它算）
			for (size_t k = i + 1; k < j; ++k) {
				const auto& rk = result_.regions[k];
				rightMost = std::max(rightMost, (rk.x + rk.w) * scaleX);
				bottomMost = std::max(bottomMost, (rk.y + rk.h) * scaleY);
			}
			// 译文和原文一模一样（目标语言等于原文，或引擎把原文原样返回）：这一段本来就不用改。
			// 什么都不画 —— 否则等于把原图上的字重新描一遍，底色块/字号/行距都会和原图错位，
			// 多栏多区块的页面看起来就是"整页错乱"。
			{
				std::wstring srcJoined;
				for (size_t k = i; k < j; ++k) srcJoined += result_.regions[k].text;
				if (comparableText(text) == comparableText(srcJoined)) {
					prevParaBottom = bottomMost;
					continue;
				}
			}
			const bool wide = hasWideGlyph(text);
			const bool srcWide = hasWideGlyph(reg.text);
			// 字号完全沿用 OCR 原位的口径：先按行框定一个字号，再像 OcrText 那样按真实排版尺寸缩进框里。
			// 这样翻译出来的大小和 OCR 结果一一对应（标题大、正文小），只是换了语言。
			const float srcBoxH = (hEff[i] > 0.f) ? hEff[i] : std::max(1.f, reg.h * scaleY);
			const float srcBoxW = std::max(1.f, reg.w * scaleX);
			const float srcInkRatio = srcWide ? kCjkInkRatio : kYaheiInkRatio;
			const float srcVFill = srcWide ? kCjkVFill : 1.f;
			float f = std::clamp(srcBoxH * srcVFill / (srcInkRatio * dpi), 7.f / dpi, 300.f / dpi);
			{
				float nw = 0.f, nh = 0.f;
				if (measureTextSize(reg.text, f, dpi, reg.bold, nw, nh)) {
					const float inkH = f * dpi * srcInkRatio;
					const float s = std::min(nw > 0.f ? srcBoxW / nw : 1.f,
						inkH > 0.f ? srcBoxH * srcVFill / inkH : 1.f);
					f *= std::clamp(s, 0.5f, 1.f);
				}
			}
			// 译文只缩不放：西文→中文不再加字号，OCR 多大最多画多大。
			const float scriptAdj = (!wide && srcWide) ? 0.95f : 1.f;
			const float fLogical = std::max(7.f / dpi, f * scriptAdj);
			// 段内所有行统一按该段宽度重排。若逐行贴回原行槽位，译文会继承原行折行的
			// 参差右边界，导致一段三行的正文被拆成三条短行、右侧出现大块空白。
			// 段首对齐：整段用**第一行**的起点（续行的缩进是同一段的折行，不能再带出来）；
			// 圆点没被并进文字的行会偏出一两个字符宽，按整块左边界吸一下。
			float px = reg.x * scaleX;
			// 竖排多列会并成一块横排译文：整块左沿取最左列（reg 是最右列），宽度才能覆盖全部列。
			if (!vcols.empty())
				for (size_t k = i; k < j; ++k) px = std::min(px, result_.regions[k].x * scaleX);
			if (bulletX >= 0.f) px = bulletX * scaleX;   // 圆点是从像素里找回来的：条目左端按圆点列对齐
			else if (aligns[i] == 0 && px > blockLeftPx && px - blockLeftPx <= 3.0f * fLogical * dpi)
				px = blockLeftPx;
			const float pw = std::max(1.f, rightMost - px);
			// 中文译文按原段落的墨迹宽度折行，避免比原文宽出一圈。
			// 英文等西文译文不按原段宽度折行：西文通常比中文长，限制为原段宽度会产生过多换行，
			// 只能通过缩小字号容纳，影响可读性。西文改为利用右侧空白加宽折行，
			// 右侧有其他文字时停在其左边界。
			float boxWidth = pw;
			if (!wide) {
				float rightLimit = w;
				float ux0 = reg.x, uy0 = reg.y, ux1 = reg.x + reg.w, uy1 = reg.y + reg.h;
				for (size_t k = i + 1; k < j; ++k) {
					const auto& rk = result_.regions[k];
					ux0 = std::min(ux0, rk.x); uy0 = std::min(uy0, rk.y);
					ux1 = std::max(ux1, rk.x + rk.w); uy1 = std::max(uy1, rk.y + rk.h);
				}
				for (size_t k = 0; k < n; ++k) {
					if (k >= i && k < j) continue;
					const auto& o = result_.regions[k];
					const float ox = o.x * scaleX;
					if (ox <= px + 0.5f) continue;   // 只看右侧的文本
					const float oy0 = o.y * scaleY, oy1 = (o.y + o.h) * scaleY;
					if (std::min(oy1, bottomMost) - std::max(oy0, py) <= 0.f) continue;
					rightLimit = std::min(rightLimit, ox);
				}
				// 再按原图像素确认右侧空白里没有未参与 OCR 的图形（红圆/图标/图片）。
				{
					const float limitImg = std::min((float)imgW,
						rightLimit / std::max(0.0001f, scaleX));
					const float safeImg = blankRightLimit(srcImage_, imgW, imgH,
						ux0, uy0, ux1 - ux0, uy1 - uy0, limitImg);
					rightLimit = std::min(rightLimit, safeImg * scaleX);
				}
				// 借右侧空白要有限度：多栏 / 多区块版式里"右边没字"往往只是这一栏自己的留白，
				// 一直借到面板右沿就会横跨到别的栏上 —— 表现为一条横贯全宽的底色带把原图盖掉。
				const float borrowCap = std::max(pw * 1.6f, pw + 8.f * fLogical * dpi);
				rightLimit = std::min({ rightLimit, (float)w, px + borrowCap });
				boxWidth = std::max(pw, rightLimit - px);
			}
			// 加粗只给整段都是大字的段落：OCR 把标题和正文并成一段时，不能因为首行是标题
			// 就把整段都加粗（否则正文看着比标题还重）
			bool paraBold = false;
			if (reg.bold) {
				if (j - i == 1) paraBold = true;
				else {
					std::vector<float> pis;
					for (size_t t = i; t < j; ++t) if (inkEff[t] >= 3.f) pis.push_back(inkEff[t]);
					std::sort(pis.begin(), pis.end());
					const float pi = pis.empty() ? 0.f : pis[pis.size() / 2];
					paraBold = pi > 3.f && bodyInkAll > 3.f && pi > bodyInkAll * 1.2f;
				}
			}
			// 先确定这一段的排版路径：逐行原位落位才需要按"目标文字的墨迹高"重算字号；
			// 竖排/斜排整段块仍按整段高度折行。
			bool verticalPara = false;
			for (size_t k = i; k < j; ++k) {
				if (result_.regions[k].vertical) { verticalPara = true; break; }
			}
			RotatedBlock rotBlock;
			bool rotatedBlock = false;
			if (!verticalPara) {
				rotBlock = rotatedParagraphGeometry(result_.regions, i, j, scaleX, scaleY);
				rotatedBlock = rotBlock.valid;
				if (rotatedBlock) {
					for (size_t k = i; k < j; ++k)
						if (!result_.regions[k].rotated) { rotatedBlock = false; break; }
				}
			}
			bool perLine = !verticalPara && !rotatedBlock;
			bool forceBlock = false;   // 横排逐行也塞不下：整段折行兜底，不截断

			// 目标文字的字号根据目标语言自身的真实字形轮廓反推，不沿用源语言的 kInk 系数：
			// 西文墨迹比约 0.8、中文约 0.96，混用会系统性偏大或偏小。
			// 探测字号取 32 px，避免 10 px 小字号下的字形度量取整影响斜体、抗锯齿和宽高比判断。
			const float availH = std::max(1.f, bottomMost - py);
			const wchar_t* trFamily = wide ? L"Microsoft YaHei UI" : L"Segoe UI";
			float fDraw = fLogical;
			float trProbeW = 0.f;
			{
				const float wantInk = (hEff[i] > 1.f) ? hEff[i] : srcBoxH;
				const TranslationFontFit fit = fitTranslationFontToInk(
					text, wantInk, dpi, paraBold, trFamily);
				if (fit.fontSize > 0.f) {
					fDraw = fit.fontSize;
					trProbeW = fit.probeInkW;
				}
			}
			float measured = measureTextHeight(text, fDraw, boxWidth / dpi, dpi, paraBold, trFamily);
			// 逐行落位由 OcrText 按每个行框的墨迹高单独收口，不再先拿"整段文本框行高"
			// 和原文墨迹高相比预缩一次。以前这一步把 13~14px 的中文字压到 9~11px，
			// 然后再按行框缩第二次，小图上就只剩一小撮字。
			if (wide && !perLine) {
				const float minF = 8.f / dpi;
				for (int it = 0; it < 3 && measured > availH && fDraw > minF; ++it) {
					const float next = std::max(minF, fDraw * (availH / measured) * 0.97f);
					if (next >= fDraw - 0.01f) break;
					fDraw = next;
					measured = measureTextHeight(text, fDraw, boxWidth / dpi, dpi, paraBold, trFamily);
				}
			}
			// 这一段自己的底色：按**本段原文的包围盒**（多行并成一块，逐段取色）采外圈中位色，
			// 与 OCR 原位覆盖同一套取色口径 —— 深底/彩色背景上才不会糊一块白板。
			uint32_t paraBg = palBg_, paraFg = palFg_;
			float ox0 = reg.x, oy0 = reg.y, ox1 = reg.x + reg.w, oy1 = reg.y + reg.h;
			for (size_t k = i + 1; k < j; ++k) {
				const auto& rk = result_.regions[k];
				ox0 = std::min(ox0, rk.x); oy0 = std::min(oy0, rk.y);
				ox1 = std::max(ox1, rk.x + rk.w); oy1 = std::max(oy1, rk.y + rk.h);
			}
			int br = 0, bgc = 0, bbc = 0;
			if (regionBg(srcImage_, imgW, imgH, ox0, oy0, ox1 - ox0, oy1 - oy0, br, bgc, bbc)) {
				paraBg = ((uint32_t)br << 24) | ((uint32_t)bgc << 16) | ((uint32_t)bbc << 8) | 0xFFu;
				const int lum = (br * 299 + bgc * 587 + bbc * 114) / 1000;
				paraFg = (lum > 150) ? 0x14181CFF : 0xF8FBFBFF;
			}
			if (i < textColors.size() && textColors[i]) paraFg = textColors[i];
			// 译文同样要过对比度关：底色深时译文用近白，别跟着原文字色一起沉下去
			paraFg = Util::readableTextColor(paraBg, paraFg);
			const float fDrawPx = fDraw * dpi;
			// pushDown 只服务于"同一栏里前一段变高"。下一段的起点跑到上一段原文下沿之上，
			// 说明已经换栏 / 换区块了：这时还带着上一栏的顺延量，就会把这一栏整个推下去，
			// 多栏页面越往下越歪 —— 这正是"多布局翻译错乱"的成因之一。
			// 换栏/回到上方 → 重置；另外如果这一段起点已经在「上一段译文的实际下沿」之下
			// （多栏文章后面另起的图片说明/天气框等，隔着一大块空白），也不再带着上一栏
			// 顺延量 —— 否则后面的独立版块会被整体推下去、压在自己的边框上。
			if (pushDown > 0.f && (py + 1.f < prevParaBottom
				|| py >= prevParaBottom + pushDown + 2.f)) pushDown = 0.f;
			const float top = py + pushDown;
			float contentBottom = top;   // 译文内容的最下沿（滚轮范围 + 后续段落下移量都用它）

			// —— 逐行落位：和识别模式**完全一致** ——
			// 识别模式是一行文字一个 OcrText、按行框贴住原文（斜排的行跟着原文旋转）；
			// 翻译以前整段一个框，落点必然对不上。这里把整段译文按原文各行的长度切开，
			// 一行一段塞进各自的行框，用同一个 OcrText 排版。
			if (perLine) {
				const size_t lineCount = j - i;
				// 每行的行框：斜排取四点的基线长度/行厚（跟原文角度走），横排取框宽/框高；
				// 宽高都去掉识别框留白（0.115 与识别模式同一套系数）。
				struct LineSlot {
					float len{ 0.f };    // 基线长度（物理像素）
					float thick{ 0.f };  // 行厚
					float pad{ 0.f };
					float ext{ 0.f };    // 可用的横向长度：原文行长度 ∪ 右侧空白（译文比原文长时借右侧）
					RotatedRegion rot{}; // 斜排几何（rot.valid=false 表示横排）
				};
				std::vector<LineSlot> slots(lineCount);
				for (size_t k = 0; k < lineCount; ++k) {
					const auto& rk = result_.regions[i + k];
					LineSlot& slot = slots[k];
					slot.rot = rotatedRegionGeometry(rk, scaleX, scaleY);
					slot.len = slot.rot.valid ? slot.rot.len : std::max(1.f, rk.w * scaleX);
					slot.thick = slot.rot.valid ? slot.rot.thick : std::max(1.f, rk.h * scaleY);
					slot.pad = std::min(slot.len, slot.thick) * 0.115f;
					// 这一行右边还有多少空白可以借：只看**同一视觉行**上的其它识别框。
					// 斜排的包围盒很高（被角度撑开），按包围盒判会把上下相邻的行也当成"右边有字"，
					// 所以用旋转后的**行厚**和行中心来判断。
					const float lineStart = rk.x * scaleX;
					const float lineCy = slot.rot.valid ? slot.rot.cy : (rk.y + rk.h * 0.5f) * scaleY;
					float rightLimit = w;
					for (size_t o = 0; o < n; ++o) {
						if (o >= i && o < j) continue;
						const auto& orr = result_.regions[o];
						const float oxw = orr.x * scaleX;
						if (oxw <= lineStart + 0.5f) continue;
						const RotatedRegion og = rotatedRegionGeometry(orr, scaleX, scaleY);
						const float oCy = og.valid ? og.cy : (orr.y + orr.h * 0.5f) * scaleY;
						const float oThick = og.valid ? og.thick : std::max(1.f, orr.h * scaleY);
						if (std::fabs(oCy - lineCy) > 0.5f * (slot.thick + oThick)) continue;
						rightLimit = std::min(rightLimit, oxw);
					}
					// 右侧空白可以借，但先用原图像素确认那一带确实是空白（没有红圆/图标/图片
					// 这类没有识别框的图形）。这样既不会压到旁边的图形，也不会让「右边明明
					// 全是空的」的正文还被行宽硬缩得比标题小一大截。
					if (slot.rot.valid) {
						slot.ext = std::max(slot.len, std::max(1.f, rightLimit - lineStart));
					}
					else {
						const float limitImg = std::min((float)imgW,
							rightLimit / std::max(0.0001f, scaleX));
						const float safeImg = blankRightLimit(srcImage_, imgW, imgH,
							rk.x, rk.y, rk.w, rk.h, limitImg);
						slot.ext = std::max(slot.len, safeImg * scaleX - lineStart);
					}
				}
				// 字号上限：整段译文放不进这些行槽位的总长度时，按目标文字的真实墨迹宽度
				// 等比例收字号；不再用包含行距/尾随空白的 TextBox 行宽去估。
				float fLine = fDraw;
				{
					const float minRead = hasWideGlyph(text) ? 13.f : 11.f;
					float totalCap = 0.f;
					for (const auto& sl : slots) totalCap += std::max(1.f, sl.ext - sl.pad * 2.f);
					if (totalCap > 1.f && fLine > 0.f && trProbeW > 0.f) {
						const float totalW = trProbeW * fLine / kOcrFontProbe;
						if (totalW > totalCap)
							fLine = std::max(std::max(minRead, 7.f / dpi), fLine * (totalCap / totalW));
					}
				}
				// 切分：按原文每一行的长度切，最多 lineCount 段；最后一行兜住剩余全文，
				// 放不下就按可读性下限缩到这一行放得下；再放不下退回整段折行（不截断）。
				std::vector<std::tuple<std::wstring, int, float>> segs;   // <文本, 槽位, 字号>
				{
					auto widthOf = [&](const std::wstring& s, float fs) {
						float w = 0.f, h = 0.f;
						return measureTextSize(s, fs, dpi, paraBold, w, h, trFamily) ? w : 1e9f;
					};
					const float minRead = hasWideGlyph(text) ? 13.f : 11.f;
					size_t pos = 0;
					for (size_t slot = 0; slot < lineCount && pos < text.size(); ++slot) {
						const LineSlot& ls = slots[slot];
						const float limit = std::max(4.f, ls.ext - ls.pad * 2.f);
						if (slot + 1 == lineCount) {
							// 最后一行：剩余全文都放这里，先缩字号（到可读下限），还放不下退回整段折行
							std::wstring rest = text.substr(pos);
							float fs = fLine;
							while (fs > minRead && widthOf(rest, fs) > limit) {
								const float next = std::max(minRead, fs * 0.92f);
								if (next >= fs - 0.01f) break;
								fs = next;
							}
							// 单行标签（按钮/胶囊/菜单项）：宁可再缩一点也要留在这个控件内部，
							// 不能触发整段折行 —— 胶囊按钮折成两行会溢出背景、盖到别的控件。
							// 下限取原字号的 45%（且不小于 8px），仍保证可读。
							if (lineCount == 1 && widthOf(rest, fs) > limit) {
								const float hardMin = std::max(8.f, fDraw * 0.45f);
								while (fs > hardMin && widthOf(rest, fs) > limit) {
									const float next = std::max(hardMin, fs * 0.92f);
									if (next >= fs - 0.01f) break;
									fs = next;
								}
							}
							if (widthOf(rest, fs) > limit) {
								// 不截断：这一段落回整段排版（按段宽自然折行、往下顺延），
								// 完整译文一条不少地画出来。
								forceBlock = true;
								break;
							}
							segs.emplace_back(rest, (int)slot, fs);
							pos = text.size();
							break;
						}
						size_t lo = 0, hi = text.size() - pos;
						while (lo < hi) {
							const size_t mid = (lo + hi + 1) / 2;
							if (widthOf(text.substr(pos, mid), fLine) <= limit) lo = mid;
							else hi = mid - 1;
						}
						size_t take = (lo > 0) ? lo : 1;   // 至少切一个字，否则死循环
						// 断点回退：别把西文单词劈开（最多回退十来个字）
						if (pos + take < text.size() && take > 1) {
							size_t back = take;
							for (int n = 0; n < 12 && back > 1; ++n, --back) {
								const wchar_t next = text[pos + back];
								const wchar_t prev = text[pos + back - 1];
								if (next == L' ' || prev == L' ' || prev == L'\t'
									|| wcschr(L"，。、；：！？,.;:!?)）】」』", prev) != nullptr)
									break;
							}
							if (back >= take / 2) take = back;
						}
						segs.emplace_back(text.substr(pos, take), (int)slot, fLine);
						pos += take;
					}
				}
				if (forceBlock) {
					segs.clear();
					perLine = false;   // 交给下面的整段兜底：按段宽折行 + pushDown，不截断
				}
				// 原文每一行都要盖住（译文更短时，剩下的原字也在块下面）。块始终按**原文位置**铺：
				// 它盖的是截图里的原文，译文往下顺延时原文位置没动。
				// 走整段兜底时由兜底路径统一铺一块大底，这里不再逐行铺（避免重复节点）。
				if (!forceBlock) {
					for (size_t k = 0; k < lineCount; ++k) addOcrBgBlock(result_.regions[i + k], paraBg);
				}
				// 建节点：一行一个 OcrText（与识别模式同一个类、同一套行框对齐）
				for (auto& seg : segs) {
					const std::wstring& s = std::get<0>(seg);
					if (s.empty()) continue;
					const size_t slotIdx = (size_t)std::get<1>(seg);
					const float fSeg = std::get<2>(seg);
					const OcrRegion& base = result_.regions[i + slotIdx];
					const LineSlot& slot = slots[slotIdx];
					const size_t colorIdx = i + slotIdx;
					const float fitWpx = std::max(1.f, slot.ext - slot.pad * 2.f);
					// 行高不再用 slot.thick - 2*pad：检测框的 15% 外扩是给背景采样留的，
					// 它的 0.115 再双倍扣掉后只剩 10px 左右，小图译文会被硬缩成 9px。
					// 与识别分支同一口径，直接用原文的真实墨迹高（hEff）作为译文行框高。
					const float fitHpx = (!slot.rot.valid && colorIdx < hEff.size() && hEff[colorIdx] > 1.f)
						? hEff[colorIdx]
						: std::max(1.f, slot.thick - slot.pad * 2.f);
					float boxL = 0.f, boxT = 0.f;
					float rotCx = 0.f, rotCy = 0.f;
					if (slot.rot.valid) {
						// 斜排：绕"原文行框中心"旋转；文字比原文长/短时沿基线把中心挪开，
						// 让文字仍从原文行首起排（否则会以行中心为轴往两边长）。
						float segW = 0.f, segH = 0.f;
						if (!measureTextSize(s, fSeg, dpi, paraBold, segW, segH)) segW = slot.len;
						const float drawnW = std::min(segW, fitWpx);
						const float rad = slot.rot.deg * kPi / 180.f;
						const float along = (drawnW - slot.len) * 0.5f;
						rotCx = slot.rot.cx + along * std::cos(rad);
						rotCy = slot.rot.cy + along * std::sin(rad) + pushDown;
						boxL = rotCx - fitWpx * 0.5f;
						boxT = rotCy - fitHpx * 0.5f;
					}
					else {
						boxL = base.x * scaleX + slot.pad;
						boxT = base.y * scaleY + slot.pad + pushDown;
					}
					const uint32_t segRaw = (colorIdx < textColors.size() && textColors[colorIdx])
						? textColors[colorIdx] : paraFg;
					// 逐行译文也过一遍对比度：这一行底色若和整段不同，浅字可能又沉下去
					const uint32_t segFg = Util::readableTextColor(paraBg, segRaw);
					// 字重跟 OCR 结果逐行一致：OCR 没判粗的行，译文也不加粗。
					const bool segBold = result_.regions[colorIdx].bold;
					auto* lineBox = newOcrText(fitWpx, fitHpx, boxL, boxT, boxL / dpi, boxT / dpi, segFg, segBold);
					// 译文只缩不放，且宽度严格压在识别行内，不能压到旁边的图形上。
					lineBox->strictWidth = true;
					if (slot.rot.valid) {
						lineBox->rotated = true;
						lineBox->rotDeg = slot.rot.deg;
						lineBox->rotCx = rotCx;
						lineBox->rotCy = rotCy;
					}
					const bool wideSeg = hasWideGlyph(s);
					const wchar_t* segFamily = wideSeg ? L"Microsoft YaHei UI" : L"Segoe UI";
					lineBox->setFontFamily(segFamily);
					// 也按目标文字的实际轮廓量墨迹高，不再用固定的中文 0.96 / 西文 0.8 系数。
					float il = 0.f, it = 0.f, iw = 0.f, ih = 0.f;
					if (measureTextInk(s, fSeg, dpi, segBold, il, it, iw, ih, segFamily)
						&& ih > 0.f && std::isfinite(ih))
						lineBox->inkH = ih;
					else
						lineBox->inkH = fSeg * dpi * (wideSeg ? kCjkInkRatio : kYaheiInkRatio);
					lineBox->vFill = 1.f;
					lineBox->align = 0;   // 译文从行首起排
					lineBox->setFontSize(fSeg);
					lineBox->setText(s);
					editors.push_back(lineBox);
					trBoxes_.push_back(lineBox);
					trTops_.push_back(boxT);
					contentBottom = std::max(contentBottom, boxT + fitHpx);
				}
			}
			if (rotatedBlock) {
				// 通用做法：每个 OCR 行一块，字号来自原文行厚；同字号组用同一个缩放比
				// （见上面的 rotFits/rotScale），块高按"到下一行的行距"控制。
				const RotLineFit& rf = rotFits[i];
				const float rad = rotBlock.deg * kPi / 180.f;
				const float cs = std::cos(rad), sn = std::sin(rad);
				const float pad = rf.ok ? rf.pad : std::clamp(rotBlock.thick * 0.12f, 1.5f, 6.f);
				const float fitW = rf.ok ? rf.fitW : std::max(4.f, rotBlock.w - pad * 2.f);
				const float fBlock = rf.ok
					? rf.fSrc * (rotScale[i] > 0.f ? rotScale[i] : rf.s)
					: std::max(8.f, rotBlock.thick * 0.72f / (kCjkInkRatio * dpi));
				auto heightAt = [&](float fs) {
					// 量宽比文本框实际内容宽再收 8px：Yoga 会把宽度吸附到整像素、
					// TextBox 的内容区也可能略窄；按名义宽度量会少算一行，最后一行被裁。
					const float measureW = std::max(4.f, fitW - 8.f);
					const float hgt = measureTextHeight(text, fs, measureW / dpi, dpi, paraBold);
					return hgt > 0.f ? hgt : 0.f;
				};
				const float need = heightAt(fBlock);
				const float blockH = std::max(rotBlock.h, need + pad * 2.f + 3.f);
				const float blockW = rf.ok ? std::max(rotBlock.w, rf.fitW + pad * 2.f) : rotBlock.w;
				const float boxW = std::max(4.f, blockW - pad * 2.f);
				const float boxH = std::max(4.f, blockH - pad * 2.f);
				const float uC = rotBlock.u0 + blockW * 0.5f;
				const float vC = rotBlock.v0 + blockH * 0.5f;
				const float bcx = uC * cs - vC * sn;
				const float bcy = uC * sn + vC * cs;
				// 本块一块底色：盖住该行原文，并给加高后的译文垫底。
				const float bgPad = std::clamp(rotBlock.thick * 0.06f, 2.f, 4.f);
				addBgRotatedBlock(bcx, bcy, blockW + bgPad * 2.f, blockH + bgPad * 2.f,
					rotBlock.deg, paraBg);
				auto* box = body->makeChild<OcrBlockText>();
				box->setFontFamily(L"Microsoft YaHei UI");
				box->setPositionType(Ling::Position::Absolute);
				box->setPosition(Ling::Edge::Left, (bcx - boxW * 0.5f) / dpi);
				box->setPosition(Ling::Edge::Top, (bcy - boxH * 0.5f) / dpi);
				box->setSize(boxW / dpi, boxH / dpi);
				box->setPadding(0.f);
				box->setAutoSize(false);
				box->setScrollBarVisible(false);
				box->setMouseSelectionEnabled(false);
				box->setSelectionBgColor(0x1890FFFF);
				box->setSelectionTextColor(0xFFFFFFFF);
				box->setColor(paraFg);
				if (result_.regions[i].bold) box->setBold(true);
				box->setFontSize(fBlock);
				box->setText(text);
				box->blockDeg = rotBlock.deg;
				editors.push_back(box);
				// 滚动范围/内容底按旋转后的轴对齐包围盒算
				const float ca = std::fabs(cs), sa = std::fabs(sn);
				const float ey = boxW * 0.5f * sa + boxH * 0.5f * ca;
				trBoxes_.push_back(box);
				trTops_.push_back(bcy - ey);
				contentBottom = std::max(contentBottom, bcy + ey);
				prevParaBottom = bottomMost;
				maxBottom = std::max(maxBottom, contentBottom);
				continue;
			}
			if (!perLine) {
				// 竖排：字号缩到整段能放进列高为止，但有可读性下限（缩到看不清就没有意义了）；
				// 宽框仍按"西文借右侧空白"来（列宽只有几十像素，硬塞会把字号压到看不清）。
				// 字号上限按**列宽**定：竖排的"墨迹高"是整列的高度，按它算会得出几百像素的字号，
				// 再缩就一路缩到下限、字小得看不清。
				if (verticalPara) {
					fDraw = std::min(fDraw, std::max(12.f, pw * 0.55f));
					const float minRead = hasWideGlyph(text) ? 13.f : 11.f;
					for (int it = 0; it < 8; ++it) {
						measured = measureTextHeight(text, fDraw, boxWidth / dpi, dpi, paraBold, trFamily);
						if (measured <= availH || fDraw <= minRead) break;
						const float next = std::max(std::min(minRead, fDraw),
							fDraw * (availH / measured) * 0.97f);
						if (next >= fDraw - 0.01f) break;
						fDraw = next;
					}
					measured = measureTextHeight(text, fDraw, boxWidth / dpi, dpi, paraBold, trFamily);
				}
				// —— 整段兜底：竖排（一个字一行，没有行框）或者译文比原文长（逐行塞不下）——
				// 译文按原文段宽折行，放不下就往下顺延，后面的段落跟着整体下移。
				// 行距：让译文整段占据**原文这一段的高度**（n 行译文 → 每行 = 段高 / n）。
				const float oneLine = measureTextHeight(L"Hg", fDraw, 1e5f, dpi, paraBold, trFamily);
				const int trLines = (oneLine > 0.f && measured > 0.f)
					? std::max(1, (int)std::lround(measured / oneLine)) : 1;
				float gapPitch = 0.f;   // 原文相邻行框顶的行距（中位）
				if (j - i >= 2) {
					std::vector<float> gaps;
					gaps.reserve(j - i - 1);
					for (size_t k = i + 1; k < j; ++k) {
						const float g = (result_.regions[k].y - result_.regions[k - 1].y) * scaleY;
						if (g > 0.f) gaps.push_back(g);
					}
					if (!gaps.empty()) {
						std::sort(gaps.begin(), gaps.end());
						gapPitch = gaps[gaps.size() / 2];
					}
				}
				float lineAdvance = 0.f;   // 物理像素；0 = 用控件默认行高
				if (oneLine > 0.f && trLines <= (int)(j - i) && availH > 1.f) {
					float adv = availH / (float)trLines;
					if (gapPitch > 0.f) adv = std::min(adv, gapPitch);
					lineAdvance = std::clamp(adv, fDrawPx * 1.15f, fDrawPx * 1.6f);
				}
				float boxH = std::max(1.f, measured > 0.f ? measured + 1.f : ph);
				if (lineAdvance > 0.f) boxH = std::max(boxH, (float)trLines * lineAdvance);
				// 首行落点：把译文第一行的**墨迹顶**对齐原文第一行的墨迹顶（识别框自带留白，
				// 直接拿框顶当文字顶会整体低 3~4px）。
				float topAdj = 0.f;
				{
					float inkL = 0.f, inkW = 0.f, inkH = 0.f, inkT = 0.f;
					float inkTopRow = 0.f;
					const float origInkH = estimateInkHeight(srcImage_, imgW, imgH, reg.x, reg.y, reg.w, reg.h,
						&inkTopRow) * scaleY;
					if (origInkH > 0.f
						&& measureTextInk(text, fDraw, dpi, paraBold, inkL, inkT, inkW, inkH, trFamily)
						&& inkT > 0.f) {
						const float origInkTop = (reg.y + inkTopRow) * scaleY;   // 原文第一行墨迹顶（面板像素）
						topAdj = std::clamp(origInkTop - inkT - top, -fDrawPx, fDrawPx);
					}
				}
				const float drawTop = top + topAdj;
				auto* box = body->makeChild<Ling::TextBox>();
				// 整段块的字族必须与上述宽度、高度测量一致：纯西文使用 Segoe UI（与识别模式
				// 的重绘规则相同），含方块字使用微软雅黑。若测量使用 Segoe UI 而绘制固定为微软雅黑，
				// 英文标题虽测量可容纳，实际却可能将「Go.」单独折成一行。
				box->setFontFamily(trFamily);
				box->setPositionType(Ling::Position::Absolute);
				box->setPosition(Ling::Edge::Left, px / dpi);
				box->setPosition(Ling::Edge::Top, drawTop / dpi);
				box->setSize(boxWidth / dpi, boxH / dpi);
				// 译文框自带底色：滚轮把整段推上去后它可能落在别的段落/图片上方，得有自己的底
				box->setBg(paraBg);
				box->setColor(paraFg);
				box->setPadding(0.f);
				box->setFontSize(fDraw);
				if (lineAdvance > 0.f) box->setLineSpacing(lineAdvance / dpi);
				if (paraBold) box->setBold(true);
				box->setScrollBarVisible(false);   // 单个框不滚（高度已按内容给足），滚动只发生在整层
				box->setTextAlignCenter(aligns[i] == 1);
				box->setSelectionBgColor(0x1890FFFF);
				box->setSelectionTextColor(0xFFFFFFFF);
				box->setMouseSelectionEnabled(false);   // 选区由 ToolOcr 统一接管
				box->setText(text);
				editors.push_back(box);
				trBoxes_.push_back(box);
				trTops_.push_back(drawTop);
				contentBottom = drawTop + boxH;
				// 整段一块底色：原文包围盒 ∪ 译文框（竖排没有逐行槽位，做不了"一行一块"）。
				constexpr float kBgPad = 2.f;   // 物理像素：盖住原字抗锯齿的外沿
				addBgRect(std::min(ox0 * scaleX, px) - kBgPad, std::min(oy0 * scaleY, drawTop) - kBgPad,
					std::max(ox1 * scaleX, px + boxWidth) + kBgPad,
					std::max(oy1 * scaleY, drawTop + boxH) + kBgPad, paraBg);
			}
			// 这一段比原文高出的部分，让后面的段落整体下移，避免压到下一段。
			// 逐行原位落位时译文已经收在各行槽位内（fitH = 原文墨迹高 hEff），不能再拿
			// boxT+fitH 和检测框 bottomMost 比着累加 pushDown——小图里 hEff 往往比检测框
			// 扣掉 padding 后的高度大，逐行累加会把后三行一路往下推。
			if (!perLine)
				pushDown += std::max(0.f, contentBottom - bottomMost);
			prevParaBottom = bottomMost;
			maxBottom = std::max(maxBottom, contentBottom);
		}
		trMaxScroll_ = std::max(0.f, maxBottom - h);
	}

	// 文本重排：整段落进一个可编辑文本框（见下面的智能排版分支）
	const size_t regionCount = (reflow_ || translateMode_) ? 0 : result_.regions.size();
	for (size_t i = 0; i < regionCount; ++i) {
		auto& reg = result_.regions[i];
		const float rx = reg.x * scaleX / dpi;
		const float ry = reg.y * scaleY / dpi;
		// 斜排：包围盒只用来取色/命中，绘制按四点的真实基线长度、行厚和角度来。
		const RotatedRegion rotGeo = rotatedRegionGeometry(reg, scaleX, scaleY);

		// 贴图的识别结果只做「可选中的透明文本层」：贴图是用户钉在桌面上的原图，
		// 把识别文字重绘上去，认错一个字图就变了（议题 #187）。截图 OCR 仍按原位覆盖
		// 显示识别文字（可核对），那条路走下面的可见重绘分支。
		const bool invisibleLayer = pinOverlay_ && !translateMode_;

		// 该框自己的底色（按框外圈中位色采样）+ 按底色亮度反相的文字色。
		// 逐框取色而不是整层一个色 —— 底色有渐变/多块时才能"贴"住原来那块背景。
		uint32_t bg = palBg_, fg = palFg_;
		int r = 0, g = 0, b = 0;
		if (regionBg(srcImage_, imgW, imgH, reg.x, reg.y, reg.w, reg.h, r, g, b)) {
			bg = ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | 0xFFu;
			const int lum = (r * 299 + g * 587 + b * 114) / 1000;
			fg = (lum > 150) ? 0x14181CFF : 0xF8FBFBFF;
		}
		if (i < textColors.size() && textColors[i]) fg = textColors[i];
		// 重绘文字：中性色（白/灰/黑）直接按底色取近白或近黑。原图文字的抗锯齿会让
		// sampleTextColor 采到中灰（实测白字采成 156,156,156），不吸附就会把正文重绘成灰字。
		// 彩色文字（蓝链接/紫标题）保留色相，只做对比度兜底。
		if (!invisibleLayer) {
			const int fr = (int)((fg >> 24) & 0xFF), fgG = (int)((fg >> 16) & 0xFF), fb = (int)((fg >> 8) & 0xFF);
			const int fmax = (std::max)({ fr, fgG, fb }), fmin = (std::min)({ fr, fgG, fb });
			const bool chromatic = fmax > 0 && (float)(fmax - fmin) / (float)fmax > 0.35f;
			const int bgR = (int)((bg >> 24) & 0xFF), bgG = (int)((bg >> 16) & 0xFF), bgB = (int)((bg >> 8) & 0xFF);
			const int bgMax = (std::max)({ bgR, bgG, bgB }), bgMin = (std::min)({ bgR, bgG, bgB });
			// 深色主题的底色常带一点冷色（#212830 饱和度约 0.31），不能算"彩色底"，
			// 否则蓝链接、紫标题都会被一起洗成白色。真正需要按明暗取字的彩色底
			// （绿徽章/蓝按钮）饱和度一般在 0.5 以上。
			const bool bgChromatic = bgMax > 0 && (float)(bgMax - bgMin) / (float)bgMax > 0.50f;
			const int bgLum = (bgR * 299 + bgG * 587 + bgB * 114) / 1000;
			// 彩色底（绿色徽章、彩色横幅）上采到的"文字色"很容易是边框/底色同色系，
			// 原样重绘会变成绿字压绿底。这类底一律按明暗取近白/近黑。
			if (!chromatic || bgChromatic) fg = (bgLum > 150) ? 0x14181CFF : 0xF8FBFBFF;
			// 彩色字保留原色相。蓝链接在深色底上的对比度本来就只有 3~4:1，
			// 用 4.5 去"提亮"会把原图的蓝色洗成近乎白色 —— 这不是可读性问题，是改色。
			else fg = Util::readableTextColor(bg, fg, 3.0f);
		}
		// 颜色格式是 RGBA：把末字节的 alpha 清零，RGB 留着（选中时用选区自己的反白色）。
		if (invisibleLayer) fg &= 0xFFFFFF00u;

		// 1) 背景块：识别框外扩 2~4px 盖住文字抗锯齿外沿；斜排按"基线长 × 行厚"绕中心旋转。
		// 行首图标不盖：识别框包含图标时，底色块从文字起点开始，图标保留原像素，
		// 否则重绘会把侧栏图标抹成一块纯色（图标本身并不属于识别文字）。
		if (!invisibleLayer) {
			OcrRegion bgReg = reg;
			if (!rotGeo.valid && i < iconStartX.size() && iconStartX[i] >= 0) {
				const float nx = (float)iconStartX[i];
				const float nr = reg.x + reg.w;
				if (nr > nx + 1.f) { bgReg.x = nx; bgReg.w = nr - nx; }
			}
			addOcrBgBlock(bgReg, bg);
		}

		// 2) 文字：字号按"字形高度 = 识别框高"取，再交给 OcrText 在 layout() 里
		//    按**真实排版尺寸**缩放并居中到识别框（字形与框上下齐平、左右拉满）。
		//    墨迹比按脚本分：方块字占 em 的比例比西文大，用同一个比会把中文算大、与上下行叠在一起。
		std::wstring text = reg.displayText.empty() ? reg.text : reg.displayText;
		// 圆点统一成「• 」：引擎有时给 ·（小中点）、有时给 •、有时完全不识别，
		// 直接画出来大小不一，看着就像"没带圆点"。这里统一成一个字形。
		if (reg.bullet && !text.empty()) {
			stripLeadingBullet(text);
			text = std::wstring(L"\u2022  ") + text;   // 圆点后留两个空格：和正文拉开一点
		}
		text = trimSpaces(text);
		// 引擎偶尔还是把行首图标留成 1~2 个 ASCII 字符（8 外观设置 / Q 功能设置）：
		// 像素上已经找到"图标→文字"的分界（iconStartX 只在识别结果确实带了可删前缀时才设）
		// 时，把这段前缀删掉；"SnowAir 设置中心"这种正常西文开头不会被误删。
		if (!rotGeo.valid && !reg.vertical && i < iconStartX.size() && iconStartX[i] >= 0) {
			const size_t k = iconPrefixChars(text);
			if (k > 0 && k < text.size()) text.erase(0, k);
		}
		const float boxW = rotGeo.valid ? rotGeo.len : std::max(1.f, reg.w * scaleX);   // 面板物理像素
		const float boxHPx = rotGeo.valid ? rotGeo.thick : std::max(1.f, reg.h * scaleY);
		// 识别框外圈带取样余量；文字定位和字号都按去掉余量后的真实字框算。
		const float textPad = std::min(boxW, boxHPx) * 0.115f;
		const float fitBoxW = std::max(1.f, boxW - textPad * 2.f);
		const float fitBoxH = std::max(1.f, boxHPx - textPad * 2.f);
		// 竖排列高各不相同（长列 679、短列 111…），不能用横排那套"统一正文行高"，
		// 否则长列被缩短上移、短列被撑高、字距拉大。竖排一律用它自己的框高。
		const float boxH = reg.vertical
			? std::max(1.f, reg.h * scaleY)
			: ((hEff[i] > 0.f) ? hEff[i] : std::max(1.f, reg.h * scaleY));

		// 文字横向目标：检测框去掉引擎固有的 15% 外扩。识别框从行首图标开始时
		// （标题栏的小图标），左边界跳到图标之后的文字起点，避免选区把图标也框进去。
		float targetL = (i < inkLeftPx.size() && inkLeftPx[i] > 0.f)
			? inkLeftPx[i] : (reg.x * scaleX + textPad);
		float targetR = (reg.x + reg.w) * scaleX - textPad;
		if (!rotGeo.valid && i < iconStartX.size() && iconStartX[i] >= 0)
			targetL = std::max(targetL, (float)iconStartX[i] * scaleX);
		// 贴图选区贴真实墨迹：右缘收到最后一个字的墨迹，不从识别框的空白开始。
		if (invisibleLayer && !rotGeo.valid && i < inkRightPx.size() && inkRightPx[i] > targetL + 1.f)
			targetR = std::min(targetR, inkRightPx[i] + 1.f);
		if (targetR <= targetL + 1.f) targetR = targetL + 2.f;

		// 该行原文字形顶 / 高（面板物理像素）：透明选区 / 重绘文字都按它落位。
		// 量不到可信墨迹时（图片横幅上的标题）退回"在检测框内居中"。
		const float srcInkH = (i < inkHeightPx.size() && inkHeightPx[i] > 0.f)
			? inkHeightPx[i] : boxH;
		const float srcInkTop = (i < inkTopPx.size() && inkTopPx[i] > 0.f)
			? inkTopPx[i]
			: (reg.y * scaleY + textPad + (fitBoxH - boxH) * 0.5f);

		// 贴图透明层：文字不可见，只保留选区高亮。字宽按识别框铺满，保证字符推进
		// 覆盖整行；高亮高度按原文字形高，不再用 1.35× 墨迹高把框上下撑大。
		if (invisibleLayer && !reg.vertical && !rotGeo.valid && !text.empty()) {
			// 贴图文字不可见：控件高度用识别框，高亮行高按字形高，再单独给选区
			// 上下加一点余量（大标题多一点），保证蓝框完整盖住字顶、字底和 g/y 下伸。
			// 贴图文字不可见：蓝框直接贴着整行墨迹包围盒（含字顶、字底、左右墨迹），
			// 不用文字排版的行高——排版行高和原文字形对不齐时就会露出字顶/字底。
			const float lineTop = (i < inkFullTopPx.size() && inkFullTopPx[i] > 0.f)
				? inkFullTopPx[i] : srcInkTop;
			const float lineInkH = (i < inkFullHeightPx.size() && inkFullHeightPx[i] > 0.f)
				? inkFullHeightPx[i] : srcInkH;
			// 抗锯齿会让墨迹盒上下各少 1~3px：按行高比例留余量（小字 2px、大字最多 8px），
			// 不依赖某张图的固定像素，g/y/p 下伸和字顶都能落在框内。
			const float pad = std::clamp(lineInkH * 0.18f, 2.f, 8.f);
			const float layerH = std::max(6.f, lineInkH + pad * 2.f);
			const float layerY = lineTop - pad;
			const float layerW = std::max(2.f, targetR - targetL);
			auto* layerBox = body->makeChild<OcrText>();
			// 纯西文用 Segoe UI，和原页面字宽更接近。
			const wchar_t* family = hasWideGlyph(text) ? L"Microsoft YaHei UI" : L"Segoe UI";
			layerBox->setFontFamily(family);
			layerBox->setPositionType(Ling::Position::Absolute);
			layerBox->setPosition(Ling::Edge::Left, targetL / dpi);
			layerBox->setPosition(Ling::Edge::Top, layerY / dpi);
			layerBox->setSize(layerW / dpi, layerH / dpi);
			layerBox->setPadding(0.f);
			layerBox->setAutoSize(false);
			layerBox->setScrollBarVisible(false);   // 个别行字号取整后可能超高：禁止弹滚动条
			layerBox->setVerticalCenter(false);
			layerBox->setColor(0xFFFFFF00);              // 常态不可见
			// 贴图 OCR 的 SelectionOnly 口径：只画半透明蓝底、不画选中文字。
			// 蓝框贴着墨迹盒，原文字形完整落在框内；白字会因控件高度被裁，故不画。
			layerBox->setSelectionBgColor(0x1890FF73);
			layerBox->setSelectionTextColor(0xFFFFFF00);
			layerBox->setSelectionBox(0.f, layerH / dpi);   // 高亮固定画满整行墨迹盒
			layerBox->setMouseSelectionEnabled(false);
			layerBox->exactBox = true;
			float naturalW = 0.f, naturalH = 0.f;
			float fLogical = 10.f;
			if (measureTextSize(text, 10.f, dpi, reg.bold, naturalW, naturalH, family) && naturalW > 0.f)
				fLogical = 10.f * std::max(2.f, layerW - 1.f) / naturalW;
			fLogical = std::clamp(fLogical, 5.f / dpi, 300.f / dpi);
			layerBox->setFontSize(fLogical);
			layerBox->setLineSpacing(srcInkH / dpi);       // 行高按字形；上下余量由 selectionExtraY 补
			layerBox->setText(text);
			editors.push_back(layerBox);
			continue;
		}

		auto* box = newOcrText(fitBoxW, (reg.vertical || rotGeo.valid) ? fitBoxH : boxH,
			targetL, srcInkTop, rx, ry, fg, reg.bold);
		if (rotGeo.valid) {
			// 斜排：交给 OcrText 绕识别框中心旋转排版（见 OcrText::layout）。
			box->rotated = true;
			box->rotDeg = rotGeo.deg;
			box->rotCx = rotGeo.cx;
			box->rotCy = rotGeo.cy;
		}
		box->align = (i < aligns.size()) ? aligns[i] : 0;
		if (invisibleLayer) {
			// 斜排 / 竖排仍用普通 OcrText 排版，但同样只留选区、不重绘字形。
			box->setSelectionBgColor(0x1890FF73);
			box->setSelectionTextColor(0xFFFFFF00);
		}

		if (reg.vertical && !text.empty()) {
			// 竖排：一个字一行（换行符让 TextBox 自然堆叠）。
			// 字号按"格的短边"定，整列再由 OcrText 按框高缩放 —— 之前按横排塞进
			// 54px 宽的窄框会把字缩到十来个像素，看起来就是一片空白。
			std::wstring stacked;
			int cells = 0;
			for (size_t k = 0; k < text.size(); ++k) {
				const wchar_t c = text[k];
				if (c == L'\r' || c == L'\n') continue;
				if (!stacked.empty()) stacked += L'\n';
				stacked += c;
				if (c >= 0xD800 && c <= 0xDBFF && k + 1 < text.size()) stacked += text[++k];   // 代理对
				++cells;
			}
			// 字号按**列宽**定（字大小跟着线宽走，不跟列高走），
			// 再用 boxH/n 兜底防止字多放不下。系数取 0.70：识别框比字形宽 0.15×列宽
			// （见 OcrEngine 的外扩），0.75 算出来会比原图略大一圈。
			const float cell = std::min(boxW * 0.70f, boxH / (float)std::max(1, cells));
			const float fLogical = std::clamp(cell / (kCjkInkRatio * dpi), 7.f / dpi, 300.f / dpi);
			box->inkH = (float)cells * fLogical * dpi * kCjkInkRatio;
			box->vFill = 0.98f;
			box->align = 1;                        // 竖排一律在列内水平居中
			box->vertical = true;
			box->logical = text;
			box->setFontSize(fLogical);
			box->setText(stacked);
		}
		else if (rotGeo.valid) {
			// 斜排：字号/落点仍沿用原来的"塞进识别框"逻辑，旋转由 layout() 统一处理。
			float inkL = 0.f, inkT = 0.f, inkW = 0.f, inkH = 0.f;
			constexpr float probe = 10.f;
			if (measureTextInk(text, probe, dpi, reg.bold, inkL, inkT, inkW, inkH)) {
				const float fit = std::min(fitBoxW / inkW, fitBoxH / inkH);
				const float fLogical = std::clamp(probe * fit, 7.f / dpi, 300.f / dpi);
				const float k = fLogical / probe;
				box->fitW = fitBoxW;
				box->fitH = fitBoxH;
				box->boxL = targetL - inkL * k;
				box->boxT = srcInkTop - inkT * k;
				box->inkH = inkH * k;
				box->vFill = 1.f;
				box->setFontSize(fLogical);
				box->setText(text);
			}
		}
		else {
			// 横排原位覆盖：字号只由**原文字身高度**决定（不再先塞进检测框、再按墨迹缩小，
			// 那一步会同时把宽度也缩掉，重绘文字比原文窄一圈）。落点按原文字形包围盒的
			// 左上角对齐，所以上下留白不对称的检测框也不会把文字推偏。
			float inkL = 0.f, inkT = 0.f, inkW = 0.f, inkH = 0.f;
			constexpr float probe = 10.f;
			// 纯西文行用 Segoe UI：YaHei UI 的西文比原页面宽，之前为了塞进检测框
			// 会把字号压小，结果就是"英文大小差不多、字间距紧一点"。Segoe UI 的
			// 字宽和 Windows 页面更接近，不需要为宽度牺牲字号。中文行仍用 YaHei UI。
			const wchar_t* family = hasWideGlyph(text) ? L"Microsoft YaHei UI" : L"Segoe UI";
			box->setFontFamily(family);
			if (measureTextInk(text, probe, dpi, reg.bold, inkL, inkT, inkW, inkH, family) && inkH > 0.f) {
				// 墨迹高/阈值总会吃掉一点字身，重绘普遍比原文小半号；补 2%，
				// 长句再被下面的 2% 宽度余量压回来，不会溢出选区。
				float fLogical = probe * (boxH / inkH) * 1.02f;
				// 西文通常比原文宽：字号先按字身高定，再按可用框宽兜一次，
				// 只缩字号、不再整体拉伸位图。中文字形宽高比接近 1，一般不会触发。
				float naturalW = 0.f, naturalH = 0.f;
				// 允许 2% 的横向余量，避免检测框比字窄一两像素就把整行字号压小；
				// 超过就按宽度收一点，否则长句会溢出选区（右侧最后一个词被裁掉）。
				if (measureTextSize(text, fLogical, dpi, reg.bold, naturalW, naturalH, family)
					&& naturalW > fitBoxW * 1.02f && fitBoxW > 2.f) {
					fLogical *= (fitBoxW * 1.02f) / naturalW;
				}
				fLogical = std::clamp(fLogical, 5.f / dpi, 300.f / dpi);
				const float k = fLogical / probe;
				if (!measureTextSize(text, fLogical, dpi, reg.bold, naturalW, naturalH, family) || naturalH <= 0.f) {
					naturalW = inkW * k;
					naturalH = inkH * k * 1.32f;
				}
				// 墨迹左/顶对齐到原文字形左/顶；fitH 用排版框高，layout() 的 s 正好为 1，
				// 不会再出现"先按框定字号、再按墨迹缩一次"的二次缩小。
				box->fitW = std::max(fitBoxW, naturalW + 1.f);
				box->fitH = naturalH;
				box->boxL = targetL - inkL * k;
				box->boxT = srcInkTop - inkT * k;
				box->inkH = inkH * k;
				box->vFill = 1.f;
				box->setFontSize(fLogical);
				box->setText(text);
			}
			else {
				// 量不到墨迹（极短/异常文本）：退回按原文字身估字号。
				float fLogical = boxH * 0.98f / (0.89f * dpi);
				float naturalW = 0.f, naturalH = 0.f;
				if (measureTextSize(text, 10.f, dpi, reg.bold, naturalW, naturalH, family) && naturalW > 0.f)
					fLogical = 10.f * fitBoxW / naturalW;
				fLogical = std::clamp(fLogical, 5.f / dpi, 300.f / dpi);
				box->inkH = fLogical * dpi * 0.89f;
				box->vFill = 0.98f;
				box->setFontSize(fLogical);
				box->setText(text);
			}
		}
		// 行内多色：只给彩色段着色（黑正文 + 蓝链接）。
		for (const auto& run : colorRuns[i]) {
			const int a = std::clamp(colorIndexAt(text, run.a), 0, (int)text.size());
			const int b = std::clamp(colorIndexAt(text, run.b), a, (int)text.size());
			if (b > a) box->setTextRangeColor(a, b, Ling::Color(run.color));
		}
		editors.push_back(box);
	}
	// 文本重排（或没有逐框结果时）落成一个整段文本框：可编辑、Enter 换行，
	// 和普通多行输入框一致。文本优先用整段识别结果，缺失时按识别框顺序拼。
	std::wstring fullText = result_.text;
	if (reflow_ && fullText.empty()) {
		for (const auto& reg : result_.regions) {
			const std::wstring& t = reg.displayText.empty() ? reg.text : reg.displayText;
			if (t.empty()) continue;
			if (!fullText.empty()) fullText += L'\n';
			fullText += t;
		}
	}
	if ((reflow_ || editors.empty()) && !fullText.empty()) {
		if (reflow_) {
			// 文本重排：整块纯色底，完全盖住原图（与「原位覆盖」只盖文字块区分）。
			// 底色按原图亮度取纯白/纯黑，文字反相。
			const int r = (int)((palBg_ >> 24) & 0xFF);
			const int g = (int)((palBg_ >> 16) & 0xFF);
			const int b = (int)((palBg_ >> 8) & 0xFF);
			const bool light = (r * 299 + g * 587 + b * 114) / 1000 > 128;
			// Ling 的颜色是 0xRRGGBBAA（不是 ARGB）：黑色是 0x000000FF，别写成 0xFF000000
			palBg_ = light ? 0xFFFFFFFFu : 0x000000FFu;
			palFg_ = light ? 0x1F2328FFu : 0xE6EDF3FFu;
			auto* bgNode = body->makeChild<Ling::Node>();
			bgNode->setPositionType(Ling::Position::Absolute);
			bgNode->setPosition(Ling::Edge::Left, 0.f);
			bgNode->setPosition(Ling::Edge::Top, 0.f);
			bgNode->setSize(w / dpi, h / dpi);
			bgNode->setBg(palBg_);
			bgs_.push_back(bgNode);
		}
		{
			// 文本重排：一行对一行，保留识别出的换行；不合并折行、不额外插空行。
			// 全篇一个字号（带可读下限），圆点统一成识别结果里出现最多的那种。
			constexpr float kMinFontCjk = 13.f;    // 中文最小字号（逻辑像素）
			constexpr float kMinFontLatin = 12.f;  // 西文最小字号
			std::vector<float> inkOf(result_.regions.size(), 0.f);
			for (size_t i = 0; i < result_.regions.size(); ++i) {
				const auto& r = result_.regions[i];
				inkOf[i] = estimateInkHeight(srcImage_, imgW, imgH, r.x, r.y, r.w, r.h) * scaleY;
			}
			std::vector<float> bodyInks;
			for (float v : inkOf) if (v >= 3.f) bodyInks.push_back(v);
			std::sort(bodyInks.begin(), bodyInks.end());
			const float bodyInk = bodyInks.empty() ? 0.f : bodyInks[bodyInks.size() / 2];

			// 圆点多数表决：OCR 可能混着 • · ●，取出现最多的；票数相同用先出现的
			wchar_t bulletChar = 0;
			{
				std::vector<wchar_t> order;
				std::vector<int> counts;
				for (const auto& r : result_.regions) {
					const std::wstring& t = r.displayText.empty() ? r.text : r.displayText;
					const wchar_t c = leadingBulletChar(t);
					if (!c) continue;
					auto it = std::find(order.begin(), order.end(), c);
					if (it == order.end()) { order.push_back(c); counts.push_back(1); }
					else ++counts[(size_t)(it - order.begin())];
				}
				if (!order.empty()) {
					size_t best = 0;
					for (size_t k = 1; k < order.size(); ++k) if (counts[k] > counts[best]) best = k;
					bulletChar = order[best];
				}
			}

			std::wstring text;
			for (const auto& r : result_.regions) {
				std::wstring t = r.displayText.empty() ? r.text : r.displayText;
				if (t.empty()) continue;
				const wchar_t lead = leadingBulletChar(t);
				if (lead) {
					// 圆点后留两个空格：和正文拉开一点，读起来不黏
					stripLeadingBullet(t);
					t = std::wstring(1, bulletChar ? bulletChar : lead) + L"  " + t;
				}
				if (!text.empty()) text += L'\n';
				text += t;
			}
			if (!text.empty()) {
				// 统一字号：识别字身（墨迹高中位）换算后再 +1 —— 同字号下重排出来的观感偏小，
				// 抬 1 号更好读；再夹在 13/12 下限与 21 上限之间。
				const bool cjk = hasWideGlyph(text);
				const float ratio = cjk ? kCjkInkRatio : kYaheiInkRatio;
				const float minFont = cjk ? kMinFontCjk : kMinFontLatin;
				const float bodyFont = std::clamp(bodyInk / (ratio * dpi) + 1.f, minFont, 21.f);
				// 文本重排：逐行建框、左对齐从上往下排；
				// 颜色/加粗/字号沿用「原位覆盖」的逐行取样，但行距/段距统一。
				const float margin = 14.f * dpi;
				const float widthPx = std::max(80.f, w - margin * 2.f);
				const float baseLineSpacing = bodyFont * 1.15f;      // 框内折行的行距
				const float lineGapPx = bodyFont * dpi * 0.10f;      // 相邻视觉行之间（比段距小得多）
				const float paraGapPx = bodyFont * dpi * 1.0f;       // 段落之间
				// 整块统一对齐方式：按识别出的逐行对齐投票（左 / 中 / 右）
				int alignVotes[3]{};
				for (size_t i = 0; i < result_.regions.size(); ++i) {
					const auto& r = result_.regions[i];
					if (r.text.empty() && r.displayText.empty()) continue;
					const int a = (i < aligns.size()) ? std::clamp(aligns[i], 0, 2) : 0;
					alignVotes[a]++;
				}
				int blockAlign = 0;
				if (alignVotes[1] > alignVotes[0] && alignVotes[1] >= alignVotes[2]) blockAlign = 1;
				else if (alignVotes[2] > alignVotes[0] && alignVotes[2] > alignVotes[1]) blockAlign = 2;
				// 字体按「段」统一：同一段内各视觉行共用一个字号/字重（取段内墨迹中位数），
				// 不再让同一段每行字号忽大忽小。
				const size_t rn = result_.regions.size();
				std::vector<float> paraFont(rn, bodyFont);
				std::vector<bool> paraBold(rn, false);
				for (size_t pi = 0; pi < rn;) {
					size_t pj = pi;
					while (pj + 1 < rn && result_.regions[pj + 1].para == result_.regions[pi].para) ++pj;
					std::vector<float> inks;
					int boldCount = 0, lineCount = 0;
					std::wstring sample;
					for (size_t k = pi; k <= pj; ++k) {
						const auto& rk = result_.regions[k];
						const std::wstring tk = rk.displayText.empty() ? rk.text : rk.displayText;
						if (tk.empty()) continue;
						++lineCount;
						if (rk.bold) ++boldCount;
						if (k < inkOf.size() && inkOf[k] >= 3.f) inks.push_back(inkOf[k]);
						if (sample.empty()) sample = tk;
					}
					float f = bodyFont;
					if (!inks.empty()) {
						std::sort(inks.begin(), inks.end());
						const float med = inks[inks.size() / 2];
						const bool cjk = hasWideGlyph(sample);
						const float ratio = cjk ? kCjkInkRatio : kYaheiInkRatio;
						const float minF = cjk ? kMinFontCjk : kMinFontLatin;
						f = std::clamp(med / (ratio * dpi) + 1.f, minF, 64.f);
					}
					const bool bold = lineCount > 0 && boldCount * 2 >= lineCount;
					for (size_t k = pi; k <= pj; ++k) {
						paraFont[k] = f;
						paraBold[k] = bold;
					}
					pi = pj + 1;
				}
				float y = margin;
				int prevPara = -1;
				bool firstLine = true;
				for (size_t i = 0; i < result_.regions.size(); ++i) {
					const auto& r = result_.regions[i];
					// 翻译模式下，同一段只有第一行带译文；续行 displayText 为空，
					// 不能再拿 r.text（原文）顶上去，否则译文里会混进英文原文。
					std::wstring line = r.displayText;
					if (line.empty()) {
						if (translateMode_) continue;
						line = r.text;
					}
					if (line.empty()) continue;
					if (!firstLine) y += (r.para != prevPara) ? paraGapPx : lineGapPx;
					firstLine = false;
					prevPara = r.para;
					const wchar_t lead = leadingBulletChar(line);
					if (lead) {
						stripLeadingBullet(line);
						line = std::wstring(1, bulletChar ? bulletChar : lead) + L"  " + line;
					}
					const bool bold = (i < paraBold.size()) ? paraBold[i] : r.bold;
					const float lineFont = (i < paraFont.size()) ? paraFont[i] : bodyFont;
					// 重排是整块纯色底：原文字色可能正好和这块底接近（浅灰字落在白底上就没了），
					// 这里统一再保证一次对比度。
					const uint32_t color = Util::readableTextColor(palBg_,
						(i < textColors.size() && textColors[i]) ? textColors[i] : palFg_);
					float hgt = measureTextHeight(line, lineFont, widthPx / dpi, dpi, bold);
					if (hgt <= 0.f) hgt = lineFont * dpi * 1.6f;
					auto* box = body->makeChild<Ling::TextBox>();
					box->setFontFamily(L"Microsoft YaHei UI");
					box->setPositionType(Ling::Position::Absolute);
					box->setPosition(Ling::Edge::Left, margin / dpi);
					box->setPosition(Ling::Edge::Top, y / dpi);
					box->setSize(widthPx / dpi, (hgt + 4.f * dpi) / dpi);
					box->setPadding(0.f);
					box->setFontSize(lineFont);
					box->setBold(bold);
					box->setScrollBarVisible(false);        // 重排块不要内部滚动条
					box->setLineSpacing(baseLineSpacing);   // 统一行距，不随各行字号变
					if (blockAlign == 1) box->setTextAlignCenter(true);
					else if (blockAlign == 2) box->setTextAlignRight(true);
					box->setBg(0);
					box->setColor(color);
					box->setSelectionBgColor(0x1890FFFF);
					box->setSelectionTextColor(0xFFFFFFFF);
					box->setText(line);
					editors.push_back(box);
					y += hgt + 2.f * dpi;
				}
			}
		}
		if (editors.empty()) {
			// 兜底（没有区域信息）：整段一个框
			auto* box = body->makeChild<Ling::TextBox>();
			box->setFontFamily(L"Microsoft YaHei UI");
			box->setPositionType(Ling::Position::Absolute);
			box->setPosition(Ling::Edge::Left, 8.f);
			box->setPosition(Ling::Edge::Top, 40.f);
			box->setSize(std::max(80.f, w / dpi - 16.f), std::max(40.f, h / dpi - 48.f));
			box->setPadding(0.f);
			box->setBg(palBg_);
			box->setColor(palFg_);
			box->setSelectionBgColor(0x1890FFFF);
			box->setSelectionTextColor(0xFFFFFFFF);
			box->setText(fullText);
			editors.push_back(box);
		}
	}
	// 选区状态跟着重建作废；镜像层保持在最上层
	selDragging_ = false;
	selSpatial_ = false;
	selALine_ = selBLine_ = -1;
	selAIdx_ = selBIdx_ = 0;
	// 所有文字统一压在背景层之上：背景是逐框建的，后一框的外扩可能盖住前一框文字。
	for (auto* e : editors) {
		if (e && e->parent == body.get()) body->bringToFront(e);
	}
	// 结果落地：先逐行扫框，再让内容淡入。放在镜像层/按钮置顶之前，
	// 扫描框才压在文字之上、标注与按钮之下。
	if (revealPending_ && !editors.empty()) startReveal();
	// 翻译等待期：尺寸/DPI 变化会重建面板，把循环扫框补回来
	if (scanWait_ && scopes_.empty() && !scanRegions_.empty()) {
		buildScopes(scanRegions_);
		animateReveal(true);
	}
	if (annotCanvas_) body->bringToFront(annotCanvas_);
	// 扫描线节点压在文字块之上（重建出来的文字块会排到它们前面）
	if (scanLineOn_ && scanTrail_) body->bringToFront(scanTrail_);
	// 提示条（只用于报错）的收/顶放在**编辑框都建好之后**：先收条、再建框，
	// 中间那段就是用户看到的"提示没了、结果还没出来"。顺序换过来，收条的同一帧结果已在场。
	if (!result_.regions.empty()) clearBanner();
	else if (!banner_.empty()) showBanner(banner_, bannerError_);
	// 右上角按钮始终在识别结果、标注镜像层与提示条之上（重建文字块会重新排到前面）
	if (compareBtn) body->bringToFront(compareBtn);
	if (copyBtn) body->bringToFront(copyBtn);
	// 不自动选中/聚焦：结果只是"叠在原图上供阅读"，一进来就整段高亮并不合适；点哪块再编辑哪块。
}

// 逐行建扫描框：描边 + 极淡填充，斜排按四点还原成"中心 + 基长 × 行厚 + 角度"。
void ToolOcr::buildScopes(const std::vector<OcrRegion>& regions)
{
	const float scaleX = (imgW > 0) ? (w / (float)imgW) : 1.f;
	const float scaleY = (imgH > 0) ? (h / (float)imgH) : 1.f;
	const float dp = (dpi > 0.f) ? dpi : 1.f;
	// 扫描框统一用主题色（和工具栏选中态同一支强调色），只改透明度区分描边/填充
	const uint32_t accent = ToolbarTheme::selection;
	const uint32_t scopeFill = (accent & 0xFFFFFF00u) | 0x1Au;
	const uint32_t scopeStroke = (accent & 0xFFFFFF00u) | 0xCCu;
	for (const auto& reg : regions) {
		const RotatedRegion rg = rotatedRegionGeometry(reg, scaleX, scaleY);
		float left = reg.x * scaleX, top = reg.y * scaleY;
		float sw = std::max(1.f, reg.w * scaleX), sh = std::max(1.f, reg.h * scaleY);
		if (rg.valid) {
			left = rg.cx - rg.len * 0.5f;
			top = rg.cy - rg.thick * 0.5f;
			sw = rg.len;
			sh = rg.thick;
		}
		auto* scope = body->makeChild<Ling::Node>();
		scope->setPositionType(Ling::Position::Absolute);
		scope->setPosition(Ling::Edge::Left, left / dp);
		scope->setPosition(Ling::Edge::Top, top / dp);
		scope->setSize(sw / dp, sh / dp);
		scope->setBg(scopeFill);             // 极淡填充
		scope->setBorder(1.f, scopeStroke);  // 主题色描边（80%）
		scope->setBorderRadius(3.f);
		scope->visual.Opacity(0.f);          // 等动画这一拍再亮起来
		if (rg.valid) {
			scope->visual.CenterPoint({ sw * 0.5f, sh * 0.5f, 0.f });
			scope->visual.RotationAngleInDegrees(rg.deg);
		}
		scopes_.push_back(scope);
	}
}

// 结果落地动效（第一步，同步）：逐行画一个扫描框，并把内容透明度归零。
// 动画放到下一拍再下发：onCreated 之后紧跟的 syncToMask 往往还会重建一次，这一拍的节点
// 可能立刻被销毁 —— 代次一变，排的队直接作废，只播最后一次重建出来的那批节点。
void ToolOcr::startReveal()
{
	const size_t n = result_.regions.size();
	if (n == 0 || editors.empty()) { revealPending_ = false; return; }

	// 这里**不再**把内容透明度清零，只有扫描框从 0 开始：
	// 淡入是"锦上添花"的动效，不能反过来决定文字可见性。之前先清零、再靠下一拍的消息
	// 把透明度动画补上；只要那一拍被丢掉（重建换代、队列繁忙、窗口正在关闭），文字就
	// 永远停在 0 —— 屏幕上只剩一圈圈扫描框、一个字都看不见。现在动画正常时观感不变
	// （关键帧本来就从 0 起），动画没跑起来时文字默认可见（opacity 1），不会"有框没字"。
	buildScopes(result_.regions);

	const unsigned gen = buildGen_;
	auto weak = body->getWeakThis();
	auto run = [this, weak, gen] { if (weak.lock() && gen == buildGen_) animateReveal(); };
	if (auto* app = Ling::App::get()) app->dq.TryEnqueue(run);
	else run();
}

// 翻译等待期：只按识别到的行循环扫框，不显示任何文字（这时还没有编辑框）。
// 复用 scopes_ 与动画：结果落地重建时统一删掉，再由 startReveal 接内容淡入。
void ToolOcr::startScanWait(OcrResult scan)
{
	if (!body) return;
	if (scan.regions.empty()) { stopScanWait(); return; }
	// 结果已经落地（翻译可能比识别的回投先到）就不再扫框
	if (!result_.regions.empty() || !editors.empty()) return;
	stopScanLine();   // 行已知：扫描线换成逐行识别框
	scanWait_ = true;
	scanRegions_ = std::move(scan.regions);
	for (auto* s : scopes_) if (s) body->removeChild(s);
	scopes_.clear();
	buildScopes(scanRegions_);
	animateReveal(true);
}

// 识别还没回来（还不知道行在哪）：一条横贯选区的扫描线从上往下扫，
// 点下识别/翻译立刻有反馈。识别完成后由 startScanWait / startReveal 换成逐行识别框。
void ToolOcr::startScanPending()
{
	if (!body || scanLineOn_) return;
	scanLineOn_ = true;
	scanPhase_ = 0.f;
	buildScanLine();
}

// 扫描线：只有一个渐变拖尾节点（本体亮线和柔光都已去掉，避免出现"多一根线"），
// 定时器每帧改它的布局坐标。
// 不用 Composition 位移动画：layout 每帧都会把 Offset 写回布局值，动画会被直接盖掉
// （上一版"只有顶部闪一下"就是这么来的）；改布局坐标则是走 layout 的正常通路。
void ToolOcr::buildScanLine()
{
	if (!body || scanTrail_) return;
	const uint32_t accent = ToolbarTheme::selection;
	const float dp = (dpi > 0.f) ? dpi : 1.f;
	const float W = w / dp;   // 节点尺寸/坐标是逻辑像素
	auto make = [&](uint32_t color, float height) {
		auto* n = body->makeChild<Ling::Node>();
		n->setPositionType(Ling::Position::Absolute);
		n->setPosition(Ling::Edge::Left, 0.f);
		n->setPosition(Ling::Edge::Top, 0.f);
		n->setSize(W, height);
		n->setBg(color);
		return n;
	};
	// 拖尾：一个节点 + 一支竖向线性渐变刷（上全透明 → 线下 30%），是真渐变不是色块
	scanTrail_ = make(0, 1.f);
	{
		auto comp = scanTrail_->visual.Compositor();
		auto brush = comp.CreateLinearGradientBrush();
		// 相对坐标：起止点按节点自身大小算，节点多高都不用改刷子
		brush.MappingMode(winrt::Windows::UI::Composition::CompositionMappingMode::Relative);
		brush.StartPoint({ 0.f, 0.f });
		brush.EndPoint({ 0.f, 1.f });
		auto addStop = [&](float offset, uint8_t alpha) {
			brush.ColorStops().Append(comp.CreateColorGradientStop(
				offset, Ling::Color((accent & 0xFFFFFF00u) | alpha).getUIColor()));
		};
		addStop(0.f, 0x00);   // 拖尾最上端 0%
		addStop(1.f, 0xFF);   // 贴着线头端 100%（整体再由节点 Opacity 压到 12%）
		scanTrail_->visual.Brush(brush);
		scanTrail_->visual.Opacity(0.12f);
	}
	scanStartTick_ = GetTickCount64();
	if (hwnd) {
		// 系统默认定时器节拍 ~15.6ms，8ms 的定时器不提高分辨率根本拿不到 ——
		// 扫这么快必须让节拍真的细下来，否则每隔一帧才动一次，看着又顿又淡
		timeBeginPeriod(1);
		setTimer(kScanTickMs, kScanTimerId);
	}
	layoutScanLine();
	refresh();
}

// 按当前相位把柔光/拖尾摆到位置上（坐标是逻辑像素，layout 会乘 dpi）
void ToolOcr::layoutScanLine()
{
	if (!scanTrail_) return;
	const float dp = (dpi > 0.f) ? dpi : 1.f;
	const float H = h / dp;
	if (H <= 1.f) return;
	const float trail = std::min(H * 0.45f, 100.f);   // 拖尾总长（逻辑像素）
	// 相位 0 时整条在选区上方之外，相位 1 时完全扫出下边界：进出都不生硬
	const float y = -trail + scanPhase_ * (H + trail);
	scanTrail_->setSize(w / dp, trail);
	scanTrail_->setPosition(Ling::Edge::Top, y - trail);
}

void ToolOcr::stopScanLine()
{
	const bool wasOn = scanLineOn_;
	scanLineOn_ = false;
	if (hwnd) killTimer(kScanTimerId);
	if (wasOn) timeEndPeriod(1);   // 与 buildScanLine 的 timeBeginPeriod 配对
	if (scanTrail_) { if (body) body->removeChild(scanTrail_); scanTrail_ = nullptr; }
	scanPhase_ = 0.f;
	if (hwnd) refresh();
}

void ToolOcr::stopScanWait()
{
	stopScanLine();
	pendingApply_ = nullptr;   // 等不到结果了，压着的那个也别落地
	scanWait_ = false;
	scanRegions_.clear();
	for (auto* s : scopes_) if (s && body) body->removeChild(s);
	scopes_.clear();
}

// 结果落地动效（第二步）：每行一个透明度关键帧，结果落地总时长固定 460ms，
// 行延迟用关键帧的归一化时间表达，行数多时自动压缩错开步长。
// loop=true 是翻译等待的循环扫框：同样逐行亮起再淡出，但一轮 660ms、永续播放。
void ToolOcr::animateReveal(bool loop)
{
	if (!loop) revealPending_ = false;
	const size_t n = loop ? scopes_.size() : result_.regions.size();
	const float kTotal = loop ? 660.f : 460.f;   // ms：一轮动画的时长
	// 逐行错开：行数多时压小步长，最多错开 200ms
	const float step = (n > 1) ? std::min(20.f, 200.f / (float)(n - 1)) : 0.f;

	// 单个节点的动画失败不能中断整批：一次 winrt 异常就把后面的节点全跳过的话，
	// 表现是"前面几行有扫描框、文字却一直不出现"（文字还停在旧透明度上）。
	auto fade = [&](Ling::Node* node, float fallbackOpacity,
		std::initializer_list<std::pair<float, float>> keys) {
		if (!node) return;
		try {
			auto anim = node->visual.Compositor().CreateScalarKeyFrameAnimation();
			float last = -1.f;
			for (const auto& k : keys) {
				const float t = std::clamp(k.first / kTotal, 0.f, 1.f);
				if (t <= last) continue;   // 同一时间点只留第一个关键帧
				anim.InsertKeyFrame(t, k.second);
				last = t;
			}
			anim.Duration(std::chrono::milliseconds{ (int)kTotal });
			if (loop) anim.IterationBehavior(winrt::Windows::UI::Composition::AnimationIterationBehavior::Forever);
			node->visual.StartAnimation(L"Opacity", anim);
		}
		catch (...) {
			// 动画没下成：直接给终态，宁可没有淡入也不能让内容看不见
			try { node->visual.Opacity(fallbackOpacity); } catch (...) {}
		}
	};

	for (size_t i = 0; i < scopes_.size() && (loop || i < n); ++i) {
		const float d = (float)i * step;
		// 亮框：55ms 淡入、停留 85ms、130ms 淡出。末尾几行不能越过总时长 ——
		// 越界会被归一化夹到 1.0，淡出关键帧就被丢掉，框会一直亮着。
		const float outEnd = std::min(d + 270.f, kTotal - 1.f);
		fade(scopes_[i], 0.f, { {d, 0.f}, {d + 55.f, 1.f}, {d + 140.f, 1.f}, {outEnd, 0.f}, {kTotal, 0.f} });
		if (loop) continue;   // 等待期没有内容可淡入
		// 框亮起后内容再淡入（翻译模式的段落框按顺序错开，不特殊处理）
		const float cd = 140.f + d;
		if (i < bgs_.size()) fade(bgs_[i], 1.f, { {0.f, 0.f}, {cd, 0.f}, {cd + 120.f, 1.f}, {kTotal, 1.f} });
		if (i < editors.size()) fade(editors[i], 1.f, { {0.f, 0.f}, {cd, 0.f}, {cd + 120.f, 1.f}, {kTotal, 1.f} });
	}
}

void ToolOcr::applyTranslateLines(const std::vector<std::wstring>& lines)
{
	// lines 是**按段**来的（WinCap 已把同段的折行拼好）：回填到每段的首行，其余行清空；
	// 排版按段取首行的 displayText（见 rebuildEditors 的翻译分支）。
	size_t seg = 0;
	for (size_t i = 0; i < result_.regions.size(); i++) {
		const bool newPara = (i == 0) || result_.regions[i].para != result_.regions[i - 1].para;
		if (newPara) {
			result_.regions[i].displayText = (seg < lines.size()) ? lines[seg] : std::wstring();
			++seg;
		}
		else {
			result_.regions[i].displayText.clear();
		}
	}
	// 兜底：只回来一条译文（引擎按整段返回）时落到第一段上
	if (lines.size() == 1 && !result_.regions.empty() && result_.regions[0].displayText.empty())
		result_.regions[0].displayText = lines[0];

	result_.text.clear();
	for (const auto& r : result_.regions) {
		if (r.displayText.empty()) continue;
		if (!result_.text.empty()) result_.text += L'\n';
		result_.text += r.displayText;
	}
}

void ToolOcr::applyTranslate(const std::vector<std::wstring>& lines)
{
	applyTranslateLines(lines);
	rebuildEditors();
}

void ToolOcr::setTranslatedResult(OcrResult result, const std::vector<std::wstring>& lines)
{
	// 结果比扫描线先到（识别很快）：先压住，等扫描线走够最短时长再落地，动画才看得见
	if (scanLineOn_ && GetTickCount64() - scanStartTick_ < kScanMinMs) {
		pendingApply_ = [this, result, lines]() mutable { setTranslatedResult(std::move(result), lines); };
		return;
	}
	result_ = std::move(result);
	applyTranslateLines(lines);
	// 翻译面板先以**空结果**创建（识别在后台运行），此时采样不到区域，底色只能取默认白。
	// 结果一到就按真实区域重采一次底色/文字色 —— 否则深色、彩色底图上会糊一块白板，
	// 和 OCR 识别模式的观感完全对不上。
	if (!srcImage_.empty())
		sampleLayerPalette(srcImage_, imgW, imgH, result_.regions, palBg_, palFg_);
	scanWait_ = false;   // 结果落地，等待期的循环扫框作废
	scanRegions_.clear();
	stopScanLine();      // 识别已回来：扫描线（画布 + 定时器）收掉
	revealPending_ = !suppressReveal_;
	suppressReveal_ = false;
	rebuildEditors();
}

void ToolOcr::setResult(OcrResult result)
{
	// 同上：结果比扫描线先到时压住，等扫描线走够最短时长
	if (scanLineOn_ && GetTickCount64() - scanStartTick_ < kScanMinMs) {
		pendingApply_ = [this, result]() mutable { setResult(std::move(result)); };
		return;
	}
	result_ = std::move(result);
	// 同上：结果后到的路径也要重采底色（面板先建、识别后填）
	if (!srcImage_.empty())
		sampleLayerPalette(srcImage_, imgW, imgH, result_.regions, palBg_, palFg_);
	scanWait_ = false;
	scanRegions_.clear();
	stopScanLine();
	revealPending_ = !suppressReveal_;
	suppressReveal_ = false;
	rebuildEditors();
}

void ToolOcr::showBanner(const std::wstring& msg, bool error, UINT autoHideMs)
{
	banner_ = msg;
	bannerError_ = error;
	// 新提示顶掉旧提示时，旧提示的自动收起定时器也必须取消，否则会提前收掉新提示。
	if (hwnd) killTimer(kHintTimerId);
	if (!bannerNode || !bannerLabel) return;
	bannerNode->setBg(error ? 0xE81123CC : 0x333333CC);
	bannerLabel->setColor(0xFFFFFFFF);
	bannerLabel->setText(msg);
	bannerNode->show();
	if (body) body->bringToFront(bannerNode);   // 提示条永远压在最上面
	if (autoHideMs > 0 && hwnd) setTimer(autoHideMs, kHintTimerId);
}

void ToolOcr::clearBanner()
{
	banner_.clear();
	if (hwnd) killTimer(kHintTimerId);
	if (bannerNode) bannerNode->hide();
}

void ToolOcr::copyAll()
{
	// 有选区就只复制选中的部分；没有就整段
	std::wstring text = selectedText();
	// 框选后把框内文字全部取消掉 = 当前没有选中内容，不能再退回"复制整段"。
	if (text.empty() && boxSparseSelection_) return;
	if (text.empty()) {
		if (reflow_ && !result_.text.empty()) {
			// 文本重排：复制**原始识别文本**（不补圆点、不改字符），出去就是纯文本
			text = result_.text;
		}
		else {
			for (size_t i = 0; i < editors.size(); i++) {
				if (i) text += L'\n';
				auto* ot = castAs<OcrText>(editors[i]);
				text += (ot && ot->vertical) ? ot->logical : editors[i]->getText();
			}
		}
	}
	if (text.empty()) text = result_.text;
	// 只写 CF_UNICODETEXT：不带 RTF/HTML，粘贴出去没有任何样式
	bool copied = false;
	if (OpenClipboard(hwnd)) {
		EmptyClipboard();
		size_t bytes = (text.size() + 1) * sizeof(wchar_t);
		HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
		if (h) {
			memcpy(GlobalLock(h), text.c_str(), bytes);
			GlobalUnlock(h);
			copied = SetClipboardData(CF_UNICODETEXT, h) != nullptr;
		}
		CloseClipboard();
	}
	// 复制没有系统提示：在面板里给一条短提示，用户才知道 Ctrl+C / 复制按钮生效了。
	if (copied && hwnd) {
		showBanner(Lang::get(L"ocr.copied"), false, 1500);
	}
}

// —— 跨行选区 ——
// 每行是一个独立控件，命中落点/选区范围都由本类统一计算（各行自身的鼠标选区已关闭），
// 因此"点到的位置"与"看到的文字"始终一致，且可以跨行拖选。

ToolOcr::SelPoint ToolOcr::hitSelPoint(POINT p) const
{
	SelPoint sp;
	if (editors.empty()) return sp;
	// 先定"行"。竖排整版时各列的 Y 区间几乎完全重合，按 Y 定会永远命中第一列
	// （表现为拖选拉不到别的列），所以竖排为主时必须按 X 定列；横排仍按 Y 定行。
	int vertCount = 0, totalCount = 0;
	for (auto* e : editors) {
		if (!e) continue;
		++totalCount;
		auto* t = castAs<OcrText>(e);
		if (t && t->vertical) ++vertCount;
	}
	const bool byX = totalCount > 0 && vertCount * 2 >= totalCount;

	int best = 0;
	float bestDist = FLT_MAX;
	for (size_t i = 0; i < editors.size(); ++i) {
		auto* e = editors[i];
		if (!e) continue;
		const float primary = byX ? (float)p.x : (float)p.y;
		const float lo = byX ? e->x : e->y;
		const float hi = lo + (byX ? e->w : e->h);
		if (primary >= lo && primary <= hi) { best = (int)i; bestDist = 0.f; break; }
		const float d = std::fabs(primary - (lo + hi) * 0.5f);
		if (d < bestDist) { bestDist = d; best = (int)i; }
	}
	auto* e = editors[best];
	if (!e) return sp;
	sp.line = best;
	auto* ot = castAs<OcrText>(e);
	if (ot && ot->vertical) {
		// 竖排控件是「字\n字\n字」，按真实文本命中后再换算回逻辑字符下标；
		// 直接按控件高度均分会忽略行距/字高差异，拖选容易整体偏移。
		const int raw = e->hitTextIndex(p);
		const std::wstring& stacked = e->getText();
		int logical = 0;
		for (int k = 0; k < raw && k < (int)stacked.size(); ++k) {
			if (stacked[k] != L'\r' && stacked[k] != L'\n') ++logical;
		}
		sp.index = logical;
	}
	else {
		// 横排（含翻译框）：按真实字形边界命中；点在框外时 DWrite 夹到首/尾，正是边缘起手/收手要的
		sp.index = e->hitTextIndex(p);
	}
	return sp;
}

void ToolOcr::applySelection()
{
	const int n = (int)editors.size();
	if (n == 0) return;
	boxSparseSelection_ = false;
	if (selALine_ < 0 || selBLine_ < 0) { clearSelection(); return; }

	// 竖排整版按空间矩形选：从左上拖到右下时，所有列、所有字的范围都应命中，
	// 不能只依赖编辑器数组顺序（OCR 的列顺序和视觉左右顺序不一定一致）。
	int verticalCount = 0;
	for (auto* e : editors) {
		auto* t = castAs<OcrText>(e);
		if (t && t->vertical) ++verticalCount;
	}
	if (selSpatial_ && verticalCount * 2 >= n) {
		const int x0 = std::min(selAnchor_.x, selCurrent_.x);
		const int x1 = std::max(selAnchor_.x, selCurrent_.x);
		const int y0 = std::min(selAnchor_.y, selCurrent_.y);
		const int y1 = std::max(selAnchor_.y, selCurrent_.y);
		int first = -1, last = -1, firstA = 0, lastB = 0;
		for (int i = 0; i < n; ++i) {
			auto* e = editors[i];
			if (!e) continue;
			if (e->x + e->w < x0 || e->x > x1) { setEditorSelection(e, 0, 0); continue; }
			auto* ot = castAs<OcrText>(e);
			if (!ot || !ot->vertical) { setEditorSelection(e, 0, 0); continue; }
			if (y1 < e->y || y0 > e->y + e->h) { setEditorSelection(e, 0, 0); continue; }
			const std::wstring& stacked = e->getText();
			auto toLogical = [&](int raw) {
				int logical = 0;
				for (int k = 0; k < raw && k < (int)stacked.size(); ++k)
					if (stacked[k] != L'\r' && stacked[k] != L'\n') ++logical;
				return logical;
			};
			auto indexAt = [&](int y) {
				if (y <= e->y) return 0;
				if (y >= e->y + e->h) return (int)ot->logical.size();
				POINT p{ (LONG)(e->x + 1.f), (LONG)y };
				return toLogical(e->hitTextIndex(p));
			};
			int a = indexAt(y0), b = indexAt(y1);
			if (a > b) std::swap(a, b);
			auto toRaw = [&](int logical) {
				int raw = 0, seen = 0;
				while (raw < (int)stacked.size() && seen < logical) {
					if (stacked[raw] != L'\r' && stacked[raw] != L'\n') ++seen;
					++raw;
				}
				return raw;
			};
			setEditorSelection(e, std::clamp(toRaw(a), 0, (int)stacked.size()),
				std::clamp(toRaw(b), 0, (int)stacked.size()));
			if (first < 0) { first = i; firstA = a; }
			last = i;
			lastB = b;
		}
		if (first < 0) {
			clearSelection();
		}
		else {
			selALine_ = first;
			selAIdx_ = firstA;
			selBLine_ = last;
			selBIdx_ = lastB;
		}
		return;
	}

	// 阅读顺序（行优先）归一化
	int sl = selALine_, si = selAIdx_, el = selBLine_, ei = selBIdx_;
	if (sl > el || (sl == el && si > ei)) { std::swap(sl, el); std::swap(si, ei); }
	for (int i = 0; i < n; ++i) {
		auto* e = editors[i];
		if (!e) continue;
		if (i < sl || i > el) { setEditorSelection(e, 0, 0); continue; }
		auto* ot = castAs<OcrText>(e);
		const bool vert = ot && ot->vertical;
		const int len = vert ? (int)ot->logical.size() : (int)e->getText().size();
		int a = 0, b = 0;
		if (sl == el) { a = si; b = ei; }
		else if (i == sl) { a = si; b = len; }
		else if (i == el) { a = 0; b = ei; }
		else { a = 0; b = len; }
		if (vert) {
			// 逻辑字符下标 → 竖排控件下标（控件里每个字之间有换行符）
			const std::wstring& stacked = e->getText();
			auto toRaw = [&](int index) {
				int raw = 0, seen = 0;
				while (raw < (int)stacked.size() && seen < index) {
					if (stacked[raw] != L'\r' && stacked[raw] != L'\n') ++seen;
					++raw;
				}
				return raw;
			};
			const int rawA = std::clamp(toRaw(a), 0, (int)stacked.size());
			const int rawB = std::clamp(toRaw(b), rawA, (int)stacked.size());
			setEditorSelection(e, rawA, rawB);
		}
		else {
			setEditorSelection(e, a, b);
		}
	}
}

void ToolOcr::clearSelection()
{
	for (auto* e : editors) if (e) setEditorSelection(e, 0, 0);
	selDragging_ = false;
	selSpatial_ = false;
	selALine_ = selBLine_ = -1;
	selAIdx_ = selBIdx_ = 0;
	boxSelecting_ = false;
	boxMoved_ = false;
	boxSparseSelection_ = false;
}

// 点在文字上（字形排版框内）返回行号；空白处返回 -1。
bool ToolOcr::nearTextBand(POINT client) const
{
	// 只拦"文字行 + 一点外扩"：远处空白留给贴图拖动。
	// 纵向多留一点，行间空白也能直接起手框选；贴图边缘/大块留白仍可拖动。
	const float padX = 20.f * (dpi > 0.f ? dpi : 1.f);
	const float padY = 20.f * (dpi > 0.f ? dpi : 1.f);
	for (auto* e : editors) {
		if (!e) continue;
		if ((float)client.x >= e->x - padX && (float)client.x <= e->x + e->w + padX
			&& (float)client.y >= e->y - padY && (float)client.y <= e->y + e->h + padY)
			return true;
	}
	return false;
}

int ToolOcr::textLineAt(POINT client) const
{
	// 文字框外扩 4px：点在字上、或贴着字的边，都算"以文字为起点"，走文字拖选；
	// 再往外才是空白，起矩形框选。避免差 1px 就从文字选择变成框选。
	const float pad = 4.f * (dpi > 0.f ? dpi : 1.f);
	for (size_t i = 0; i < editors.size(); ++i) {
		auto* e = editors[i];
		if (!e) continue;
		if ((float)client.x >= e->x - pad && (float)client.x <= e->x + e->w + pad
			&& (float)client.y >= e->y - pad && (float)client.y <= e->y + e->h + pad)
			return (int)i;
	}
	return -1;
}

void ToolOcr::beginBoxSelection(POINT client)
{
	boxSelecting_ = true;
	boxMoved_ = false;
	boxStart_ = boxCurrent_ = client;
	// 框选只保留"矩形内的行"：先把旧选区清空，不做叠加/反选。
	for (auto* e : editors) if (e) setEditorSelection(e, 0, 0);
	boxSparseSelection_ = false;
	selDragging_ = false;
	selSpatial_ = false;
	selALine_ = selBLine_ = -1;
	SetFocus(hwnd);
	SetCapture(hwnd);
	refresh();
}

void ToolOcr::updateBoxSelection(POINT client)
{
	if (!boxSelecting_) return;
	boxCurrent_ = client;
	const int dx = client.x - boxStart_.x, dy = client.y - boxStart_.y;
	if (!boxMoved_ && dx * dx + dy * dy >= 16) boxMoved_ = true;   // 4px 起判，避免单击误选
	if (!boxMoved_) return;

	const int l = (std::min)(boxStart_.x, boxCurrent_.x);
	const int r = (std::max)(boxStart_.x, boxCurrent_.x);
	const int t = (std::min)(boxStart_.y, boxCurrent_.y);
	const int b = (std::max)(boxStart_.y, boxCurrent_.y);
	for (size_t i = 0; i < editors.size(); ++i) {
		auto* e = editors[i];
		if (!e) continue;
		const bool hit = (e->x + e->w >= (float)l && e->x <= (float)r
			&& e->y + e->h >= (float)t && e->y <= (float)b);
		const int len = (int)e->getText().size();
		setEditorSelection(e, 0, hit ? len : 0);   // 只选矩形内的整行，其余一律取消
	}
	refresh();
}

void ToolOcr::finishBoxSelection(bool moved)
{
	boxSelecting_ = false;
	if (GetCapture() == hwnd) ReleaseCapture();
	if (!moved) {
		clearSelection();
	}
	else {
		boxSparseSelection_ = true;   // selectedText() 按各行实际选区拼文本
		selDragging_ = false;
		selSpatial_ = false;
		selALine_ = selBLine_ = -1;
	}
	boxMoved_ = false;
	refresh();
}

std::wstring ToolOcr::selectedText() const
{
	const int n = (int)editors.size();
	// 矩形框选：选中的行不一定连续，直接按各行当前选区拼；竖排控件里的
	// 选择范围是"每个字一行"的 raw 下标，拼接时把换行去掉。
	if (boxSparseSelection_) {
		std::wstring out;
		for (auto* e : editors) {
			if (!e) continue;
			auto* ot = castAs<OcrText>(e);
			if (!ot || ot->lastSelA < 0 || ot->lastSelB <= ot->lastSelA) continue;
			const std::wstring& t = e->getText();
			const int a = std::clamp(ot->lastSelA, 0, (int)t.size());
			const int b = std::clamp(ot->lastSelB, a, (int)t.size());
			std::wstring part = t.substr((size_t)a, (size_t)(b - a));
			if (ot->vertical) part.erase(std::remove(part.begin(), part.end(), L'\n'), part.end());
			if (part.empty()) continue;
			if (!out.empty()) out += L'\n';
			out += part;
		}
		return out;
	}
	if (n == 0 || selALine_ < 0 || selBLine_ < 0) return L"";
	int sl = selALine_, si = selAIdx_, el = selBLine_, ei = selBIdx_;
	if (sl > el || (sl == el && si > ei)) { std::swap(sl, el); std::swap(si, ei); }
	if (sl < 0 || el >= n) return L"";
	std::wstring out;
	for (int i = sl; i <= el; ++i) {
		auto* e = editors[i];
		if (!e) continue;
		auto* ot = castAs<OcrText>(e);
		const std::wstring t = (ot && ot->vertical) ? ot->logical : e->getText();
		const int len = (int)t.size();
		int a = (i == sl) ? si : 0;
		int b = (i == el) ? ei : len;
		a = std::clamp(a, 0, len);
		b = std::clamp(b, 0, len);
		if (b <= a) continue;
		if (!out.empty()) out += L'\n';
		out += t.substr((size_t)a, (size_t)(b - a));
	}
	return out;
}

void ToolOcr::layout()
{
	Ling::WinBase::layout();
	// 标注/控件镜像层：两个窗口无法互相穿插，把宿主的内容镜像到本窗口顶层。
	// 控件画在标注之后（同一层里最后画），保证锁定/编辑/关闭永远在文字与标注之上。
	if (annotCanvas_ && hasMask_ && (annotPainter_ || chromePainter_ || boxSelecting_)) {
		auto* ctx = annotCanvas_->startPaint();
		if (ctx) {
			ctx->Clear(0);
			if (annotPainter_) {
				ctx->SetTransform(D2D1::Matrix3x2F::Translation(-maskRect_.left, -maskRect_.top));
				annotPainter_(ctx);
			}
			if (chromePainter_) {
				ctx->SetTransform(D2D1::Matrix3x2F::Identity());
				chromePainter_(ctx);
			}
			if (boxSelecting_) {
				ctx->SetTransform(D2D1::Matrix3x2F::Identity());
				paintMarquee(ctx);
			}
			annotCanvas_->finishPaint();
		}
	}
}

void ToolOcr::paintMarquee(ID2D1DeviceContext* ctx)
{
	if (!ctx || !boxSelecting_) return;
	const float l = (float)(std::min)(boxStart_.x, boxCurrent_.x);
	const float t = (float)(std::min)(boxStart_.y, boxCurrent_.y);
	const float r = (float)(std::max)(boxStart_.x, boxCurrent_.x);
	const float b = (float)(std::max)(boxStart_.y, boxCurrent_.y);
	if (r - l < 1.f || b - t < 1.f) return;
	// 绿色虚线框：不填充，避免盖住原图文字。
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> stroke;
	const D2D1_COLOR_F green = D2D1::ColorF(0.13f, 0.77f, 0.37f, 1.f);   // #22C55E
	if (FAILED(ctx->CreateSolidColorBrush(green, stroke.GetAddressOf())) || !stroke) return;
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle> dash;
	if (auto* d2d = Ling::D2D::get(); d2d && d2d->d2dFactory) {
		const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
			D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
			D2D1_LINE_JOIN_MITER, 10.f, D2D1_DASH_STYLE_DASH, 0.f);
		d2d->d2dFactory->CreateStrokeStyle(props, nullptr, 0, dash.GetAddressOf());
	}
	ctx->DrawRectangle(D2D1::RectF(l, t, r, b), stroke.Get(), 1.f, dash.Get());
}

void ToolOcr::syncToMask(const D2D1_RECT_F& maskRect, int hostX, int hostY)
{
	maskRect_ = maskRect;
	hasMask_ = true;
	hostX_ = hostX;
	hostY_ = hostY;
	const int left = (int)std::lround(maskRect.left);
	const int top = (int)std::lround(maskRect.top);
	const int right = (int)std::lround(maskRect.right);
	const int bottom = (int)std::lround(maskRect.bottom);
	// 面板尺寸取「覆盖矩形」；识别源图尺寸 imgW/imgH 保持不变 ——
	// rebuildEditors 用 w/imgW 求缩放比，贴图缩放后识别框才会跟着一起放大。
	const int panelW = std::max(1, right - left);
	const int panelH = std::max(1, bottom - top);
	const bool sizeChanged = (panelW != panelW_ || panelH != panelH_);
	panelW_ = panelW;
	panelH_ = panelH;
	// 结果面板按选区所在显示器取 DPI：截图主窗可能跨屏，host->dpi 未必是选区屏的
	// 缩放。否则文字仍按图缩放，但右上角复制/对比按钮这类纯逻辑尺寸的控件会停在旧 DPI。
	const RECT selScreen{
		hostX + (LONG)std::lround(maskRect.left),
		hostY + (LONG)std::lround(maskRect.top),
		hostX + (LONG)std::lround(maskRect.right),
		hostY + (LONG)std::lround(maskRect.bottom)
	};
	const float targetDpi = DpiUtil::dpiForRect(selScreen);
	if (targetDpi > 0.f && std::fabs(targetDpi - dpi) > 0.001f) {
		dpi = targetDpi;
		// 重新把逻辑尺寸套到当前 DPI，右上角按钮才会跟着选区屏缩放。
		if (body) body->applyDpiChange();
	}
	applyMaskGeometry();
	// 字号和坐标都是按 dpi 换算的：dpi 变了（换屏 / 改缩放）必须重排。
	// dpi 的变化就发生在上面的 setPosition 里，所以放在这里判断。
	if (sizeChanged || std::fabs(dpi - builtDpi_) > 0.001f) rebuildEditors();
}

// 把面板重新贴回选区。跨屏缩放不同时，系统会在 WM_DPICHANGED 后按「建议矩形」改窗口尺寸，
// 所以 DPI 稳定后再按选区物理尺寸重算一次；顺序仍是先定位、后定尺寸。
void ToolOcr::applyMaskGeometry()
{
	if (!hwnd || !hasMask_ || panelW_ <= 0 || panelH_ <= 0) return;
	setPosition(hostX_ + (int)std::lround(maskRect_.left),
		hostY_ + (int)std::lround(maskRect_.top));
	setSize((float)panelW_ / dpi, (float)panelH_ / dpi);
}

bool ToolOcr::hitText(POINT client)
{
	if (!hwnd || !IsWindowVisible(hwnd)) return false;
	for (auto* e : editors) {
		if (e && e->isPosIn(client)) return true;
	}
	// 背景块也归"文字区域"：框内留白同样是文字的地盘，只有框间空档才让给窗口拖动。
	// 文本重排的背景块铺满整块，不能算（否则整张贴图都没法拖了）。
	if (!reflow_) {
		for (auto* bg : bgs_) {
			if (bg && bg->isPosIn(client)) return true;
		}
	}
	return false;
}

BOOL ToolOcr::setCursor()
{
	if (hwnd) {
		POINT p{};
		GetCursorPos(&p);
		ScreenToClient(hwnd, &p);
		if (pinOverlay_ && chromeHit_ && chromeHit_(p)) return Ling::WinBase::setCursor();
		if (buttonsShown_ && ((copyBtn && copyBtn->isPosIn(p)) || (compareBtn && compareBtn->isPosIn(p))))
			return Ling::WinBase::setCursor();
		if (reflow_) return Ling::WinBase::setCursor();
		// 框选不改变光标：文字拖选、矩形框选都用普通箭头。
		return Ling::WinBase::setCursor();
	}
	return Ling::WinBase::setCursor();
}

LRESULT ToolOcr::onHitTest(const POINT screenPos)
{
	POINT client = screenPos;
	ScreenToClient(hwnd, &client);
	// 截图宿主：结果面板铺满选区，整块都归 OCR —— 空白处也能起手拖选文字。
	if (!pinOverlay_) return HTCLIENT;
	// 贴图拖动和框选要兼顾：
	//   · 文字行本身 + 8px 外扩 → 归 OCR（文字拖选 / 行边起手框选）；
	//   · 远处空白 → 穿透给贴图，正常拖动移位、缩放；
	//   · 任意空白想框选时按住 Ctrl 拖，浮层才临时接收整块面板。
	if (pinOverlay_ && chromeHit_ && chromeHit_(client)) return HTCLIENT;
	if (buttonsShown_ && ((copyBtn && copyBtn->isPosIn(client)) || (compareBtn && compareBtn->isPosIn(client))))
		return HTCLIENT;
	if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) return HTCLIENT;
	if (nearTextBand(client)) return HTCLIENT;
	return HTTRANSPARENT;
}

void ToolOcr::onMinMaxInfo(MINMAXINFO* mmi)
{
	mmi->ptMinTrackSize.x = 1;
	mmi->ptMinTrackSize.y = 1;
}
