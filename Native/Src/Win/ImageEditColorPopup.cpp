#include "pch.h"
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <functional>
#include <string>
#include <vector>
#include <wrl/client.h>
#include "../Tool/IconCodes.h"
#include "../Tool/ColorSwatch.h"
#include "../Tool/ToolbarChrome.h"
#include "../Tool/ToolbarStore.h"
#include "../Util.h"
#include "ImageEditTheme.h"
#include "ImageEditColorPopup.h"
#include "ScreenCapture.h"

using namespace Microsoft::WRL;

namespace {
    // 临时诊断日志（定位吸管问题用）：%TEMP%\snowair_colorpick.log
    void pickLog(const wchar_t* fmt, ...)
    {
        wchar_t path[MAX_PATH]{};
        GetTempPathW(MAX_PATH, path);
        wcscat_s(path, L"snowair_colorpick.log");
        FILE* f = nullptr;
        if (_wfopen_s(&f, path, L"a, ccs=UTF-8") != 0 || !f) return;
        SYSTEMTIME st{};
        GetLocalTime(&st);
        fwprintf(f, L"[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        va_list ap;
        va_start(ap, fmt);
        vfwprintf(f, fmt, ap);
        va_end(ap);
        fwprintf(f, L"\n");
        fclose(f);
    }

    // 色板/滑条的内容都先在 2× 位图上画，再高质量缩小贴回（与工具栏气泡同一套逻辑）：
    // 圆角/端点的 AA 和渐变的轻微色阶都被平均掉，看起来更干净。
    constexpr float kSuperSample{ 2.f };
    constexpr float kPadL{ 14.f }, kPadT{ 14.f }, kPadB{ 11.f };
    constexpr float kPanelW{ 200.f }, kPanelH{ 292.f };
    constexpr float kBoardW{ 174.f }, kBoardH{ 140.f }, kBoardRadius{ 10.f };
    constexpr float kPanelRadius{ 15.f };                   // 截图浮动与图片编辑器取色器统一外框圆角
    constexpr float kRowGap{ 12.f };                        // 色板 → 滑条行
    constexpr float kStripW{ 132.f }, kStripH{ 12.f }, kStripRadius{ 6.f };
    constexpr float kStripGapY{ 14.f };                     // 色相条 → 透明度条
    constexpr float kHueY{ kBoardH + kRowGap };             // 152
    constexpr float kAlphaY{ kHueY + kStripH + kStripGapY };// 178
    constexpr float kStripX{ kBoardW - kStripW };           // 42（滑条靠右）
    constexpr float kCanvasH{ kAlphaY + kStripH };          // 190
    // 自绘画布铺满面板宽（含指针出界余量）：滑条两端/色板边角的圆环指针
    // 半径接近 10，若画布只有色板大小，指针会被画布自身边界裁成半个。
    constexpr float kCanvasW{ kPanelW };
    constexpr float kCanvasSurfaceH{ kPadT + kCanvasH + 10.f };
    constexpr float kPickSize{ 28.f };                      // 吸管按钮（4 内边距 + 20 图标）
    // 吸管在两条滑条之间垂直居中
    constexpr float kPickY{ kHueY + (kStripH * 2.f + kStripGapY - kPickSize) * 0.5f };
    constexpr float kRowH{ 28.f };
    constexpr float kHexRowW{ 122.f };                      // 色块 + #RRGGBB
    constexpr float kAlphaRowW{ 42.f };                      // 百分比输入
    constexpr float kHexY{ kCanvasH + 14.f };               // 204（相对内容区）
    constexpr float kPresetTop{ kHexY + kRowH + 11.f };     // 243
    constexpr float kPresetBox{ 24.f };                     // 18 色块 + 3 内边距
    constexpr float kPresetGap{ (kBoardW - 6.f * kPresetBox) / 5.f };
    // 滑条命中区左右各外扩这么多（逻辑像素）：指针贴在端点时也能一把按住
    constexpr float kStripHitPad{ 8.f };

    // 预设色：与截图属性栏的 6 个常用色一致
    const uint32_t kPresets[6]{
        0xFF272CFF, 0x00FF40FF, 0x1677FFFF, 0xFFCC00FF, 0x0F0F0FFF, 0xFFFFFFFF
    };

    // 取色器有两套互不关联的主题：
    //   · 图片编辑器内嵌取色器 → 跟随软件外观（浅色 / 深色）
    //   · 截图 / 贴图工具栏的浮动取色器 → 跟随工具栏主题
    struct PickerPalette
    {
        uint32_t windowBg{ 0x262626FF };
        uint32_t border{ 0x333333FF };
        uint32_t inputBg{ 0x232323FF };
        uint32_t controlBg{ 0x232323FF };
        uint32_t controlHover{ 0x333333FF };
        uint32_t fg{ 0xFAFAFAFF };
        uint32_t fgMuted{ 0xA3A3A3FF };
        uint32_t placeholder{ 0x737373FF };
        uint32_t unitDim{ 0xFFFFFF33 };
        bool dark{ true };
    };

    uint32_t pickerWithAlpha(uint32_t c, uint32_t a)
    {
        return (c & 0xFFFFFF00u) | (a & 0xFFu);
    }

    uint32_t pickerMixColor(uint32_t a, uint32_t b, float t)
    {
        auto mix = [t](uint32_t x, uint32_t y) {
            return (int)std::lround((float)x + ((float)y - (float)x) * t);
        };
        const uint32_t r = (uint32_t)mix((a >> 24) & 0xFF, (b >> 24) & 0xFF);
        const uint32_t g = (uint32_t)mix((a >> 16) & 0xFF, (b >> 16) & 0xFF);
        const uint32_t bl = (uint32_t)mix((a >> 8) & 0xFF, (b >> 8) & 0xFF);
        const uint32_t al = (uint32_t)mix(a & 0xFF, b & 0xFF);
        return (r << 24) | (g << 16) | (bl << 8) | al;
    }

    bool pickerColorIsDark(uint32_t c)
    {
        const float r = (float)((c >> 24) & 0xFF);
        const float g = (float)((c >> 16) & 0xFF);
        const float b = (float)((c >> 8) & 0xFF);
        return (0.2126f * r + 0.7152f * g + 0.0722f * b) < 128.f;
    }

    PickerPalette imageEditPickerPalette()
    {
        PickerPalette p;
        p.windowBg = ImageEditTheme::windowBg;
        p.border = ImageEditTheme::cardLine;
        p.inputBg = ImageEditTheme::inputBg;
        p.controlBg = ImageEditTheme::trackBg;
        p.controlHover = ImageEditTheme::hoverBg;
        p.fg = ImageEditTheme::fg;
        p.fgMuted = ImageEditTheme::fgMuted;
        p.placeholder = ImageEditTheme::placeholder;
        p.unitDim = ImageEditTheme::unitDim;
        p.dark = ImageEditTheme::dark;
        return p;
    }

    PickerPalette toolbarPickerPalette()
    {
        const ToolbarStore::Colors c = ToolbarStore::current();
        PickerPalette p;
        p.windowBg = c.primary;
        p.border = pickerWithAlpha(c.icon, 0x1Au);   // 与工具栏描边同透明度（neutral border）
        p.inputBg = c.hover;
        p.controlBg = c.hover;
        p.controlHover = pickerMixColor(c.hover, c.icon, 0.10f);
        p.fg = c.icon;
        p.fgMuted = pickerWithAlpha(c.icon, 0xB3u);
        p.placeholder = pickerWithAlpha(c.icon, 0x66u);
        p.unitDim = pickerWithAlpha(c.icon, 0x99u);
        p.dark = pickerColorIsDark(c.primary);
        return p;
    }

    // 本文件内部统一用 packed RGB（0x00RRGGBB）表示颜色，透明度单独用 percent；
    // Ling 的 uint32 颜色是 RRGGBBAA，只在 apply 回调与色块赋值时转换。
    void hsvToRgb(float h, float s, float v, uint32_t& outRgb)
    {
        h = std::fmod(h + 1.f, 1.f) * 6.f;
        const int i = (int)h;
        const float f = h - (float)i;
        const float p = v * (1.f - s);
        const float q = v * (1.f - s * f);
        const float t = v * (1.f - s * (1.f - f));
        float r = 0.f, g = 0.f, b = 0.f;
        switch (i % 6) {
        case 0: r = v; g = t; b = p; break;
        case 1: r = q; g = v; b = p; break;
        case 2: r = p; g = v; b = t; break;
        case 3: r = p; g = q; b = v; break;
        case 4: r = t; g = p; b = v; break;
        default: r = v; g = p; b = q; break;
        }
        outRgb = ((uint32_t)std::lround(r * 255.f) << 16)
            | ((uint32_t)std::lround(g * 255.f) << 8)
            | (uint32_t)std::lround(b * 255.f);
    }

    // 灰阶/纯黑没有色相：这种输入保留当前色相，避免色相条指针跳回红色起点
    void rgbToHsv(uint32_t rgb, float& h, float& s, float& v)
    {
        const float r = ((rgb >> 16) & 0xFF) / 255.f;
        const float g = ((rgb >> 8) & 0xFF) / 255.f;
        const float b = (rgb & 0xFF) / 255.f;
        const float mx = (std::max)({ r, g, b });
        const float mn = (std::min)({ r, g, b });
        const float d = mx - mn;
        v = mx;
        s = mx <= 0.f ? 0.f : d / mx;
        if (d <= 0.f) return;
        if (mx == r) h = (g - b) / d / 6.f;
        else if (mx == g) h = (2.f + (b - r) / d) / 6.f;
        else h = (4.f + (r - g) / d) / 6.f;
        if (h < 0.f) h += 1.f;
    }

    // "#RRGGBB" / "RRGGBB"（大小写均可）：只有凑满 6 位才算有效输入，
    // 避免用户一边输入一边被中间态改色（例如 "#FF" 被当成 #0000FF）。
    bool parseHexColor(const std::wstring& text, uint32_t& out)
    {
        wchar_t digits[7]{};
        int n = 0;
        for (wchar_t c : text) {
            if (c == L'#' || c == L' ' || c == L'\t') continue;
            const bool hex = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
            if (!hex || n >= 6) return false;
            digits[n++] = c;
        }
        if (n != 6) return false;
        unsigned v = 0;
        if (swscanf_s(digits, L"%6X", &v) != 1) return false;
        out = v & 0xFFFFFFu;
        return true;
    }

    // 面板底板：只在布局/尺寸变化时画一次，拖动取色时不再重复绘制。
    // 用与工具栏气泡同一套 2× 超采样圆角绘制，避免 Composition 圆角裁剪的锯齿。
    class ChromeCanvas : public Ling::Canvas
    {
    public:
        explicit ChromeCanvas(Ling::WinBase* w) : Ling::Canvas(w) {}
        uint32_t bg{ 0x262626FF };
        uint32_t borderRgba{ 0x333333FF };
        // 截图工具栏的独立浮窗：同一块底板改成「描边气泡 + 指向色块的箭头」。
        bool bubble{ false };
        float bubbleArrowX{ 0.f };
        bool bubbleTipDown{ false };
        bool bubbleBorderless{ false };

        void layout() override
        {
            Ling::Canvas::layout();
            paint();
        }

        void paint()
        {
            auto ctx = startPaint();
            if (!ctx) return;
            ctx->Clear(0);
            const float d = (win && win->dpi > 0.f) ? win->dpi : 1.f;
            ComPtr<ID2D1SolidColorBrush> brush;
            ctx->CreateSolidColorBrush(Ling::Color(bg).getD2DColor(), brush.GetAddressOf());
            if (brush && w > 0.f && h > 0.f) {
                if (bubble) {
                    ToolbarChrome::paintPropBubble(ctx, w, h, d, brush.Get(), bubbleArrowX,
                        bubbleTipDown, bubbleBorderless ? 0.f : ToolbarTheme::borderWidth, borderRgba,
                        kPanelRadius);
                }
                else {
                    ToolbarChrome::paintRoundBar(ctx, D2D1::RectF(0.f, 0.f, w, h),
                        kPanelRadius * d, brush.Get(), 0.f);
                }
            }
            finishPaint();
        }
    };

    // 饱和度/明度板 + 色相条 + 透明度条（一块 Canvas 全部自绘，尺寸固定）
    class PickerCanvas : public Ling::Canvas
    {
    public:
        explicit PickerCanvas(Ling::WinBase* w) : Ling::Canvas(w) {}
        float hue{ 0.f }, sat{ 1.f }, val{ 1.f }, alpha{ 1.f };
        uint32_t rgb{ 0xFFFFFF };

        // 色板/两条滑条都先烘成方形位图，再用圆角几何一次性贴回：
        // 多次圆角填充各自 AA 会在角/端点叠出噪点，烘图后只剩贴回时这一次 AA。
        // 各自缓存，内容不变（色板色相、透明度条颜色）时不重复绘制。
        ComPtr<ID2D1Bitmap1> boardBmp, hueBmp, alphaBmp;
        uint32_t boardHue{ 0xFFFFFFFF }, alphaRgb{ 0xFFFFFFFF };
        float boardW{ 0.f }, boardH{ 0.f };
        float hueW{ 0.f }, hueH{ 0.f };
        float alphaW{ 0.f }, alphaH{ 0.f };

        void layout() override
        {
            Ling::Canvas::layout();
            paint();
        }

        void paint()
        {
            auto ctx = startPaint();
            if (!ctx) return;
            ctx->Clear(0);
            const float d = (win && win->dpi > 0.f) ? win->dpi : 1.f;

            uint32_t hueRgb = 0;
            hsvToRgb(hue, 1.f, 1.f, hueRgb);

            // 圆角几何
            auto fillRound = [ctx, d](float x, float y, float rw, float rh, float rad, ID2D1Brush* br) {
                ComPtr<ID2D1Factory> fac;
                ctx->GetFactory(fac.GetAddressOf());
                ComPtr<ID2D1RoundedRectangleGeometry> geo;
                if (fac) {
                    fac->CreateRoundedRectangleGeometry(
                        D2D1::RoundedRect(D2D1::RectF(x, y, x + rw, y + rh), rad * d, rad * d),
                        geo.GetAddressOf());
                }
                if (geo) ctx->FillGeometry(geo.Get(), br);
                else ctx->FillRectangle(D2D1::RectF(x, y, x + rw, y + rh), br);
            };

            // —— 饱和度/明度板：底 = 纯色相，左叠白（低饱和），下叠黑（低明度）
            // 画布从面板左上角起算，所有绘制都加 (kPadL, kPadT) 偏移 —— 画布比色板大，
            // 指针圆环越出色板/滑条端点时仍在画布内，不会被裁。
            const float ox = kPadL * d, oy = kPadT * d;
            const float bw = kBoardW * d, bh = kBoardH * d;
            if (auto* bmp = ensureBoard(ctx, bw, bh, hueRgb))
                paintBaked(ctx, ox, oy, bw, bh, kBoardRadius, bmp);
            else {
                // 位图不可用时的兜底：只铺纯色相（不做三层叠加，避免四角噪点）
                ComPtr<ID2D1SolidColorBrush> base;
                ctx->CreateSolidColorBrush(HueColor(hueRgb), base.GetAddressOf());
                fillRound(ox, oy, bw, bh, kBoardRadius, base.Get());
            }
            // 色板选中点：白圈 + 当前色填充
            {
                // 圆心内缩 6，指针不会在边角糊出去
                const float inset = 6.f * d;
                const float mx = ox + std::clamp(bw * std::clamp(sat, 0.f, 1.f), inset, bw - inset);
                const float my = oy + std::clamp(bh * (1.f - std::clamp(val, 0.f, 1.f)), inset, bh - inset);
                drawThumb(ctx, mx, my, rgb, d);
            }

            const float sx = ox + kStripX * d;
            const float sw = kStripW * d, sh = kStripH * d;
            const float hueY = oy + kHueY * d;
            const float alphaY = oy + kAlphaY * d;
            // 指针圆心内缩 6，端点处整颗指针仍在轨道内。
            const float thumbInset = 6.f * d;
            auto thumbX = [&](float t) {
                return sx + thumbInset + (sw - thumbInset * 2.f) * std::clamp(t, 0.f, 1.f);
            };

            // 色相条：六段线性渐变
            {
                if (auto* bmp = ensureHue(ctx, sw, sh))
                    paintBaked(ctx, sx, hueY, sw, sh, kStripRadius, bmp);
                else {
                    D2D1_GRADIENT_STOP hueStops[6]{
                        { 0.f, D2D1::ColorF(1.f, 0.f, 0.f) },
                        { 0.2f, D2D1::ColorF(1.f, 0.851f, 0.f) },
                        { 0.4f, D2D1::ColorF(0.118f, 1.f, 0.f) },
                        { 0.6f, D2D1::ColorF(0.f, 1.f, 0.918f) },
                        { 0.8f, D2D1::ColorF(0.035f, 0.f, 1.f) },
                        { 1.f, D2D1::ColorF(1.f, 0.f, 0.867f) },
                    };
                    ComPtr<ID2D1GradientStopCollection> col;
                    ctx->CreateGradientStopCollection(hueStops, 6, col.GetAddressOf());
                    ComPtr<ID2D1LinearGradientBrush> br;
                    ctx->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(sx, hueY), D2D1::Point2F(sx + sw, hueY)),
                        col.Get(), br.GetAddressOf());
                    fillRound(sx, hueY, sw, sh, kStripRadius, br.Get());
                }
                drawThumb(ctx, thumbX(hue), hueY + sh * 0.5f, hueRgb, d);
            }

            // —— 透明度条：白 → 当前色
            {
                if (auto* bmp = ensureAlpha(ctx, sw, sh, rgb))
                    paintBaked(ctx, sx, alphaY, sw, sh, kStripRadius, bmp);
                else {
                    D2D1_GRADIENT_STOP stops[2]{
                        { 0.f, D2D1::ColorF(1.f, 1.f, 1.f, 1.f) },
                        { 1.f, HueColor(rgb) },
                    };
                    ComPtr<ID2D1GradientStopCollection> col;
                    ctx->CreateGradientStopCollection(stops, 2, col.GetAddressOf());
                    ComPtr<ID2D1LinearGradientBrush> br;
                    ctx->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(sx, alphaY), D2D1::Point2F(sx + sw, alphaY)),
                        col.Get(), br.GetAddressOf());
                    fillRound(sx, alphaY, sw, sh, kStripRadius, br.Get());
                }
                drawThumb(ctx, thumbX(alpha), alphaY + sh * 0.5f, rgb, d);
            }
            finishPaint();
        }

        // 把内容烘到一张位图（方形、无圆角）：之后只用圆角几何贴一次，
        // 避免多块圆角填充各自 AA 在角/端点叠出噪点。
        ComPtr<ID2D1Bitmap1> bake(ID2D1DeviceContext* ctx, float bw, float bh,
            const std::function<void(ID2D1DeviceContext*, float, float)>& draw,
            float ss = kSuperSample)
        {
            const UINT tw = (UINT)std::ceil(bw * ss);
            const UINT th = (UINT)std::ceil(bh * ss);
            if (!tw || !th) return nullptr;
            D2D1_BITMAP_PROPERTIES1 props{};
            props.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
            props.dpiX = 96.f;
            props.dpiY = 96.f;
            props.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET;
            ComPtr<ID2D1Bitmap1> bmp;
            if (FAILED(ctx->CreateBitmap(D2D1::SizeU(tw, th), nullptr, 0, &props, bmp.GetAddressOf())))
                return nullptr;

            ComPtr<ID2D1Image> prevTarget;
            ctx->GetTarget(prevTarget.GetAddressOf());
            D2D1_MATRIX_3X2_F prevXf{};
            ctx->GetTransform(&prevXf);
            ctx->SetTarget(bmp.Get());
            ctx->SetTransform(D2D1::Matrix3x2F::Scale(ss, ss));
            ctx->Clear(D2D1::ColorF(0, 0.f));
            if (draw) draw(ctx, bw, bh);
            ctx->SetTarget(prevTarget.Get());
            ctx->SetTransform(prevXf);
            // 这个位图马上会被当源贴回同一个 DeviceContext：按 Direct2D 的约定，
            // 作为渲染目标写完后再当源使用必须先 Flush（否则第一帧可能读到还没写入的空位图）。
            ctx->Flush();
            return bmp;
        }

        // 圆角几何 + 2× 位图高质量缩小贴回：圆角/端点只做一次 AA
        bool paintBaked(ID2D1DeviceContext* ctx, float x, float y, float bw, float bh,
            float radiusLogical, ID2D1Bitmap1* bmp)
        {
            if (!bmp) return false;
            const float d = (win && win->dpi > 0.f) ? win->dpi : 1.f;
            ComPtr<ID2D1Factory> fac;
            ctx->GetFactory(fac.GetAddressOf());
            ComPtr<ID2D1RoundedRectangleGeometry> geo;
            if (fac) {
                fac->CreateRoundedRectangleGeometry(
                    D2D1::RoundedRect(D2D1::RectF(x, y, x + bw, y + bh),
                        radiusLogical * d, radiusLogical * d),
                    geo.GetAddressOf());
            }
            if (!geo) return false;
            D2D1_BITMAP_BRUSH_PROPERTIES1 bp{
                D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP,
                D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC };
            ComPtr<ID2D1BitmapBrush1> bb;
            ctx->CreateBitmapBrush(bmp, bp, bb.GetAddressOf());
            if (!bb) return false;
            bb->SetTransform(D2D1::Matrix3x2F::Scale(1.f / kSuperSample, 1.f / kSuperSample)
                * D2D1::Matrix3x2F::Translation(x, y));
            ctx->FillGeometry(geo.Get(), bb.Get());
            return true;
        }

        // 色板底：纯色相 + 左白 + 下黑（只在色相/尺寸变化时重建）
        ID2D1Bitmap1* ensureBoard(ID2D1DeviceContext* ctx, float bw, float bh, uint32_t hueRgb)
        {
            if (boardBmp && boardHue == hueRgb
                && std::fabs(bw - boardW) < 0.5f && std::fabs(bh - boardH) < 0.5f)
                return boardBmp.Get();
            boardBmp = bake(ctx, bw, bh, [hueRgb](ID2D1DeviceContext* c, float w, float h) {
                ComPtr<ID2D1SolidColorBrush> base;
                c->CreateSolidColorBrush(HueColor(hueRgb), base.GetAddressOf());
                if (base) c->FillRectangle(D2D1::RectF(0.f, 0.f, w, h), base.Get());
                D2D1_GRADIENT_STOP wStops[2]{
                    { 0.f, D2D1::ColorF(1.f, 1.f, 1.f, 1.f) },
                    { 1.f, D2D1::ColorF(1.f, 1.f, 1.f, 0.f) },
                };
                ComPtr<ID2D1GradientStopCollection> wc;
                c->CreateGradientStopCollection(wStops, 2, wc.GetAddressOf());
                ComPtr<ID2D1LinearGradientBrush> wb;
                c->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.f, 0.f), D2D1::Point2F(w, 0.f)),
                    wc.Get(), wb.GetAddressOf());
                if (wb) c->FillRectangle(D2D1::RectF(0.f, 0.f, w, h), wb.Get());
                D2D1_GRADIENT_STOP bStops[2]{
                    { 0.f, D2D1::ColorF(0.f, 0.f, 0.f, 0.f) },
                    { 1.f, D2D1::ColorF(0.f, 0.f, 0.f, 1.f) },
                };
                ComPtr<ID2D1GradientStopCollection> bc;
                c->CreateGradientStopCollection(bStops, 2, bc.GetAddressOf());
                ComPtr<ID2D1LinearGradientBrush> bb;
                c->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.f, 0.f), D2D1::Point2F(0.f, h)),
                    bc.Get(), bb.GetAddressOf());
                if (bb) c->FillRectangle(D2D1::RectF(0.f, 0.f, w, h), bb.Get());
                });
            if (!boardBmp) return nullptr;
            boardHue = hueRgb;
            boardW = bw;
            boardH = bh;
            return boardBmp.Get();
        }

        // 色相条（固定彩虹，只建一次）
        ID2D1Bitmap1* ensureHue(ID2D1DeviceContext* ctx, float w, float h)
        {
            if (hueBmp && std::fabs(w - hueW) < 0.5f && std::fabs(h - hueH) < 0.5f)
                return hueBmp.Get();
            hueBmp = bake(ctx, w, h, [](ID2D1DeviceContext* c, float bw2, float bh2) {
                D2D1_GRADIENT_STOP stops[6]{
                    { 0.f, D2D1::ColorF(1.f, 0.f, 0.f) },
                    { 0.2f, D2D1::ColorF(1.f, 0.851f, 0.f) },
                    { 0.4f, D2D1::ColorF(0.118f, 1.f, 0.f) },
                    { 0.6f, D2D1::ColorF(0.f, 1.f, 0.918f) },
                    { 0.8f, D2D1::ColorF(0.035f, 0.f, 1.f) },
                    { 1.f, D2D1::ColorF(1.f, 0.f, 0.867f) },
                };
                ComPtr<ID2D1GradientStopCollection> col;
                c->CreateGradientStopCollection(stops, 6, col.GetAddressOf());
                ComPtr<ID2D1LinearGradientBrush> br;
                c->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.f, 0.f), D2D1::Point2F(bw2, 0.f)),
                    col.Get(), br.GetAddressOf());
                if (br) c->FillRectangle(D2D1::RectF(0.f, 0.f, bw2, bh2), br.Get());
                });
            if (!hueBmp) return nullptr;
            hueW = w;
            hueH = h;
            return hueBmp.Get();
        }

        // 透明度条：棋盘底 + 当前色 0→100% 的 alpha 渐变（颜色变了才重建）
        // 用棋盘底而不是纯白/纯色底：选白色或深色时也能一眼看出"透明度"，
        // 否则整条会糊成一条纯色。
        ID2D1Bitmap1* ensureAlpha(ID2D1DeviceContext* ctx, float w, float h, uint32_t fillRgb)
        {
            if (alphaBmp && alphaRgb == fillRgb
                && std::fabs(w - alphaW) < 0.5f && std::fabs(h - alphaH) < 0.5f)
                return alphaBmp.Get();
            alphaBmp = bake(ctx, w, h, [fillRgb](ID2D1DeviceContext* c, float bw2, float bh2) {
                const float cell = 6.f;
                ComPtr<ID2D1SolidColorBrush> light, dark;
                c->CreateSolidColorBrush(D2D1::ColorF(0.92f, 0.92f, 0.92f), light.GetAddressOf());
                c->CreateSolidColorBrush(D2D1::ColorF(0.70f, 0.70f, 0.70f), dark.GetAddressOf());
                if (light && dark) {
                    int row = 0;
                    for (float y = 0.f; y < bh2; y += cell, ++row) {
                        int col = 0;
                        for (float x = 0.f; x < bw2; x += cell, ++col) {
                            auto* br = ((row + col) & 1) ? dark.Get() : light.Get();
                            c->FillRectangle(D2D1::RectF(x, y,
                                (std::min)(x + cell, bw2), (std::min)(y + cell, bh2)), br);
                        }
                    }
                }
                D2D1_COLOR_F c0 = HueColor(fillRgb);
                c0.a = 0.f;
                D2D1_COLOR_F c1 = HueColor(fillRgb);
                c1.a = 1.f;
                D2D1_GRADIENT_STOP stops[2]{ { 0.f, c0 }, { 1.f, c1 } };
                ComPtr<ID2D1GradientStopCollection> col;
                c->CreateGradientStopCollection(stops, 2, col.GetAddressOf());
                ComPtr<ID2D1LinearGradientBrush> br;
                c->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.f, 0.f), D2D1::Point2F(bw2, 0.f)),
                    col.Get(), br.GetAddressOf());
                if (br) c->FillRectangle(D2D1::RectF(0.f, 0.f, bw2, bh2), br.Get());
                });
            if (!alphaBmp) return nullptr;
            alphaRgb = fillRgb;
            alphaW = w;
            alphaH = h;
            return alphaBmp.Get();
        }

        static D2D1_COLOR_F HueColor(uint32_t rgb)
        {
            return D2D1::ColorF(((rgb >> 16) & 0xFF) / 255.f, ((rgb >> 8) & 0xFF) / 255.f, (rgb & 0xFF) / 255.f, 1.f);
        }

        // 指针：16×16 白圈（3px 内描边）+ 当前色填充 + 一圈淡影。
        // 小圆在 1× 直接画时边缘一圈台阶很明显：先 4× 超采样烘图，再高质量缩小贴回。
        void drawThumb(ID2D1DeviceContext* ctx, float cx, float cy, uint32_t fillRgb, float d)
        {
            const float radius = 10.f * d;   // 半幅（含淡影环的外沿）
            auto bmp = bake(ctx, radius * 2.f, radius * 2.f,
                [fillRgb, d](ID2D1DeviceContext* c, float bw, float bh) {
                    const float mx = bw * 0.5f, my = bh * 0.5f;
                    ComPtr<ID2D1SolidColorBrush> shadow;
                    c->CreateSolidColorBrush(D2D1::ColorF(0.f, 0.f, 0.f, 0.28f), shadow.GetAddressOf());
                    c->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(mx, my), 9.5f * d, 9.5f * d), shadow.Get(), 1.f * d);
                    ComPtr<ID2D1SolidColorBrush> fill;
                    c->CreateSolidColorBrush(HueColor(fillRgb), fill.GetAddressOf());
                    c->FillEllipse(D2D1::Ellipse(D2D1::Point2F(mx, my), 6.5f * d, 6.5f * d), fill.Get());
                    ComPtr<ID2D1SolidColorBrush> ring;
                    c->CreateSolidColorBrush(D2D1::ColorF(1.f, 1.f, 1.f, 1.f), ring.GetAddressOf());
                    c->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(mx, my), 8.f * d, 8.f * d), ring.Get(), 3.f * d);
                }, 4.f);
            if (bmp) {
                ctx->DrawBitmap(bmp.Get(),
                    D2D1::RectF(cx - radius, cy - radius, cx + radius, cy + radius),
                    1.f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                return;
            }
            // 位图创建失败时退回直接绘制
            ComPtr<ID2D1SolidColorBrush> shadow;
            ctx->CreateSolidColorBrush(D2D1::ColorF(0.f, 0.f, 0.f, 0.28f), shadow.GetAddressOf());
            ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 9.5f * d, 9.5f * d), shadow.Get(), 1.f * d);
            ComPtr<ID2D1SolidColorBrush> fill;
            ctx->CreateSolidColorBrush(HueColor(fillRgb), fill.GetAddressOf());
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 6.5f * d, 6.5f * d), fill.Get());
            ComPtr<ID2D1SolidColorBrush> ring;
            ctx->CreateSolidColorBrush(D2D1::ColorF(1.f, 1.f, 1.f, 1.f), ring.GetAddressOf());
            ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 8.f * d, 8.f * d), ring.Get(), 3.f * d);
        }
    };

    class PickLoupe;

    class LoupeCanvas : public Ling::Canvas
    {
    public:
        // 放大镜每帧都要重画（跟随光标），必须走 swap chain：
        // CompositionDrawingSurface 每帧 BeginDraw/EndDraw 都要映射一次共享表面，
        // 60 帧下开销足以让放大镜明显落后于光标。
        explicit LoupeCanvas(Ling::WinBase* w) : Ling::Canvas(w) { enableSwapChain(); }
        void layout() override;
        void paint();
        PickLoupe* owner{ nullptr };
    };

    // 吸色放大镜浮窗：白底圆角框，
    // 左侧 7×7 放大格 + 中心格描边，右侧色块/#RRGGBB + 「单击确认颜色」。
    // 置顶 + 点击穿透：跟随光标、全屏可见，但不抢鼠标（点击仍落到持有捕获的编辑窗口）。
    class PickLoupe : public Ling::WinBase
    {
    public:
        PickLoupe(Ling::WinBase* owner, const PickerPalette& pal, bool externalSnapshot = false)
            : palette(pal)
        {
            dpi = (owner && owner->dpi > 0.f) ? owner->dpi : 1.f;
            w = kW * dpi;
            h = kH * dpi;
            // 取一帧完整桌面的静态快照，之后的跟随只从内存里采 7×7：
            // GDI 读屏实测单次约 16ms 且与刷新率同步，每移动一次就 BitBlt 会让放大镜明显落后。
            // 必须在创建放大镜窗口前抓，避免把放大镜自己的上一帧采进去。
            if (!externalSnapshot) prepareSnapshot();
            createNativeWindow(
                WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT, WS_POPUP);
            if (owner && owner->hwnd && hwnd)
                SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, (LONG_PTR)owner->hwnd);
            body->setBg(0);
            canvas_ = body->makeChild<LoupeCanvas>();
            canvas_->setPositionType(Ling::Position::Absolute);
            canvas_->setPosition(Ling::Edge::Left, 0.f);
            canvas_->setPosition(Ling::Edge::Top, 0.f);
            canvas_->setSize(kW, kH);
            canvas_->owner = this;
        }

        ~PickLoupe()
        {
            if (hwnd) { close(); hwnd = nullptr; }
        }

        void setExternalSnapshot(POINT origin, int w, int h, std::vector<BYTE> bgra)
        {
            snapshotRect_ = RECT{ origin.x, origin.y, origin.x + w, origin.y + h };
            snapshotW_ = w;
            snapshotH_ = h;
            snapshot_ = std::move(bgra);
        }

        bool sampleColorAt(POINT screen, uint32_t& rgb) const
        {
            if (snapshotW_ <= 0 || snapshotH_ <= 0) return false;
            const int x = screen.x - snapshotRect_.left;
            const int y = screen.y - snapshotRect_.top;
            if (x < 0 || y < 0 || x >= snapshotW_ || y >= snapshotH_) return false;
            const size_t off = ((size_t)y * snapshotW_ + x) * 4;
            if (off + 4 > snapshot_.size()) return false;
            const BYTE* p = snapshot_.data() + off;
            rgb = ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
            return true;
        }

        // 跟随光标（屏幕坐标），刷新放大格与色号。
        // 位置没变就整帧跳过：吸色时定时器和 mouseMove 会同时喂进来，
        // 同一位置重复 BitBlt + 全窗重绘纯属白做，正是"不跟手"的来源。
        void updateAt(POINT sp)
        {
            if (!hwnd) return;
            if (shown_ && sp.x == lastSp_.x && sp.y == lastSp_.y) return;
            if (!capture(sp)) return;
            lastSp_ = sp;
            color_ = cells_[(kGrid / 2) * kGrid + kGrid / 2];
            MONITORINFO mi{ sizeof(MONITORINFO) };
            HMONITOR mon = MonitorFromPoint(sp, MONITOR_DEFAULTTONEAREST);
            if (mon) GetMonitorInfo(mon, &mi);
            const LONG gap = (LONG)std::lround(18.f * dpi);
            LONG x = sp.x + gap;
            LONG y = sp.y + gap;
            if (x + (LONG)w > mi.rcWork.right) x = sp.x - gap - (LONG)w;
            if (y + (LONG)h > mi.rcWork.bottom) y = sp.y - gap - (LONG)h;
            if (x < mi.rcWork.left) x = mi.rcWork.left;
            if (y < mi.rcWork.top) y = mi.rcWork.top;
            setPosition(x, y);
            if (!shown_) {
                shown_ = true;
                SetWindowPos(hwnd, HWND_TOPMOST, x, y, (int)w, (int)h,
                    SWP_SHOWWINDOW | SWP_NOACTIVATE);
            }
            if (canvas_) canvas_->paint();
        }

        void paintLoupe(ID2D1DeviceContext* ctx, float pw, float ph)
        {
            const float d = (dpi > 0.f) ? dpi : 1.f;
            auto brush = [ctx](uint32_t rgba) {
                ComPtr<ID2D1SolidColorBrush> b;
                ctx->CreateSolidColorBrush(Ling::Color(rgba).getD2DColor(), b.GetAddressOf());
                return b;
            };
            const auto white = brush(palette.windowBg);
            const auto line = brush(palette.border);
            const uint32_t gridRgba = palette.dark ? 0xFFFFFF26u : 0x0000001Au;
            const uint32_t hubRgba = palette.dark ? 0xFFFFFFAAu : 0x00000088u;
            const D2D1_ROUNDED_RECT panel = D2D1::RoundedRect(
                D2D1::RectF(0.5f, 0.5f, pw - 0.5f, ph - 0.5f), 10.f * d, 10.f * d);
            if (white) ctx->FillRoundedRectangle(panel, white.Get());

            // —— 放大格 50×50 @ (6,6)
            const float gx = 6.f * d, gy = 6.f * d, gs = 50.f * d;
            const float cell = gs / kGrid;
            ComPtr<ID2D1Factory> fac;
            ctx->GetFactory(fac.GetAddressOf());
            ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
            if (fac) {
                fac->CreateRoundedRectangleGeometry(
                    D2D1::RoundedRect(D2D1::RectF(gx, gy, gx + gs, gy + gs), 5.f * d, 5.f * d),
                    clipGeo.GetAddressOf());
            }
            if (clipGeo) {
                const D2D1_LAYER_PARAMETERS1 lp = D2D1::LayerParameters1(
                    D2D1::InfiniteRect(), clipGeo.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                ctx->PushLayer(&lp, nullptr);
            }
            // 7×7 抓图 → 一张位图一次缩放贴进去（最近邻，格子边界不糊）：
            // 逐格建画刷 + 49 次 FillRectangle 在跟随光标时是纯浪费。
            {
                BYTE bgra[kGrid * kGrid * 4]{};
                for (int i = 0; i < kGrid * kGrid; ++i) {
                    bgra[i * 4 + 0] = (BYTE)(cells_[i] & 0xFF);
                    bgra[i * 4 + 1] = (BYTE)((cells_[i] >> 8) & 0xFF);
                    bgra[i * 4 + 2] = (BYTE)((cells_[i] >> 16) & 0xFF);
                    bgra[i * 4 + 3] = 0xFF;
                }
                const D2D1_BITMAP_PROPERTIES bp{
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f, 96.f };
                ComPtr<ID2D1Bitmap> shot;
                if (SUCCEEDED(ctx->CreateBitmap(D2D1::SizeU(kGrid, kGrid), bgra, kGrid * 4,
                    bp, shot.GetAddressOf())) && shot) {
                    ctx->DrawBitmap(shot.Get(), D2D1::RectF(gx, gy, gx + gs, gy + gs), 1.f,
                        D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
                }
            }
            if (const auto grid = brush(gridRgba)) {
                for (int i = 1; i < kGrid; ++i) {
                    const float x = gx + i * cell;
                    ctx->DrawLine(D2D1::Point2F(x, gy), D2D1::Point2F(x, gy + gs), grid.Get(), 1.f * d);
                    const float y = gy + i * cell;
                    ctx->DrawLine(D2D1::Point2F(gx, y), D2D1::Point2F(gx + gs, y), grid.Get(), 1.f * d);
                }
            }
            if (const auto hub = brush(hubRgba)) {
                const int mid = kGrid / 2;
                ctx->DrawRectangle(D2D1::RectF(gx + mid * cell, gy + mid * cell,
                    gx + (mid + 1) * cell, gy + (mid + 1) * cell), hub.Get(), 1.f * d);
            }
            if (clipGeo) ctx->PopLayer();
            if (line) {
                ctx->DrawRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(gx, gy, gx + gs, gy + gs), 5.f * d, 5.f * d),
                    line.Get(), 1.f * d);
            }

            // —— 色块 + 色号
            const float sx = 66.f * d, sy = 14.f * d, ss = 16.f * d;
            if (const auto sw = brush((color_ << 8) | 0xFFu)) {
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(sx, sy, sx + ss, sy + ss), 4.f * d, 4.f * d), sw.Get());
            }
            if (line) {
                ctx->DrawRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(sx, sy, sx + ss, sy + ss), 4.f * d, 4.f * d),
                    line.Get(), 1.f * d);
            }
            // 文本布局缓存：提示行/图标只建一次，色号只在颜色变化时重建。
            // CreateTextLayout 每帧建三次在跟随光标时也是明显开销。
            if (!hexLay_ || hexStamp_ != color_) {
                wchar_t hex[16]{};
                swprintf_s(hex, L"#%06X", (unsigned)(color_ & 0xFFFFFF));
                makeLayout(hexLay_, hex, L"Microsoft YaHei UI", 12.f);
                hexStamp_ = color_;
            }
            if (!hintLay_) makeLayout(hintLay_, L"单击确认颜色", L"Microsoft YaHei UI", 10.f);
            if (!iconLay_) makeLayout(iconLay_, Icon::Click, Icon::Family, 14.f);
            drawText(ctx, hexLay_.Get(), palette.fg, sx + 21.f * d, sy - 1.f * d);
            // 提示行：点击图标（\ue6a9）+「单击确认颜色」
            drawText(ctx, iconLay_.Get(), palette.fgMuted, sx + 1.f * d, 39.f * d);
            drawText(ctx, hintLay_.Get(), palette.fgMuted, sx + 20.f * d, 40.f * d);

            if (line) ctx->DrawRoundedRectangle(panel, line.Get(), 1.f * d);
        }

    private:
        void prepareSnapshot();

        bool makeLayout(ComPtr<IDWriteTextLayout>& slot, const std::wstring& text,
            const wchar_t* family, float sizeLogical)
        {
            slot.Reset();
            auto* d2d = Ling::D2D::get();
            if (!d2d || !d2d->dwriteFactory) return false;
            // 图标字体是应用内自定义字体集合（不在系统集合里）：必须用 customFormats，
            // 直接 CreateTextFormat 会找不到字形而显示成方框。
            IDWriteTextFormat* fmt = nullptr;
            ComPtr<IDWriteTextFormat> owned;
            std::wstring key{ family };
            std::transform(key.begin(), key.end(), key.begin(), ::towlower);
            auto it = d2d->customFormats.find(key);
            if (it != d2d->customFormats.end()) {
                fmt = it->second.Get();
            }
            else {
                d2d->dwriteFactory->CreateTextFormat(family, nullptr,
                    DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                    sizeLogical * dpi, L"", owned.GetAddressOf());
                if (!owned) return false;
                fmt = owned.Get();
            }
            d2d->dwriteFactory->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt,
                180.f * dpi, 24.f * dpi, slot.GetAddressOf());
            if (!slot) return false;
            slot->SetFontSize(sizeLogical * dpi, { 0, INT_MAX });
            return true;
        }

        static void drawText(ID2D1DeviceContext* ctx, IDWriteTextLayout* lay,
            uint32_t rgba, float x, float y)
        {
            if (!lay) return;
            ComPtr<ID2D1SolidColorBrush> b;
            ctx->CreateSolidColorBrush(Ling::Color(rgba).getD2DColor(), b.GetAddressOf());
            if (b) ctx->DrawTextLayout(D2D1::Point2F(x, y), lay, b.Get());
        }

        // 以光标为中心取 7×7 个屏幕像素（BGRA→RGB）。
        bool capture(POINT sp)
        {
            // 优先从进入吸色时抓好的桌面快照取样：内存读取几乎零成本，放大镜才能真正跟手。
            if (snapshotW_ > 0 && snapshotH_ > 0 && !snapshot_.empty()) {
                const int half = kGrid / 2;
                const int left = sp.x - half - snapshotRect_.left;
                const int top = sp.y - half - snapshotRect_.top;
                if (left >= 0 && top >= 0 && left + kGrid <= snapshotW_
                    && top + kGrid <= snapshotH_) {
                    for (int y = 0; y < kGrid; ++y) {
                        const BYTE* row = snapshot_.data()
                            + (static_cast<size_t>(top + y) * snapshotW_ + left) * 4;
                        for (int x = 0; x < kGrid; ++x) {
                            const BYTE* p = row + x * 4;
                            cells_[y * kGrid + x] = (static_cast<uint32_t>(p[2]) << 16)
                                | (static_cast<uint32_t>(p[1]) << 8) | p[0];
                        }
                    }
                    return true;
                }
            }
            // 快照覆盖不到（极少数情况：抓屏失败 / 桌面尺寸变化）才退回逐次读屏兜底。
            const int half = kGrid / 2;
            const auto pixels = Util::captureScreen(sp.x - half, sp.y - half, kGrid, kGrid);
            if (pixels.size() != static_cast<size_t>(kGrid) * kGrid * 4) return false;
            for (int i = 0; i < kGrid * kGrid; ++i) {
                const BYTE* p = pixels.data() + i * 4;
                cells_[i] = (static_cast<uint32_t>(p[2]) << 16)
                    | (static_cast<uint32_t>(p[1]) << 8) | p[0];
            }
            return true;
        }

        static constexpr float kW{ 200.f }, kH{ 64.f };
        static constexpr int kGrid{ 7 };
        LoupeCanvas* canvas_{ nullptr };
        bool shown_{ false };
        PickerPalette palette;
        POINT lastSp_{ -1000000, -1000000 };
        uint32_t color_{ 0 };
        uint32_t cells_[kGrid * kGrid]{};
        std::vector<BYTE> snapshot_;
        RECT snapshotRect_{};
        int snapshotW_{ 0 }, snapshotH_{ 0 };
        // 文本布局缓存（提示行/图标常驻，色号随颜色重建）
        ComPtr<IDWriteTextLayout> hexLay_, hintLay_, iconLay_;
        uint32_t hexStamp_{ 0xFFFFFFFFu };
    };

    void PickLoupe::prepareSnapshot()
    {
        const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (vw <= 0 || vh <= 0) return;
        ScreenCapture::dropCachedFrames();
        snapshot_ = ScreenCapture::captureOrGdi(vx, vy, vw, vh);
        if (snapshot_.size() != static_cast<size_t>(vw) * vh * 4) {
            snapshot_.clear();
            return;
        }
        snapshotRect_ = RECT{ vx, vy, vx + vw, vy + vh };
        snapshotW_ = vw;
        snapshotH_ = vh;
    }

    void LoupeCanvas::layout()
    {
        Ling::Canvas::layout();
        paint();
    }

    void LoupeCanvas::paint()
    {
        auto ctx = startPaint();
        if (!ctx) return;
        ctx->Clear(0);
        if (owner) owner->paintLoupe(ctx, w, h);
        finishPaint();
    }
}

