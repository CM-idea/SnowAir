#pragma once

#include <cstdio>
#include <cstring>
#include <array>
#include <unordered_map>
#include <deque>
#include <condition_variable>
#include <functional>
#include <atomic>
#include <mutex>
#include <chrono>
#include <thread>
#include <algorithm>
#include <cmath>
#include <limits>
#include "pch.h"
#include "Util.h"
#if defined(SNOWAIR_SELFTEST)
#include "Image/AnimatedImage.h"
#endif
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

    inline bool writeAll(FILE* f, const void* data, size_t size)
    {
        return f && (size == 0 || fwrite(data, 1, size, f) == size);
    }

    inline bool writePngChunk(FILE* f, const char type[4], const unsigned char* data, unsigned int len)
    {
        unsigned char lb[4];
        putBe32(lb, len);
        bool ok = writeAll(f, lb, 4) && writeAll(f, type, 4)
            && (!len || !data || writeAll(f, data, len));
        std::vector<unsigned char> tb;
        tb.reserve(4 + len);
        tb.insert(tb.end(), type, type + 4);
        if (len && data) tb.insert(tb.end(), data, data + len);
        unsigned char cb[4];
        putBe32(cb, apngCrc32(tb.data(), tb.size()));
        return ok && writeAll(f, cb, 4);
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

    // 三种动图共用同一套时序：重复画面只延长上一帧，不再每个采样点都写一帧；
    // 帧延时取真实采集间隔，因此即使某一帧编码变慢，成片也不会被快放。
    struct AnimationTiming
    {
        double intervalMs{ 100.0 };
        int stepMs{ 10 };
        int minMs{ 20 };
        int maxMs{ 655350 };

        // 累计时间轴取整：先按绝对时间算“应写到哪一毫秒”，再由写出器减去已写出的时间。
        // 每帧单独四舍五入会把 ±半个刻度的误差一代代累加，长录屏最终会快放或慢放。
        long long deadlineMs(double elapsedMs) const
        {
            const double step = stepMs > 0 ? (double)stepMs : 1.0;
            return (long long)std::llround(std::max(0.0, elapsedMs) / step) * stepMs;
        }
    };

    inline AnimationTiming animationTiming(const GifParam* param)
    {
        const double fps = param->fps > 0 ? (double)param->fps : 10.0;
        AnimationTiming t;
        if (param->format == 1) {
            // WebP：毫秒级延时，帧间隔按所选 FPS 四舍五入。
            t.stepMs = 1;
            t.minMs = 20;
            t.maxMs = 0xFFFFFF;
            t.intervalMs = std::max(2.0, std::round(1000.0 / fps));
        }
        else if (param->format == 2) {
            // APNG 用毫秒/1000 记录延时。
            t.stepMs = 1;
            t.minMs = 20;
            t.maxMs = 65535;
            t.intervalMs = std::max(2.0, 1000.0 / fps);
        }
        else {
            // GIF 延时只能按 10ms 量化，采集节拍也跟最终写入值一致。
            const int cs = std::clamp(2, (int)std::max(2.0, std::round(100.0 / fps)), 65535);
            t.stepMs = 10;
            t.minMs = 20;
            t.maxMs = 655350;
            t.intervalMs = cs * 10.0;
        }
        return t;
    }

    // 抓帧、合并完全相同的帧，再把「上一帧实际显示了多久」交给格式写出器。
    // 暂停开始时先把待写帧按已显示时间结算，暂停时间不会混进动图时长。
    template <class Emit>
    inline bool captureAnimationFrames(GifParam* param, int ow, int oh,
        const AnimationTiming& timing, Emit&& emit)
    {
        if (ow <= 0 || oh <= 0 || param->w <= 0 || param->h <= 0) return false;
        GdiFrameTarget frame;
        if (!frame.create(param->w, param->h)) return false;

        const size_t rgbBytes = (size_t)ow * (size_t)oh * 3;
        std::vector<unsigned char> bgra_buffer((size_t)param->w * 4u * (size_t)param->h);
        std::vector<unsigned char> rgb_buffer(rgbBytes);
        std::vector<unsigned char> pending;
        bool hasPending = false;
        bool paused = false;
        double timelineMs = 0.0;
        std::chrono::steady_clock::time_point pendingAt{};
        CaptureTick tick;

        auto elapsedMs = [](std::chrono::steady_clock::time_point from,
            std::chrono::steady_clock::time_point to) {
            return std::chrono::duration<double, std::milli>(to - from).count();
        };

        while (!param->isFinish) {
            if (param->isPaused) {
                if (!paused) {
                    const auto pauseAt = std::chrono::steady_clock::now();
                    if (hasPending) {
                        timelineMs += elapsedMs(pendingAt, pauseAt);
                        if (!emit(pending.data(), timelineMs, true))
                            return false;
                        hasPending = false;
                    }
                    paused = true;
                }
                Sleep(50);
                tick.reset();
                continue;
            }
            if (paused) {
                paused = false;
                tick.reset();
            }
            if (!tick.waitNext(std::chrono::duration<double, std::milli>(timing.intervalMs),
                &param->isFinish))
                break;

            const auto capturedAt = std::chrono::steady_clock::now();
            if (rgb_buffer.size() != rgbBytes) rgb_buffer.resize(rgbBytes);
            grabFrame(frame.screen, frame.mem, frame.bits, param,
                bgra_buffer, rgb_buffer, ow, oh);

            if (!hasPending) {
                pending.swap(rgb_buffer);
                pendingAt = capturedAt;
                hasPending = true;
                continue;
            }
            // 整帧一致：不压缩、不增加输出帧，继续延长当前待写帧的停留时间。
            if (std::memcmp(pending.data(), rgb_buffer.data(), rgbBytes) == 0)
                continue;

            timelineMs += elapsedMs(pendingAt, capturedAt);
            if (!emit(pending.data(), timelineMs, false)) return false;
            pending.swap(rgb_buffer);
            pendingAt = capturedAt;
        }

        if (hasPending) {
            const auto stopAt = std::chrono::steady_clock::now();
            timelineMs += elapsedMs(pendingAt, stopAt);
            if (!emit(pending.data(), timelineMs, true))
                return false;
        }
        return true;
    }

    // RGB 差分量化和调色板复用。只处理变化像素，颜色变化不大时沿用上一帧的调色板；
    // 未变化像素在写出时使用透明索引，由 cgif 的差分窗口只压缩真正的变化区域。
    class GifDeltaPalette
    {
        struct FlatColor
        {
            uint32_t color{};
            uint64_t count{};
        };

    public:
        static constexpr size_t kBins = 32 * 32 * 32;
        static constexpr size_t kMaxColors = 255;
        static constexpr unsigned char kTransparent = 255;

        void beginFrame()
        {
            for (uint16_t key : touched_) {
                counts_[key] = 0;
                sumR_[key] = sumG_[key] = sumB_[key] = 0;
            }
            touched_.clear();
            changedPixels_ = 0;
            exact_.clear();
            exactValid_ = true;
            flats_.clear();
            runLength_ = 0;
            lastColor_ = 0;
        }

        void addColor(unsigned char r, unsigned char g, unsigned char b)
        {
            ++changedPixels_;
            const uint32_t packed = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            if (exactValid_) {
                const auto inserted = exact_.emplace(packed, 0);
                ++inserted.first->second;
                if (exact_.size() > kMaxColors) {
                    exact_.clear();
                    exactValid_ = false;
                }
            }
            if (runLength_ != 0 && packed == lastColor_) {
                ++runLength_;
            }
            else {
                if (runLength_ != 0) addFlatRun(lastColor_, runLength_);
                lastColor_ = packed;
                runLength_ = 1;
            }

            const uint16_t key = (uint16_t)(((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
            if (counts_[key] == 0) touched_.push_back(key);
            ++counts_[key];
            sumR_[key] += r;
            sumG_[key] += g;
            sumB_[key] += b;
        }

        // 返回 true 表示这帧重建了调色板，false 表示沿用了上一套。
        bool ensurePalette()
        {
            finishFrame();
            if (!hasPalette_) return rebuild();
            uint64_t total = 0;
            uint64_t error = 0;
            for (uint16_t key : touched_) {
                const uint32_t count = counts_[key];
                const auto color = meanColor(key);
                const auto found = nearest(color[0], color[1], color[2]);
                if (!ambiguous_[key]) cache_[key] = found.first;
                total += count;
                error += (uint64_t)found.second * count;
                // 单个色箱或整帧误差过大才重建，避免新出现的纯色被旧调色板明显带偏。
                if (found.second > 3u * 30u * 30u
                    || error > total * 3ull * 8ull * 8ull)
                    return rebuild();
            }
            return false;
        }

        unsigned char indexFor(unsigned char r, unsigned char g, unsigned char b)
        {
            const uint32_t packed = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            const auto exact = paletteExact_.find(packed);
            if (exact != paletteExact_.end()) return exact->second;
            const uint16_t key = (uint16_t)(((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
            if (ambiguous_[key]) return nearest(r, g, b).first;
            if (cache_[key] == 0xFFFFu)
                cache_[key] = nearest(r, g, b).first;
            return (unsigned char)cache_[key];
        }

        const std::array<unsigned char, 256 * 3>& table() const { return table_; }
        bool buildInitial() { finishFrame(); return rebuild(); }

    private:
        struct QBin
        {
            uint32_t count{};
            unsigned char r{}, g{}, b{};
        };
        struct Box
        {
            std::vector<QBin> bins;
            uint64_t count{};
            uint32_t extent{};
            uint64_t score{};
        };

        std::array<unsigned char, 3> meanColor(uint16_t key) const
        {
            const uint64_t count = counts_[key];
            return {
                (unsigned char)((sumR_[key] + count / 2) / count),
                (unsigned char)((sumG_[key] + count / 2) / count),
                (unsigned char)((sumB_[key] + count / 2) / count)
            };
        }

        static Box makeBox(std::vector<QBin>&& bins)
        {
            Box box;
            box.bins = std::move(bins);
            unsigned char lo[3] = { 255, 255, 255 };
            unsigned char hi[3] = { 0, 0, 0 };
            for (const auto& bin : box.bins) {
                box.count += bin.count;
                lo[0] = (std::min)(lo[0], bin.r); hi[0] = (std::max)(hi[0], bin.r);
                lo[1] = (std::min)(lo[1], bin.g); hi[1] = (std::max)(hi[1], bin.g);
                lo[2] = (std::min)(lo[2], bin.b); hi[2] = (std::max)(hi[2], bin.b);
            }
            box.extent = (std::max)({ (unsigned)(hi[0] - lo[0]), (unsigned)(hi[1] - lo[1]),
                (unsigned)(hi[2] - lo[2]) });
            box.score = box.count * (uint64_t)box.extent * box.extent;
            return box;
        }

        std::pair<unsigned char, uint32_t> nearest(unsigned char r,
            unsigned char g, unsigned char b) const
        {
            uint32_t best = (std::numeric_limits<uint32_t>::max)();
            unsigned char index = 0;
            for (size_t i = 0; i < colors_.size(); ++i) {
                const int dr = (int)r - colors_[i][0];
                const int dg = (int)g - colors_[i][1];
                const int db = (int)b - colors_[i][2];
                const uint32_t distance = (uint32_t)(dr * dr + dg * dg + db * db);
                if (distance < best) {
                    best = distance;
                    index = (unsigned char)i;
                }
            }
            return { index, best };
        }

        void finishFrame()
        {
            if (runLength_ != 0) {
                addFlatRun(lastColor_, runLength_);
                runLength_ = 0;
            }
        }

        void addFlatRun(uint32_t color, uint32_t length)
        {
            if (length < 8) return;
            for (auto& flat : flats_) {
                if (flat.color == color) {
                    flat.count += length;
                    return;
                }
            }
            if (flats_.size() < 64) {
                flats_.push_back(FlatColor{ color, length });
                return;
            }
            auto smallest = std::min_element(flats_.begin(), flats_.end(),
                [](const FlatColor& a, const FlatColor& b) { return a.count < b.count; });
            if (smallest != flats_.end() && smallest->count < length)
                *smallest = FlatColor{ color, length };
        }

        bool rebuild()
        {
            colors_.clear();
            table_.fill(0);
            auto appendColor = [this](const std::array<unsigned char, 3>& color) {
                if (colors_.size() >= kMaxColors) return;
                const size_t index = colors_.size();
                colors_.push_back(color);
                table_[index * 3 + 0] = color[0];
                table_[index * 3 + 1] = color[1];
                table_[index * 3 + 2] = color[2];
            };

            // 变化像素本来就装得下调色板时，直接使用原始 RGB，禁止颜色桶把相邻颜色平均掉。
            if (exactValid_ && !exact_.empty() && exact_.size() <= kMaxColors) {
                std::vector<std::pair<uint32_t, uint32_t>> ordered(exact_.begin(), exact_.end());
                std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
                    return a.second != b.second ? a.second > b.second : a.first < b.first;
                });
                for (const auto& entry : ordered) {
                    appendColor({
                        (unsigned char)(entry.first >> 16),
                        (unsigned char)(entry.first >> 8),
                        (unsigned char)entry.first
                    });
                }
                finalizePalette();
                return true;
            }

            // 颜色较多时，先保住大面积纯色（窗口底色、标题栏、光标等），剩余颜色再做中位切分。
            // 否则这些高频主色会被周围渐变平均，文字和界面边缘容易出现偏色和抖动。
            std::vector<std::array<unsigned char, 3>> reserved;
            std::vector<FlatColor> flats = flats_;
            std::sort(flats.begin(), flats.end(), [](const FlatColor& a, const FlatColor& b) {
                return a.count != b.count ? a.count > b.count : a.color < b.color;
            });
            const uint64_t minFlatCount = (std::max)(uint64_t(8), changedPixels_ / 256);
            for (const auto& flat : flats) {
                if (reserved.size() >= 32 || flat.count < minFlatCount) break;
                const unsigned char r = (unsigned char)(flat.color >> 16);
                const unsigned char g = (unsigned char)(flat.color >> 8);
                const unsigned char b = (unsigned char)flat.color;
                const uint16_t key = (uint16_t)(((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
                if (counts_[key] == 0) continue;
                const uint32_t take = (uint32_t)(std::min<uint64_t>(flat.count, counts_[key]));
                if (take == 0) continue;
                counts_[key] -= take;
                sumR_[key] -= (uint64_t)r * take;
                sumG_[key] -= (uint64_t)g * take;
                sumB_[key] -= (uint64_t)b * take;
                reserved.push_back({ r, g, b });
            }
            for (const auto& color : reserved) appendColor(color);

            std::vector<QBin> bins;
            bins.reserve(touched_.size());
            for (uint16_t key : touched_) {
                if (counts_[key] == 0) continue;
                const auto color = meanColor(key);
                bins.push_back(QBin{ counts_[key], color[0], color[1], color[2] });
            }
            if (!bins.empty()) {
                const size_t targetColors = kMaxColors - reserved.size();
                std::vector<Box> boxes;
                boxes.push_back(makeBox(std::move(bins)));
                while (boxes.size() < targetColors) {
                    int best = -1;
                    for (int i = 0; i < (int)boxes.size(); ++i) {
                        if (boxes[i].bins.size() <= 1 || boxes[i].score == 0) continue;
                        if (best < 0 || boxes[i].score > boxes[best].score) best = i;
                    }
                    if (best < 0) break;
                    std::vector<QBin> items = std::move(boxes[best].bins);
                    unsigned char lo[3] = { 255, 255, 255 };
                    unsigned char hi[3] = { 0, 0, 0 };
                    for (const auto& bin : items) {
                        lo[0] = (std::min)(lo[0], bin.r); hi[0] = (std::max)(hi[0], bin.r);
                        lo[1] = (std::min)(lo[1], bin.g); hi[1] = (std::max)(hi[1], bin.g);
                        lo[2] = (std::min)(lo[2], bin.b); hi[2] = (std::max)(hi[2], bin.b);
                    }
                    int axis = 0;
                    if ((hi[1] - lo[1]) > (hi[axis] - lo[axis])) axis = 1;
                    if ((hi[2] - lo[2]) > (hi[axis] - lo[axis])) axis = 2;
                    std::sort(items.begin(), items.end(), [axis](const QBin& a, const QBin& b) {
                        return axis == 0 ? a.r < b.r : (axis == 1 ? a.g < b.g : a.b < b.b);
                    });
                    uint64_t total = 0;
                    for (const auto& bin : items) total += bin.count;
                    const uint64_t half = (total + 1) / 2;
                    uint64_t prefix = 0;
                    size_t split = 1;
                    for (size_t i = 0; i < items.size(); ++i) {
                        prefix += items[i].count;
                        if (prefix >= half) {
                            split = std::clamp<size_t>(i + 1, 1, items.size() - 1);
                            break;
                        }
                    }
                    std::vector<QBin> left(items.begin(), items.begin() + split);
                    std::vector<QBin> right(items.begin() + split, items.end());
                    boxes[best] = makeBox(std::move(left));
                    boxes.push_back(makeBox(std::move(right)));
                }
                for (const auto& box : boxes) {
                    uint64_t r = 0, g = 0, b = 0;
                    for (const auto& bin : box.bins) {
                        r += (uint64_t)bin.r * bin.count;
                        g += (uint64_t)bin.g * bin.count;
                        b += (uint64_t)bin.b * bin.count;
                    }
                    if (box.count == 0) continue;
                    appendColor({
                        (unsigned char)((r + box.count / 2) / box.count),
                        (unsigned char)((g + box.count / 2) / box.count),
                        (unsigned char)((b + box.count / 2) / box.count)
                    });
                }
            }
            if (colors_.empty()) appendColor({ 0, 0, 0 });
            finalizePalette();
            return true;
        }

        void finalizePalette()
        {
            cache_.fill(0xFFFFu);
            ambiguous_.fill(0);
            paletteExact_.clear();
            std::vector<unsigned char> seen(kBins, 0);
            for (size_t i = 0; i < colors_.size(); ++i) {
                const auto& color = colors_[i];
                paletteExact_[((uint32_t)color[0] << 16) | ((uint32_t)color[1] << 8) | color[2]]
                    = (unsigned char)i;
                const uint16_t key = (uint16_t)(((color[0] >> 3) << 10)
                    | ((color[1] >> 3) << 5) | (color[2] >> 3));
                if (seen[key]) ambiguous_[key] = 1;
                else seen[key] = 1;
            }
            hasPalette_ = true;
        }

        std::array<uint32_t, kBins> counts_{};
        std::array<uint64_t, kBins> sumR_{}, sumG_{}, sumB_{};
        std::array<uint16_t, kBins> cache_{};
        std::vector<uint16_t> touched_;
        std::vector<std::array<unsigned char, 3>> colors_;
        std::unordered_map<uint32_t, uint32_t> exact_;
        std::unordered_map<uint32_t, unsigned char> paletteExact_;
        std::vector<FlatColor> flats_;
        uint64_t changedPixels_{};
        uint32_t lastColor_{};
        uint32_t runLength_{};
        bool exactValid_{ true };
        std::array<unsigned char, kBins> ambiguous_{};
        std::array<unsigned char, 256 * 3> table_{};
        bool hasPalette_{ false };
    };

    class GifAnimationWriter
    {
    public:
        GifAnimationWriter(const std::wstring& path, int w, int h, const AnimationTiming& timing)
            : path_(path), w_(w), h_(h), timing_(timing),
              palette_(std::make_unique<GifDeltaPalette>()) {}
        ~GifAnimationWriter() { finish(); }

        bool addFrame(const unsigned char* rgb, double timestampMs)
        {
            if (!ok_ || !rgb) return false;
            const size_t pixels = (size_t)w_ * (size_t)h_;
            palette_->beginFrame();

            if (first_) {
                for (size_t i = 0; i < pixels; ++i)
                    palette_->addColor(rgb[i * 3], rgb[i * 3 + 1], rgb[i * 3 + 2]);
                if (!palette_->buildInitial()) return fail();
                ++paletteRebuilds_;
                globalPalette_ = palette_->table();
                if (!openGif()) return false;
                indexed_.resize(pixels);
                for (size_t i = 0; i < pixels; ++i)
                    indexed_[i] = palette_->indexFor(rgb[i * 3], rgb[i * 3 + 1], rgb[i * 3 + 2]);
                activeIsGlobal_ = true;
            }
            else {
                size_t changed = 0;
                for (size_t y = 0; y < (size_t)h_; ++y) {
                    const unsigned char* row = rgb + y * (size_t)w_ * 3;
                    const unsigned char* old = previousRgb_.data() + y * (size_t)w_ * 3;
                    if (std::memcmp(row, old, (size_t)w_ * 3) == 0) continue;
                    for (size_t x = 0; x < (size_t)w_; ++x) {
                        const size_t at = x * 3;
                        if (std::memcmp(row + at, old + at, 3) == 0) continue;
                        ++changed;
                        palette_->addColor(row[at], row[at + 1], row[at + 2]);
                    }
                }
                // 共用采集循环已经合并完全相同的帧；这里只处理异常的单帧调用。
                if (changed == 0) return true;
                if (palette_->ensurePalette()) {
                    activeIsGlobal_ = false;
                    ++paletteRebuilds_;
                }
                localPalette_ = palette_->table();
                indexed_.assign(pixels, GifDeltaPalette::kTransparent);
                for (size_t y = 0; y < (size_t)h_; ++y) {
                    const unsigned char* row = rgb + y * (size_t)w_ * 3;
                    const unsigned char* old = previousRgb_.data() + y * (size_t)w_ * 3;
                    if (std::memcmp(row, old, (size_t)w_ * 3) == 0) continue;
                    for (size_t x = 0; x < (size_t)w_; ++x) {
                        const size_t at = x * 3;
                        if (std::memcmp(row + at, old + at, 3) == 0) continue;
                        indexed_[y * (size_t)w_ + x] =
                            palette_->indexFor(row[at], row[at + 1], row[at + 2]);
                    }
                }
            }

            CGIF_FrameConfig frame{};
            frame.pImageData = indexed_.data();
            if (!first_) {
                frame.attrFlags = CGIF_FRAME_ATTR_HAS_SET_TRANS;
                frame.transIndex = GifDeltaPalette::kTransparent;
                frame.genFlags = CGIF_FRAME_GEN_USE_DIFF_WINDOW;
                if (!activeIsGlobal_) {
                    frame.attrFlags |= CGIF_FRAME_ATTR_USE_LOCAL_TABLE;
                    frame.pLocalPalette = localPalette_.data();
                    frame.numLocalPaletteEntries = 256;
                }
            }
            const long long target = timing_.deadlineMs(timestampMs);
            long long end = (std::max)(target, writtenMs_ + (long long)timing_.minMs);
            while (writtenMs_ < end) {
                const long long remaining = end - writtenMs_;
                const long long chunkMs = (std::min)(remaining, (long long)timing_.maxMs);
                const long long delayCs = std::clamp<long long>(chunkMs / 10, 2, 65535);
                frame.delay = (uint16_t)delayCs;
                if (cgif_addframe(gif_, &frame) != 0) return fail();
                writtenMs_ += delayCs * 10;
            }
            previousRgb_.assign(rgb, rgb + pixels * 3);
            first_ = false;
            ++frames_;
            return true;
        }

#if defined(SNOWAIR_SELFTEST)
        int paletteRebuildCount() const { return paletteRebuilds_; }
#endif

        bool finish()
        {
            bool good = ok_ && frames_ > 0 && gif_ != nullptr;
            if (gif_) {
                const int r = cgif_close(gif_);
                gif_ = nullptr;
                if (r != 0) good = false;
            }
            if (file_) {
                if (fflush(file_) != 0) good = false;
                if (fclose(file_) != 0) good = false;
                file_ = nullptr;
            }
            ok_ = false;
            return good;
        }

    private:
        bool fail() { ok_ = false; return false; }

        bool openGif()
        {
            if (_wfopen_s(&file_, path_.c_str(), L"wb") != 0 || !file_) return fail();
            CGIF_Config config{};
            config.pWriteFn = [](void* ctx, const uint8_t* data, const size_t size) -> int {
                return fwrite(data, 1, size, static_cast<FILE*>(ctx)) == size ? 0 : -1;
            };
            config.pContext = file_;
            config.pGlobalPalette = globalPalette_.data();
            config.numGlobalPaletteEntries = 256;
            config.width = (uint16_t)w_;
            config.height = (uint16_t)h_;
            config.attrFlags = CGIF_ATTR_IS_ANIMATED;
            config.genFlags = CGIF_GEN_KEEP_IDENT_FRAMES;
            gif_ = cgif_newgif(&config);
            if (!gif_) {
                fclose(file_);
                file_ = nullptr;
                return fail();
            }
            return true;
        }

        std::wstring path_;
        int w_{}, h_{};
        AnimationTiming timing_;
        FILE* file_{};
        CGIF* gif_{};
        std::unique_ptr<GifDeltaPalette> palette_;
        std::array<unsigned char, 256 * 3> globalPalette_{};
        std::array<unsigned char, 256 * 3> localPalette_{};
        std::vector<unsigned char> indexed_;
        std::vector<unsigned char> previousRgb_;
        bool first_{ true };
        bool ok_{ true };
        bool activeIsGlobal_{ true };
        int frames_{};
        int paletteRebuilds_{};
        long long writtenMs_{};
    };

    // WebP 边编边写 ANMF，不再把所有压缩帧留在内存里等最后统一封装。
    class WebpAnimationWriter
    {
    public:
        WebpAnimationWriter(const std::wstring& path, int w, int h, const AnimationTiming& timing)
            : w_(w), h_(h), timing_(timing)
        {
            std::vector<unsigned char> body;
            unsigned char vp8x[10]{};
            vp8x[0] = 0x02;
            putLe24(vp8x + 4, (unsigned int)(w - 1));
            putLe24(vp8x + 7, (unsigned int)(h - 1));
            appendRiffChunk(body, "VP8X", vp8x, 10);
            unsigned char anim[6]{};
            anim[4] = 0; anim[5] = 0;
            appendRiffChunk(body, "ANIM", anim, 6);
            if (_wfopen_s(&file_, path.c_str(), L"wb") != 0 || !file_) {
                ok_ = false;
                return;
            }
            const unsigned char size[4]{ 0, 0, 0, 0 };
            ok_ = writeAll(file_, "RIFF", 4) && writeAll(file_, size, 4)
                && writeAll(file_, "WEBP", 4)
                && (body.empty() || writeAll(file_, body.data(), body.size()));
        }
        ~WebpAnimationWriter() { finish(); }

        bool addFrame(const unsigned char* rgb, double timestampMs)
        {
            if (!ok_ || !rgb) return false;
            std::vector<unsigned char> chunks;
            if (!encodeWebpFrame(rgb, w_, h_, chunks)) { ok_ = false; return false; }
            const long long target = timing_.deadlineMs(timestampMs);
            const long long end = (std::max)(target, writtenMs_ + (long long)timing_.minMs);
            while (writtenMs_ < end) {
                const long long remaining = end - writtenMs_;
                const long long duration = (std::min)(remaining, (long long)timing_.maxMs);
                std::vector<unsigned char> anmf;
                unsigned char hdr[16]{};
                putLe24(hdr + 0, 0);
                putLe24(hdr + 3, 0);
                putLe24(hdr + 6, (unsigned int)(w_ - 1));
                putLe24(hdr + 9, (unsigned int)(h_ - 1));
                putLe24(hdr + 12, (unsigned int)std::clamp<long long>(duration, 2, 0xFFFFFF));
                hdr[15] = 0x01;
                anmf.insert(anmf.end(), hdr, hdr + 16);
                anmf.insert(anmf.end(), chunks.begin(), chunks.end());
                std::vector<unsigned char> body;
                appendRiffChunk(body, "ANMF", anmf.data(), (unsigned int)anmf.size());
                if (!writeAll(file_, body.data(), body.size())) { ok_ = false; return false; }
                writtenMs_ += duration;
                ++frames_;
            }
            return true;
        }

        bool finish()
        {
            bool good = ok_ && frames_ > 0 && file_ != nullptr;
            if (file_) {
                if (good) {
                    const long long end = _ftelli64(file_);
                    const long long size = end - 8;
                    if (end < 8 || _fseeki64(file_, 4, SEEK_SET) != 0) good = false;
                    else {
                        unsigned char sz[4];
                        putLe32(sz, (unsigned int)size);
                        if (!writeAll(file_, sz, 4)) good = false;
                    }
                    if (_fseeki64(file_, end, SEEK_SET) != 0) good = false;
                }
                if (fflush(file_) != 0) good = false;
                if (fclose(file_) != 0) good = false;
                file_ = nullptr;
            }
            ok_ = false;
            return good;
        }

    private:
        int w_{}, h_{};
        AnimationTiming timing_;
        FILE* file_{};
        bool ok_{ true };
        int frames_{};
        long long writtenMs_{};
    };

    // APNG 也流式写：acTL 的帧数先占位，收尾时回填，再补 IEND。
    class ApngAnimationWriter
    {
    public:
        ApngAnimationWriter(const std::wstring& path, int w, int h, const AnimationTiming& timing)
            : path_(path), w_(w), h_(h), timing_(timing) {}
        ~ApngAnimationWriter() { finish(); }
        void setFactory(IWICImagingFactory* factory) { factory_ = factory; }

        bool addFrame(const unsigned char* rgb, double timestampMs)
        {
            if (!ok_ || !factory_ || !rgb) return false;
            std::vector<unsigned char> idat;
            if (!encodePngFrame(rgb, w_, h_, ihdr_, idat, factory_)) {
                ok_ = false;
                return false;
            }
            if (!header_ && !open()) return false;

            const long long target = timing_.deadlineMs(timestampMs);
            const long long end = (std::max)(target, writtenMs_ + (long long)timing_.minMs);
            while (writtenMs_ < end) {
                const long long remaining = end - writtenMs_;
                const long long delayMs = (std::min)(remaining, (long long)timing_.maxMs);
                unsigned char fctl[26]{};
                putBe32(fctl, seq_++);
                putBe32(fctl + 4, (unsigned int)w_);
                putBe32(fctl + 8, (unsigned int)h_);
                putBe32(fctl + 12, 0);
                putBe32(fctl + 16, 0);
                const unsigned int delay = (unsigned int)std::clamp<long long>(delayMs, 1, 65535);
                fctl[20] = (unsigned char)(delay >> 8);
                fctl[21] = (unsigned char)(delay & 0xFF);
                fctl[22] = 0x03;
                fctl[23] = (unsigned char)0xE8; // delay_den = 1000
                fctl[24] = 0;
                fctl[25] = 0;
                if (!writePngChunk(file_, "fcTL", fctl, 26)) { ok_ = false; return false; }
                if (frames_ == 0) {
                    if (!writePngChunk(file_, "IDAT", idat.data(), (unsigned int)idat.size())) {
                        ok_ = false;
                        return false;
                    }
                }
                else {
                    std::vector<unsigned char> fdat(4 + idat.size());
                    putBe32(fdat.data(), seq_++);
                    if (!idat.empty()) memcpy(fdat.data() + 4, idat.data(), idat.size());
                    if (!writePngChunk(file_, "fdAT", fdat.data(), (unsigned int)fdat.size())) {
                        ok_ = false;
                        return false;
                    }
                }
                writtenMs_ += delayMs;
                ++frames_;
            }
            return true;
        }

        bool finish()
        {
            bool good = ok_ && header_ && frames_ > 0 && file_ != nullptr;
            if (file_) {
                if (good) {
                    unsigned char count[4];
                    putBe32(count, (unsigned int)frames_);
                    if (_fseeki64(file_, actlCountPos_, SEEK_SET) != 0) good = false;
                    else if (!writeAll(file_, count, 4)) good = false;
                    if (_fseeki64(file_, 0, SEEK_END) != 0) good = false;
                    else if (!writePngChunk(file_, "IEND", nullptr, 0)) good = false;
                }
                if (fflush(file_) != 0) good = false;
                if (fclose(file_) != 0) good = false;
                file_ = nullptr;
            }
            ok_ = false;
            return good;
        }

    private:
        bool open()
        {
            if (_wfopen_s(&file_, path_.c_str(), L"wb") != 0 || !file_) {
                ok_ = false;
                return false;
            }
            static const unsigned char sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
            if (!writeAll(file_, sig, 8)
                || !writePngChunk(file_, "IHDR", ihdr_.data(), (unsigned int)ihdr_.size())) {
                ok_ = false;
                return false;
            }
            actlCountPos_ = _ftelli64(file_) + 8;
            unsigned char actl[8]{};
            putBe32(actl + 4, 0); // num_plays = 0：无限循环
            if (!writePngChunk(file_, "acTL", actl, 8)) {
                ok_ = false;
                return false;
            }
            header_ = true;
            return true;
        }

        IWICImagingFactory* factory_{};
        std::wstring path_;
        int w_{}, h_{};
        AnimationTiming timing_;
        FILE* file_{};
        bool ok_{ true };
        bool header_{ false };
        unsigned int frames_{};
        unsigned int seq_{};
        long long actlCountPos_{};
        std::vector<unsigned char> ihdr_;
        long long writtenMs_{};
    };

    // 采集与编码之间的有界内存流水线。队列按 64MB 预算限制 2~8 帧；
    // 编码不会占住采集线程，队列满时用背压而不是无限攒内存。
    class AsyncFrameEncoder
    {
    public:
        using EncodeFn = std::function<bool(const unsigned char*, double)>;
        using InitFn = std::function<bool()>;
        using StopFn = std::function<void()>;

        AsyncFrameEncoder(EncodeFn encode, size_t frameBytes,
            InitFn init = {}, StopFn stop = {}, size_t memoryBudget = 64ull * 1024ull * 1024ull)
            : encode_(std::move(encode)), init_(std::move(init)), stop_(std::move(stop)),
              frameBytes_(frameBytes)
        {
            const size_t byBudget = frameBytes_ ? memoryBudget / frameBytes_ : 0;
            maxFrames_ = std::clamp<size_t>(byBudget, 2, 8);
            worker_ = std::thread([this]() { run(); });
        }
        ~AsyncFrameEncoder() { finish(); }

        // important=false：编码队列满时丢这一帧，但采集时间轴照常前进，
        // 后一帧的绝对时间戳会把这段停留补回来。important=true（暂停/停止边界）
        // 则等待队列腾出位置，保证首尾和暂停点不会丢。
        bool push(const unsigned char* rgb, double timestampMs, bool important = false)
        {
            if (!rgb || frameBytes_ == 0) return false;
            std::unique_lock<std::mutex> lock(mutex_);
            if (important) {
                cv_.wait(lock, [this]() {
                    return !ok_.load(std::memory_order_relaxed) || closed_
                        || queue_.size() < maxFrames_;
                });
            }
            if (!ok_.load(std::memory_order_relaxed) || closed_) return false;
            if (queue_.size() >= maxFrames_) {
                dropped_.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            FrameJob job;
            job.pixels.assign(rgb, rgb + frameBytes_);
            job.timestampMs = timestampMs;
            queue_.push_back(std::move(job));
            cv_.notify_one();
            return true;
        }

        bool finish()
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (finished_) return ok_.load(std::memory_order_relaxed);
                closed_ = true;
                finished_ = true;
                cv_.notify_all();
            }
            if (worker_.joinable()) worker_.join();
            return ok_.load(std::memory_order_relaxed);
        }

        size_t droppedFrames() const { return dropped_.load(std::memory_order_relaxed); }

    private:
        struct FrameJob
        {
            std::vector<unsigned char> pixels;
            double timestampMs{};
        };

        void run()
        {
            bool started = true;
            if (init_) {
                try { started = init_(); }
                catch (...) { started = false; }
            }
            if (!started) ok_.store(false, std::memory_order_relaxed);

            for (;;) {
                FrameJob job;
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    cv_.wait(lock, [this]() { return !queue_.empty() || closed_; });
                    if (queue_.empty() && closed_) break;
                    job = std::move(queue_.front());
                    queue_.pop_front();
                    cv_.notify_all();
                }
                if (!ok_.load(std::memory_order_relaxed) || !started) continue;
                bool encoded = false;
                try { encoded = encode_(job.pixels.data(), job.timestampMs); }
                catch (...) { encoded = false; }
                if (!encoded) {
                    ok_.store(false, std::memory_order_relaxed);
                    cv_.notify_all();
                }
            }

            if (stop_) {
                try { stop_(); }
                catch (...) {}
            }
        }

        EncodeFn encode_;
        InitFn init_;
        StopFn stop_;
        size_t frameBytes_{};
        size_t maxFrames_{ 2 };
        std::thread worker_;
        std::mutex mutex_;
        std::condition_variable cv_;
        std::deque<FrameJob> queue_;
        bool closed_{ false };
        bool finished_{ false };
        std::atomic<bool> ok_{ true };
        std::atomic<size_t> dropped_{ 0 };
    };

    inline void createApng(GifParam* param)
    {
        const int ow = param->outW > 0 ? param->outW : param->w;
        const int oh = param->outH > 0 ? param->outH : param->h;
        const auto timing = animationTiming(param);
        ApngAnimationWriter writer(param->path, ow, oh, timing);
        IWICImagingFactory* factory = nullptr;
        bool comInitialized = false;
        AsyncFrameEncoder pipeline(
            [&](const unsigned char* rgb, double timestampMs) {
                return writer.addFrame(rgb, timestampMs);
            },
            (size_t)ow * (size_t)oh * 3,
            [&]() -> bool {
                const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                if (FAILED(hr)) return false;
                comInitialized = true;
                if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                    __uuidof(IWICImagingFactory), (void**)&factory)) || !factory)
                    return false;
                writer.setFactory(factory);
                return true;
            },
            [&]() {
                if (factory) { factory->Release(); factory = nullptr; }
                if (comInitialized) { CoUninitialize(); comInitialized = false; }
            });
        const bool captured = captureAnimationFrames(param, ow, oh, timing,
            [&](const unsigned char* rgb, double timestampMs, bool important) {
                return pipeline.push(rgb, timestampMs, important);
            });
        const bool drained = pipeline.finish();
        if (!writer.finish() || !captured || !drained) param->failed = true;

        // 轨迹效果层的 WIC / D2D 工厂由采集线程创建，仍由采集线程释放。
        MouseFxDraw::dispose();
    }

    inline void createWebp(GifParam* param)
    {
        const int ow = param->outW > 0 ? param->outW : param->w;
        const int oh = param->outH > 0 ? param->outH : param->h;
        const auto timing = animationTiming(param);
        WebpAnimationWriter writer(param->path, ow, oh, timing);
        AsyncFrameEncoder pipeline(
            [&](const unsigned char* rgb, double timestampMs) {
                return writer.addFrame(rgb, timestampMs);
            },
            (size_t)ow * (size_t)oh * 3);
        const bool captured = captureAnimationFrames(param, ow, oh, timing,
            [&](const unsigned char* rgb, double timestampMs, bool important) {
                return pipeline.push(rgb, timestampMs, important);
            });
        const bool drained = pipeline.finish();
        if (!writer.finish() || !captured || !drained) param->failed = true;
    }

    inline void createGifInternal(GifParam* param)
    {
        const int ow = param->outW > 0 ? param->outW : param->w;
        const int oh = param->outH > 0 ? param->outH : param->h;
        // GIF 的宽高字段是 16 位；超出直接判失败，免得写进错乱的尺寸。
        if (ow < 2 || oh < 2 || ow > 65535 || oh > 65535) { param->failed = true; return; }
        const auto timing = animationTiming(param);
        GifAnimationWriter writer(param->path, ow, oh, timing);
        AsyncFrameEncoder pipeline(
            [&](const unsigned char* rgb, double timestampMs) {
                return writer.addFrame(rgb, timestampMs);
            },
            (size_t)ow * (size_t)oh * 3);
        const bool captured = captureAnimationFrames(param, ow, oh, timing,
            [&](const unsigned char* rgb, double timestampMs, bool important) {
                return pipeline.push(rgb, timestampMs, important);
            });
        const bool drained = pipeline.finish();
        if (!writer.finish() || !captured || !drained) param->failed = true;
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

#if defined(SNOWAIR_SELFTEST)
    // 仅自检版：同一组「静态桌面 + 小块变化」帧，比较旧的全帧量化与新差分路径。
    inline void RunVideoGifBenchmark(FILE* log)
    {
        if (!log) return;
        const int w = 960, h = 540, frames = 60;
        const size_t bytes = (size_t)w * h * 3;
        std::vector<std::vector<unsigned char>> images(
            frames, std::vector<unsigned char>(bytes));
        auto fill = [&](std::vector<unsigned char>& img, int x0, int y0, int x1, int y1,
            unsigned char r, unsigned char g, unsigned char b) {
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) {
                    const size_t at = ((size_t)y * w + x) * 3;
                    img[at] = r; img[at + 1] = g; img[at + 2] = b;
                }
        };
        fill(images[0], 0, 0, w, h, 224, 226, 230);
        fill(images[0], 0, 0, 240, h, 42, 49, 58);
        fill(images[0], 240, 0, 480, h, 238, 242, 247);
        fill(images[0], 480, 0, 720, h, 94, 108, 126);
        const unsigned char palette[4][3] = {
            { 224, 226, 230 }, { 42, 49, 58 }, { 238, 242, 247 }, { 94, 108, 126 }
        };
        for (int i = 1; i < frames; ++i) {
            images[i] = images[0];
            const int x = (i * 37) % (w - 80);
            const int y = (i * 23) % (h - 40);
            const auto& c = palette[i % 4];
            fill(images[i], x, y, x + 80, y + 40, c[0], c[1], c[2]);
        }

        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring base = std::wstring(tmp) + L"SnowAir-videogif-bench-"
            + std::to_wstring(GetCurrentProcessId());
        const std::wstring oldPath = base + L"-old.gif";
        const std::wstring newPath = base + L"-new.gif";

        auto started = std::chrono::steady_clock::now();
        {
            FILE* file = nullptr;
            _wfopen_s(&file, oldPath.c_str(), L"wb");
            if (!file) return;
            CGIFrgb_Config config{};
            config.pWriteFn = [](void* ctx, const uint8_t* data, const size_t size) -> int {
                return fwrite(data, 1, size, static_cast<FILE*>(ctx)) == size ? 0 : -1;
            };
            config.pContext = file;
            config.width = (uint16_t)w;
            config.height = (uint16_t)h;
            config.genFlags = CGIF_FRAME_GEN_USE_DIFF_WINDOW | CGIF_FRAME_GEN_USE_TRANSPARENCY;
            CGIFrgb* gif = cgif_rgb_newgif(&config);
            CGIFrgb_FrameConfig frame{};
            frame.fmtChan = CGIF_CHAN_FMT_RGB;
            frame.delay = 7;
            frame.attrFlags = CGIF_RGB_FRAME_ATTR_NO_DITHERING;
            for (const auto& image : images) {
                frame.pImageData = const_cast<unsigned char*>(image.data());
                if (!gif || cgif_rgb_addframe(gif, &frame) < 0) break;
            }
            if (gif) cgif_rgb_close(gif);
            fflush(file);
            fclose(file);
        }
        const auto oldMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - started).count();

        started = std::chrono::steady_clock::now();
        {
            GifAnimationWriter writer(newPath, w, h, AnimationTiming{});
            for (size_t i = 0; i < images.size(); ++i)
                if (!writer.addFrame(images[i].data(), (double)(i + 1) * 70.0)) break;
            writer.finish();
        }
        const auto newMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - started).count();

        std::error_code ec;
        const auto oldSize = std::filesystem::file_size(oldPath, ec);
        const auto newSize = std::filesystem::file_size(newPath, ec);
        fwprintf(log, L"[INFO] GIF 960x540×60帧小改动：旧全帧量化 %.1fms，新差分路径 %.1fms，"
            L"约 %.2f 倍；文件 %llu / %llu 字节\n",
            oldMs, newMs, newMs > 0 ? oldMs / newMs : 0.0,
            (unsigned long long)oldSize, (unsigned long long)newSize);
        std::filesystem::remove(oldPath, ec);
        std::filesystem::remove(newPath, ec);
    }

    // 仅自检版：模拟采集线程逐帧生成画面，再比较“采集内同步编码”和
    // “采集线程只生成、独立编码线程并行处理”的三格式耗时。
    inline void RunVideoGifPipelineBenchmark(FILE* log)
    {
        if (!log) return;
        const int w = 960, h = 540, frames = 48;
        const size_t bytes = (size_t)w * h * 3;
        std::vector<unsigned char> base(bytes), frame(bytes);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const size_t at = ((size_t)y * w + x) * 3;
                base[at + 0] = (unsigned char)(x * 255 / (w - 1));
                base[at + 1] = (unsigned char)(y * 255 / (h - 1));
                base[at + 2] = (unsigned char)((x + y) * 127 / (w + h - 2) + 64);
            }
        }
        for (int y = 0; y < 42; ++y)
            for (int x = 0; x < w; ++x) {
                const size_t at = ((size_t)y * w + x) * 3;
                base[at + 0] = 42; base[at + 1] = 49; base[at + 2] = 58;
            }
        auto makeFrame = [&](int index) {
            std::memcpy(frame.data(), base.data(), bytes);
            const int rx = (index * 29) % (w - 180);
            const int ry = 60 + (index * 17) % (h - 140);
            const unsigned char color[3] = {
                (unsigned char)(220 - (index % 5) * 30),
                (unsigned char)(70 + (index % 7) * 20),
                (unsigned char)(45 + (index % 3) * 60)
            };
            for (int y = ry; y < ry + 80; ++y) {
                for (int x = rx; x < rx + 180; ++x) {
                    const size_t at = ((size_t)y * w + x) * 3;
                    frame[at + 0] = color[0];
                    frame[at + 1] = color[1];
                    frame[at + 2] = color[2];
                }
            }
        };
        auto now = []() { return std::chrono::steady_clock::now(); };
        auto msSince = [&](auto started) {
            return std::chrono::duration<double, std::milli>(now() - started).count();
        };

        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring prefix = std::wstring(tmp) + L"SnowAir-videogif-pipe-"
            + std::to_wstring(GetCurrentProcessId()) + L"-";

        VideoGif::AnimationTiming gifTiming;
        VideoGif::AnimationTiming webpTiming;
        webpTiming.stepMs = 1;
        webpTiming.minMs = 20;
        webpTiming.maxMs = 0xFFFFFF;
        webpTiming.intervalMs = 67;
        auto apngTiming = webpTiming;
        apngTiming.maxMs = 65535;

        // GIF
        {
            double syncLoop = 0, syncTotal = 0, asyncLoop = 0, asyncTotal = 0;
            bool syncOk = false, asyncOk = false;
            size_t dropped = 0;
            {
                auto started = now();
                VideoGif::GifAnimationWriter writer(prefix + L"sync.gif", w, h, gifTiming);
                for (int i = 0; i < frames; ++i) {
                    makeFrame(i);
                    if (!writer.addFrame(frame.data(), (i + 1) * 70.0)) break;
                }
                syncLoop = msSince(started);
                syncOk = writer.finish();
                syncTotal = msSince(started);
            }
            {
                auto started = now();
                VideoGif::GifAnimationWriter writer(prefix + L"async.gif", w, h, gifTiming);
                VideoGif::AsyncFrameEncoder pipeline(
                    [&](const unsigned char* rgb, double timestampMs) {
                        return writer.addFrame(rgb, timestampMs);
                    }, bytes);
                for (int i = 0; i < frames; ++i) {
                    makeFrame(i);
                    if (!pipeline.push(frame.data(), (i + 1) * 70.0, i + 1 == frames)) break;
                }
                asyncLoop = msSince(started);
                const bool drained = pipeline.finish();
                dropped = pipeline.droppedFrames();
                asyncOk = drained && writer.finish();
                asyncTotal = msSince(started);
            }
            fwprintf(log, L"[INFO] 自适应并行 GIF：同步总 %.1fms / 采集线程 %.1fms；"
                L"并行总 %.1fms / 采集线程 %.1fms；总耗时 %.2f 倍；丢帧 %llu%s%s\n",
                syncTotal, syncLoop, asyncTotal, asyncLoop,
                asyncTotal > 0 ? syncTotal / asyncTotal : 0.0,
                (unsigned long long)dropped,
                syncOk ? L"" : L" [同步失败]", asyncOk ? L"" : L" [并行失败]");
            std::error_code ec;
            std::filesystem::remove(prefix + L"sync.gif", ec);
            std::filesystem::remove(prefix + L"async.gif", ec);
        }

        // WebP
        {
            double syncLoop = 0, syncTotal = 0, asyncLoop = 0, asyncTotal = 0;
            bool syncOk = false, asyncOk = false;
            size_t dropped = 0;
            {
                auto started = now();
                VideoGif::WebpAnimationWriter writer(prefix + L"sync.webp", w, h, webpTiming);
                for (int i = 0; i < frames; ++i) {
                    makeFrame(i);
                    if (!writer.addFrame(frame.data(), (i + 1) * 70.0)) break;
                }
                syncLoop = msSince(started);
                syncOk = writer.finish();
                syncTotal = msSince(started);
            }
            {
                auto started = now();
                VideoGif::WebpAnimationWriter writer(prefix + L"async.webp", w, h, webpTiming);
                VideoGif::AsyncFrameEncoder pipeline(
                    [&](const unsigned char* rgb, double timestampMs) {
                        return writer.addFrame(rgb, timestampMs);
                    }, bytes);
                for (int i = 0; i < frames; ++i) {
                    makeFrame(i);
                    if (!pipeline.push(frame.data(), (i + 1) * 70.0, i + 1 == frames)) break;
                }
                asyncLoop = msSince(started);
                const bool drained = pipeline.finish();
                dropped = pipeline.droppedFrames();
                asyncOk = drained && writer.finish();
                asyncTotal = msSince(started);
            }
            fwprintf(log, L"[INFO] 自适应并行 WebP：同步总 %.1fms / 采集线程 %.1fms；"
                L"并行总 %.1fms / 采集线程 %.1fms；总耗时 %.2f 倍；丢帧 %llu%s%s\n",
                syncTotal, syncLoop, asyncTotal, asyncLoop,
                asyncTotal > 0 ? syncTotal / asyncTotal : 0.0,
                (unsigned long long)dropped,
                syncOk ? L"" : L" [同步失败]", asyncOk ? L"" : L" [并行失败]");
            std::error_code ec;
            std::filesystem::remove(prefix + L"sync.webp", ec);
            std::filesystem::remove(prefix + L"async.webp", ec);
        }

        // APNG：当前线程给同步编码准备 WIC，流水线编码线程自己初始化 COM/WIC。
        const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool uninitCo = SUCCEEDED(co);
        IWICImagingFactory* mainFactory = nullptr;
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            __uuidof(IWICImagingFactory), (void**)&mainFactory);
        {
            double syncLoop = 0, syncTotal = 0, asyncLoop = 0, asyncTotal = 0;
            bool syncOk = false, asyncOk = false;
            size_t dropped = 0;
            {
                auto started = now();
                VideoGif::ApngAnimationWriter writer(prefix + L"sync.png", w, h, apngTiming);
                writer.setFactory(mainFactory);
                for (int i = 0; i < frames; ++i) {
                    makeFrame(i);
                    if (!writer.addFrame(frame.data(), (i + 1) * 70.0)) break;
                }
                syncLoop = msSince(started);
                syncOk = writer.finish();
                syncTotal = msSince(started);
            }
            {
                auto started = now();
                VideoGif::ApngAnimationWriter writer(prefix + L"async.png", w, h, apngTiming);
                IWICImagingFactory* workerFactory = nullptr;
                bool workerCom = false;
                VideoGif::AsyncFrameEncoder pipeline(
                    [&](const unsigned char* rgb, double timestampMs) {
                        return writer.addFrame(rgb, timestampMs);
                    }, bytes,
                    [&]() -> bool {
                        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                        if (FAILED(hr)) return false;
                        workerCom = true;
                        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                            CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory),
                            (void**)&workerFactory)) || !workerFactory)
                            return false;
                        writer.setFactory(workerFactory);
                        return true;
                    },
                    [&]() {
                        if (workerFactory) { workerFactory->Release(); workerFactory = nullptr; }
                        if (workerCom) { CoUninitialize(); workerCom = false; }
                    });
                for (int i = 0; i < frames; ++i) {
                    makeFrame(i);
                    if (!pipeline.push(frame.data(), (i + 1) * 70.0, i + 1 == frames)) break;
                }
                asyncLoop = msSince(started);
                const bool drained = pipeline.finish();
                dropped = pipeline.droppedFrames();
                asyncOk = drained && writer.finish();
                asyncTotal = msSince(started);
            }
            fwprintf(log, L"[INFO] 自适应并行 APNG：同步总 %.1fms / 采集线程 %.1fms；"
                L"并行总 %.1fms / 采集线程 %.1fms；总耗时 %.2f 倍；丢帧 %llu%s%s\n",
                syncTotal, syncLoop, asyncTotal, asyncLoop,
                asyncTotal > 0 ? syncTotal / asyncTotal : 0.0,
                (unsigned long long)dropped,
                syncOk ? L"" : L" [同步失败]", asyncOk ? L"" : L" [并行失败]");
        }
        if (mainFactory) mainFactory->Release();
        if (uninitCo) CoUninitialize();
        std::error_code ec;
        std::filesystem::remove(prefix + L"sync.png", ec);
        std::filesystem::remove(prefix + L"async.png", ec);
    }
