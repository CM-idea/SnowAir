#pragma once

#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>
#include <chrono>
#include <thread>
#include <algorithm>
#include <cmath>
#include "pch.h"
#include "Util.h"
#include "Image/WebpCodec.h"
#include <wincodec.h>
#include "cgif/cgif.h"
#include "MagnifierDraw.h"
#include "CursorDraw.h"
#include "LensSceneTap.h"
#include "MouseFxDraw.h"

namespace VideoGif {

    // 抓帧节拍：按绝对截止时间驱动。原来用 Sleep(帧长 - 本帧耗时)，
    // Sleep 的粒度误差（默认 ~15.6ms）会一代代累积，动图播放速度就和真实时间对不上。
    struct CaptureTick
    {
        std::chrono::steady_clock::time_point next{};
        bool started = false;

        void reset() { started = false; }

        // 在每帧抓取之前调用：睡到下一拍，再把下一拍推进一个帧长。
        // 编码/抓帧慢了超过一拍时丢掉积压的拍子，保证输出仍是真实时间。
        // 在等拍子的间隙里检查 stop：用户点了 ✓ 之后不必睡满这一拍、
        // 也不再多抓/多编一帧（那会让「点 ✓ → 剪贴板就绪」多等一整个帧周期）。
        // 返回 false = 已收到收工信号，调用方直接跳出循环即可。
        template <class Rep, class Period>
        bool waitNext(std::chrono::duration<Rep, Period> interval,
            const std::atomic<bool>* stop)
        {
            const auto iv =
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(interval);
            const auto now = std::chrono::steady_clock::now();
            if (!started)
            {
                started = true;
                next = now;
            }
            if (next > now)
            {
                // 4ms 一拍地等：停止信号到得早就立刻醒，不用等满 66ms 的下一帧。
                for (;;)
                {
                    if (stop->load(std::memory_order_relaxed)) return false;
                    const auto t = std::chrono::steady_clock::now();
                    if (t >= next) break;
                    auto left = next - t;
                    if (left > std::chrono::milliseconds(4)) left = std::chrono::milliseconds(4);
                    std::this_thread::sleep_for(left);
                }
            }
            if (stop->load(std::memory_order_relaxed)) return false;

            next += iv;
            const auto after = std::chrono::steady_clock::now();
            if (next + iv < after)   // 落后超过一拍：不追帧，重新起拍
                next = after + iv;
            return true;
        }
    };

    struct GifParam
    {
        std::atomic<bool> isFinish{ false };
        std::atomic<bool> isPaused{ false };
        // 编码/抓帧失败（含驱动访问违例被兜住）：产物不完整，停止后直接丢弃。
        std::atomic<bool> failed{ false };
        std::wstring path;
        int w;
        int h;
        int x;
        int y;
        // 录制中选区被整体拖动：相对开录时的平移量，抓帧时叠到 x/y 上（见 grabFrame / drawCursor）
        std::atomic<int> followX{ 0 };
        std::atomic<int> followY{ 0 };
        // 输出尺寸（「动图分辨率」上限）：0 = 按选区原生尺寸直出
        int outW{ 0 };
        int outH{ 0 };
        UINT fps{16};
        // 「动图格式」：0 = GIF（cgif），1 = WebP（动画封装的静态帧），2 = APNG
        int format{ 0 };
        // 「光标放大 / 光标波纹组合」：采集线程自己轮询按键并写入倍率
        std::atomic<float> cursorZoom{ 1.f };
        std::atomic<bool> cursorZoomOn{ false };
        // 放大动画期间由覆盖层接管光标，采集侧不画，避免视频里出现两个光标
        std::atomic<bool> cursorHidden{ false };
        // 局部放大：在抓到的帧里画圆形放大镜（屏幕上的镜头窗被排除在捕获之外）
        std::atomic<bool> localMagnifierOn{ false };
        std::atomic<int> localMagnifierSize{ 150 };
        std::atomic<float> localMagnifierZoom{ 1.5f };
        // 屏幕预览的取景源：采集线程每帧把干净帧里的一小块交给镜头（见 LensSceneTap.h）
        std::shared_ptr<LensScene::Tap> lensTap;
        std::mutex clickOverlayMutex;
        MagnifierDraw::ClickOverlayFrame clickOverlay;
        // 高亮提醒 / 线条跟随（排除捕获层，采集线程在镜头之后重画）
        std::mutex mouseFxMutex;
        MouseFxDraw::Frame mouseFx;
        ULONGLONG zoomClickAt{ 0 };
        bool zoomPrevBtn{ false };
        bool zoomReady{ false };
    };