// 内嵌取色板的状态与子控件（真正建在宿主窗口的节点树里，不再是独立窗口）
struct ImageEditColorPicker::Impl
{
    ImageEditColorPicker* self{ nullptr };
    Ling::WinBase* win{ nullptr };
    Ling::Button* anchor{ nullptr };
    Ling::Node* contentArea{ nullptr };
    std::function<void(uint32_t, int)> apply;
    std::function<void()> dismiss;
    bool closeOnPreset{ false };   // 预设色点选后是否收起面板（截图工具栏开启）
    bool paletteFollowSoftware{ false };   // 气泡壳 + 软件主题配色（设置页取色板）
    std::function<void(bool)> pickingChanged;
    ImageEditColorPicker::FrozenSnapshotProvider frozenSnapshotProvider;
    bool hasFrozenSnapshot{ false };

    ChromeCanvas* chrome{ nullptr };
    Ling::Node* contentRoot{ nullptr };   // 浮窗内容整体：随箭头方向上下让位，不把控件画进箭头区
    float contentOffsetY{ 0.f };           // 浮窗内容相对窗口顶部的逻辑偏移（箭头朝上时为 caret 高度）
    PickerCanvas* canvas{ nullptr };
    PickerPalette palette;
    Ling::Button* pickBtn{ nullptr };
    ColorSwatchCanvas* swatch{ nullptr };
    Ling::TextBox* hexBox{ nullptr };
    Ling::TextBox* alphaBox{ nullptr };