#endif
}

#if defined(SNOWAIR_SELFTEST)
// --selftest：用同一组合成帧分别生成 GIF / WebP / APNG，再由 WIC 实际解码，
// 验证流式写盘、帧延时和多帧数量。GIF 另查小改动是否复用了调色板。
inline int RunVideoGifSelfTest(FILE* log)
{
    int fail = 0;
    auto check = [&](bool ok, const wchar_t* name) {
        if (!ok) ++fail;
        if (log) fwprintf(log, L"[%s] %s\n", ok ? L"PASS" : L"FAIL", name);
    };

    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring dir = std::wstring(tmp) + L"SnowAir-videogif-selftest-"
        + std::to_wstring(GetCurrentProcessId()) + L"\\";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninitCo = SUCCEEDED(co);
    IWICImagingFactory* factory = nullptr;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        __uuidof(IWICImagingFactory), (void**)&factory);

    const int w = 96, h = 64;
    const size_t bytes = (size_t)w * h * 3;
    std::vector<unsigned char> a(bytes), b(bytes), c(bytes);
    VideoGif::AnimationTiming gifTiming;
    VideoGif::AnimationTiming webpTiming;
    webpTiming.stepMs = 1;
    webpTiming.minMs = 20;
    webpTiming.maxMs = 0xFFFFFF;
    webpTiming.intervalMs = 67;
    auto apngTiming = webpTiming;
    apngTiming.maxMs = 65535;
    auto fillRect = [&](std::vector<unsigned char>& img, int x0, int y0, int x1, int y1,
        unsigned char r, unsigned char g, unsigned char bl) {
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                const size_t at = ((size_t)y * w + x) * 3;
                img[at] = r; img[at + 1] = g; img[at + 2] = bl;
            }
    };
    fillRect(a, 0, 0, w, h, 40, 44, 52);
    fillRect(a, 0, 0, 32, h, 220, 40, 32);
    fillRect(a, 32, 0, 64, h, 32, 86, 220);
    fillRect(a, 64, 0, w, h, 48, 190, 80);
    b = a;
    fillRect(b, 0, 0, 32, h, 32, 86, 220); // 换成第一帧已有的颜色
    c = b;
    fillRect(c, 32, 0, 64, h, 48, 190, 80);

    auto verify = [&](const std::wstring& path, const wchar_t* label) {
        AnimatedImage::Animation anim;
        const bool loaded = AnimatedImage::Load(path, anim);
        check(loaded && anim.width == w && anim.height == h && anim.frames.size() == 3,
            label);
        if (loaded && anim.frames.size() == 3) {
            bool delayOk = true;
            for (const auto& frame : anim.frames)
                delayOk = delayOk && frame.delayMs >= 60 && frame.delayMs <= 80;
            check(delayOk, (std::wstring(label) + L"：三帧延时均约 70ms").c_str());
            const unsigned char expected[3][3][3] = {
                { { 220, 40, 32 }, { 32, 86, 220 }, { 48, 190, 80 } },
                { { 32, 86, 220 }, { 32, 86, 220 }, { 48, 190, 80 } },
                { { 32, 86, 220 }, { 48, 190, 80 }, { 48, 190, 80 } }
            };
            bool pixelsOk = true;
            for (size_t f = 0; f < 3; ++f) {
                for (int region = 0; region < 3; ++region) {
                    const size_t at = ((size_t)(h / 2) * w + region * 32 + 16) * 4;
                    const auto* p = anim.frames[f].bgra.data() + at;
                    pixelsOk = pixelsOk
                        && std::abs((int)p[2] - expected[f][region][0]) <= 12
                        && std::abs((int)p[1] - expected[f][region][1]) <= 12
                        && std::abs((int)p[0] - expected[f][region][2]) <= 12;
                }
            }
            check(pixelsOk, (std::wstring(label) + L"：透明差分后的画面内容正确").c_str());
        }
    };

    {
        const std::wstring path = dir + L"test.gif";
        VideoGif::GifAnimationWriter writer(path, w, h, gifTiming);
        bool ok = writer.addFrame(a.data(), 70);
        ok = writer.addFrame(b.data(), 140) && ok;
        ok = writer.addFrame(c.data(), 210) && ok;
        ok = writer.finish() && ok;
        check(ok, L"GIF 流式编码成功");
        check(writer.paletteRebuildCount() == 1, L"GIF 小改动复用调色板，不逐帧重建");
        verify(path, L"GIF 可完整解码且为三帧");
    }
    {
        const std::wstring path = dir + L"test.webp";
        VideoGif::WebpAnimationWriter writer(path, w, h, webpTiming);
        bool ok = writer.addFrame(a.data(), 70);
        ok = writer.addFrame(b.data(), 140) && ok;
        ok = writer.addFrame(c.data(), 210) && ok;
        ok = writer.finish() && ok;
        check(ok, L"WebP 边编边写成功");
        verify(path, L"WebP 可完整解码且为三帧");
    }
    if (factory) {
        const std::wstring path = dir + L"test.png";
        VideoGif::ApngAnimationWriter writer(path, w, h, apngTiming);
        writer.setFactory(factory);
        bool ok = writer.addFrame(a.data(), 70);
        ok = writer.addFrame(b.data(), 140) && ok;
        ok = writer.addFrame(c.data(), 210) && ok;
        ok = writer.finish() && ok;
        check(ok, L"APNG 边编边写成功");
        verify(path, L"APNG 可完整解码且为三帧");
    }
    else {
        check(false, L"WIC 工厂创建成功（APNG 自检前置）");
    }

    // 同一 5 位颜色桶里的两个原始颜色：颜色总数不到 256 时不得被桶均值合并。
    {
        const int ew = 64, eh = 16;
        std::vector<unsigned char> first((size_t)ew * eh * 3);
        for (int y = 0; y < eh; ++y) {
            for (int x = 0; x < ew; ++x) {
                const size_t at = ((size_t)y * ew + x) * 3;
                const bool left = x < ew / 2;
                first[at + 0] = 100 + (left ? 0 : 3);
                first[at + 1] = 50 + (left ? 0 : 2);
                first[at + 2] = 20 + (left ? 0 : 2);
            }
        }
        auto second = first;
        second[0] = 104; second[1] = 51; second[2] = 21;
        const std::wstring path = dir + L"exact-colors.gif";
        VideoGif::GifAnimationWriter writer(path, ew, eh, gifTiming);
        bool ok = writer.addFrame(first.data(), 70);
        ok = writer.addFrame(second.data(), 140) && ok;
        ok = writer.finish() && ok;
        AnimatedImage::Animation anim;
        const bool loaded = AnimatedImage::Load(path, anim);
        bool exact = loaded && anim.frames.size() == 2;
        if (exact) {
            const auto* left = anim.frames[0].bgra.data() + ((size_t)(eh / 2) * ew + 8) * 4;
            const auto* right = anim.frames[0].bgra.data() + ((size_t)(eh / 2) * ew + ew - 8) * 4;
            exact = left[2] == 100 && left[1] == 50 && left[0] == 20
                && right[2] == 103 && right[1] == 52 && right[0] == 22;
        }
        check(ok && exact, L"GIF 调色板：颜色不足 256 个时完整保留原始 RGB");
    }

    // 渐变背景超过调色板容量时，大面积纯色仍应以精确 RGB 占一个调色板槽位。
    {
        const int fw = 64, fh = 64;
        std::vector<unsigned char> first((size_t)fw * fh * 3);
        for (int y = 0; y < fh; ++y) {
            for (int x = 0; x < fw; ++x) {
                const size_t at = ((size_t)y * fw + x) * 3;
                first[at + 0] = (unsigned char)(x * 4);
                first[at + 1] = (unsigned char)(y * 4);
                first[at + 2] = (unsigned char)((x + y) * 2);
            }
        }
        for (int y = 16; y < 48; ++y) {
            for (int x = 16; x < 48; ++x) {
                const size_t at = ((size_t)y * fw + x) * 3;
                first[at + 0] = 7; first[at + 1] = 250; first[at + 2] = 17;
            }
        }
        auto second = first;
        second[0] = 1; second[1] = 2; second[2] = 3;
        const std::wstring path = dir + L"flat-colors.gif";
        VideoGif::GifAnimationWriter writer(path, fw, fh, gifTiming);
        bool ok = writer.addFrame(first.data(), 70);
        ok = writer.addFrame(second.data(), 140) && ok;
        ok = writer.finish() && ok;
        AnimatedImage::Animation anim;
        const bool loaded = AnimatedImage::Load(path, anim);
        bool preserved = loaded && anim.frames.size() == 2;
        if (preserved) {
            const auto* p = anim.frames[0].bgra.data() + ((size_t)32 * fw + 32) * 4;
            preserved = p[2] == 7 && p[1] == 250 && p[0] == 17;
        }
        check(ok && preserved, L"GIF 调色板：颜色过多时优先保留大面积纯色");
    }

    // 24/48/72ms 三次采样按累计时间取整后应写为 20/30/20ms，总长 70ms；
    // 逐帧各自取整会得到 20/20/20ms，长录屏误差会不断累积。
    {
        const int tw = 8, th = 8;
        std::vector<unsigned char> f0((size_t)tw * th * 3, 30);
        auto f1 = f0;
        auto f2 = f0;
        f1[0] = 90; f1[1] = 90; f1[2] = 90;
        f2[3] = 200; f2[4] = 180; f2[5] = 160;
        const std::wstring path = dir + L"cumulative-timing.gif";
        VideoGif::GifAnimationWriter writer(path, tw, th, gifTiming);
        bool ok = writer.addFrame(f0.data(), 24);
        ok = writer.addFrame(f1.data(), 48) && ok;
        ok = writer.addFrame(f2.data(), 72) && ok;
        ok = writer.finish() && ok;
        AnimatedImage::Animation anim;
        const bool loaded = AnimatedImage::Load(path, anim);
        int totalDelay = 0;
        if (loaded)
            for (const auto& frame : anim.frames) totalDelay += frame.delayMs;
        check(ok && loaded && anim.frames.size() == 3 && totalDelay == 70,
            L"GIF 时序：按累计时间取整，三帧总延时 70ms");
    }

    if (factory) factory->Release();
    if (uninitCo) CoUninitialize();
    std::filesystem::remove_all(dir, ec);
    return fail;
}
#endif