    // 光标不在这里画：统一由 grabFrame 在镜头之后用 CursorDraw 叠加，
    // 这样 GIF / MP4 只有一份光标画法（单色光标反色像素也不会消失）。

    // BGRA(sw×sh) → RGB(dw×dh)。尺寸相同则逐像素转换，否则面积平均缩小。
    inline void bgraToRgbScaled(const unsigned char* bgra, int sw, int sh,
        unsigned char* rgb, int dw, int dh)
    {
        if (dw == sw && dh == sh) {
            for (int row = 0; row < dh; ++row) {
                const unsigned char* s = bgra + (size_t)row * sw * 4;
                unsigned char* d = rgb + (size_t)row * dw * 3;
                for (int col = 0; col < dw; ++col) {
                    d[col * 3 + 0] = s[col * 4 + 2];
                    d[col * 3 + 1] = s[col * 4 + 1];
                    d[col * 3 + 2] = s[col * 4 + 0];
                }
            }
            return;
        }
        for (int j = 0; j < dh; ++j) {
            int sy0 = (int)((long long)j * sh / dh);
            int sy1 = (int)(((long long)(j + 1) * sh + dh - 1) / dh);
            if (sy1 <= sy0) sy1 = sy0 + 1;
            if (sy1 > sh) sy1 = sh;
            unsigned char* d = rgb + (size_t)j * dw * 3;
            for (int i = 0; i < dw; ++i) {
                int sx0 = (int)((long long)i * sw / dw);
                int sx1 = (int)(((long long)(i + 1) * sw + dw - 1) / dw);
                if (sx1 <= sx0) sx1 = sx0 + 1;
                if (sx1 > sw) sx1 = sw;
                unsigned int b = 0, g = 0, r = 0, n = 0;
                for (int y = sy0; y < sy1; ++y) {
                    const unsigned char* s = bgra + ((size_t)y * sw + sx0) * 4;
                    for (int x = sx0; x < sx1; ++x) {
                        b += s[0]; g += s[1]; r += s[2];
                        s += 4; ++n;
                    }
                }
                d[i * 3 + 0] = (unsigned char)(r / n);
                d[i * 3 + 1] = (unsigned char)(g / n);
                d[i * 3 + 2] = (unsigned char)(b / n);
            }
        }
    }