    uint32_t rgb{ 0xFFFFFF };
    int percent{ 100 };
    int minPct{ 0 }, maxPct{ 100 };
    float hue{ 0.f }, sat{ 1.f }, val{ 1.f };
    int dragZone{ -1 };
    bool picking{ false };
    bool ignoreUp{ false };   // 开启吸色那一次按下对应的松开，不算提交
    bool finishing{ false };  // 已单击取色：等这次松开也被吞掉后再退出吸色
    HHOOK pickMouseHook_{ nullptr };
    inline static Impl* hookOwner_{ nullptr };
    bool syncing{ false };
    int sampleLogCount{ 0 };  // 诊断日志节流（吸色流程确认可用后连同 pickLog 一起删）
    bool loggedPlace{ false };
    std::unique_ptr<PickLoupe> loupe;   // 吸色放大镜浮窗（吸色期间存在）
    bool attached{ false };
    float lastLeft{ 1e9f }, lastTop{ 1e9f };
    // 面板左上角（窗口客户区物理坐标）与物理尺寸：命中测试用它，不依赖布局结果
    float baseX{ 1e9f }, baseY{ 1e9f }, panelW{ 0.f }, panelH{ 0.f };

    winrt::event_token downTok{}, moveTok{}, upTok{}, wheelTok{}, capTok{}, timerTok{};
    // 吸色期间用定时器轮询光标位置：即使某些环境下窗口收不到鼠标移动，也能持续吸色
    static constexpr UINT kPickTimer{ 0x7A11 };