    // 抓一帧（区域 param->x/y/w/h）并缩放到 rgb_buffer（ow×oh）
    // dibBits 是 BitBlt 目标 DIB 区段里的像素（32 位、top-down），直接拷出来用；
    // 不再对"已选进 DC 的位图"调用 GetDIBits——那是未定义行为，部分显卡/驱动组合下会崩。
    inline void grabFrame(HDC hScreenDC, HDC hMemDC, const unsigned char* dibBits, GifParam* param,
        std::vector<unsigned char>& bgra_buffer, std::vector<unsigned char>& rgb_buffer, int ow, int oh)
    {
        // 录制中拖动选区：抓取区域整体平移（同上，尺寸不变）
        BitBlt(hMemDC, 0, 0, param->w, param->h, hScreenDC,
            param->x + param->followX.load(), param->y + param->followY.load(), SRCCOPY);
        // 光标放大：采集线程自己按帧轮询按键，不依赖 UI 的钩子/定时器
        if (param->cursorZoomOn.load(std::memory_order_relaxed)) {
            const bool down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0
                || (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0
                || (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
            if (!param->zoomReady) {
                param->zoomPrevBtn = down;
                param->zoomReady = true;
            }
            else {
                if (down && !param->zoomPrevBtn) param->zoomClickAt = GetTickCount64();
                param->zoomPrevBtn = down;
                const ULONGLONG age = GetTickCount64() - param->zoomClickAt;
                float zoom = 1.f;
                if (age < 320) {
                    const float k = (float)age / 320.f;
                    zoom = 1.f + 0.8f * std::sin(k * 3.14159265f);
                }
                param->cursorZoom.store(zoom);
            }
        }
        else {
            param->cursorZoom.store(1.f);
        }
        // DIB 区段与屏幕都是 32 位 BGRA，行序也一致（biHeight 为负 = top-down），直接整块拷。
        memcpy(bgra_buffer.data(), dibBits, (size_t)param->w * 4u * (size_t)param->h);
        const int originX = param->x + param->followX.load();
        const int originY = param->y + param->followY.load();

        // 一帧只取一次光标快照：镜头圆心和光标叠加都用它，帧内不再二次查询。
        // 单击放大藏起光标时沿用上一次的本体偏移（镜头不跟着放大动画移位）。
        static thread_local CursorDraw::Tracker cursorTracker;
        static const CursorDraw::Snapshot kNoCursor;
        const bool cursorHidden = param->cursorHidden.load(std::memory_order_relaxed);
        const CursorDraw::Snapshot* shot = cursorHidden ? nullptr : cursorTracker.update(false);
        const CursorDraw::Snapshot& cursorShot = shot ? *shot : kNoCursor;
        POINT cursorPos{};
        if (!GetCursorPos(&cursorPos)) cursorPos = POINT{};
        // 屏幕预览的镜头从这里取景（干净帧：还没叠光标/镜头/单击层）
        if (param->lensTap)
            param->lensTap->publish(bgra_buffer.data(), param->w, param->h,
                originX, originY, false);

        if (param->localMagnifierOn.load(std::memory_order_relaxed)) {
            const POINT anchor = cursorShot.valid ? cursorShot.pos : cursorPos;
            float ox = 0.f, oy = 0.f;
            cursorTracker.bodyOffset(ox, oy);   // 藏光标期间沿用同一偏移，镜头不跟着单击放大移位
            MagnifierDraw::Spec lens{};
            lens.center = POINT{ anchor.x + (LONG)ox, anchor.y + (LONG)oy };
            lens.sizePx = (std::max)(32, param->localMagnifierSize.load(std::memory_order_relaxed));
            lens.zoom = param->localMagnifierZoom.load(std::memory_order_relaxed);
            // 这块帧缓冲是从负 biHeight 的 DIB 区段直接拷来的 top-down 数据，不能沿用 MP4 的 bottom-up 寻址。
            MagnifierDraw::draw(bgra_buffer, param->w, param->h, originX, originY, lens, false);
        }
        // 高亮提醒 / 线条跟随：镜头之后、光标之前（与屏幕层级一致）
        {
            MouseFxDraw::Frame mfx;
            {
                std::lock_guard<std::mutex> lock(param->mouseFxMutex);
                mfx = param->mouseFx;
            }
            // 和这一帧里的光标对齐（原因同 MP4：UI 同步过来的圆心可能比帧时刻旧）
            if (mfx.highlight) {
                const POINT anchor = cursorShot.valid ? cursorShot.pos : cursorPos;
                float ox = 0.f, oy = 0.f;
                cursorTracker.bodyOffset(ox, oy);
                mfx.highlightCenter = POINT{ anchor.x + (LONG)ox, anchor.y + (LONG)oy };
            }
            if (mfx.enabled && (mfx.trail || mfx.highlight)) {
                std::vector<BYTE> fx;
                int fxX = 0, fxY = 0, fxW = 0, fxH = 0;
                if (MouseFxDraw::render(fx, fxX, fxY, fxW, fxH, mfx, (int64_t)GetTickCount64())) {
                    MouseFxDraw::blend(bgra_buffer, param->w, param->h, false, originX, originY,
                        fx.data(), fxX - originX, fxY - originY, fxW, fxH);
                }
            }
        }
        // 光标在镜头之后按 1:1 补画，与 MP4 / 屏幕保持同一层级。
        if (!cursorHidden && cursorShot.visible && cursorShot.valid) {
            CursorDraw::blend(bgra_buffer, param->w, param->h, originX, originY, false,
                cursorShot.pos, cursorShot,
                (std::max)(1.f, param->cursorZoom.load(std::memory_order_relaxed)));
        }
        // 独立单击层不进抓帧源；最后在镜头之上补画，波纹和放大光标都不会被二次放大。
        MagnifierDraw::ClickOverlayFrame clickOverlay;
        {
            std::lock_guard<std::mutex> lock(param->clickOverlayMutex);
            clickOverlay = param->clickOverlay;
        }
        MagnifierDraw::drawClickOverlay(bgra_buffer, param->w, param->h,
            originX, originY, clickOverlay, false);
        bgraToRgbScaled(bgra_buffer.data(), param->w, param->h, rgb_buffer.data(), ow, oh);
    }

    // ============================ APNG ============================
    // APNG 是 PNG 的超集：签名 + IHDR + acTL + （fcTL + IDAT）首帧 + 后续（fcTL + fdAT）+ IEND。
    // 这里每帧都是全尺寸、不透明，dispose=OP_NONE、blend=OP_SOURCE，不涉及帧间叠加/处置。
    inline unsigned int apngCrc32(const unsigned char* buf, size_t len)
    {
        static unsigned int table[256];
        static bool inited = false;
        if (!inited) {
            for (unsigned int i = 0; i < 256; ++i) {
                unsigned int c = i;
                for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                table[i] = c;
            }
            inited = true;
        }
        unsigned int c = 0xFFFFFFFFu;
        for (size_t i = 0; i < len; ++i) c = table[(c ^ buf[i]) & 0xFF] ^ (c >> 8);
        return c ^ 0xFFFFFFFFu;
    }

    inline void putBe32(unsigned char* p, unsigned int v)
    {
        p[0] = (unsigned char)((v >> 24) & 0xFF);
        p[1] = (unsigned char)((v >> 16) & 0xFF);
        p[2] = (unsigned char)((v >> 8) & 0xFF);
        p[3] = (unsigned char)(v & 0xFF);
    }

    inline unsigned int readBe32(const unsigned char* p)
    {
        return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) | ((unsigned int)p[2] << 8) | (unsigned int)p[3];
    }

    inline void writePngChunk(FILE* f, const char type[4], const unsigned char* data, unsigned int len)
    {
        unsigned char lb[4];
        putBe32(lb, len);
        fwrite(lb, 1, 4, f);
        fwrite(type, 1, 4, f);
        if (len && data) fwrite(data, 1, len, f);
        std::vector<unsigned char> tb;
        tb.reserve(4 + len);
        tb.insert(tb.end(), type, type + 4);
        if (len && data) tb.insert(tb.end(), data, data + len);
        unsigned char cb[4];
        putBe32(cb, apngCrc32(tb.data(), tb.size()));
        fwrite(cb, 1, 4, f);
    }

    // 用 WIC 把一帧 RGB(top-down) 编成 PNG，取出 IHDR（仅首帧需要）与拼接后的 IDAT 负载
    inline bool encodePngFrame(const unsigned char* rgb, int w, int h,
        std::vector<unsigned char>& ihdrOut, std::vector<unsigned char>& idatOut, IWICImagingFactory* factory)
    {
        if (!factory) return false;
        IStream* stream = nullptr;
        if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || !stream) return false;
        bool ok = false;
        IWICBitmapEncoder* enc = nullptr;
        IWICBitmapFrameEncode* frame = nullptr;
        do {
            if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) || !enc) break;
            if (FAILED(enc->Initialize(stream, WICBitmapEncoderNoCache))) break;
            if (FAILED(enc->CreateNewFrame(&frame, nullptr)) || !frame) break;
            if (FAILED(frame->Initialize(nullptr))) break;
            if (FAILED(frame->SetSize((UINT)w, (UINT)h))) break;
            WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
            if (FAILED(frame->SetPixelFormat(&fmt)) || !IsEqualGUID(fmt, GUID_WICPixelFormat24bppBGR)) break;
            // ★ 24bppBGR 的字节序是 B,G,R，而调用方（bgraToRgbScaled）给的是 R,G,B。
            //   原样写进去会把红蓝对调 —— APNG 输出"严重偏色"就是这么来的。
            //   这里换一次通道再写，声明不用动（PNG 编码器对 24bppBGR 的支持是稳定的，
            //   改成 24bppRGB 反而可能被 SetPixelFormat 回调成别的格式而整条链路失败）。
            std::vector<unsigned char> bgr((size_t)w * (size_t)h * 3);
            for (size_t i = 0, n = bgr.size(); i + 2 < n; i += 3) {
                bgr[i + 0] = rgb[i + 2];
                bgr[i + 1] = rgb[i + 1];
                bgr[i + 2] = rgb[i + 0];
            }
            const UINT stride = (UINT)w * 3;
            if (FAILED(frame->WritePixels((UINT)h, stride, stride * (UINT)h, bgr.data()))) break;
            if (FAILED(frame->Commit())) break;
            if (FAILED(enc->Commit())) break;
            ok = true;
        } while (false);

        if (ok) {
            STATSTG stat{};
            HGLOBAL hg = nullptr;
            if (SUCCEEDED(stream->Stat(&stat, STATFLAG_NONAME))
                && SUCCEEDED(GetHGlobalFromStream(stream, &hg)) && hg) {
                auto p = (const unsigned char*)GlobalLock(hg);
                const size_t n = (size_t)stat.cbSize.QuadPart;
                if (p && n > 8) {
                    size_t pos = 8; // 跳过 PNG 签名
                    while (pos + 8 <= n) {
                        const unsigned int len = readBe32(p + pos);
                        const char* type = (const char*)(p + pos + 4);
                        const size_t dataPos = pos + 8;
                        if (dataPos + len + 4 > n) break;
                        if (memcmp(type, "IHDR", 4) == 0 && ihdrOut.empty())
                            ihdrOut.assign(p + dataPos, p + dataPos + len);
                        else if (memcmp(type, "IDAT", 4) == 0)
                            idatOut.insert(idatOut.end(), p + dataPos, p + dataPos + len);
                        else if (memcmp(type, "IEND", 4) == 0)
                            break;
                        pos = dataPos + len + 4;
                    }
                }
                if (p) GlobalUnlock(hg);
            }
        }
        if (frame) frame->Release();
        if (enc) enc->Release();
        stream->Release();
        return ok && !idatOut.empty() && !ihdrOut.empty();
    }

    inline bool assembleApng(const std::wstring& path, int w, int h, int fps,
        const std::vector<unsigned char>& ihdr, const std::vector<std::vector<unsigned char>>& frames)
    {
        if (ihdr.empty() || frames.empty()) return false;
        FILE* f = nullptr;
        if (_wfopen_s(&f, path.data(), L"wb") != 0 || !f) return false;
        const unsigned char sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
        fwrite(sig, 1, 8, f);
        writePngChunk(f, "IHDR", ihdr.data(), (unsigned int)ihdr.size());
        unsigned char actl[8];
        putBe32(actl, (unsigned int)frames.size());
        putBe32(actl + 4, 0); // num_plays = 0：无限循环
        writePngChunk(f, "acTL", actl, 8);

        const unsigned int den = (fps > 0 ? (unsigned int)fps : 10u);
        unsigned int seq = 0;
        for (size_t i = 0; i < frames.size(); ++i) {
            unsigned char fctl[26];
            putBe32(fctl, seq++);
            putBe32(fctl + 4, (unsigned int)w);
            putBe32(fctl + 8, (unsigned int)h);
            putBe32(fctl + 12, 0);
            putBe32(fctl + 16, 0);
            fctl[20] = 0; fctl[21] = 1;                                              // delay_num = 1
            fctl[22] = (unsigned char)((den >> 8) & 0xFF); fctl[23] = (unsigned char)(den & 0xFF); // delay_den = fps
            fctl[24] = 0;                                                            // dispose_op = NONE
            fctl[25] = 0;                                                            // blend_op = SOURCE
            writePngChunk(f, "fcTL", fctl, 26);
            if (i == 0) {
                writePngChunk(f, "IDAT", frames[0].data(), (unsigned int)frames[0].size());
            }
            else {
                std::vector<unsigned char> fdat(4 + frames[i].size());
                putBe32(fdat.data(), seq++);
                memcpy(fdat.data() + 4, frames[i].data(), frames[i].size());
                writePngChunk(f, "fdAT", fdat.data(), (unsigned int)fdat.size());
            }
        }
        writePngChunk(f, "IEND", nullptr, 0);
        fclose(f);
        return true;
    }

    // 32 位 top-down DIB 区段 + 内存 DC：BitBlt 直接写像素，抓帧侧只做一次整块拷贝。
    struct GdiFrameTarget
    {
        HDC screen{ nullptr };
        HDC mem{ nullptr };
        HBITMAP bmp{ nullptr };
        HGDIOBJ oldBmp{ nullptr };
        unsigned char* bits{ nullptr };
        ~GdiFrameTarget() { release(); }
        bool create(int w, int h)
        {
            if (w <= 0 || h <= 0) return false;
            screen = GetDC(nullptr);
            if (!screen) return false;
            mem = CreateCompatibleDC(screen);
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = w;
            bmi.bmiHeader.biHeight = -h;   // top-down：行序和屏幕一致
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            bmp = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, (void**)&bits, nullptr, 0);
            if (!mem || !bmp || !bits) { release(); return false; }
            oldBmp = SelectObject(mem, bmp);
            return true;
        }
        void release()
        {
            if (mem && oldBmp) { SelectObject(mem, oldBmp); oldBmp = nullptr; }
            if (bmp) { DeleteObject(bmp); bmp = nullptr; }
            if (mem) { DeleteDC(mem); mem = nullptr; }
            if (screen) { ReleaseDC(nullptr, screen); screen = nullptr; }
            bits = nullptr;
        }
    };

    inline void createApng(GifParam* param)
    {
        const int ow = param->outW > 0 ? param->outW : param->w;
        const int oh = param->outH > 0 ? param->outH : param->h;
        // WIC / 流对象要求本线程已初始化 COM
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IWICImagingFactory* factory = nullptr;
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            __uuidof(IWICImagingFactory), (void**)&factory);
        if (!factory) { CoUninitialize(); param->failed = true; return; }

        std::vector<unsigned char> bgra_buffer((size_t)param->w * 4 * param->h);
        std::vector<unsigned char> rgb_buffer((size_t)ow * oh * 3);
        std::vector<unsigned char> ihdr;
        std::vector<std::vector<unsigned char>> frames;

        GdiFrameTarget frame;
        if (!frame.create(param->w, param->h)) {
            factory->Release();
            MouseFxDraw::dispose();
            CoUninitialize();
            param->failed = true;
            return;
        }
        // APNG 的帧时长按 1/fps 精确记录，采集节拍也用同一间隔。
        const double frameMs = 1000.0 / (param->fps > 0 ? param->fps : 16u);
        CaptureTick tick;
        while (!param->isFinish) {
            if (param->isPaused) { Sleep(50); tick.reset(); continue; }
            if (!tick.waitNext(std::chrono::duration<double, std::milli>(frameMs), &param->isFinish))
                break;
            grabFrame(frame.screen, frame.mem, frame.bits, param, bgra_buffer, rgb_buffer, ow, oh);
            std::vector<unsigned char> idat;
            if (!encodePngFrame(rgb_buffer.data(), ow, oh, ihdr, idat, factory)) break;
            frames.push_back(std::move(idat));
        }
        // 抓完再统一封装：只有全部帧都拿到才写文件
        if (frames.empty() || !assembleApng(param->path, ow, oh, (int)param->fps, ihdr, frames))
            param->failed = true;

        frame.release();
        factory->Release();
        // 轨迹效果层的 WIC / D2D 工厂要在 CoUninitialize 之前放开（见 MouseFxDraw::dispose）
        MouseFxDraw::dispose();
        CoUninitialize();
    }
    // =============================================================

    // ============================ WebP（动画） ============================
    // 内置 libwebp 逐帧编静态 WebP，抠出其中的图像块（VP8 / VP8L，含可选的 ALPH），
    // 再按动画 WebP 容器规范拼装：
    // RIFF/WEBP + VP8X(动画标志) + ANIM + 每帧 ANMF(帧头 + 图像块) + pad。
    inline void putLe32(unsigned char* p, unsigned int v)
    {
        p[0] = (unsigned char)(v & 0xFF);
        p[1] = (unsigned char)((v >> 8) & 0xFF);
        p[2] = (unsigned char)((v >> 16) & 0xFF);
        p[3] = (unsigned char)((v >> 24) & 0xFF);
    }

    inline unsigned int readLe32(const unsigned char* p)
    {
        return (unsigned int)p[0] | ((unsigned int)p[1] << 8) | ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
    }

    inline void putLe24(unsigned char* p, unsigned int v)
    {
        p[0] = (unsigned char)(v & 0xFF);
        p[1] = (unsigned char)((v >> 8) & 0xFF);
        p[2] = (unsigned char)((v >> 16) & 0xFF);
    }

    // 追加一个 RIFF 块：FourCC + 长度(LE) + 负载 + 偶数字节对齐
    inline void appendRiffChunk(std::vector<unsigned char>& v, const char* fourcc,
        const unsigned char* data, unsigned int len)
    {
        v.insert(v.end(), fourcc, fourcc + 4);
        unsigned char sz[4];
        putLe32(sz, len);
        v.insert(v.end(), sz, sz + 4);
        if (len && data) v.insert(v.end(), data, data + len);
        if (len & 1) v.push_back(0);
    }

    // 用内置 libwebp 把一帧 RGB 编成静态 WebP，抠出 ALPH(可选) + VP8/VP8L 图像块（按原样，含各自的头与对齐）
    inline bool encodeWebpFrame(const unsigned char* rgb, int w, int h,
        std::vector<unsigned char>& imgChunksOut)
    {
        std::vector<uint8_t> file;
        // method 取 3：动图逐帧编码，优先保证录制帧率
        if (!WebpCodec::EncodeRGB(rgb, w, h, w * 3, 90.f, 3, file)) return false;
        const unsigned char* p = file.data();
        const size_t n = file.size();
        if (!p || n <= 12 || memcmp(p, "RIFF", 4) != 0 || memcmp(p + 8, "WEBP", 4) != 0) return false;
        size_t pos = 12;
        while (pos + 8 <= n) {
            const unsigned int len = readLe32(p + pos + 4);
            const size_t dataPos = pos + 8;
            const size_t chunkLen = 8 + len + (len & 1);
            if (dataPos + len > n) break;
            const char* fourcc = (const char*)(p + pos);
            if (memcmp(fourcc, "ALPH", 4) == 0 || memcmp(fourcc, "VP8 ", 4) == 0
                || memcmp(fourcc, "VP8L", 4) == 0) {
                const size_t copy = (std::min)(chunkLen, n - pos);
                imgChunksOut.insert(imgChunksOut.end(), p + pos, p + pos + copy);
                if (memcmp(fourcc, "VP8L", 4) == 0 || memcmp(fourcc, "VP8 ", 4) == 0) break; // 图像块之后不用再看
            }
            pos += chunkLen;
        }
        return !imgChunksOut.empty();
    }

    inline bool assembleWebpAnim(const std::wstring& path, int w, int h, int fps,
        const std::vector<std::vector<unsigned char>>& frames)
    {
        if (frames.empty()) return false;
        std::vector<unsigned char> body;
        {
            unsigned char d[10]{};
            d[0] = 0x02;                 // 特性位：动画
            putLe24(d + 4, (unsigned int)(w - 1));
            putLe24(d + 7, (unsigned int)(h - 1));
            appendRiffChunk(body, "VP8X", d, 10);
        }
        {
            unsigned char d[6]{};
            putLe32(d, 0);               // 背景色 BGRA
            d[4] = 0; d[5] = 0;          // 循环次数 0 = 无限
            appendRiffChunk(body, "ANIM", d, 6);
        }
        const unsigned int durMs = (fps > 0) ? (unsigned int)(1000.0 / fps + 0.5) : 100u;
        for (size_t i = 0; i < frames.size(); ++i) {
            std::vector<unsigned char> anmf;
            unsigned char hdr[16]{};
            putLe24(hdr + 0, 0);                     // 帧左上角 x / 2
            putLe24(hdr + 3, 0);                     // 帧左上角 y / 2
            putLe24(hdr + 6, (unsigned int)(w - 1)); // 帧宽 - 1
            putLe24(hdr + 9, (unsigned int)(h - 1)); // 帧高 - 1
            putLe24(hdr + 12, durMs);                // 时长（毫秒）
            hdr[15] = 0x01;                          // 位0=不混合（整帧覆盖），位1=dispose none
            anmf.insert(anmf.end(), hdr, hdr + 16);
            anmf.insert(anmf.end(), frames[i].begin(), frames[i].end());
            appendRiffChunk(body, "ANMF", anmf.data(), (unsigned int)anmf.size());
        }

        FILE* f = nullptr;
        if (_wfopen_s(&f, path.data(), L"wb") != 0 || !f) return false;
        fwrite("RIFF", 1, 4, f);
        unsigned char sz[4];
        putLe32(sz, (unsigned int)(4 + body.size()));
        fwrite(sz, 1, 4, f);
        fwrite("WEBP", 1, 4, f);
        if (!body.empty()) fwrite(body.data(), 1, body.size(), f);
        fclose(f);
        return true;
    }

    inline void createWebp(GifParam* param)
    {
        const int ow = param->outW > 0 ? param->outW : param->w;
        const int oh = param->outH > 0 ? param->outH : param->h;

        GdiFrameTarget frame;
        if (!frame.create(param->w, param->h)) { param->failed = true; return; }
        std::vector<unsigned char> bgra_buffer((size_t)param->w * 4 * param->h);
        std::vector<unsigned char> rgb_buffer((size_t)ow * oh * 3);
        std::vector<std::vector<unsigned char>> frames;
        const int delayMs = std::max(2, (int)(1000.0 / param->fps + 0.5));
        CaptureTick tick;
        while (!param->isFinish) {
            if (param->isPaused) { Sleep(50); tick.reset(); continue; }
            if (!tick.waitNext(std::chrono::milliseconds(delayMs), &param->isFinish)) break;
            grabFrame(frame.screen, frame.mem, frame.bits, param, bgra_buffer, rgb_buffer, ow, oh);
            std::vector<unsigned char> chunks;
            if (!encodeWebpFrame(rgb_buffer.data(), ow, oh, chunks)) break;
            frames.push_back(std::move(chunks));
        }
        if (frames.empty() || !assembleWebpAnim(param->path, ow, oh, (int)param->fps, frames))
            param->failed = true;
    }
    // =====================================================================

    inline void createGifInternal(GifParam* param)
    {
        const int ow = param->outW > 0 ? param->outW : param->w;
        const int oh = param->outH > 0 ? param->outH : param->h;
        // GIF 的宽高字段是 16 位；超出直接判失败，免得写进错乱的尺寸。
        if (ow < 2 || oh < 2 || ow > 65535 || oh > 65535) { param->failed = true; return; }
        FILE* file{ nullptr };
        if (_wfopen_s(&file, param->path.data(), L"wb") != 0 || !file) { param->failed = true; return; }
        CGIFrgb_Config config = { 0 };
        config.pWriteFn = [](void* ctx, const uint8_t* data, const size_t size) -> int {
            return fwrite(data, 1, size, static_cast<FILE*>(ctx)) == size ? 0 : -1;
        };
        config.pContext = file;
        config.width = ow;
        config.height = oh;
        config.attrFlags = 0;
        config.genFlags = CGIF_FRAME_GEN_USE_DIFF_WINDOW | CGIF_FRAME_GEN_USE_TRANSPARENCY;
        CGIFrgb* pGIF = cgif_rgb_newgif(&config);
        if (!pGIF) {
            fclose(file);
            param->failed = true;
            return;
        }
        CGIFrgb_FrameConfig fconfig = { 0 };
        fconfig.fmtChan = CGIF_CHAN_FMT_RGB;
        fconfig.delay = static_cast<uint16_t>(std::max(2, static_cast<int>(100.0 / param->fps + 0.5)));
        fconfig.attrFlags = CGIF_RGB_FRAME_ATTR_NO_DITHERING;
        const int actualDelayMs = fconfig.delay * 10;
        GdiFrameTarget frame;
        if (!frame.create(param->w, param->h)) {
            cgif_rgb_close(pGIF);
            fclose(file);
            param->failed = true;
            return;
        }
        std::vector<unsigned char> bgra_buffer((size_t)param->w * 4 * param->h);
        std::vector<unsigned char> rgb_buffer((size_t)ow * oh * 3);
        int frameCount = 0;
        // GIF 的帧延时只能按 10ms 量化，采集节拍必须跟最终写入的延时一致，
        // 否则成片会比真实时间快/慢（原来按 1000/fps 睡、写入按 10ms 取整）。
        CaptureTick tick;
        while (!param->isFinish) {
            if (param->isPaused) {
                Sleep(50);
                tick.reset();
                continue;
            }
            if (!tick.waitNext(std::chrono::milliseconds(actualDelayMs), &param->isFinish)) break;
            grabFrame(frame.screen, frame.mem, frame.bits, param, bgra_buffer, rgb_buffer, ow, oh);
            fconfig.pImageData = rgb_buffer.data();
            // 写盘失败（磁盘满/回调出错）直接收尾，别继续抓一堆编不进去的帧。
            if (cgif_rgb_addframe(pGIF, &fconfig) < 0) {
                param->failed = true;
                break;
            }
            ++frameCount;
        }
        cgif_rgb_close(pGIF);
        fclose(file);
        if (frameCount == 0) param->failed = true;
    }

    // 入口：按「动图格式」分派
    inline void createGifBody(GifParam* param) {
        if (param->format == 1) createWebp(param);
        else if (param->format == 2) createApng(param);
        else createGifInternal(param);
        // 收工：把采集线程上为轨迹效果建的 COM 对象放开。
        // APNG 已在 createApng 的 CoUninitialize 前释放过，这里不再重复调用。
        if (param->format != 2) MouseFxDraw::dispose();
    }

    // C++ 异常兜底：std::bad_alloc 等逃出采集线程会直接 std::terminate（表现为闪退）。
    inline void createGifCpp(GifParam* param)
    {
        try { createGifBody(param); }
        catch (...) { param->failed = true; param->isFinish = true; }
    }

    // 采集线程总入口：GDI / cgif / 显卡驱动里偶尔会有访问违例，录制失败可以，
    // 整个程序不能跟着退出。用 SEH 兜住，标记 failed 由上层按"未产出"处理。
    inline void createGif(GifParam* param)
    {
#if defined(_MSC_VER)
        __try { createGifCpp(param); }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            param->failed = true;
            param->isFinish = true;
        }
#else
        createGifCpp(param);
#endif
    }
}