    // 吸色期间用低级鼠标钩子吞掉确认取色的那一下左键（按下 + 松开）。
    // 光靠 SetCapture 不够：宿主的色板/编辑器不是前台窗口时（截图工具栏、设置页浮窗，
    // 或用户点到别的程序），按下仍可能被目标窗口/按钮收到，取色的同时把下面的按钮也点了。
    // 这里的回调运行在装钩子的 UI 线程；取色直接读内存里的冻屏快照，很轻，不会拖慢钩子链。
    static LRESULT CALLBACK pickMouseProc(int code, WPARAM wParam, LPARAM lParam)
    {
        Impl* self = hookOwner_;
        if (code == HC_ACTION && self && self->picking) {
            auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
            if (wParam == WM_LBUTTONDOWN) {
                POINT sp = ms->pt;
                POINT cp = sp;
                if (self->win && self->win->hwnd) ScreenToClient(self->win->hwnd, &cp);
                const bool onEyedropper = self->inRect(cp, kPadL, kPadT + kPickY, kPickSize, kPickSize);
                pickLog(L"down pos=(%d,%d) right=0 picking=1 hit=%d inPick=%d hook=1",
                    (int)cp.x, (int)cp.y, (int)self->hitTest(cp), (int)onEyedropper);
                if (onEyedropper) {
                    // 再点吸管 = 取消吸色（和原按下路径一致，不触发下面的按钮/其它窗口）
                    self->stopPicking();
                    return 1;
                }
                // 单击取色：这里就提交；松开也继续吞掉，避免松开落到光标下面把别人点了。
                self->pickAtClient(cp);
                self->finishing = true;
                if (self->win) self->win->killTimer(kPickTimer);
                self->loupe.reset();
                return 1;
            }
            if (wParam == WM_LBUTTONUP && self->finishing) {
                self->finishing = false;
                auto dismissFn = self->dismiss;   // stopPicking 后 self 可能被宿主收回
                self->stopPicking();
                if (dismissFn) dismissFn();
                return 1;
            }
            if (wParam == WM_RBUTTONDOWN) {
                // 右键取消吸色，也不让这一下漏到下面的程序（否则可能弹出右键菜单）。
                self->stopPicking();
                return 1;
            }
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    void installPickMouseHook()
    {
        if (pickMouseHook_) return;
        hookOwner_ = this;
        pickMouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, pickMouseProc, GetModuleHandleW(nullptr), 0);
        if (!pickMouseHook_) {
            if (hookOwner_ == this) hookOwner_ = nullptr;
            pickLog(L"pick hook install failed err=%lu", GetLastError());
        }
    }

    void uninstallPickMouseHook()
    {
        if (pickMouseHook_) {
            UnhookWindowsHookEx(pickMouseHook_);
            pickMouseHook_ = nullptr;
        }
        if (hookOwner_ == this) hookOwner_ = nullptr;
    }

    void start(Ling::Button* a, Ling::Node* content, uint32_t rgba, int pct,
        int minPercent, int maxPercent,
        std::function<void(uint32_t, int)> applyFn, std::function<void()> dismissFn)
    {
        anchor = a;
        contentArea = content;
        apply = std::move(applyFn);
        dismiss = std::move(dismissFn);
        minPct = std::clamp(minPercent, 0, 100);
        maxPct = std::clamp(maxPercent, minPct + 1, 100);
        percent = std::clamp(pct, minPct, maxPct);
        rgb = (rgba >> 8) & 0xFFFFFFu;
        rgbToHsv(rgb, hue, sat, val);
        const float d = (win->dpi > 0.f) ? win->dpi : 1.f;
        panelW = kPanelW * d;
        panelH = kPanelH * d;

        buildUi();
        place();
        win->refresh();
    }

    void startFloating(uint32_t rgba, int pct, int minPercent, int maxPercent,
        std::function<void(uint32_t, int)> applyFn, std::function<void()> dismissFn,
        bool ownChrome, bool followSoftwareTheme = false)
    {
        anchor = nullptr;
        contentArea = nullptr;
        apply = std::move(applyFn);
        dismiss = std::move(dismissFn);
        minPct = std::clamp(minPercent, 0, 100);
        maxPct = std::clamp(maxPercent, minPct + 1, 100);
        percent = std::clamp(pct, minPct, maxPct);
        rgb = (rgba >> 8) & 0xFFFFFFu;
        rgbToHsv(rgb, hue, sat, val);
        paletteFollowSoftware = followSoftwareTheme;
        const float d = (win && win->dpi > 0.f) ? win->dpi : 1.f;
        panelW = kPanelW * d;
        panelH = kPanelH * d;
        buildUi(ownChrome);
        self->setPositionType(Ling::Position::Absolute);
        self->setPosition(Ling::Edge::Left, 0.f);
        self->setPosition(Ling::Edge::Top, 0.f);
        baseX = 0.f;
        baseY = 0.f;
        lastLeft = 0.f;
        lastTop = 0.f;
        if (win) win->refresh();
    }

    void setFloatingBubble(float arrowX, bool tipDown, bool borderless)
    {
        if (!chrome) return;
        chrome->bubbleArrowX = arrowX;
        chrome->bubbleTipDown = tipDown;
        chrome->bubbleBorderless = borderless;
        // 气泡箭头朝上时，底板从 caret 之后开始；内部控件必须同步整体下移，
        // 才能保持与向上弹出相同的上 14px / 下 11px 内容留白。
        if (contentRoot) {
            contentOffsetY = tipDown ? 0.f : ToolbarTheme::caretSize;
            contentRoot->setPosition(Ling::Edge::Top, contentOffsetY);
        }
        if (win) win->refresh();
    }

    void setPickingChanged(std::function<void(bool)> changed)
    {
        pickingChanged = std::move(changed);
    }

    // 宿主窗口事件：点面板外面 = 收起；面板内部交给子控件/拖动区。
    // 这些监听在触发它的点击派发结束后才挂（宿主用调度队列延后 attachInput），
    // 所以不会把"打开面板的那一次按下"当成点外面。
    void attach()
    {
        if (attached || !win) return;
        attached = true;
        downTok = win->onMouseDown.add([this](POINT pos, bool right) {
            pickLog(L"down pos=(%d,%d) right=%d picking=%d hit=%d inPick=%d",
                (int)pos.x, (int)pos.y, (int)right, (int)picking, (int)hitTest(pos),
                (int)inRect(pos, kPadL, kPadT + kPickY, kPickSize, kPickSize));
            if (right) {
                if (picking) stopPicking();
                return;
            }
            if (picking) {
                // 吸色模式：再点吸管 = 取消；其余位置（包括取色器面板自身）都取色并结束。
                // 取色器界面也会叠回冻屏快照，所以从色板/预设上吸色同样有效。
                if (inRect(pos, kPadL, kPadT + kPickY, kPickSize, kPickSize)) {
                    stopPicking();
                    return;
                }
                // 单击 = 取色。先吞掉这次按下，等本次松开也吞掉后再退出吸色，
                // 否则松开会落到光标下面的其它窗口，像点了别人一下。
                pickAtClient(pos);
                finishing = true;
                if (win) win->killTimer(kPickTimer);
                loupe.reset();   // 单击确认的同时关掉放大镜
                return;
            }
            if (!hitTest(pos)) {
                if (dismiss) dismiss();
                return;
            }
            onDown(pos);
            });
        moveTok = win->onMouseMove.add([this](POINT pos) { onMove(pos); });
        upTok = win->onMouseUp.add([this](POINT, bool) {
            if (picking) {
                if (finishing) {
                    // 取色的那次单击：按下已被吞，松开也在这里吞掉再退出吸色
                    finishing = false;
                    stopPicking();
                    // 取色完成就收起色板，不再把取色器留在画布上
                    if (dismiss) dismiss();
                    return;
                }
                // 开启吸色的那一次松开不算提交；之后保持吸色模式等单击取色
                if (ignoreUp) ignoreUp = false;
                return;
            }
            onUp();
            });
        wheelTok = win->onMouseWheel.add([this](POINT pos, float space) {
            if (space != 0.f && hitTest(pos) && wheelAdjust(pos, space > 0.f ? 1 : -1))
                return;   // 滑条/百分比上的滚轮用于调值，不再重定位
            place();
            });
        capTok = win->onCaptureLost.add([this]() {
            dragZone = -1;
            if (picking) stopPicking();
            });
        timerTok = win->onTimer.add([this](UINT id) {
            if (picking && !finishing && id == kPickTimer) pickAtCursor();
            });
    }

    void detach()
    {
        if (!attached || !win) return;
        attached = false;
        if (picking) stopPicking();
        win->onMouseDown.remove(downTok);
        win->onMouseMove.remove(moveTok);
        win->onMouseUp.remove(upTok);
        win->onMouseWheel.remove(wheelTok);
        win->onCaptureLost.remove(capTok);
        win->onTimer.remove(timerTok);
        win->killTimer(kPickTimer);
    }

    // 面板矩形（客户区物理坐标）：用 place() 记下的原点计算，面板刚建好/正在换位也不受影响
    bool hitTest(POINT pos) const
    {
        const float d = (win && win->dpi > 0.f) ? win->dpi : 1.f;
        const float bodyTop = baseY + contentOffsetY * d;
        return pos.x >= baseX && pos.y >= bodyTop
            && pos.x < baseX + panelW && pos.y < bodyTop + panelH;
    }

    // 设计坐标（逻辑）→ 客户区物理矩形，用来判色板/滑条命中
    bool inRect(POINT pos, float x, float y, float w, float h) const
    {
        const float d = (win->dpi > 0.f) ? win->dpi : 1.f;
        const float l = baseX + x * d, t = baseY + (contentOffsetY + y) * d;
        return pos.x >= l && pos.x < l + w * d && pos.y >= t && pos.y < t + h * d;
    }

    void buildUi(bool ownChrome = true)
    {
        palette = (ownChrome || paletteFollowSoftware) ? imageEditPickerPalette() : toolbarPickerPalette();
        self->setPositionType(Ling::Position::Absolute);
        const float caret = ownChrome ? 0.f : ToolbarTheme::caretSize;
        self->setSize(kPanelW, kPanelH + caret);
        self->setBg(0);

        // 底板（只画一次；圆角用工具栏气泡同一套超采样绘制，无锯齿）
        // 截图浮窗模式：底板直接画成带描边、带箭头的属性栏气泡。
        chrome = self->makeChild<ChromeCanvas>();
        chrome->setPositionType(Ling::Position::Absolute);
        chrome->setPosition(Ling::Edge::Left, 0.f);
        chrome->setPosition(Ling::Edge::Top, 0.f);
        chrome->setSize(kPanelW, kPanelH + caret);
        chrome->bg = palette.windowBg;
        chrome->borderRgba = palette.border;
        chrome->bubble = !ownChrome;
        contentOffsetY = ownChrome ? 0.f : caret;
        Ling::Node* contentParent = self;
        if (!ownChrome) {
            contentRoot = self->makeChild<Ling::Node>();
            contentRoot->setPositionType(Ling::Position::Absolute);
            contentRoot->setPosition(Ling::Edge::Left, 0.f);
            contentRoot->setPosition(Ling::Edge::Top, contentOffsetY);
            contentRoot->setSize(kPanelW, kPanelH);
            contentRoot->setBg(0);
            contentParent = contentRoot;
        }

        // 色板 + 两条滑条画在同一块 Canvas 上（铺满面板宽、下方留出指针余量）
        canvas = contentParent->makeChild<PickerCanvas>();
        canvas->setPositionType(Ling::Position::Absolute);
        canvas->setPosition(Ling::Edge::Left, 0.f);
        canvas->setPosition(Ling::Edge::Top, 0.f);
        canvas->setSize(kCanvasW, kCanvasSurfaceH);

        // 命中区（色板 / 两条滑条）不再建节点：直接用面板原点 + 设计坐标计算，
        // 不依赖布局是否已经跑完，避免刚弹出时坐标还是 0 导致点不中。
        pickBtn = contentParent->makeChild<Ling::Button>();
        pickBtn->setPositionType(Ling::Position::Absolute);
        pickBtn->setPosition(Ling::Edge::Left, kPadL);
        pickBtn->setPosition(Ling::Edge::Top, kPadT + kPickY);
        pickBtn->setSize(kPickSize, kPickSize);
        pickBtn->setBg(palette.controlBg);
        pickBtn->setHoverBg(palette.controlHover);
        pickBtn->setBorderRadius(5.f);
        pickBtn->setText(Icon::Eyedropper);
        pickBtn->setFontFamily(Icon::Family);
        pickBtn->setFontSize(20.f);
        pickBtn->setColor(palette.fgMuted);
        pickBtn->setHoverColor(palette.fg);

        // #RRGGBB 输入（左） + 透明度百分比输入（右），两个输入框与色板/滑条双向联动
        auto* hexRow = contentParent->makeChild<Ling::Node>();
        hexRow->setPositionType(Ling::Position::Absolute);
        hexRow->setPosition(Ling::Edge::Left, kPadL);
        hexRow->setPosition(Ling::Edge::Top, kPadT + kHexY);
        hexRow->setSize(kHexRowW, kRowH);
        hexRow->setBg(palette.inputBg);
        hexRow->setBorderRadius(5.f);

        swatch = hexRow->makeChild<ColorSwatchCanvas>();
        swatch->setPositionType(Ling::Position::Absolute);
        swatch->setPosition(Ling::Edge::Left, 5.f);
        swatch->setPosition(Ling::Edge::Top, 5.f);
        swatch->setSize(18.f, 18.f);
        swatch->setBorderRadius(4.f);

        hexBox = hexRow->makeChild<Ling::TextBox>();
        hexBox->setPositionType(Ling::Position::Absolute);
        hexBox->setPosition(Ling::Edge::Left, 29.f);
        hexBox->setPosition(Ling::Edge::Top, 0.f);
        hexBox->setSize(kHexRowW - 34.f, kRowH);
        hexBox->setBg(0);
        hexBox->setPadding(0.f);
        hexBox->setSingleLine(true);
        hexBox->setVerticalCenter(true);
        hexBox->setColor(palette.fg);
        hexBox->setFontSize(12.f);
        hexBox->onTextChanged.add([this](Ling::TextBox*, const std::wstring& text) {
            if (syncing) return;
            uint32_t v = 0;
            if (!parseHexColor(text, v)) return;
            if (v == rgb) return;
            rgb = v;
            rgbToHsv(rgb, hue, sat, val);
            sync();
            emit();
            });
        // 输入中途没凑满 6 位就失焦：把框里内容收回当前颜色
        hexBox->onFocusChanged.add([this](Ling::TextBox*, bool focused) {
            if (!focused) sync();
            });

        auto* alphaRow = contentParent->makeChild<Ling::Node>();
        alphaRow->setPositionType(Ling::Position::Absolute);
        alphaRow->setPosition(Ling::Edge::Right, 12.f);
        alphaRow->setPosition(Ling::Edge::Top, kPadT + kHexY);
        alphaRow->setSize(kAlphaRowW, kRowH);
        alphaRow->setBg(palette.inputBg);
        alphaRow->setBorderRadius(5.f);

        alphaBox = alphaRow->makeChild<Ling::TextBox>();
        alphaBox->setPositionType(Ling::Position::Absolute);
        alphaBox->setPosition(Ling::Edge::Left, 5.f);
        alphaBox->setPosition(Ling::Edge::Top, 0.f);
        alphaBox->setSize(22.f, kRowH);
        alphaBox->setBg(0);
        alphaBox->setPadding(0.f);
        alphaBox->setSingleLine(true);
        alphaBox->setVerticalCenter(true);
        alphaBox->setColor(palette.fg);
        alphaBox->setFontSize(12.f);
        alphaBox->setPlaceholder(L"100");
        alphaBox->setPlaceholderColor(palette.placeholder);
        alphaBox->onTextChanged.add([this](Ling::TextBox*, const std::wstring& text) {
            if (syncing) return;
            const int p = std::clamp(_wtoi(text.c_str()), minPct, maxPct);
            if (p == percent) return;
            percent = p;
            sync();
            emit();
            });
        alphaBox->onFocusChanged.add([this](Ling::TextBox*, bool focused) {
            if (!focused) sync();
            });

        auto* unit = alphaRow->makeChild<Ling::Label>();
        unit->setPositionType(Ling::Position::Absolute);
        unit->setPosition(Ling::Edge::Right, 3.f);
        unit->setPosition(Ling::Edge::Top, 7.f);
        unit->setSize(12.f, 14.f);
        unit->setText(L"%");
        unit->setFontSize(10.f);
        unit->setJustifyContent(Ling::Justify::End);
        unit->setColor(palette.unitDim);

        // 6 个预设色
        for (int i = 0; i < 6; ++i) {
            auto* btn = contentParent->makeChild<Ling::Button>();
            btn->setPositionType(Ling::Position::Absolute);
            btn->setPosition(Ling::Edge::Left, kPadL + i * (kPresetBox + kPresetGap));
            btn->setPosition(Ling::Edge::Top, kPadT + kPresetTop);
            btn->setSize(kPresetBox, kPresetBox);
            btn->setBg(0);
            btn->setHoverBg(0);
            btn->setBorderRadius(0.f);
            btn->setBorder(0.f, 0);
            auto* chip = btn->makeChild<Ling::Label>();
            chip->setPositionType(Ling::Position::Absolute);
            chip->setPosition(Ling::Edge::Left, 3.f);
            chip->setPosition(Ling::Edge::Top, 3.f);
            chip->setSize(18.f, 18.f);
            chip->setBg(kPresets[i]);
            chip->setBorderRadius(4.f);
            if ((kPresets[i] >> 8) == 0xFFFFFF) chip->setBorder(1.f, 0xA8A8A8FF);
            const uint32_t c = kPresets[i];
            btn->onClick.add([this, c](Ling::Button*) {
                rgb = (c >> 8) & 0xFFFFFFu;
                rgbToHsv(rgb, hue, sat, val);
                sync();
                emit();
                if (closeOnPreset && dismiss) dismiss();
                });
        }
        sync();
    }

    // 右侧：面板右缘距内容区右缘 12，纵向以锚定行居中，再夹在浮层容器内
    void place()
    {
        if (!win || !anchor || !contentArea || !self->parent) return;
        const float d = (win->dpi > 0.f) ? win->dpi : 1.f;
        float scrollY = 0.f;
        for (Ling::Node* p = anchor->parent; p; p = p->parent)
            if (auto* sb = castAs<Ling::ScrollerBox>(p)) scrollY += sb->getScrollY();

        const float anchorCenterY = anchor->y - scrollY + anchor->h * 0.5f;
        const float contentRight = contentArea->x + contentArea->w;
        Ling::Node* par = self->parent;
        const float pw = kPanelW * d, ph = kPanelH * d;
        const float m = 14.f * d;

        float left = contentRight - 12.f * d - pw;
        float top = anchorCenterY - ph * 0.5f;
        left = std::clamp(left, par->x + m, par->x + par->w - m - pw);
        top = std::clamp(top, par->y + m, par->y + par->h - m - ph);

        const float leftLocal = (left - par->x) / d;
        const float topLocal = (top - par->y) / d;
        // 命中测试用的绝对原点：定位是否变化都要跟着更新
        baseX = left;
        baseY = top;
        if (!loggedPlace) {
            loggedPlace = true;
            pickLog(L"place base=(%.0f,%.0f) panel=(%.0fx%.0f) dpi=%.2f anchorY=%.0f contentRight=%.0f",
                baseX, baseY, panelW, panelH, d, anchorCenterY, contentRight);
        }
        if (std::fabs(leftLocal - lastLeft) < 0.01f && std::fabs(topLocal - lastTop) < 0.01f)
            return;
        lastLeft = leftLocal;
        lastTop = topLocal;
        self->setPosition(Ling::Edge::Left, leftLocal);
        self->setPosition(Ling::Edge::Top, topLocal);
        win->refresh();
    }

    // 颜色/透明度 → 色板、滑条、色块、两个输入框（正在输入的框不改写，避免打断输入）
    void sync()
    {
        if (!canvas) return;
        canvas->hue = hue;
        canvas->sat = sat;
        canvas->val = val;
        canvas->alpha = (percent - minPct) / (float)(maxPct - minPct);
        canvas->rgb = rgb;
        canvas->paint();

        syncing = true;
        if (swatch) {
            const UINT32 a = (UINT32)std::lround(255.f * std::clamp(percent, 0, 100) / 100.f);
            swatch->setBg((rgb << 8) | (a & 0xFFu));
            swatch->setBorder(0.f, 0);   // 无描边（圆角描边看起来像噪点）
        }
        if (hexBox && !hexBox->isFocused()) {
            wchar_t buf[16]{};
            swprintf_s(buf, L"#%06X", (unsigned)(rgb & 0xFFFFFF));
            hexBox->setText(buf);
        }
        if (alphaBox && !alphaBox->isFocused())
            alphaBox->setText(std::to_wstring(percent));
        syncing = false;
    }

    void emit()
    {
        // 回给属性栏的是 Ling 的 RRGGBBAA
        const uint32_t alpha = (uint32_t)std::lround(percent * 2.55);
        if (apply) apply((rgb << 8) | alpha, percent);
    }

    void setFloatingColor(uint32_t rgba, int pct)
    {
        if (picking) return;
        const uint32_t nextRgb = (rgba >> 8) & 0xFFFFFFu;
        const int nextPct = std::clamp(pct, minPct, maxPct);
        if (nextRgb == rgb && nextPct == percent) return;
        rgb = nextRgb;
        percent = nextPct;
        rgbToHsv(rgb, hue, sat, val);
        sync();
        if (win) win->refresh();
    }

    int zoneAt(POINT pos) const
    {
        if (inRect(pos, kPadL, kPadT, kBoardW, kBoardH)) return 0;
        if (inRect(pos, kPadL + kStripX - kStripHitPad, kPadT + kHueY - 6.f,
            kStripW + kStripHitPad * 2.f, kStripH + 12.f)) return 1;
        if (inRect(pos, kPadL + kStripX - kStripHitPad, kPadT + kAlphaY - 6.f,
            kStripW + kStripHitPad * 2.f, kStripH + 12.f)) return 2;
        return -1;
    }

    // 滚轮：透明度（滑条 / 百分比输入框）±1；色相条 ±1%；返回是否消费
    bool wheelAdjust(POINT pos, int dir)
    {
        const float pctBoxX = kPanelW - 12.f - kAlphaRowW;
        const bool onAlphaBar = inRect(pos, kPadL + kStripX - kStripHitPad, kPadT + kAlphaY - 6.f,
            kStripW + kStripHitPad * 2.f, kStripH + 12.f);
        const bool onPctBox = inRect(pos, pctBoxX, kPadT + kHexY, kAlphaRowW, kRowH);
        if (onAlphaBar || onPctBox) {
            const int nv = std::clamp(percent + dir, minPct, maxPct);
            if (nv != percent) {
                percent = nv;
                sync();
                emit();
            }
            return true;
        }
        const bool onHueBar = inRect(pos, kPadL + kStripX - kStripHitPad, kPadT + kHueY - 6.f,
            kStripW + kStripHitPad * 2.f, kStripH + 12.f);
        if (onHueBar) {
            hue = std::fmod(hue + dir * 0.01f + 1.f, 1.f);
            uint32_t out = 0;
            hsvToRgb(hue, sat, val, out);
            rgb = out;
            sync();
            emit();
            return true;
        }
        return false;
    }

    void applyZone(int zone, POINT pos)
    {
        const float d = (win && win->dpi > 0.f) ? win->dpi : 1.f;
        if (d <= 0.f || panelW <= 0.f) return;
        // 鼠标相对面板左上角的设计坐标
        const float lx = (pos.x - baseX) / d;
        const float ly = (pos.y - baseY) / d - contentOffsetY;
        if (zone == 0) {
            sat = std::clamp((lx - kPadL) / kBoardW, 0.f, 1.f);
            val = 1.f - std::clamp((ly - kPadT) / kBoardH, 0.f, 1.f);
            uint32_t out = 0;
            hsvToRgb(hue, sat, val, out);
            rgb = out;
        }
        else if (zone == 1) {
            hue = std::clamp((lx - kPadL - kStripX) / kStripW, 0.f, 1.f);
            uint32_t out = 0;
            hsvToRgb(hue, sat, val, out);
            rgb = out;
        }
        else {
            const float fx = std::clamp((lx - kPadL - kStripX) / kStripW, 0.f, 1.f);
            percent = minPct + (int)std::lround(fx * (maxPct - minPct));
        }
        sync();
        emit();
    }

    // 屏幕取色：1×1 DIB + BitBlt（失败再退回 GetPixel）
    uint32_t sampleScreen(POINT screen, bool* bltOk = nullptr, bool* pixelOk = nullptr) const
    {
        if (hasFrozenSnapshot && loupe) {
            uint32_t frozen = 0;
            if (loupe->sampleColorAt(screen, frozen)) {
                if (bltOk) *bltOk = true;
                if (pixelOk) *pixelOk = true;
                return frozen & 0xFFFFFFu;
            }
        }
        bool okBlt = false, okPix = false;
        HDC screenDc = GetDC(nullptr);
        if (!screenDc) return rgb;
        uint32_t out = rgb;
        HDC mem = CreateCompatibleDC(screenDc);
        if (mem) {
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = 1;
            bi.bmiHeader.biHeight = -1;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            HBITMAP bmp = CreateDIBSection(screenDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (bmp && bits) {
                HGDIOBJ old = SelectObject(mem, bmp);
                if (BitBlt(mem, 0, 0, 1, 1, screenDc, screen.x, screen.y, SRCCOPY | CAPTUREBLT)) {
                    const BYTE* p = static_cast<const BYTE*>(bits);
                    out = ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
                    okBlt = true;
                }
                SelectObject(mem, old);
            }
            if (bmp) DeleteObject(bmp);
            DeleteDC(mem);
        }
        // BitBlt 失败时退回 GetPixel（两种取法互为兜底）
        if (!okBlt) {
            const COLORREF c = GetPixel(screenDc, screen.x, screen.y);
            if (c != CLR_INVALID) {
                out = (GetRValue(c) << 16) | (GetGValue(c) << 8) | GetBValue(c);
                okPix = true;
            }
        }
        ReleaseDC(nullptr, screenDc);
        if (bltOk) *bltOk = okBlt;
        if (pixelOk) *pixelOk = okPix;
        return out;
    }

    void pickAtCursor()
    {
        POINT sp{};
        if (!GetCursorPos(&sp)) return;
        // 放大镜始终跟随光标（含停在面板上的时候）。
        // 预览阶段只更新放大镜，不改面板颜色、不通知宿主：
        // 每次移动都重绘面板/下发样式会让跟随明显发飘。
        // 放大镜的中心格就是光标下的像素，颜色直接从抓图里取，不再额外 BitBlt 一次。
        if (loupe) loupe->updateAt(sp);
        POINT cp = sp;
        if (win->hwnd) ScreenToClient(win->hwnd, &cp);
        if (hitTest(cp)) return;
        SetCursor(LoadCursor(nullptr, IDC_CROSS));
    }

    // 在指定客户区坐标处取色（吸色模式下单击提交用）
    void pickAtClient(POINT clientPos)
    {
        POINT sp = clientPos;
        if (win->hwnd) ClientToScreen(win->hwnd, &sp);
        bool blt = false, pix = false;
        const uint32_t c = sampleScreen(sp, &blt, &pix);
        pickLog(L"commit: client=(%d,%d) screen=(%d,%d) blt=%d pixel=%d out=%06X",
            (int)clientPos.x, (int)clientPos.y, (int)sp.x, (int)sp.y, (int)blt, (int)pix, (unsigned)c);
        if (c == rgb) return;
        rgb = c;
        rgbToHsv(rgb, hue, sat, val);
        sync();
        emit();
    }

    bool buildFrozenSnapshot(POINT& origin, int& width, int& height,
        std::vector<BYTE>& bgra)
    {
        if (!frozenSnapshotProvider) return false;
        if (!frozenSnapshotProvider(origin, width, height, bgra)
            || width <= 0 || height <= 0
            || bgra.size() < (size_t)width * height * 4)
            return false;
        // 颜色选择器是独立浮窗，不在冻结的底图里；把当前显示的取色窗叠回冻屏画面，
        // 这样既仍从冻屏背景取色，又能直接从取色窗的色板/预设上吸色。
        if (win && win->hwnd) {
            RECT wr{};
            if (GetWindowRect(win->hwnd, &wr)) {
                const int rw = wr.right - wr.left, rh = wr.bottom - wr.top;
                if (rw > 0 && rh > 0) {
                    auto live = Util::captureScreen(wr.left, wr.top, rw, rh);
                    if (live.size() == (size_t)rw * rh * 4) {
                        const int l = (std::max)(wr.left, origin.x);
                        const int t = (std::max)(wr.top, origin.y);
                        const int r = (std::min)(wr.right, origin.x + width);
                        const int b = (std::min)(wr.bottom, origin.y + height);
                        for (int yy = t; yy < b; ++yy) {
                            for (int xx = l; xx < r; ++xx) {
                                const size_t fi = ((size_t)(yy - origin.y) * width
                                    + (xx - origin.x)) * 4;
                                const size_t li = ((size_t)(yy - wr.top) * rw
                                    + (xx - wr.left)) * 4;
                                memcpy(bgra.data() + fi, live.data() + li, 4);
                            }
                        }
                    }
                }
            }
        }
        return true;
    }

    void startPicking()
    {
        if (picking) return;
        picking = true;
        ignoreUp = true;
        if (pickingChanged) pickingChanged(true);
        if (!loupe && win) {
            POINT origin{};
            int sw = 0, sh = 0;
            std::vector<BYTE> frozen;
            const bool gotFrozen = buildFrozenSnapshot(origin, sw, sh, frozen);
            loupe = std::make_unique<PickLoupe>(win, palette, gotFrozen);
            if (gotFrozen) {
                loupe->setExternalSnapshot(origin, sw, sh, std::move(frozen));
                hasFrozenSnapshot = true;
            }
            else {
                hasFrozenSnapshot = false;
            }
        }
        if (win->hwnd) SetCapture(win->hwnd);
        installPickMouseHook();
        win->setTimer(16, kPickTimer);
        SetCursor(LoadCursor(nullptr, IDC_CROSS));
        pickLog(L"startPicking capture=%d", (int)(GetCapture() == win->hwnd));
        pickAtCursor();   // 立刻把放大镜摆到光标旁
    }

    void stopPicking()
    {
        if (!picking) return;
        picking = false;
        uninstallPickMouseHook();
        ignoreUp = false;
        finishing = false;
        if (win) win->killTimer(kPickTimer);
        if (win && win->hwnd && GetCapture() == win->hwnd) ReleaseCapture();
        SetCursor(LoadCursor(nullptr, IDC_ARROW));
        hasFrozenSnapshot = false;
        loupe.reset();
        if (pickingChanged) pickingChanged(false);
        pickLog(L"stopPicking");
    }

    void onDown(POINT pos)
    {
        if (inRect(pos, kPadL, kPadT + kPickY, kPickSize, kPickSize)) {
            startPicking();   // 进入吸色模式：移动预览、单击取色
            return;
        }
        const int zone = zoneAt(pos);
        if (zone < 0) return;
        dragZone = zone;
        if (win->hwnd) SetCapture(win->hwnd);
        applyZone(zone, pos);
    }

    void onMove(POINT pos)
    {
        if (finishing) return;
        if (picking) {
            pickAtCursor();
            return;
        }
        if (dragZone < 0) return;
        applyZone(dragZone, pos);
    }

    void onUp()
    {
        if (dragZone >= 0) {
            dragZone = -1;
            if (win->hwnd && GetCapture() == win->hwnd) ReleaseCapture();
        }
    }
};

ImageEditColorPicker::ImageEditColorPicker(Ling::WinBase* w)
    : Ling::Node(w), impl_(std::make_unique<Impl>())
{
    impl_->self = this;
    impl_->win = w;
}

ImageEditColorPicker::~ImageEditColorPicker()
{
    impl_->detach();
}

void ImageEditColorPicker::start(Ling::Button* anchor, Ling::Node* contentArea,
    uint32_t rgba, int percent, int minPercent, int maxPercent,
    std::function<void(uint32_t, int)> apply, std::function<void()> dismiss)
{
    impl_->start(anchor, contentArea, rgba, percent, minPercent, maxPercent,
        std::move(apply), std::move(dismiss));
}

void ImageEditColorPicker::startFloating(uint32_t rgba, int percent, int minPercent,
    int maxPercent, std::function<void(uint32_t, int)> apply,
    std::function<void()> dismiss, bool ownChrome, bool followSoftwareTheme)
{
    impl_->startFloating(rgba, percent, minPercent, maxPercent,
        std::move(apply), std::move(dismiss), ownChrome, followSoftwareTheme);
}

void ImageEditColorPicker::setFloatingColor(uint32_t rgba, int percent)
{
    impl_->setFloatingColor(rgba, percent);
}

void ImageEditColorPicker::setFloatingBubble(float arrowX, bool tipDown, bool borderless)
{
    impl_->setFloatingBubble(arrowX, tipDown, borderless);
}

void ImageEditColorPicker::setCloseOnPreset(bool on)
{
    impl_->closeOnPreset = on;
}

void ImageEditColorPicker::setPickingChanged(std::function<void(bool)> changed)
{
    impl_->setPickingChanged(std::move(changed));
}

void ImageEditColorPicker::cancelPicking()
{
    impl_->stopPicking();
}

void ImageEditColorPicker::setFrozenSnapshotProvider(FrozenSnapshotProvider provider)
{
    impl_->frozenSnapshotProvider = std::move(provider);
}

void ImageEditColorPicker::attachInput()
{
    impl_->attach();
}

void ImageEditColorPicker::place()
{
    impl_->place();
}

bool ImageEditColorPicker::hitTest(POINT clientPos) const
{
    return impl_->hitTest(clientPos);
}

bool ImageEditColorPicker::isPicking() const
{
    return impl_->picking;
}
