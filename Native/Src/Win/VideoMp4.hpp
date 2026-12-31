#pragma once

#include "pch.h"
#include <wininet.h>
#include <process.h>
#include <commctrl.h>
#include <stdio.h>
#include <mutex>
#include <queue>
#include <sstream>
#include <thread>
#include <tchar.h>
#include <memory>
#include <functional>
#include "../compat/CComPtr.h"
#include "../RunLog.h"
#include "RecorderClock.h"
#include "MediaWriter.h"
#include "ScreenCapture.h"   // 竖屏旋转映射（与截图共用同一份实现）
#include "MagnifierDraw.h"
#include "CursorDraw.h"
#include "LensSceneTap.h"
#include "MouseFxDraw.h"
#include <codecapi.h>
#include <mfidl.h>
#include <mfapi.h>
#include <mftransform.h>
#include <mfreadwrite.h>
#include <dshow.h>
#include <effects.h>
#include <Wmcodecdsp.h>
#include <setjmp.h>
#include <Mferror.h>
#include <optional>
#include <d2d1_2.h>
#include <d2d1_3.h>
#include <dxgi.h>
#include <wincodec.h>
#include <dxgi1_2.h>
#include <dxgi1_5.h>
#include <d3d11.h>
#include <shlobj.h>
#include <propvarutil.h>
#include <audioclient.h>
#include <avrt.h>
#include <timeapi.h>
#include <mmdeviceapi.h>
#include <chrono>
#pragma comment(lib, "winmm.lib")
#include <audiosessiontypes.h>
#include <atomic>
#include <array>
#include <cmath>
#include <cstring>


namespace VideoMp4{
// —— HDR(scRGB) → SDR sRGB 的统一转换 ——
// 截图与录屏共用同一套口径：scRGB 1.0 = 80 尼特，按当前显示器的 SDR 白点缩放后
// 再做 linear→sRGB。录屏出口固定为 8 位 sRGB，不再保留 10 位浮点通路。
inline float halfToFloat(unsigned short h)
{
    const unsigned int sign = (unsigned int)(h & 0x8000u) << 16;
    unsigned int exp = (h >> 10) & 0x1F;
    unsigned int mant = h & 0x3FF;
    unsigned int bits = 0;
    if (exp == 0) {
        if (mant == 0) bits = sign;
        else {
            exp = 127 - 15 + 1;
            while ((mant & 0x400u) == 0) { mant <<= 1; --exp; }
            mant &= 0x3FFu;
            bits = sign | (exp << 23) | (mant << 13);
        }
    }
    else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    }
    else {
        bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float f = 0.f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

inline unsigned char linearToSrgbByte(float v)
{
    if (!(v > 0.f)) return 0;
    if (v >= 1.f) return 255;
    const float s = (v <= 0.0031308f) ? v * 12.92f : 1.055f * std::pow(v, 1.f / 2.4f) - 0.055f;
    const int n = (int)std::lround(s * 255.f);
    return (unsigned char)(n < 0 ? 0 : (n > 255 ? 255 : n));
}

// 高光滚降：拐点以下按原值输出，SDR 内容（含接近白点的界面）保持原样；
// 超过拐点的部分用双曲曲线压进剩余码值，避免 HDR 高光在 8 位输出里被整片裁成纯白。
// 曲线在拐点处值与斜率都连续（斜率 1），所以过渡不会出现台阶或色带；
// 拐点取 0.9 后，SDR 白落到约 249，余下的 6 个码值留给高光层次；两者都在
// 肉眼不易察觉的范围内。输入已按「SDR 白点归一化」，1.0 即屏幕上的 SDR 白。
inline float softHighlightKnee(float v)
{
    constexpr float knee = 0.9f;
    if (!(v > knee)) return v;
    const float t = (v - knee) / (1.f - knee);
    return knee + (1.f - knee) * (t / (1.f + t));
}

// 当前显示器的"SDR 内容亮度"（尼特）。非高级颜色 / 查询失败按 80 尼特。
inline float querySdrWhiteNits(HMONITOR mon)
{
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return 80.f;

    UINT32 pathCount = 0, modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
        return 80.f;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS)
        return 80.f;

    for (UINT32 i = 0; i < pathCount; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = paths[i].sourceInfo.adapterId;
        src.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) continue;
        if (_wcsicmp(src.viewGdiDeviceName, mi.szDevice) != 0) continue;

        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO color{};
        color.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
        color.header.size = sizeof(color);
        color.header.adapterId = paths[i].targetInfo.adapterId;
        color.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&color.header) != ERROR_SUCCESS || !color.advancedColorEnabled)
            return 80.f;

        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = paths[i].targetInfo.adapterId;
        white.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel > 0)
            return (float)white.SDRWhiteLevel * 80.f / 1000.f;
        return 80.f;
    }
    return 80.f;
}

class AHANDLE
{
private:
    HANDLE hX = INVALID_HANDLE_VALUE;

public:

    AHANDLE()
    {
        hX = INVALID_HANDLE_VALUE;
    }
    ~AHANDLE()
    {
        Close();
    }
    AHANDLE(const AHANDLE& h)
    {
        DuplicateHandle(GetCurrentProcess(), h.hX, GetCurrentProcess(), &hX, 0, 0, DUPLICATE_SAME_ACCESS);
    }
    AHANDLE(AHANDLE&& h)
    {
        hX = h.hX;
        h.hX = INVALID_HANDLE_VALUE;
    }
    AHANDLE(HANDLE hY)
    {
        hX = hY;
    }
    AHANDLE& operator =(const AHANDLE& h)
    {
        Close();
        DuplicateHandle(GetCurrentProcess(), h.hX, GetCurrentProcess(), &hX, 0, 0, DUPLICATE_SAME_ACCESS);
        return *this;
    }
    AHANDLE& operator =(AHANDLE&& h)
    {
        Close();
        hX = h.hX;
        h.hX = INVALID_HANDLE_VALUE;
        return *this;
    }

    void Close()
    {
        if (hX != INVALID_HANDLE_VALUE)
            CloseHandle(hX);
        hX = INVALID_HANDLE_VALUE;
    }

    operator bool() const
    {
        if (hX == INVALID_HANDLE_VALUE)
            return false;
        return true;
    }
    operator HANDLE() const
    {
        return hX;
    }


};
struct REBUFFERLOCK
{
    std::recursive_mutex* mm;
    REBUFFERLOCK(std::recursive_mutex& m)
    {
        mm = &m;
        m.lock();
    }
    ~REBUFFERLOCK()
    {
        mm->unlock();
    }
};
template <typename T = float>
class MIXBUFFER
{
    T* m = 0;
    unsigned int count = 0;
public:

    MIXBUFFER(T* f = 0)
    {
        Set(f);
    }
    void Set(T* f)
    {
        m = f;
    }
    void Reset(unsigned long long samples)
    {
        if (m)
            memset(m, 0, (size_t)(samples * sizeof(T)));
        count = 0;
    }
    void Put(T* data, unsigned long long samples, bool ForceIfEmpty = false, float VOut = 1.0f)
    {
        if (!m)
            return;
        if (!samples)
            return;

        // 空指针或空长度都直接忽略
        if (ForceIfEmpty == false && data)
        {
            bool Silence = true;
            for (unsigned long long ismp = 0; ismp < samples; ismp++)
            {
                if (data[ismp] > 0.001f || data[ismp] < -0.001f)
                {
                    Silence = false;
                    break;
                }
            }
            if (Silence)
                return;
        }
        if (ForceIfEmpty == false && !data)
            return;

        if (data)
        {
            if (count == 0 && VOut >= 0.99f && VOut <= 1.01f)
                memcpy(m, data, (size_t)(samples * sizeof(T)));
            else
            {
                for (unsigned long long s = 0; s < samples; s++)
                {
                    m[s] += data[s] * VOut;
                }
            }
        }
        else
        {
            if (count == 0)
                memset(m, 0, (size_t)(samples * sizeof(T)));
            else
            {
            }
        }
        count++;
    }
    T* Fin(unsigned long long samples)
    {
        if (count <= 1 || !m)
        {
            count = 0;
            return m;
        }

        for (unsigned long long s = 0; s < samples; s++)
            m[s] /= (float)count;
        count = 0;
        return m;
    }

};
struct REBUFFER
{
    std::recursive_mutex m;
    std::vector<char> d;
    AHANDLE Has = CreateEvent(0, TRUE, 0, 0);

    size_t PushX(const char* dd, size_t sz)
    {
        REBUFFERLOCK l(m);
        auto s = d.size();
        d.resize(s + sz);
        if (dd)
            memcpy(d.data() + s, dd, sz);
        else
            memset(d.data() + s, 0, sz);

        SetEvent(Has);
        return s + sz;
    }

    size_t Av()
    {
        REBUFFERLOCK l(m);
        return d.size();
    }

    size_t PopX(char* trg, size_t sz, DWORD wi = 0, bool NR = false)
    {
        if (wi)
            WaitForSingleObject(Has, wi);
        REBUFFERLOCK l(m);
        if (sz >= d.size())
            sz = d.size();
        if (sz == 0)
            return 0;
        if (trg)
            memcpy(trg, d.data(), sz);
        if (NR == false)
            d.erase(d.begin(), d.begin() + sz);
        if (d.size() == 0)
            ResetEvent(Has);
        return sz;
    }


    void Clear()
    {
        REBUFFERLOCK l(m);
        d.clear();
    }
};
class CAPTURE
{
public:
    // 没走桌面复制时给 GDI 用的那套 DC/位图。位图按 32bpp、正高度（自下而上）建，
    // 抓下来的行序与桌面复制一致，后面的缩放/编码链路不用区分来源。
    ~CAPTURE()
    {
        if (gdiMem && gdiOld) SelectObject(gdiMem, gdiOld);
        if (gdiBmp) DeleteObject(gdiBmp);
        if (gdiMem) DeleteDC(gdiMem);
        if (gdiScreen) ReleaseDC(nullptr, gdiScreen);
    }

    bool PrepareGdi(const RECT& deskRect)
    {
        gdiW = (int)(deskRect.right - deskRect.left);
        gdiH = (int)(deskRect.bottom - deskRect.top);
        if (gdiW <= 0 || gdiH <= 0) return false;
        gdiScreen = GetDC(nullptr);
        if (!gdiScreen) return false;
        gdiMem = CreateCompatibleDC(gdiScreen);
        if (!gdiMem) return false;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = gdiW;
        // 正高度 = 自下而上的行序：GDI 位图与 MFVideoFormat_RGB32 的输入口径相同
        bmi.bmiHeader.biHeight = gdiH;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        bmi.bmiHeader.biSizeImage = (DWORD)gdiW * (DWORD)gdiH * 4u;
        gdiBmp = CreateDIBSection(gdiScreen, &bmi, DIB_RGB_COLORS, &gdiBits, nullptr, 0);
        if (!gdiBmp || !gdiBits) return false;
        gdiOld = SelectObject(gdiMem, gdiBmp);
        gdiRect = deskRect;
        gdiMode = true;
        InHDR = DXGI_FORMAT_UNKNOWN;   // GDI 只有 8 位 SDR
        return true;
    }

    // 完全不动的桌面，桌面复制可能一直不返回第一帧（AcquireNextFrame 一直超时）。
    // 用一次 GDI 抓屏做种子，保证录像至少有一帧画面，也避免 MP4 音频一直在等视频交错。
    // 只用于 SDR：HDR 帧是 FP16，GDI 拿到的 BGRA 不能混进同一条色调映射通路。
    bool SeedGdi(const RECT& deskRect)
    {
        const int w = (int)(deskRect.right - deskRect.left);
        const int h = (int)(deskRect.bottom - deskRect.top);
        if (w <= 0 || h <= 0) return false;
        HDC screen = GetDC(nullptr);
        if (!screen) return false;
        HDC mem = CreateCompatibleDC(screen);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = h;   // 正高度 = 自下而上，和 MFVideoFormat_RGB32 一致
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        bmi.bmiHeader.biSizeImage = (DWORD)w * (DWORD)h * 4u;
        void* bits = nullptr;
        HBITMAP bmp = mem ? CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
        bool ok = false;
        if (bmp && bits)
        {
            HGDIOBJ old = SelectObject(mem, bmp);
            if (BitBlt(mem, 0, 0, w, h, screen, deskRect.left, deskRect.top, SRCCOPY | CAPTUREBLT))
            {
                const size_t need = (size_t)w * (size_t)h * 4u;
                if (buf.size() != need) buf.resize(need);
                memcpy(buf.data(), bits, need);
                ok = true;
            }
            SelectObject(mem, old);
        }
        if (bmp) DeleteObject(bmp);
        if (mem) DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        return ok;
    }

    // 抓一帧（deskRect 是桌面坐标）。光标不在这里画：它统一由采集出口的
    // CursorDraw 在镜头之后按 1:1 叠加，SDR/HDR/GIF 三条路只有一份光标的画法。
    bool GrabGdi(const RECT& deskRect)
    {
        if (!gdiScreen || !gdiMem || !gdiBits) return false;
        if (!BitBlt(gdiMem, 0, 0, gdiW, gdiH, gdiScreen, deskRect.left, deskRect.top,
                SRCCOPY | CAPTUREBLT))
            return false;
        const size_t need = (size_t)gdiW * (size_t)gdiH * 4;
        if (buf.size() != need) buf.resize(need);
        memcpy(buf.data(), gdiBits, need);
        return true;
    }

    DXGI_FORMAT InHDR = DXGI_FORMAT_UNKNOWN;
    // 是否退到了"只列 BGRA8、由系统转换"的桌面复制，见 Prepare
    bool SDRForced = false;
    // —— 统一 HDR→SDR：所有帧出口都是 BGRA8(sRGB) ——
    float sdrWhiteNits{ 80.f };
    std::array<unsigned char, 65536> srgbLut{};
    float srgbLutWhite{ 0.f };
    bool srgbLutValid{ false };
    std::vector<BYTE> sdrBuf;
    ULONGLONG lastWhiteRefresh{ 0 };

    void ensureSrgbLut()
    {
        const float white = (sdrWhiteNits > 1.f) ? sdrWhiteNits : 80.f;
        if (srgbLutValid && std::fabs(srgbLutWhite - white) < 0.5f) return;
        const float inv = 80.f / white;
        for (int bits = 0; bits < 65536; ++bits) {
            // scRGB 线性 → 以 SDR 白点为单位 → 高光滚降 → sRGB 编码。
            // 前两步固定，滚降只让超出 SDR 白点的部分让步，SDR 内容仍按原值出图。
            float v = halfToFloat((unsigned short)bits) * inv;
            srgbLut[(size_t)bits] = linearToSrgbByte(softHighlightKnee(v));
        }
        srgbLutWhite = white;
        srgbLutValid = true;
    }

    void refreshSdrWhite()
    {
        lastWhiteRefresh = GetTickCount64();
        const HMONITOR mon = MonitorFromRect(&monRect, MONITOR_DEFAULTTONEAREST);
        const float next = querySdrWhiteNits(mon);
        if (std::fabs(next - sdrWhiteNits) >= 0.5f) {
            sdrWhiteNits = next;
            srgbLutValid = false;
        }
    }

    // FP16(scRGB) → BGRA8(sRGB)。输入 buf 是自下而上的行序，输出保持一致，
    // 直接满足 MFVideoFormat_RGB32 的输入口径。只有 HDR 屏才会拿到 FP16 复制表面，
    // SDR 屏不会进这个函数。
    bool toneMapHdrToBgra(int w, int h)
    {
        if (w <= 0 || h <= 0 || buf.empty()) return false;
        const size_t need = (size_t)w * (size_t)h * 4;
        if (sdrBuf.size() != need) sdrBuf.resize(need);
        ensureSrgbLut();
        if (InHDR != DXGI_FORMAT_R16G16B16A16_FLOAT) return false;
        const unsigned short* src = reinterpret_cast<const unsigned short*>(buf.data());
        if ((size_t)w * h * 4 > buf.size() / 2) return false;
        for (size_t i = 0, n = (size_t)w * h; i < n; ++i) {
            const unsigned short* p = src + i * 4;
            BYTE* d = sdrBuf.data() + i * 4;
            d[0] = srgbLut[p[2]];   // B
            d[1] = srgbLut[p[1]];   // G
            d[2] = srgbLut[p[0]];   // R
            d[3] = 255;
        }
        return true;
    }

    // 光标 / 镜头统一在采集出口按「先镜头、后光标」合成（见 CursorDraw.h、MagnifierDraw.h）。

    // —— GDI 兜底（见 DESKTOPCAPTUREPARAMS::GdiFallback）——
    bool gdiMode = false;
    // 由采集循环每帧更新（1 = 原始大小）
    float CursorZoom = 1.f;
    ULONGLONG zoomClickAt = 0;   // 最近一次按下左/右/中键的时刻
    bool zoomPrevBtn = false;
    bool zoomReady = false;      // 首帧只记录按键状态，避免把"点开始录制"当成单击
    HDC gdiScreen = nullptr;
    HDC gdiMem = nullptr;
    HBITMAP gdiBmp = nullptr;
    HGDIOBJ gdiOld = nullptr;
    void* gdiBits = nullptr;
    int gdiW = 0, gdiH = 0;
    RECT gdiRect{};
    HRESULT CreateDirect3DDevice(IDXGIAdapter1* g)
    {
        HRESULT hr = S_OK;

        // 没有指定适配器时，按「硬件 → WARP → 软件参考驱动」的顺序试
        D3D_DRIVER_TYPE DriverTypes[] =
        {
            D3D_DRIVER_TYPE_HARDWARE,
            D3D_DRIVER_TYPE_WARP,
            D3D_DRIVER_TYPE_REFERENCE,
        };
        UINT NumDriverTypes = ARRAYSIZE(DriverTypes);

        // 桌面复制只要求 D3D11，低版本作为老机器的退路
        D3D_FEATURE_LEVEL FeatureLevels[] =
        {
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0,
            D3D_FEATURE_LEVEL_9_3,
            D3D_FEATURE_LEVEL_9_2,
            D3D_FEATURE_LEVEL_9_1
        };
        UINT NumFeatureLevels = ARRAYSIZE(FeatureLevels);

        D3D_FEATURE_LEVEL FeatureLevel;

        // 指定了适配器时 DriverType 必须传 UNKNOWN，否则 D3D11CreateDevice 直接 E_INVALIDARG，
        // 下面那个循环三种 DriverType 会全军覆没
        if (g)
        {
            hr = D3D11CreateDevice(g, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, FeatureLevels, NumFeatureLevels,
                D3D11_SDK_VERSION, &device, &FeatureLevel, &context);
            if (SUCCEEDED(hr))
                return S_OK;
            g = nullptr; //指定的那块建不起来就退回默认适配器，别整个录制卡死在这
        }

        // 逐个驱动类型尝试，第一个成功的就留着
        for (UINT DriverTypeIndex = 0; DriverTypeIndex < NumDriverTypes; ++DriverTypeIndex)
        {
            hr = D3D11CreateDevice(g, DriverTypes[DriverTypeIndex], nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, FeatureLevels, NumFeatureLevels,
                D3D11_SDK_VERSION, &device, &FeatureLevel, &context);
            if (SUCCEEDED(hr))
                break;
        }
        if (FAILED(hr))
            return hr;

        return S_OK;
    }



    std::vector<BYTE> buf;
    CComPtr<ID3D11Device> device;
    CComPtr<ID3D11DeviceContext> context;
    CComPtr<IDXGIOutputDuplication> lDeskDupl;
    CComPtr<ID3D11Texture2D> lDestImage;
    DXGI_OUTDUPL_DESC lOutputDuplDesc = {};
    // 当前采集目标那块屏在虚拟桌面里的矩形（Prepare 时记下）：换屏跟随要拿它判断"是否换屏"
    RECT monRect{};
    // —— 竖屏 / 翻转屏 ——
    // 桌面复制给的表面是未旋转的：90°/270° 时表面宽高与 ModeDesc（桌面尺寸）互换，
    // 拷贝时按 rotation 把像素转回桌面方向（MS 文档「Rotating the desktop image」，与截图共用
    // ScreenCapture.h 里的同一份映射）。
    DXGI_MODE_ROTATION rawRotation = DXGI_MODE_ROTATION_IDENTITY;   // GetDesc 原值
    DXGI_MODE_ROTATION rotation = DXGI_MODE_ROTATION_IDENTITY;      // 按表面真实尺寸校验后的有效值
    int surfaceW = 0, surfaceH = 0;   // 复制表面真实尺寸（纹理按它建）
    int deskW = 0, deskH = 0;         // 桌面方向下这块屏的宽高（ModeDesc）
    bool IsRotated() const noexcept { return rotation != DXGI_MODE_ROTATION_IDENTITY; }

    // 换屏跟随：在本设备所属适配器下找目标显示器的输出索引。
    // 只有这个范围内可行 —— 挂在别的适配器上的屏，DuplicateOutput 用本设备的纹理接不住
    static bool FindOutputOnDeviceAdapter(ID3D11Device* dev, const RECT& wantMon, UINT& outIndex)
    {
        if (!dev) return false;
        CComPtr<IDXGIDevice> dxgiDev;
        if (FAILED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) || !dxgiDev) return false;
        CComPtr<IDXGIAdapter> ad;
        if (FAILED(dxgiDev->GetParent(__uuidof(IDXGIAdapter), (void**)&ad)) || !ad) return false;
        for (UINT i = 0;; ++i)
        {
            CComPtr<IDXGIOutput> out;
            if (FAILED(ad->EnumOutputs(i, &out)) || !out) break;
            DXGI_OUTPUT_DESC d{};
            if (FAILED(out->GetDesc(&d))) continue;
            if (d.DesktopCoordinates.left == wantMon.left && d.DesktopCoordinates.top == wantMon.top
                && d.DesktopCoordinates.right == wantMon.right && d.DesktopCoordinates.bottom == wantMon.bottom)
            {
                outIndex = i;
                return true;
            }
        }
        return false;
    }

    static void GetAdapters(std::vector<CComPtr<IDXGIAdapter1>>& a)
    {
        CComPtr<IDXGIFactory1> df;
        CreateDXGIFactory1(__uuidof(IDXGIFactory1),(void**)&df);
        a.clear();
        if (!df)
            return;
        int L = 0;
        for (;;)
        {
            CComPtr<IDXGIAdapter1> lDxgiAdapter;
            df->EnumAdapters1(L, &lDxgiAdapter);
            if (!lDxgiAdapter)
                break;
            L++;
            a.push_back(lDxgiAdapter);
        }
        return;
    }

    // 屏幕上的圆形镜头预览：从**整块屏**的复制表面直接取景。
    // 注意和上面按裁剪区拷贝的区别：镜头跟着光标走，光标移到选框外时仍然需要画面；
    // 用整屏表面就不必再回落 GDI 抓屏（GDI 读屏一次十几毫秒，是拖动时抖动的来源）。
    // 只拷贝镜头请求的那一小块，并在这里完成 HDR 色调映射 / 竖屏旋转的坐标换算。
    void publishLensTap(LensScene::Tap* tap, const D3D11_MAPPED_SUBRESOURCE& res, int multi)
    {
        if (!tap) return;
        RECT want{};
        if (!tap->wanted(want)) return;
        RECT r{
            (std::max)(want.left, monRect.left),
            (std::max)(want.top, monRect.top),
            (std::min)(want.right, monRect.right),
            (std::min)(want.bottom, monRect.bottom) };
        if (r.right <= r.left || r.bottom <= r.top) return;
        const int w = (int)(r.right - r.left);
        const int h = (int)(r.bottom - r.top);
        const bool half = InHDR == DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (half) ensureSrgbLut();
        std::vector<BYTE> out((size_t)w * h * 4, 0);
        const BYTE* base = reinterpret_cast<const BYTE*>(res.pData);
        const int left = (int)(r.left - monRect.left);
        const int top = (int)(r.top - monRect.top);
        for (int y = 0; y < h; ++y) {
            BYTE* d = out.data() + (size_t)y * w * 4;
            for (int x = 0; x < w; ++x, d += 4) {
                int sx = left + x, sy = top + y;
                if (IsRotated())
                    ScreenCaptureSurfacePoint(rotation, left + x, top + y, surfaceW, surfaceH, sx, sy);
                if ((unsigned)sx >= (unsigned)surfaceW || (unsigned)sy >= (unsigned)surfaceH) continue;
                const BYTE* s = base + (size_t)sy * res.RowPitch + (size_t)sx * multi;
                if (half) {
                    const unsigned short* p = reinterpret_cast<const unsigned short*>(s);
                    d[0] = srgbLut[p[2]];
                    d[1] = srgbLut[p[1]];
                    d[2] = srgbLut[p[0]];
                }
                else {
                    d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
                }
                d[3] = 255;
            }
        }
        tap->publishTopDown(r, std::move(out));
    }

    bool Get(IDXGIResource* lDesktopResource, RECT* rcx = 0, LensScene::Tap* lensTap = 0)
    {
        // 取到的帧资源只有当它是 2D 纹理时才能拷进本设备的纹理
        CComPtr<ID3D11Texture2D> lAcquiredDesktopImage;
        if (!lDesktopResource)
            return 0;
        auto hr = lDesktopResource->QueryInterface(IID_PPV_ARGS(&lAcquiredDesktopImage));
        if (!lAcquiredDesktopImage)
            return 0;
        lDesktopResource = 0;

        // 首帧校正：驱动实际给的表面尺寸/格式才作数（个别驱动直接给桌面方向的图）。
        // 尺寸对不上 CopyResource 就拷不出画面，所以发现不一致就按真实尺寸重建纹理。
        {
            D3D11_TEXTURE2D_DESC td{};
            lAcquiredDesktopImage->GetDesc(&td);
            if ((int)td.Width != surfaceW || (int)td.Height != surfaceH
                || td.Format != lOutputDuplDesc.ModeDesc.Format)
            {
                if (!CreateTextures((int)td.Width, (int)td.Height, td.Format))
                    return 0;
                lOutputDuplDesc.ModeDesc.Format = td.Format;
                // 表面尺寸变了，旋转关系重算（尺寸已经等于桌面尺寸时 helper 会自动退回不旋转）
                rotation = ScreenCaptureResolveRotation(rawRotation, surfaceW, surfaceH, deskW, deskH);
            }
        }

        // 帧保持干净：光标和镜头统一在采集出口按桌面坐标 CPU 合成，
        // 这样 SDR / HDR / 竖屏 / GDI 兜底只有一套绘制顺序（镜头 → 光标 → 单击层）。
        context->CopyResource(lDestImage, lAcquiredDesktopImage);

        // 从暂存纹理映射到内存，按裁剪区拷成紧凑位图
        D3D11_MAPPED_SUBRESOURCE resource;
        UINT subresource = D3D11CalcSubresource(0, 0, 0);
        hr = context->Map(lDestImage, subresource, D3D11_MAP_READ_WRITE, 0, &resource);
        if (FAILED(hr))
            return 0;

        int multi = 4;
        if (InHDR == DXGI_FORMAT_R16G16B16A16_FLOAT)
            multi = 8; // FP16 每像素 8 字节

        // 屏幕镜头预览取景（整屏，含选框外）：必须在 Unmap 之前从映射表面读
        publishLensTap(lensTap, resource, multi);

        // 输出的是"桌面方向"的裁剪块（宽高与 ModeDesc 一致，与表面宽高无关）
        const int outW = rcx ? (rcx->right - rcx->left) : deskW;
        const int outH = rcx ? (rcx->bottom - rcx->top) : deskH;
        const size_t sz = (size_t)outW * (size_t)outH * (size_t)multi;
        // 直接按目标尺寸 resize：先按整屏再缩到选区的话，capacity 会一直停在整屏大小，
        // 录一小块区域也要占一整屏内存。
        if (buf.size() != sz) buf.resize(sz);

        if (IsRotated())
        {
            // 竖屏 / 翻转屏：表面是未旋转的，逐像素反查表面坐标，仍按自下而上的顺序填 buf
            const BYTE* base = reinterpret_cast<const BYTE*>(resource.pData);
            const int left = rcx ? (int)rcx->left : 0;
            const int top = rcx ? (int)rcx->top : 0;
            for (int y = 0; y < outH; ++y)
            {
                BYTE* drow = buf.data() + (size_t)(outH - 1 - y) * (size_t)outW * multi;
                const int dy = top + y;
                for (int x = 0; x < outW; ++x)
                {
                    int sx = 0, sy = 0;
                    ScreenCaptureSurfacePoint(rotation, left + x, dy, surfaceW, surfaceH, sx, sy);
                    if ((unsigned)sx >= (unsigned)surfaceW || (unsigned)sy >= (unsigned)surfaceH)
                        continue;
                    memcpy(drow + (size_t)x * multi,
                        base + (size_t)sy * resource.RowPitch + (size_t)sx * multi, multi);
                }
            }
        }
        else
        {
            // 未旋转（绝大多数情况）：整行拷贝最省事
            UINT lBmpRowPitch = (UINT)deskW * multi;
            if (rcx)
                lBmpRowPitch = (UINT)outW * multi;
            UINT lRowPitch = std::min<UINT>(lBmpRowPitch, resource.RowPitch);

            BYTE* sptr = reinterpret_cast<BYTE*>(resource.pData);
            BYTE* dptr = buf.data() + sz - lBmpRowPitch;
            if (rcx)
                sptr += rcx->left * multi;
            for (size_t h = 0; h < (size_t)deskH; ++h)
            {
                if (rcx && h < (size_t)rcx->top)
                {
                    sptr += resource.RowPitch;
                    continue;
                }
                if (rcx && h >= (size_t)rcx->bottom)
                    break;
                memcpy_s(dptr, lBmpRowPitch, sptr, lRowPitch);
                sptr += resource.RowPitch;
                dptr -= lBmpRowPitch;
            }
        }
        context->Unmap(lDestImage, subresource);
        return 1;
    }

    bool Prepare(UINT Output = 0)
    {
        // 从已建好的 D3D 设备反查它所属的 DXGI 设备与适配器
        CComPtr<IDXGIDevice> lDxgiDevice;
        lDxgiDevice = device;
        if (!lDxgiDevice)
            return 0;

        HRESULT hr = 0;

        CComPtr<IDXGIAdapter> lDxgiAdapter;
        hr = lDxgiDevice->GetParent(
            __uuidof(IDXGIAdapter),
            reinterpret_cast<void**>(&lDxgiAdapter));

        if (FAILED(hr))
            return 0;

        lDxgiDevice = 0;

        // 按输出索引取要录的那块显示器
        CComPtr<IDXGIOutput> lDxgiOutput;
        hr = lDxgiAdapter->EnumOutputs(Output, &lDxgiOutput);
        if (FAILED(hr))
            return 0;

        lDxgiAdapter = 0;

        DXGI_OUTPUT_DESC lOutputDesc;
        hr = lDxgiOutput->GetDesc(&lOutputDesc);
        monRect = lOutputDesc.DesktopCoordinates;   // 换屏跟随的判据
        // HDR→SDR 的基准：当前这块屏的 Windows「SDR 内容亮度」
        sdrWhiteNits = querySdrWhiteNits(lOutputDesc.Monitor);
        srgbLutValid = false;
        lastWhiteRefresh = GetTickCount64();

        // 创建桌面复制至少需要 Output1
        CComPtr<IDXGIOutput1> lDxgiOutput1;
        lDxgiOutput1 = lDxgiOutput;
        if (!lDxgiOutput1)
            return 0;

        lDxgiOutput = 0;

        // 按桌面原生格式取帧：把 FP16(scRGB) 和 BGRA8 一起交给 DuplicateOutput1，HDR 屏拿到
        // FP16、SDR 屏拿到 BGRA8，两者都命中桌面当前格式，系统不做任何转换。
        // 只列 BGRA8 时系统会替我们把 FP16 转成 8 位，这个换算没有线性→sRGB 编码，
        // 中间调会被压暗，且高光截断位置不受本程序控制 —— 色调映射必须自己做，
        // 所以这里只在驱动不认双格式列表时才退回系统转换。
        // DuplicateOutput1 要求 Win10 1703 以上且进程 per-monitor DPI aware；拿不到就退回旧接口
        CComPtr<IDXGIOutput5> lDxgiOutput5;
        lDxgiOutput5 = lDxgiOutput1;
        SDRForced = false;
        bool nativeFormats = false;
        if (lDxgiOutput5)
        {
            const DXGI_FORMAT want[] = { DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM };
            hr = lDxgiOutput5->DuplicateOutput1(device, 0, 2, want, &lDeskDupl);
            nativeFormats = SUCCEEDED(hr);
            if (!nativeFormats)
            {
                // 个别驱动不认双格式列表：只能退到只列 BGRA8，系统转换画质差但还能录
                const DXGI_FORMAT wantSdr[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
                hr = lDxgiOutput5->DuplicateOutput1(device, 0, 1, wantSdr, &lDeskDupl);
                SDRForced = SUCCEEDED(hr);
            }
        }
        if (!nativeFormats && !SDRForced)
            hr = lDxgiOutput1->DuplicateOutput(
                device,
                &lDeskDupl);

        if (FAILED(hr))
            return 0;

        lDxgiOutput5 = 0;
        lDxgiOutput1 = 0;

        // 建 CPU 可读暂存纹理：帧本身保持干净（不含光标/镜头），合成统一在采集出口做
        lDeskDupl->GetDesc(&lOutputDuplDesc);
        // 只列了 BGRA8 一个，拿到的帧就只可能是它 —— 别听 GetDesc 报的显示模式格式，
        // 那个在 HDR 屏上仍是 FP16，照它建纹理会让下面的 CopyResource 拿不到画面
        if (SDRForced)
            lOutputDuplDesc.ModeDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;

        // 竖屏 / 翻转屏：复制给的表面是**未旋转**的，90°/270° 时宽高与 ModeDesc（桌面尺寸）互换
        //（MS 文档「Rotating the desktop image」）。纹理按表面尺寸建，拷贝时再转回桌面方向（见 Get）。
        deskW = (int)lOutputDuplDesc.ModeDesc.Width;
        deskH = (int)lOutputDuplDesc.ModeDesc.Height;
        rawRotation = lOutputDuplDesc.Rotation;
        const bool quarterRaw = rawRotation == DXGI_MODE_ROTATION_ROTATE90
            || rawRotation == DXGI_MODE_ROTATION_ROTATE270;
        const int surfW = quarterRaw ? deskH : deskW;
        const int surfH = quarterRaw ? deskW : deskH;
        rotation = ScreenCaptureResolveRotation(rawRotation, surfW, surfH, deskW, deskH);
        return CreateTextures(surfW, surfH, lOutputDuplDesc.ModeDesc.Format) ? 1 : 0;
    }

    // 只需一张 CPU 可读暂存位：光标/镜头统一在采集出口按 CPU 合成，
    // 不再需要 GDI 兼容纹理来 DrawIconEx。
    bool CreateTextures(int w, int h, DXGI_FORMAT fmt)
    {
        if (!device || w <= 0 || h <= 0)
            return false;

        InHDR = (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) ? fmt : DXGI_FORMAT_UNKNOWN;

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = (UINT)w;
        desc.Height = (UINT)h;
        desc.Format = fmt;
        desc.ArraySize = 1;
        desc.BindFlags = 0;
        desc.MiscFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.SampleDesc.Count = 1;
        desc.SampleDesc.Quality = 0;
        desc.MipLevels = 1;
        lDestImage = 0;
        if (FAILED(device->CreateTexture2D(&desc, NULL, &lDestImage)))
            return false;

        surfaceW = w;
        surfaceH = h;
        return true;
    }

};

// 录制期间把系统定时器精度提到 1ms：采集节拍靠 QPC + Sleep/超时等待，
// 默认 ~15.6ms 的粒度会让 30/60fps 的槽位忽早忽晚（视频抖动的来源之一）。
struct TimerResolutionGuard
{
    TimerResolutionGuard() { timeBeginPeriod(1); }
    ~TimerResolutionGuard() { timeEndPeriod(1); }
};

// 一个要录的音频端点：id 取自 IMMDevice::GetId，loopback=true 表示「系统声音」
// （播放端点 + AUDCLNT_STREAMFLAGS_LOOPBACK），false 表示麦克风。
struct AUDIOSOURCE
{
    std::wstring id;
    bool loopback = false;
};
struct DESKTOPCAPTUREPARAMS
{
    bool HasVideo = 1;
    bool HasAudio = 1;
    std::vector<AUDIOSOURCE> AudioFrom;
    GUID VIDEO_ENCODING_FORMAT = MFVideoFormat_H264;
    GUID AUDIO_ENCODING_FORMAT = MFAudioFormat_MP3;
    std::wstring f;
    void* cb = 0;
    std::function<HRESULT(const BYTE* d, size_t sz,void* cb)> Streamer;
    std::function<HRESULT(DXGI_FORMAT dxgi,int wi,int he,const BYTE* d, size_t sz,void* cb)> Framer;
    std::function<void(IMFAttributes* a)> PrepareAttributes;
    int fps = 25;
    int NumThreads = 0;
    int Qu = -1;
    int vbrm = 0;
    int vbrq = 0;
    // 恒定 QP（0 = 不干预，交给码控）。MinQP / MaxQP 取同一个值即为 CQP。
    // x264 使用 CRF，NVENC 使用 constqp，AMF 使用 cqp，通过固定量化参数控制画质。
    // 质量模式由编码器自行分配比特率，拖动窗口时大量块需要重画，编码器会降低比特数，
    // 旧内容的残差无法编码，留在参考帧中形成残影。
    int QP = 0;
    int BR = 4000;
    // 输出分辨率上限（高度像素；0 = 按选区原生分辨率直出）。超过时按比例缩到该高度
    int MaxOutHeight = 0;
    int NCH = 2;
    int SR = 44100;
    int ABR = 192;
    bool Cursor = true;
    // 单击放大光标：采集侧把真实光标按该倍率绘制（1 = 原始大小）。
    // 采集线程自己轮询按键并驱动 320ms 的放大动画，不依赖 UI 的钩子/定时器。
    std::atomic<float> CursorZoom{ 1.f };
    std::atomic<bool> CursorZoomOn{ false };
    // 放大动画期间由覆盖层接管光标绘制：采集侧暂时不画光标，避免视频里出现两个光标
    std::atomic<bool> CursorHidden{ false };
    // 「鼠标轨迹效果 → 局部放大」：采集侧在画面里画圆形放大镜（覆盖层那个镜头被排除在录制外）
    std::atomic<bool> LocalMagnifierOn{ false };
    std::atomic<int> LocalMagnifierSize{ 150 };
    std::atomic<float> LocalMagnifierZoom{ 1.5f };
    // 屏幕上圆形镜头的取景源：采集线程每帧把"干净帧"里镜头需要的一小块交给预览，
    // 预览因此不用再 BitBlt 屏幕，也就不会把镜头自己读进取景源（见 LensSceneTap.h）。
    std::shared_ptr<LensScene::Tap> lensTap;
    // 单击层在桌面捕获之外，最终帧里由采集线程后合成，避免被局部放大二次采样
    std::mutex clickOverlayMutex;
    MagnifierDraw::ClickOverlayFrame clickOverlay;
    // 高亮提醒 / 线条跟随也在排除捕获的层里画，采集线程按同一时间戳在镜头之后重画
    std::mutex mouseFxMutex;
    MouseFxDraw::Frame mouseFx;
    // 是否允许 SinkWriter 使用硬件 MFT（编码器）。关掉即只走软件编码
    bool HwTransforms = true;
    // SinkWriter 建好视频链路后，从实际编码 MFT 的硬件 URL 属性判定。
    // 不能拿“枚举到了硬件编码器”当“SinkWriter 已经用了硬件编码器”：硬件不可用时
    // SinkWriter 会回退微软软编，只有看最终插入链路的 MFT 才能正确配置线程数。
    // 采集线程写入、UI 线程在点保存时读取：必须原子，用于预估收尾耗时与提示时机。
    std::atomic<bool> UsingHwEncoder{ false };
    RECT rx = { 0,0,0,0 };
    // 录制中选区被挪动：UI 线程报告「期望的裁剪区左上角（桌面坐标）」，采集线程据此平移裁剪框；
    // 落到别的显示器上就换采集目标（同适配器内无缝切，换不过去保持原屏）。
    // 坐标打包进一个原子值（高 32 位 x / 低 32 位 y），免得读到半新半旧的一对坐标。
    std::atomic<bool> followOn{ false };
    std::atomic<long long> wantOrigin{ 0 };
    // 换屏失败记录：采集线程判定某块屏换不过去时写入它的左上角（桌面坐标）。
    // UI 侧据此把该屏从"可跨屏"中排除 —— 混合显卡下适配器报告了某块屏、实际复制不起来是常见情况，
    // 排除后选区不会再移过去又被回退。
    std::atomic<bool> hasBlocked{ false };
    std::atomic<long long> switchBlocked{ 0 };
    HWND hWnd = 0;
    IDXGIAdapter1* ad = 0;
    UINT nOutput = 0;
    // —— 桌面复制不可用时的 GDI 兜底 ——
    // 混合显卡（独显跑本程序、画面由核显输出）、虚拟显示器（远程桌面 / 云桌面 / 投屏）、
    // 部分老驱动上，IDXGIOutput1::DuplicateOutput 会直接失败（DXGI_ERROR_UNSUPPORTED）。
    // 那不是设置问题，改「省电」也未必有用 —— 这条路仍能录，只是走 BitBlt，没有 HDR。
    bool GdiFallback = false;
    // GDI 兜底用的裁剪区（**桌面坐标**，不是显示器局部坐标）
    RECT rxDesk = { 0,0,0,0 };
    // 上一次采集是不是 HDR（FP16）那条路：编码器失败时据此退回 GDI（8 位 SDR）再试一次
    bool LastCapturedHdr = false;

    unsigned long long StartMS = 0; // 0, none
    unsigned long long EndMS = 0; // 0, none
    // UI 线程写、采集线程读：停止信号必须是原子量，不能依赖后续 stop() 中的 join 作为同步保障。
    std::atomic<bool> MustEnd{ false };
    // 用户主动取消（✕ / Esc / 退出）：这段录制本来就要丢弃，收尾阶段再失败也不必弹框
    std::atomic<bool> UserAbort{ false };
    // UI 线程写、采集线程读：必须是原子量，否则暂停/恢复在采集循环里可能读不到最新值。
    std::atomic<bool> Pause{ false };

    // 真正 WriteSample 成功的视频帧数。一帧都没写就不是有效视频，函数末尾据此报错 ——
    // 循环里所有失败都是 break，跟"用户点停止"走同一个出口，光看返回值分不出这两种情况
    unsigned long long framesWritten = 0;
    // 采集线程的最终结果。Finalize 失败时即使 framesWritten > 0，文件仍不完整；
    // stop() 据此不返回该文件。
    bool Failed = false;
};
struct VectorStreamX2 : public IMFByteStream
{
    ULONG r = 1;
    std::vector<char> d;
    size_t p = 0;

    // IUnknown
    virtual HRESULT STDMETHODCALLTYPE QueryInterface(
        /* [in] */ REFIID riid,
        /* [iid_is][out] */ _COM_Outptr_ void __RPC_FAR* __RPC_FAR* ppvObject)
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFByteStream))
        {
            *ppvObject = (IStream*)this;
            r++;
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    virtual ULONG STDMETHODCALLTYPE AddRef(void)
    {
        return ++r;
    }

    virtual ULONG STDMETHODCALLTYPE Release(void)
    {
        return --r;
    }

    HRESULT __stdcall  BeginRead(
        BYTE* pb,
        ULONG            cb,
        IMFAsyncCallback* pCallback,
        IUnknown* punkState
    )
    {
        ULONG pcb = 0;
        Read(pb, cb, &pcb);
        NextCB = pcb;
        CComPtr<IMFAsyncResult> ar;
        MFCreateAsyncResult(0, pCallback, punkState, &ar);
        pCallback->Invoke(ar);
        return S_OK;
    }

    ULONG NextCB = 0;
    HRESULT __stdcall   BeginWrite(
        const BYTE* pb,
        ULONG            cb,
        IMFAsyncCallback* pCallback,
        IUnknown* punkState
    )
    {
        ULONG pcb = 0;
        Write(pb, cb, &pcb);
        NextCB = pcb;
        CComPtr<IMFAsyncResult> ar;
        MFCreateAsyncResult(0, pCallback, punkState, &ar);
        pCallback->Invoke(ar);
        return S_OK;
    }

    HRESULT __stdcall   Close(

    )
    {
        return S_OK;
    }

    HRESULT __stdcall  EndRead(
        IMFAsyncResult*,
        ULONG* pcbRead
    )
    {
        if (!pcbRead)
            return E_POINTER;
        *pcbRead = NextCB;
        return S_OK;
    }

    HRESULT __stdcall EndWrite(
        IMFAsyncResult* ,
        ULONG* pcbWritten
    )
    {
        if (!pcbWritten)
            return E_POINTER;
        *pcbWritten = NextCB;
        return S_OK;
    }

    HRESULT __stdcall  Flush()
    {
        return S_OK;
    }

    HRESULT __stdcall   GetCapabilities(
        DWORD* pdwCapabilities
    )
    {
        if (!pdwCapabilities)
            return E_POINTER;
        *pdwCapabilities = MFBYTESTREAM_IS_READABLE | MFBYTESTREAM_IS_WRITABLE | MFBYTESTREAM_IS_SEEKABLE;
        return S_OK;
    }

    HRESULT __stdcall  GetCurrentPosition(
        QWORD* pqwPosition
    )
    {
        if (!pqwPosition)
            return E_POINTER;
        *pqwPosition = p;
        return S_OK;
    }

    HRESULT __stdcall  GetLength(
        QWORD* q
    )
    {
        if (!q)
            return E_POINTER;
        *q = d.size();
        return S_OK;
    }

    HRESULT __stdcall  IsEndOfStream(
        BOOL* q
    )
    {
        if (!q)
            return E_POINTER;
        *q = FALSE;
        if (p == d.size())
            *q = TRUE;
        return S_OK;
    }

    HRESULT __stdcall  Read(
        BYTE* pv,
        ULONG cb,
        ULONG* pcbRead
    )
    {
        auto av = d.size() - p;
        if (cb < av)
            av = cb;
        memcpy(pv, d.data() + p, av);
        p += av;
        if (pcbRead)
            *pcbRead = (ULONG)av;
        if (av < cb)
            return S_FALSE;
        return S_OK;
    }

    std::function<HRESULT(const BYTE*, size_t,void* cb)> func;
    void* cbx = 0;
    HRESULT __stdcall  Write(
        const BYTE* pv,
        ULONG      cb,
        ULONG* pcbWritten
    )
    {
        if (d.size() < (p + cb))
        {
            auto exc = (p + cb) - d.size();
            d.resize(d.size() + exc);
        }
        memcpy(d.data() + p, pv, cb);

        if (func)
        {
          auto hr = func(pv, cb,cbx);
          if (FAILED(hr))
              return hr;
        }


        p += cb;
        if (pcbWritten)
            *pcbWritten = cb;
        return S_OK;
    }

    HRESULT __stdcall  SetLength(
        QWORD qwLength
    )

    {
        d.resize(qwLength);
        if (p >= qwLength)
            p = qwLength;
        return S_OK;
    }
    
    HRESULT __stdcall  SetCurrentPosition(
        QWORD q
    )
    {
        if (q > d.size())
            return E_FAIL;
        p = q;
        return S_OK;

    }


    HRESULT __stdcall Seek(
        MFBYTESTREAM_SEEK_ORIGIN dwOrigin,
        LONGLONG                 llSeekOffset,
        DWORD                    ,
        QWORD* pqwCurrentPosition
    )
    {
        LARGE_INTEGER lo = { 0 };
        if (dwOrigin == msoBegin)
        {
            p = llSeekOffset;
        }
        if (dwOrigin == msoCurrent)
        {
            p += llSeekOffset;
        }
        if (p >= d.size())
            p = d.size();
        if (pqwCurrentPosition)
            *pqwCurrentPosition = p;

        return S_OK;
    }


};

// 录谁：默认播放端点走 loopback（系统声音），默认录音端点走麦克风。
// 只记端点 id 与用途，具体格式由采集端统一成 16bit/dp.SR，再由音频引擎转换。
inline void setAudio(DESKTOPCAPTUREPARAMS* dp, bool useSpeaker, bool useMic)
{
    if (!useMic && !useSpeaker) return;
    dp->AudioFrom.clear();
    ComPtr<IMMDeviceEnumerator> deviceEnumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_INPROC_SERVER, __uuidof(IMMDeviceEnumerator), (LPVOID*)&deviceEnumerator)) || !deviceEnumerator)
        return;
    const std::pair<EDataFlow, bool> want[] = { { eCapture, false }, { eRender, true } };
    for (auto& [flow, loopback] : want)
    {
        if (loopback ? !useSpeaker : !useMic) continue;
        ComPtr<IMMDevice> dev = nullptr;
        if (FAILED(deviceEnumerator->GetDefaultAudioEndpoint(flow, eConsole, &dev)) || !dev) continue;
        LPWSTR id = nullptr;
        if (FAILED(dev->GetId(&id)) || !id) continue;
        dp->AudioFrom.push_back({ id, loopback });
        CoTaskMemFree(id);
    }
}

// 桌面复制帧的 BGRA 面积平均缩放。源/目标都是紧凑排列（stride = w*4），行序一致，
// 所以这里只按"行索引比例"映射，不做翻转。仅在需要缩小时使用（画质档位）。
inline void scaleBGRABox(const BYTE* src, int sw, int sh, BYTE* dst, int dw, int dh)
{
    for (int j = 0; j < dh; ++j) {
        int sy0 = (int)((long long)j * sh / dh);
        int sy1 = (int)(((long long)(j + 1) * sh + dh - 1) / dh);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        if (sy1 > sh) sy1 = sh;
        BYTE* drow = dst + (size_t)j * dw * 4;
        for (int i = 0; i < dw; ++i) {
            int sx0 = (int)((long long)i * sw / dw);
            int sx1 = (int)(((long long)(i + 1) * sw + dw - 1) / dw);
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sx1 > sw) sx1 = sw;
            unsigned int b = 0, g = 0, r = 0, a = 0, n = 0;
            for (int y = sy0; y < sy1; ++y) {
                const BYTE* srow = src + ((size_t)y * sw + sx0) * 4;
                for (int x = sx0; x < sx1; ++x) {
                    b += srow[0]; g += srow[1]; r += srow[2]; a += srow[3];
                    srow += 4; ++n;
                }
            }
            drow[i * 4 + 0] = (BYTE)(b / n);
            drow[i * 4 + 1] = (BYTE)(g / n);
            drow[i * 4 + 2] = (BYTE)(r / n);
            drow[i * 4 + 3] = (BYTE)(a / n);
        }
    }
}

// 从 SinkWriter 实际插入的视频变换链路里找编码器 MFT。微软文档要求硬件 MFT
// 在自身属性存储上提供 MFT_ENUM_HARDWARE_URL_Attribute，因此它比“枚举到过某个
// 硬件 MFT”或靠 ICodecAPI 猜类型可靠；软硬编的参数必须按这个结果分流。
inline bool SinkWriterUsesHardwareEncoder(IMFSinkWriter* writer, DWORD streamIndex)
{
    if (!writer) return false;
    IMFSinkWriterEx* ex = nullptr;
    if (FAILED(writer->QueryInterface(__uuidof(IMFSinkWriterEx), (void**)&ex)) || !ex)
        return false;

    bool hardware = false;
    for (DWORD i = 0;; ++i)
    {
        GUID category{};
        IMFTransform* transform = nullptr;
        if (FAILED(ex->GetTransformForStream(streamIndex, i, &category, &transform)) || !transform)
            break;
        if (category == MFT_CATEGORY_VIDEO_ENCODER)
        {
            IMFAttributes* attrs = nullptr;
            if (SUCCEEDED(transform->GetAttributes(&attrs)) && attrs)
            {
                UINT32 chars = 0;
                if (SUCCEEDED(attrs->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute, &chars))
                    && chars > 0)
                    hardware = true;
                attrs->Release();
            }
        }
        transform->Release();
        if (hardware) break;
    }
    ex->Release();
    return hardware;
}

inline int DesktopCapture(DESKTOPCAPTUREPARAMS& dp)
{
    HRESULT hr = S_OK;
    // 每次尝试都从零计帧：换适配器 / 换编码器 / 换 GDI 兜底时重来一遍，
    // 上一次尝试写进去的帧数不能带到这一次（否则"一帧没写成"的判断会失灵）
    dp.framesWritten = 0;
    dp.UsingHwEncoder = false;
    struct AUDIOIN
    {
    private:
        BYTE* pData = 0;
        UINT32 framesAvailable = 0;
        DWORD  flags = 0;

    public:
        CComPtr<IAudioClient> ac;
        CComPtr<IAudioClient> ac2;
        CComPtr<IAudioCaptureClient> cap;
        CComPtr<IAudioRenderClient> ren;
        // 采集格式由初始化时统一指定（16bit / dp.NCH / dp.SR），各设备差异由音频引擎转换，
        // 所以这里只有一种样本格式，混音端不必再按位深/声道分叉。
        WAVEFORMATEX wfx = {};

        std::vector<float> tempf;
        std::vector<std::shared_ptr<REBUFFER>> buffer;
        HANDLE hEv = 0;
        // 最近一个 WASAPI 包结束位置的 QPC（100ns）。主循环用它给音频块定 PTS，
        // 而不是用“当前墙钟”。0 表示这个包没有可用的设备时间戳。
        std::atomic<UINT64> lastQpc{ 0 };



        // 由采集线程与音频线程共享。使用原子类型避免停止标志的数据竞争，
        // 并确保循环每次迭代重新读取。
        std::atomic<bool> Capturing{ true };
        std::atomic<bool> CapturingFin1{ false };
        std::atomic<bool> CapturingFin2{ false };
        std::shared_ptr<REBUFFER> AudioDataX;
        std::vector<char> PopBuffer;

        ~AUDIOIN()
        {
            // 线程通过 shared_ptr 持有本对象，可能晚于 ains 释放，因此句柄由对象析构时关闭。
            // 若由 AINRELEASE 超时关闭，仍在 WaitForSingleObject 的线程会使用无效句柄。
            if (hEv)
            {
                CloseHandle(hEv);
                hEv = 0;
            }
        }

        size_t AvFrames()
        {
            auto avs = AudioDataX->Av();
            avs /= wfx.nChannels;
            avs /= (wfx.wBitsPerSample / 8);
            return avs;
        }

        void PlaySilence(REFERENCE_TIME rt)
        {
            // rt 是 100ns 单位，先折成毫秒再乘采样率，得到这一帧时长对应的采样数
            rt /= 10000;
            auto ns = (wfx.nSamplesPerSec * rt);
            ns /= 1000;
            while (Capturing.load(std::memory_order_relaxed))
            {
                if (!ren)
                    break;

                Sleep((DWORD)(rt / 2));

                if (!Capturing.load(std::memory_order_relaxed))
                    break;

                // 先问渲染缓冲还空着多少，只补空位，避免一次塞满导致累计延迟
                UINT32 numFramesPadding = 0;
                auto hr = ac2->GetCurrentPadding(&numFramesPadding);
                if (FAILED(hr))
                    break;


                auto numFramesAvailable = ns - numFramesPadding;
                if (!numFramesAvailable)
                    continue;

                BYTE* db = 0;
                hr = ren->GetBuffer((UINT32)numFramesAvailable, &db);
                if (FAILED(hr))
                    break;
                auto bs = numFramesAvailable * wfx.nChannels * wfx.wBitsPerSample / 8;
                memset(db, 0,(size_t) bs);
                ren->ReleaseBuffer((UINT32)numFramesAvailable, 0); //AUDCLNT_BUFFERFLAGS_SILENT
            }
            CapturingFin2.store(true, std::memory_order_relaxed);
        }

        void ThreadLoopCapture()
        {
            UINT64 up, uq;
#ifdef _WIN32
            // 把音频采集线程交给 MMCSS 的 Audio 类别，
            // 4K 编码把 CPU 吃满时，系统仍会优先调度音频线程，避免长时间录制时掉样。
            DWORD mmTaskIndex = 0;
            HANDLE mmTask = AvSetMmThreadCharacteristicsW(L"Audio", &mmTaskIndex);
#endif
            while (Capturing.load(std::memory_order_relaxed))
            {
                if (hEv)
                    WaitForSingleObject(hEv, INFINITE);

                if (!Capturing.load(std::memory_order_relaxed))
                    break;
                auto hr = cap->GetBuffer(&pData, &framesAvailable, &flags, &up, &uq);
                if (FAILED(hr))
                    break;
                if (framesAvailable == 0)
                    continue;

                auto ThisAudioBytes = framesAvailable * wfx.nChannels * wfx.wBitsPerSample/8 ;

                if (uq != 0 && !(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)
                    && wfx.nSamplesPerSec != 0)
                {
                    const UINT64 endQpc = uq +
                        (UINT64)framesAvailable * 10000000ull / wfx.nSamplesPerSec;
                    lastQpc.store(endQpc, std::memory_order_relaxed);
                }
                else
                {
                    lastQpc.store(0, std::memory_order_relaxed);
                }

                AudioDataX->PushX((const char*)pData, ThisAudioBytes);
                cap->ReleaseBuffer(framesAvailable);
            }
#ifdef _WIN32
            if (mmTask)
                AvRevertMmThreadCharacteristics(mmTask);
#endif
            CapturingFin1.store(true, std::memory_order_relaxed);
        }
    };
    // ---------------------- 
    std::vector<std::shared_ptr<AUDIOIN>> ains;

    class AINRELEASE
    {
        std::vector<std::shared_ptr<AUDIOIN>>* ains = 0;
    public:
        AINRELEASE(std::vector<std::shared_ptr<AUDIOIN>>& x)
        {
            ains = &x;
        }
        ~AINRELEASE()
        {
            if (!ains)
                return;
            for (auto& a : *ains)
            {
                a->Capturing.store(false, std::memory_order_relaxed);
                if (a->hEv)
                    SetEvent(a->hEv);
                // 等待音频线程退出。即使超时也不关闭句柄或销毁对象：
                // 线程创建时捕获了 shared_ptr，由最后一个引用负责释放，避免 use-after-free。
                for (int i = 0; i < 20; i++)
                {
                    if (a->CapturingFin1.load(std::memory_order_relaxed)
                        && a->CapturingFin2.load(std::memory_order_relaxed))
                        break;
                    Sleep(100);
                }
            }
        }

    };
    AINRELEASE arx(ains);

    // 音频流缓冲长度 = 一帧视频的时长（100ns 单位）：SR 在原来的换算里会被约掉
    const REFERENCE_TIME rt = 10000000 / dp.fps;

    if (dp.hWnd)
    {
        GetWindowRect(dp.hWnd, &dp.rx);
        if (dp.rx.left < 0 || dp.rx.right < 0)
            dp.rx = {};
    }

    CComPtr<IMMDeviceEnumerator> deviceEnumerator = 0;
    if(dp.HasAudio)
        hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_INPROC_SERVER, __uuidof(IMMDeviceEnumerator), (LPVOID*)&deviceEnumerator);

    CAPTURE cap;
    int wi = 0, he = 0;
    if (dp.HasVideo)
    {
        dp.LastCapturedHdr = false;
        if (dp.GdiFallback)
        {
            // 桌面复制在所有候选适配器上都拿不到 → 换 GDI 抓屏，画质/帧率略降但能录
            if (!cap.PrepareGdi(dp.rxDesk))
                return -2;
            wi = cap.gdiW;
            he = cap.gdiH;
        }
        else
        {
            if (FAILED(cap.CreateDirect3DDevice(dp.ad)))
                return -1;
            if (!cap.Prepare(dp.nOutput))
                return -2;
            // HDR 帧在采集出口统一色调映射成 BGRA8，编码器不再强制 HEVC
            dp.LastCapturedHdr = cap.InHDR != DXGI_FORMAT_UNKNOWN;
            wi = cap.lOutputDuplDesc.ModeDesc.Width;
            he = cap.lOutputDuplDesc.ModeDesc.Height;
            if (dp.rx.right && dp.rx.bottom)
            {
                wi = dp.rx.right - dp.rx.left;
                he = dp.rx.bottom - dp.rx.top;
            }
        }
    }

    // —— 录制中「选区跨屏」跟随 ——
    // UI 报的是期望的裁剪区左上角（桌面坐标）；这里记下它与本帧实际裁剪原点的差，之后每次跟随
    // 都按同一口径平移（避免跟随开始那一下画面整体跳几像素）。尺寸一律沿用开录时定下的裁剪
    // 尺寸 —— 编码器的帧尺寸不可变，所以跟随只平移、不缩放。
    long followBiasX = 0, followBiasY = 0;
    long followCropW = 0, followCropH = 0;
    long lastWantX = LONG_MIN, lastWantY = 0;
    if (dp.HasVideo)
    {
        if (cap.gdiMode)
        {
            // GDI 直接抓桌面坐标的裁剪区，没有「显示器局部坐标」这一层
            followCropW = cap.gdiW;
            followCropH = cap.gdiH;
            cap.gdiRect = dp.rxDesk;
        }
        else
        {
            followCropW = dp.rx.right - dp.rx.left;
            followCropH = dp.rx.bottom - dp.rx.top;
            if (dp.followOn.load(std::memory_order_relaxed))
            {
                const long long packed = dp.wantOrigin.load(std::memory_order_relaxed);
                lastWantX = (long)(int)(packed >> 32);
                lastWantY = (long)(int)(packed & 0xFFFFFFFFll);
                followBiasX = (dp.rx.left + cap.monRect.left) - lastWantX;
                followBiasY = (dp.rx.top + cap.monRect.top) - lastWantY;
            }
        }
    }

    // 「视频质量」输出分辨率上限：只缩不放，宽对齐 4、高对齐 2（与选区对齐要求一致）。
    // 出口已经是 BGRA8，HDR/SDR 都能走同一套缩放。
    int encW = wi, encH = he;
    if (dp.HasVideo && dp.MaxOutHeight > 0 && he > dp.MaxOutHeight)
    {
        const double f = (double)dp.MaxOutHeight / (double)he;
        encW = std::max(4, (int)(wi * f + 0.5) & ~3);
        encH = std::max(2, (int)(he * f + 0.5) & ~1);
        if (encW > wi) encW = wi;
        if (encH > he) encH = he;
    }
    CComPtr<IMFAttributes> attrs;
    MFCreateAttributes(&attrs, 0);
    attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, dp.HwTransforms ? 1u : 0u);
    // SinkWriter 默认会按「实时速率」节流 WriteSample，音频/视频时间轴一旦有偏差，
    // 写线程就会被它阻塞。我们已经有 64 包有界队列做背压，不需要它再节流一次；
    // 关掉后 WriteSample 只受编码器本身速度约束，队列容量由上面的有界队列控制。
    attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, 1u);

    VectorStreamX2 bs;
    bs.func = dp.Streamer;
    CComPtr<IMFSinkWriter> pSinkWriter;
    if (dp.f.empty())
    {
        if (dp.Framer)
        {
            hr = S_OK;
        }
        else
        {
            if (dp.HasVideo)
                attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
            else
                attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MP3);
            if (dp.PrepareAttributes)
                dp.PrepareAttributes(attrs);
            hr = MFCreateSinkWriterFromURL(NULL, &bs, attrs, &pSinkWriter);
        }
    }
    else
        hr = MFCreateSinkWriterFromURL(dp.f.c_str(), NULL, attrs, &pSinkWriter);
    if (FAILED(hr)) return -3;


    CComPtr<IMFMediaType> pMediaTypeOutVideo;
    DWORD OutVideoStreamIndex = 0;
    CComPtr<IMFMediaType> pMediaTypeVideoIn;
    if (dp.HasVideo && !dp.Framer)
    {
        hr = MFCreateMediaType(&pMediaTypeOutVideo);
        if (FAILED(hr)) return -4;

        pMediaTypeOutVideo->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);

        pMediaTypeOutVideo->SetGUID(MF_MT_SUBTYPE, dp.VIDEO_ENCODING_FORMAT);

        pMediaTypeOutVideo->SetUINT32(MF_MT_AVG_BITRATE, dp.BR * 1000);
        MFSetAttributeSize(pMediaTypeOutVideo, MF_MT_FRAME_SIZE, encW, encH);
        MFSetAttributeRatio(pMediaTypeOutVideo, MF_MT_FRAME_RATE, dp.fps, 1);
        MFSetAttributeRatio(pMediaTypeOutVideo, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        pMediaTypeOutVideo->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

        // 色彩口径显式声明。输入是 RGB32（全范围），RGB→YUV 由 SinkWriter 的 Color Converter 做；
        // 不声明 MF_MT_YUV_MATRIX 时它默认按 BT.601 转，而高清编码器写 VUI 通常按 BT.709 ——
        // 两边对不上，颜色会偏（饱和度、肤色最明显）。这里按分辨率选，与播放器的通行约定一致。
        const UINT32 yuvMatrix = (encH >= 720) ? MFVideoTransferMatrix_BT709
                                              : MFVideoTransferMatrix_BT601;
        pMediaTypeOutVideo->SetUINT32(MF_MT_YUV_MATRIX, yuvMatrix);
        if (encH >= 720) {
            pMediaTypeOutVideo->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
            pMediaTypeOutVideo->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        }


        if (dp.VIDEO_ENCODING_FORMAT == MFVideoFormat_H265 || dp.VIDEO_ENCODING_FORMAT == MFVideoFormat_HEVC || dp.VIDEO_ENCODING_FORMAT == MFVideoFormat_HEVC_ES)
            pMediaTypeOutVideo->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_Normal);

        if (dp.VIDEO_ENCODING_FORMAT == MFVideoFormat_VP80 || dp.VIDEO_ENCODING_FORMAT == MFVideoFormat_VP90)
            pMediaTypeOutVideo->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_Normal);

        hr = pSinkWriter->AddStream(pMediaTypeOutVideo, &OutVideoStreamIndex);
        if (FAILED(hr)) return -5;
    }

    // Audio：采集格式统一成 16bit / dp.NCH / dp.SR，设备本来的采样率、位深、声道数
    // 全交给 AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 在音频引擎里转换 —— 96k、24bit、
    // 单声道设备都不用再各自适配，混音端也就只剩一种样本格式。
    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = (WORD)dp.NCH;
    wfx.nSamplesPerSec = dp.SR;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = wfx.nChannels * wfx.wBitsPerSample / 8;
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

    std::vector<HANDLE> AudioEvents;
    if (deviceEnumerator && dp.HasAudio)
    {
        for (auto& src : dp.AudioFrom)
        {
            std::shared_ptr<AUDIOIN> ain = std::make_shared<AUDIOIN>();
            ain->AudioDataX = std::make_shared<REBUFFER>();

            CComPtr<IMMDevice> d;
            deviceEnumerator->GetDevice(src.id.c_str(), &d);
            if (!d)
                continue;

            // 麦克风和 loopback 都走事件回调，采集线程阻塞等事件，不空转占满一核。
            // （loopback 同样支持 AUDCLNT_STREAMFLAGS_EVENTCALLBACK + SetEventHandle。）
            DWORD flg = AUDCLNT_STREAMFLAGS_NOPERSIST | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
                | AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
            if (src.loopback)
                flg |= AUDCLNT_STREAMFLAGS_LOOPBACK;

            hr = d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (LPVOID*)&ain->ac);
            if (!ain->ac)
                continue;

            hr = ain->ac->Initialize(AUDCLNT_SHAREMODE_SHARED, flg, rt, 0, &wfx, 0);
            if (FAILED(hr))
                continue;

            hr = ain->ac->GetService(__uuidof(IAudioCaptureClient), (void**)&ain->cap);
            if (!ain->cap)
                continue;

            ain->hEv = CreateEvent(0, 0, 0, 0);
            if (!ain->hEv)
                continue;
            hr = ain->ac->SetEventHandle(ain->hEv);
            if (FAILED(hr))
                continue;

            if (src.loopback)
            {
                // 播放端点：另开一路持续写静音，系统没在放声音时 loopback 也照样有数据可抓
                hr = d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (LPVOID*)&ain->ac2);
                if (!ain->ac2)
                    continue;
                hr = ain->ac2->Initialize(AUDCLNT_SHAREMODE_SHARED,
                    AUDCLNT_STREAMFLAGS_NOPERSIST | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, rt, 0, &wfx, 0);
                if (FAILED(hr))
                    continue;
                hr = ain->ac2->GetService(__uuidof(IAudioRenderClient), (void**)&ain->ren);
                if (!ain->ren)
                    continue;
            }

            hr = ain->ac->Start();
            if (FAILED(hr))
                continue;

            ain->wfx = wfx;
            if (ain->ren)
            {
                hr = ain->ac2->Start();
                if (FAILED(hr))
                    continue;
            }
            // 仅在端点初始化成功后登记事件。若提前登记，初始化失败的端点不会置位事件，
            // 采集循环会在 WaitForMultipleObjects 中永久阻塞。
            AudioEvents.push_back(ain->AudioDataX->Has);
            ains.push_back(ain);
            if (ain->ren)
                std::thread([ain, rt]() { ain->PlaySilence(rt); }).detach();
            else
                ain->CapturingFin2.store(true, std::memory_order_relaxed);
            std::thread([ain]() { ain->ThreadLoopCapture(); }).detach();
        }
    }

    if (ains.empty())
        dp.HasAudio = 0;

    CComPtr<IMFMediaType> pMediaTypeOutAudio;
    DWORD OutAudioStreamIndex = 0;



    if (dp.HasAudio)
    {
        hr = MFCreateMediaType(&pMediaTypeOutAudio);
        if (FAILED(hr)) return -6;

        hr = pMediaTypeOutAudio->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        if (FAILED(hr)) return -7;


        // mp3（不指定编码器时的默认输出）
        if (dp.AUDIO_ENCODING_FORMAT == MFAudioFormat_MP3)
        {
            pMediaTypeOutAudio->SetGUID(MF_MT_SUBTYPE, dp.AUDIO_ENCODING_FORMAT);
            pMediaTypeOutAudio->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, dp.NCH);
            pMediaTypeOutAudio->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, dp.SR);
            pMediaTypeOutAudio->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, dp.ABR*1000 / 8);
        }

        // aac
        if (dp.AUDIO_ENCODING_FORMAT == MFAudioFormat_AAC || dp.AUDIO_ENCODING_FORMAT == MFAudioFormat_FLAC)
        {
            pMediaTypeOutAudio->SetGUID(MF_MT_SUBTYPE, dp.AUDIO_ENCODING_FORMAT);
            pMediaTypeOutAudio->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, dp.NCH);
            pMediaTypeOutAudio->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            pMediaTypeOutAudio->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, dp.SR);
            pMediaTypeOutAudio->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, dp.ABR*1000 / 8);
        }

        hr = pSinkWriter->AddStream(pMediaTypeOutAudio, &OutAudioStreamIndex);
        if (FAILED(hr)) return -8;
    }



    hr = MFCreateMediaType(&pMediaTypeVideoIn);
    if (FAILED(hr)) 
        return -9;
    pMediaTypeVideoIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);

    MFSetAttributeSize(pMediaTypeVideoIn, MF_MT_FRAME_SIZE, encW, encH);
    MFSetAttributeRatio(pMediaTypeVideoIn, MF_MT_FRAME_RATE, dp.fps, 1);
    MFSetAttributeRatio(pMediaTypeVideoIn, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    // 部分硬件编码器的 SetInputMediaType 会因为输入类型缺这个属性而拒绝（MF_E_INVALIDMEDIATYPE），
    // 之后悄悄退回软件编码。补上，避免莫名其妙地掉到软编。
    pMediaTypeVideoIn->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);




    // 输入固定为 RGB32（BGRA8 全范围）：色调映射已在采集出口完成，
    // RGB→YUV 与范围收缩交给 SinkWriter 自带的颜色转换。
    pMediaTypeVideoIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    if (dp.HasVideo && !dp.Framer)
    {
        hr = pSinkWriter->SetInputMediaType(OutVideoStreamIndex, pMediaTypeVideoIn, NULL);
        if (FAILED(hr)) return -10;

        // SinkWriter 允许硬编失败时回退软件编码，只有看实际链路才知道软/硬编。
        // 配置参数前先确认，避免把硬件档位和线程策略套到微软软编上。
        dp.UsingHwEncoder = SinkWriterUsesHardwareEncoder(pSinkWriter, OutVideoStreamIndex);

        CComPtr<ICodecAPI> ca;
        hr = pSinkWriter->GetServiceForStream(OutVideoStreamIndex, GUID_NULL, __uuidof(ICodecAPI), (void**)&ca);
        if (ca)
        {
            // 根据已确认的编码器类型配置参数，不通过 ICodecAPI 探测反推硬件编码或软件编码。
            // 软件编码（微软 H.264 MFT）采用实时优先：Qu=0（QualityVsSpeed 最快档）。
            // 软件 worker 线程数由用户设置（0=不限制，由 MFT 自动选择）；硬件编码不套此设置。
            int thr2 = dp.NumThreads;
            int qu = dp.Qu;
            if (!dp.UsingHwEncoder)
            {
                qu = 0;
            }
            else {
                thr2 = 0;
            }
            if (thr2)
            {
                VARIANT v = {};
                v.vt = VT_UI4;
                v.ulVal = thr2;
                ca->SetValue(&CODECAPI_AVEncNumWorkerThreads, &v);
            }
            if (qu >= 0 && qu <= 100)
            {
                VARIANT v = {};
                v.vt = VT_UI4;
                v.ulVal = qu;
                ca->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v);
            }
            RunLog::info(wfmt(L"record: encoder hwReq=%d hw=%d qu=%d threads=%d qp=%d fps=%d w=%d h=%d",
                dp.HwTransforms ? 1 : 0, dp.UsingHwEncoder ? 1 : 0,
                qu, thr2, dp.QP, dp.fps, encW, encH));

            if (dp.vbrm > 0)
            {
                VARIANT v = {};
                v.vt = VT_UI4;
                if (dp.vbrm == 1)
                    v.ulVal = eAVEncCommonRateControlMode_UnconstrainedVBR;
                if (dp.vbrm == 2)
                    v.ulVal = eAVEncCommonRateControlMode_Quality;
                if (dp.vbrm == 3)
                    v.ulVal = eAVEncCommonRateControlMode_CBR;
                ca->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
                if (dp.vbrm == 2)
                {
                    VARIANT v7 = {};
                    v7.vt = VT_UI4;
                    v7.ulVal = dp.vbrq;
                    ca->SetValue(&CODECAPI_AVEncCommonQuality, &v7);
                }

                // 码率上限只当保险丝：恒定 QP 下码率随画面浮动，这里兜住异常场景
                // （整屏闪烁、大段渐变），避免个别帧把文件拉爆。
                // 质量模式（vbrm==2）下 MeanBitRate 会把码率钉死，所以只给峰值不设平均；
                // UnconstrainedVBR 才用 mean 收敛平均码率，峰值给 4 倍余量。
                VARIANT vmax = {};
                vmax.vt = VT_UI4;
                const ULONGLONG peakMul = (dp.vbrm == 2) ? 8000ull : 4000ull;
                vmax.ulVal = (ULONG)std::min<ULONGLONG>(
                    (ULONGLONG)dp.BR * peakMul, 120000000ull);
                ca->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &vmax);

                if (dp.vbrm != 2)
                {
                    VARIANT vmean = {};
                    vmean.vt = VT_UI4;
                    vmean.ulVal = (ULONG)std::min<ULONGLONG>(
                        (ULONGLONG)dp.BR * 1000ull, 120000000ull);
                    ca->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &vmean);
                }
            }

            // 「编码质量」档使用恒定 QP：MinQP 与 MaxQP 取同一个值即为 CQP，量化步长固定，
            // 拖动窗口时每个块都必须编码残差，旧位置的内容不会留在参考帧中形成残影。
            // 不同编码器使用固定量化参数控制画质：x264 使用 CRF，NVENC 使用 constqp，
            // AMF 使用 cqp(qp_i/qp_p)。
            if (dp.QP > 0)
            {
                VARIANT vqp = {};
                vqp.vt = VT_UI4;
                vqp.ulVal = (ULONG)dp.QP;
                const HRESULT minHr = ca->SetValue(&CODECAPI_AVEncVideoMinQP, &vqp);
                const HRESULT maxHr = ca->SetValue(&CODECAPI_AVEncVideoMaxQP, &vqp);
                // QP 上下限不是所有 MFT 都认（微软软编就不认，硬件编码器通常认）。
                if (FAILED(minHr) || FAILED(maxHr))
                {
                    // 硬件编码器（AMD AMF / NVENC）：质量模式本身按画面给比特，保持现状即可。
                    // 微软软编（Microsoft H.264 Encoder MFT）：质量模式会把「擦掉旧内容」的残差
                    // 省掉，拖动窗口时留下一片残影 —— 换成按码率给足的 UnconstrainedVBR，
                    // 平均码率 3 倍余量、VBV 缓冲 1 秒，峰值沿用上面的 8 倍保险丝。
                    if (!dp.UsingHwEncoder)
                    {
                        VARIANT vrc = {};
                        vrc.vt = VT_UI4;
                        vrc.ulVal = eAVEncCommonRateControlMode_UnconstrainedVBR;
                        ca->SetValue(&CODECAPI_AVEncCommonRateControlMode, &vrc);

                        const ULONGLONG brBits =
                            (ULONGLONG)dp.BR * 1000ull;
                        VARIANT vmean = {};
                        vmean.vt = VT_UI4;
                        vmean.ulVal = (ULONG)std::min<ULONGLONG>(
                            brBits * 3ull, 120000000ull);
                        ca->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &vmean);

                        VARIANT vbuf = {};
                        vbuf.vt = VT_UI4;
                        vbuf.ulVal = (ULONG)std::min<ULONGLONG>(
                            brBits * 3ull, 120000000ull);
                        ca->SetValue(&CODECAPI_AVEncCommonBufferSize, &vbuf);
                    }
                }
            }
        }
    }

    CComPtr<IMFMediaType> pMediaTypeAudioIn;
    if (dp.HasAudio)
    {
        hr = MFCreateMediaType(&pMediaTypeAudioIn);
        if (FAILED(hr)) return -11;

        pMediaTypeAudioIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        pMediaTypeAudioIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        pMediaTypeAudioIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, dp.NCH);
        pMediaTypeAudioIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, dp.SR);
        pMediaTypeAudioIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        int BA = (int)((16 / 8) * dp.NCH);
        pMediaTypeAudioIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, BA);
        pMediaTypeAudioIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, (UINT32)(dp.SR * BA));

        hr = pSinkWriter->SetInputMediaType(OutAudioStreamIndex, pMediaTypeAudioIn, NULL);
        if (FAILED(hr)) return -12;
    }


    // 出口统一 BGRA8：无论 HDR 还是 SDR，编码器输入都是 4 字节/像素
    const int multi = 4;

    if (!dp.Framer)
    {
        if (pSinkWriter)
            hr = pSinkWriter->BeginWriting();
        if (FAILED(hr)) return -13;
    }

    const LONG cbWidth = multi * encW;
    DWORD VideoBufferSize = cbWidth * encH;
    // 编码器输入缓冲池：采集线程拿一帧，writer 线程写完后归还。
    // 池空时采集线程等待，形成有界背压，不会无限堆 4K 帧。
    VideoFramePool videoPool;
    if (dp.HasVideo && !dp.Framer)
    {
        if (!videoPool.Init(VideoBufferSize, 3))
            return -16;
    }
    MediaWriter mediaWriter;
    if (!dp.Framer && pSinkWriter)
    {
        // 传「录制已停止」而不是「用户放弃」：点完成/保存也要立刻打断写队列等待。
        // 只认 UserAbort 时，正常保存会永远等在满队列上，收尾线程再 join 采集线程，
        // 保存回调就永远回不到 UI（issue #314）。
        if (!mediaWriter.Start(pSinkWriter, OutVideoStreamIndex, OutAudioStreamIndex, &videoPool,
                &dp.MustEnd))
            return -17;
    }
    // Framer 路径不走 SinkWriter，仍需要一个临时 BGRA 缓冲。
    CComPtr<IMFMediaBuffer> pVideoBuffer = NULL;

    // 会话时间轴：视频采集、音频包、暂停恢复都走同一个 QPC 时钟。
    RecorderClock clock;
    clock.Start();
    struct AudioBlock
    {
        std::vector<char> data;
        UINT64 endQpc = 0;   // 0 = 没有设备时间戳，写 sample 时用当前会话时钟
        unsigned long long dur = 0;
    };
    std::vector<AudioBlock> audioBlocks;
    int64_t mediaOriginPts = -1;   // 第一帧视频的会话 PTS，音频/视频都从这里开始算 0
    unsigned long long rtA = 0;
    unsigned long long rtV = 0;
    std::chrono::system_clock::time_point last_frame_time_point;
    bool isFirstFrame = true;

    // 视频固定槽位：时间轴按 1/fps 前进，采集也按同一节拍取样。
    // 旧实现每轮循环都写一帧（超时写重复帧）、PTS 每帧 +1/fps，
    // 循环速度（音频开着时约 50~100 次/秒）远高于目标帧率，视频就被压成快进。
    const int64_t frameDur100ns = 10000000ll / (dp.fps > 0 ? (int64_t)dp.fps : 25ll);
    int64_t nextTickPts = -1;      // 下一个视频槽位的会话 PTS（100ns）；-1 = 还没对齐
    TimerResolutionGuard timerGuard;

    std::vector<std::vector<float>> v(dp.NCH);
    std::vector<MIXBUFFER<float>> mixv(dp.NCH);
    CursorDraw::Tracker cursorTracker;   // 形状不变时不重复解析光标位图
    // 暂停期间不采帧；恢复后重新对齐节拍，不能把暂停时长算进视频时间轴。
    bool wasPaused = false;
    bool resumeFrame = false;
    // 停用音频端点：置停止位并唤醒音频线程，后续只编码视频
    auto stopAudio = [&]() {
        for (auto& a : ains)
        {
            a->Capturing.store(false, std::memory_order_relaxed);
            if (a->hEv) SetEvent(a->hEv);
        }
    };
    ULONGLONG captureStartMs = GetTickCount64();
    ULONGLONG lastCaptureStatsMs = captureStartMs;
    unsigned long long captureLoops = 0;
    // 补静音时按累计时长换算采样数的余数（单位：1e-7 个采样），
    // 避免每帧取整让音频时间轴慢慢跑偏。
    unsigned long long silenceAccum = 0;
    for (;;)
    {
        if (dp.MustEnd)
            break;
        ++captureLoops;

        // 暂停状态在本轮开头取一次。暂停期间循环仍会排空音频队列（样本不写），
        // 恢复后重新对齐节拍，避免把暂停那段墙钟时间算进视频时间线。
        const bool paused = dp.Pause.load(std::memory_order_relaxed);
        if (paused)
        {
            if (!clock.IsPaused())
                clock.Pause();
            wasPaused = true;
        }
        else
        {
            if (clock.IsPaused())
                clock.Resume();
            if (wasPaused)
            {
                wasPaused = false;
                resumeFrame = true;
                nextTickPts = -1;   // 恢复后从当前时刻重新起拍
                last_frame_time_point = std::chrono::system_clock::now();
            }
        }

        // Windows 的「SDR 内容亮度」可能在录制中被调整；定期刷新，避免整段录屏沿用旧白点。
        if (cap.InHDR != DXGI_FORMAT_UNKNOWN
            && GetTickCount64() - cap.lastWhiteRefresh > 2000)
            cap.refreshSdrWhite();

        // 还没到下一个视频槽位：本轮只等音频/睡到节拍，不取帧。
        // 这样采集速度严格等于设定帧率，PTS 也就不会被循环速度带快。
        DWORD tickWaitMs = 0;
        if (paused)
        {
            // 暂停时只排空音频，不取帧；给一个短等待，避免空转把 CPU 吃满。
            tickWaitMs = 20;
        }
        else if (dp.HasVideo && !dp.Framer)
        {
            const int64_t nowPts = clock.NowPts();
            if (nowPts >= 0)
            {
                if (nextTickPts < 0)
                    nextTickPts = nowPts;   // 第一帧立即取，不额外等
                if (nowPts < nextTickPts)
                {
                    const int64_t remain = nextTickPts - nowPts;
                    tickWaitMs = (DWORD)(std::min<int64_t>(remain / 10000 + 1, 15));
                }
            }
        }

        unsigned long long ThisDurV = 0;
        UINT64 audioEndQpc = 0;
        audioBlocks.clear();

        // 没到视频槽位时只按剩余时间睡到下一拍，不再等音频数据事件。
        // 音频事件是「缓冲区非空」的保持型事件，而排空要等这一拍真正写视频时
        // 才做；在两者之间等它只会发现它一直置位并立刻返回，把主循环变成每帧
        // 几百万次的空转（issue #314 的单核 100%）。音频线程仍独立收集数据，
        // 到拍后一次性排空即可，排队时长不超过一帧。
        if (tickWaitMs > 0)
        {
            Sleep(tickWaitMs);
        }
        else if (!dp.HasVideo && dp.HasAudio && !AudioEvents.empty())
        {
            // 没有视频节拍可等时（纯音频路径）用音频事件控制节奏，带 5ms 超时
            // 保证停止信号仍能及时检查；数据统一在 drainAudio 中排空。
            const DWORD wr = WaitForMultipleObjects((DWORD)AudioEvents.size(),
                AudioEvents.data(), FALSE, 5);
            if (wr == WAIT_FAILED)
            {
                // 事件句柄失效才是真的没救，停掉音频端点，视频继续。
                stopAudio();
                dp.HasAudio = 0;
            }
        }

        // 把音频队列排空到 audioBlocks（只混音，不写盘）。
        auto drainAudio = [&]()
        {
            if (!dp.HasAudio)
                return;
            size_t totalAvailable = 0;
            for (auto& ain : ains)
            {
                auto frm = ain->AvFrames();
                if (frm < totalAvailable || totalAvailable == 0)
                    totalAvailable = frm;
            }

            // 这一轮音频的“总结束时刻”取所有音源里最早的包尾 QPC。
            // 用包自带的设备时间戳，而不是主循环此刻的墙钟；编码器卡顿时
            // 音频 PTS 不会被写盘时间拖走。
            if (totalAvailable > 0)
            {
                for (auto& ain : ains)
                {
                    const UINT64 q = ain->lastQpc.load(std::memory_order_relaxed);
                    if (q != 0 && (audioEndQpc == 0 || q < audioEndQpc))
                        audioEndQpc = q;
                }
            }

            // 按真实采样数写一个音频包：有多少写多少，不补零、不按固定块取整。
            // 包时长就是 take / 采样率，音频时间轴与采集到的样本严格一致。
            // （过去把每轮零头补满 10ms 块，24fps 下一帧 41.7ms 会被写成 50ms，
            // 音频每帧多跑 8.3ms，越录越超前。）
            const size_t take = totalAvailable;
            if (take > 0)
            {
                std::vector<char> blockData(take * (size_t)dp.NCH * 2, 0);

                // Pop 出来按声道拆成 float；样本统一是 16bit，混音端不再分位深
                int TotalBuffers = 0;
                for (auto& ain : ains)
                {
                    const size_t ThisAudioBytes = take * dp.NCH * sizeof(short);

                    ain->PopBuffer.resize(ThisAudioBytes);
                    ain->AudioDataX->PopX(ain->PopBuffer.data(), ThisAudioBytes);

                    const short* s = (const short*)ain->PopBuffer.data();
                    ain->buffer.resize(dp.NCH);
                    for (int ch = 0; ch < dp.NCH; ch++)
                    {
                        auto& aa = ain->buffer[ch];
                        if (!aa)
                            aa = std::make_shared<REBUFFER>();
                        ain->tempf.resize(take);
                        for (size_t j = 0; j < take; j++)
                            ain->tempf[j] = s[j * dp.NCH + ch] / 32768.0f;

                        aa->PushX((const char*)ain->tempf.data(), take * sizeof(float));
                        TotalBuffers++;
                    }
                }

                for (int i = 0; i < dp.NCH; i++)
                    v[i].resize(take);

                if (TotalBuffers == dp.NCH)
                {
                    // 只有一路音源（最常见：系统声音），按声道直接拷贝
                    int ib = 0;
                    for (auto& ain : ains)
                    {
                        for (auto& b : ain->buffer)
                        {
                            if (!take)
                                continue;
                            b->PopX((char*)v[ib].data(), take * sizeof(float));
                            ib++;
                        }
                    }
                }
                else
                {
                    // 麦克风 + 系统声音：各路都摊到每个声道上再合回去
                    for (int ich = 0; ich < dp.NCH; ich++)
                    {
                        mixv[ich].Set(v[ich].data());
                        mixv[ich].Reset(take);
                    }

                    for (auto& ain : ains)
                    {
                        if (take == 0)
                            continue;
                        for (auto& b : ain->buffer)
                        {
                            if (!take)
                                continue;
                            b->PopX((char*)ain->tempf.data(), take * sizeof(float));
                            for (int ich = 0; ich < dp.NCH; ich++)
                                mixv[ich].Put(ain->tempf.data(), take);
                        }
                    }
                    for (int ich = 0; ich < dp.NCH; ich++)
                        mixv[ich].Fin(take);
                }

                // 混音结果是 ±1 的 float，这里转回 16bit 样本。
                short* ad = (short*)blockData.data();
                for (size_t i = 0; i < take; i++)
                {
                    for (int nch = 0; nch < dp.NCH; nch++)
                    {
                        float V = v[nch][i];
                        short S = (short)(V * 32768.0f);
                        ad[i * dp.NCH + nch] = S;
                    }
                }

                AudioBlock block;
                block.data = std::move(blockData);
                block.dur = (unsigned long long)take * 10000000ull
                    / (unsigned long long)dp.SR;
                block.endQpc = audioEndQpc;
                audioBlocks.push_back(std::move(block));
            }
        };

        if (paused)
        {
            // 暂停期间音频不写，但继续排空，避免音频缓冲一直涨。
            drainAudio();
            audioBlocks.clear();
            continue;
        }

        // 本轮是否到了视频槽位。到点就推进槽位；没到点直接下一轮（音频留在缓冲里）。
        bool tickDue = true;
        int64_t tickPts = -1;
        if (dp.HasVideo && !dp.Framer && nextTickPts >= 0)
        {
            const int64_t nowPts = clock.NowPts();
            if (nowPts >= 0 && nowPts < nextTickPts)
                tickDue = false;
        }
        if (tickDue && dp.HasVideo && !dp.Framer)
        {
            tickPts = nextTickPts;
            nextTickPts += frameDur100ns;
            const int64_t nowPts = clock.NowPts();
            if (nowPts >= 0 && nextTickPts + frameDur100ns < nowPts)
                nextTickPts = nowPts;   // 采集/编码落后超过一个槽位：丢掉积压槽位，重新对齐
            ThisDurV = (unsigned long long)frameDur100ns;
        }

        if (!tickDue)
            continue;

        // 到槽位才排空音频：视频 sample 先入队，音频随后，MP4 交错不会等视频。
        drainAudio();

        BYTE* pData = NULL;
        // 音频落盘（静音补齐 + 这一拍排空的样本）；必须在视频 sample 入队之后调用。
        auto flushAudio = [&]() -> bool
        {
            // 还没有任何一帧画面时不要把音频先写进 sink：
            // MP4 交错器等不到视频样本就会把 WriteSample 堵住。
            if (cap.buf.empty())
            {
                audioBlocks.clear();
                return true;
            }
            // 这一拍完全没有音频样本时，只补和这拍视频时长等长的静音。
            // 按「时长 × 采样率」直接得到采样数，不再先算 10ms 块数：
            // 旧公式少除了每块帧数，一帧会补出约 18 秒静音（issue #314）。
            if (dp.HasAudio && ThisDurV > 0 && dp.SR > 0 && dp.NCH > 0)
            {
                if (audioBlocks.empty())
                {
                    // 一帧 41.67ms 对应的小数采样先累计，攒满一个采样再写，
                    // 长时间静音也不会因为每帧四舍五入而偏快/偏慢。
                    silenceAccum += ThisDurV * (unsigned long long)dp.SR;
                    const size_t samples = (size_t)(silenceAccum / 10000000ull);
                    silenceAccum %= 10000000ull;
                    if (samples > 0)
                    {
                        AudioBlock silence;
                        silence.data.assign(samples * (size_t)dp.NCH * 2, 0);
                        silence.endQpc = 0;
                        silence.dur = (unsigned long long)samples * 10000000ull
                            / (unsigned long long)dp.SR;
                        audioBlocks.push_back(std::move(silence));
                    }
                }
                else
                    silenceAccum = 0;
            }

            for (auto& block : audioBlocks)
            {
                CComPtr<IMFMediaBuffer> pAudioBuffer = NULL;
                hr = MFCreateMemoryBuffer((DWORD)block.data.size(), &pAudioBuffer);
                if (FAILED(hr))
                    return false;

                hr = pAudioBuffer->Lock(&pData, NULL, NULL);
                if (FAILED(hr))
                    return false;

                memcpy(pData, block.data.data(), block.data.size());

                hr = pAudioBuffer->Unlock();
                if (FAILED(hr))
                    return false;

                hr = pAudioBuffer->SetCurrentLength((DWORD)block.data.size());
                if (FAILED(hr))
                    return false;

                CComPtr<IMFSample> pAudioSample = NULL;
                hr = MFCreateSample(&pAudioSample);
                if (FAILED(hr))
                    return false;

                hr = pAudioSample->AddBuffer(pAudioBuffer);
                if (FAILED(hr))
                    return false;

                // 音频 PTS 用会话时钟：优先包尾 QPC，没有时间戳再用当前时间。
                // 起点 = 块尾 - 本块时长；多块连续写时用 rtA 保证单调。
                int64_t audioEndPts = block.endQpc
                    ? clock.ToPts100ns((int64_t)block.endQpc)
                    : clock.NowPts();
                if (audioEndPts < 0)
                    audioEndPts = mediaOriginPts >= 0
                        ? mediaOriginPts + (int64_t)rtV
                        : 0;
                if (mediaOriginPts < 0)
                    mediaOriginPts = audioEndPts;

                int64_t audioRel = audioEndPts - mediaOriginPts - (int64_t)block.dur;
                if (audioRel < 0)
                    audioRel = 0;
                if ((unsigned long long)audioRel > rtA)
                    rtA = (unsigned long long)audioRel;

                hr = pAudioSample->SetSampleTime(rtA);
                if (FAILED(hr))
                    return false;

                hr = pAudioSample->SetSampleDuration(block.dur);
                if (FAILED(hr))
                    return false;

                if (!mediaWriter.WriteAudio(pAudioSample, block.data.size()))
                    return false;

                rtA += block.dur;
            }
            audioBlocks.clear();
            return true;
        };

        // 「光标放大 / 光标波纹组合」：采集线程自己按帧轮询按键并驱动放大动画。
        // 不依赖 UI 的全局钩子或定时器 —— 那些在权限/远程桌面/多实例环境下不一定可用。
        cap.CursorZoom = 1.f;
        if (dp.CursorZoomOn.load(std::memory_order_relaxed)) {
            const bool down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0
                || (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0
                || (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
            if (!cap.zoomReady) {
                cap.zoomPrevBtn = down;
                cap.zoomReady = true;
            }
            else {
                if (down && !cap.zoomPrevBtn) cap.zoomClickAt = GetTickCount64();
                cap.zoomPrevBtn = down;
                const ULONGLONG age = GetTickCount64() - cap.zoomClickAt;
                if (age < 320) {
                    const float k = (float)age / 320.f;
                    cap.CursorZoom = 1.f + 0.8f * std::sin(k * 3.14159265f);
                }
            }
        }
        // UI 侧如果也在驱动（钩子/轮询任一可用），取两者较大的倍率：
        // 采集侧轮询可能刚好错过很短的点击，UI 侧可以作为兜底。
        {
            const float uiZoom = dp.CursorZoom.load(std::memory_order_relaxed);
            if (uiZoom > cap.CursorZoom) cap.CursorZoom = uiZoom;
        }

        CComPtr<IDXGIResource> lDesktopResource;
        DXGI_OUTDUPL_FRAME_INFO lFrameInfo;

        // 取下一帧；超时说明桌面这一拍没有新画面。旧实现会拿上一帧再写一遍，
        // 时间轴按循环速度前进，拖动窗口就会在成片里“一瞬间过去”。
        HRESULT hrf = S_FALSE;
        bool gotFrame = false;
        // 视频池没有空槽时直接跳过这一帧采集，不阻塞主循环；音频继续走，
        // writer 端也会丢旧视频保最新帧。这样编码慢时不会把采集/音频一起拖死。
        bool videoWritten = false;
        if (dp.HasVideo && (dp.Framer || videoPool.HasFree()))
        {
            if (cap.gdiMode)
            {
                // GDI 兜底：跟随只平移抓取原点（帧尺寸不可变），抓帧本身没有任何 COM 调用
                if (dp.followOn.load(std::memory_order_relaxed))
                {
                    const long long packed = dp.wantOrigin.load(std::memory_order_relaxed);
                    const long wx = (long)(int)(packed >> 32);
                    const long wy = (long)(int)(packed & 0xFFFFFFFFll);
                    if (wx != lastWantX || wy != lastWantY)
                    {
                        lastWantX = wx;
                        lastWantY = wy;
                        const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
                        const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
                        const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
                        const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
                        long l = wx, t = wy;
                        if (l < vx) l = vx;
                        if (t < vy) t = vy;
                        if (vw >= followCropW && l > vx + vw - followCropW) l = vx + vw - followCropW;
                        if (vh >= followCropH && t > vy + vh - followCropH) t = vy + vh - followCropH;
                        cap.gdiRect = { l, t, l + followCropW, t + followCropH };
                    }
                }
                if (!cap.GrabGdi(cap.gdiRect))
                    break;
                gotFrame = true;
            }
            else
            {
                // 换屏跟随：选区移到别的显示器时切换采集目标继续录制（只平移，帧尺寸不变）。
                // 位置必须在 AcquireNextFrame **之前** —— 换屏会释放并重建复制对象，此刻不能持有上一帧，
                // 否则随后的 ReleaseFrame 会作用到新对象上，帧数据也可能取自另一块屏。
                // 目标屏挂在别的适配器上时无法切换 → 保持当前屏，不做部分跟随。
                if (dp.followOn.load(std::memory_order_relaxed))
                {
                    const long long packed = dp.wantOrigin.load(std::memory_order_relaxed);
                    const long wx = (long)(int)(packed >> 32);
                    const long wy = (long)(int)(packed & 0xFFFFFFFFll);
                    if (wx != lastWantX || wy != lastWantY)
                    {
                        lastWantX = wx;
                        lastWantY = wy;
                        const long dx = wx + followBiasX;   // 期望的裁剪原点（虚拟桌面坐标）
                        const long dy = wy + followBiasY;
                        POINT mid{ (LONG)(dx + followCropW / 2), (LONG)(dy + followCropH / 2) };
                        HMONITOR hm = MonitorFromPoint(mid, MONITOR_DEFAULTTONEAREST);
                        MONITORINFO mi{ sizeof(MONITORINFO) };
                        if (hm && GetMonitorInfoW(hm, &mi))
                        {
                            // 采集帧尺寸不可变：目标屏装不下裁剪框就**不换**（换过去必然裁到屏外）。
                            // 选区那侧同一条取舍（CutMask::clampToSingleMonitor）—— 两边行为一致。
                            const bool fits = followCropW <= (mi.rcMonitor.right - mi.rcMonitor.left)
                                && followCropH <= (mi.rcMonitor.bottom - mi.rcMonitor.top);
                            if (fits && !EqualRect(&mi.rcMonitor, &cap.monRect))
                            {
                                UINT idx = 0;
                                if (CAPTURE::FindOutputOnDeviceAdapter(cap.device, mi.rcMonitor, idx)
                                    && cap.Prepare(idx))
                                {
                                    cap.monRect = mi.rcMonitor;
                                    dp.nOutput = idx;   // ACCESS_LOST 后的重建沿用该索引
                                }
                                else
                                {
                                    // 切换失败：记录该显示器，UI 侧随后会禁止选区再移向这里
                                    dp.switchBlocked.store(
                                        ((long long)(int)mi.rcMonitor.left << 32)
                                        | (long long)(unsigned int)(int)mi.rcMonitor.top,
                                        std::memory_order_relaxed);
                                    dp.hasBlocked.store(true, std::memory_order_relaxed);
                                }
                            }
                            if (EqualRect(&mi.rcMonitor, &cap.monRect))
                            {
                                // 换算成当前屏的局部裁剪框并夹进复制纹理（尺寸仍是开录时定下的）
                                long l = dx - cap.monRect.left;
                                long t = dy - cap.monRect.top;
                                const long maxL = (long)cap.lOutputDuplDesc.ModeDesc.Width - followCropW;
                                const long maxT = (long)cap.lOutputDuplDesc.ModeDesc.Height - followCropH;
                                if (l < 0) l = 0; else if (l > maxL) l = maxL > 0 ? maxL : 0;
                                if (t < 0) t = 0; else if (t > maxT) t = maxT > 0 ? maxT : 0;
                                dp.rx = { l, t, l + followCropW, t + followCropH };
                            }
                        }
                    }
                }

                hr = cap.lDeskDupl->AcquireNextFrame(
                    0,
                    &lFrameInfo,
                    &lDesktopResource);
                if (hr == DXGI_ERROR_WAIT_TIMEOUT)
                    hr = S_OK;
                if (hr == DXGI_ERROR_ACCESS_LOST)
                {
                    cap.lDeskDupl = 0;
                    bool C = false;
                    for (int i = 0; i < 10; i++)
                    {
                        if (cap.Prepare(dp.nOutput))
                        {
                            C = true;
                            break;
                        }
                        Sleep(250);
                    }
                    if (!C)
                        break;
                    hr = S_OK;
                }
                if (FAILED(hr))
                    break;



                // 抓帧并拷进内存；有裁剪区时只拷选区那一块
                if (lDesktopResource)
                {
                    if (!cap.Get(lDesktopResource, dp.rx.right && dp.rx.bottom ? &dp.rx : 0,
                            dp.lensTap.get()))
                        break;
                    gotFrame = true;
                }
            }

            // 还没拿到任何一帧画面：桌面复制在完全静止的屏幕上不会返回首帧，
            // 先用一次 GDI 抓屏做种子；拿不到才跳过这一拍。
            if (!gotFrame && cap.buf.empty())
            {
                if (cap.InHDR == DXGI_FORMAT_UNKNOWN && cap.SeedGdi(dp.rxDesk))
                    gotFrame = true;
                else
                    continue;
            }

            // 一帧只取一次光标快照：镜头圆心、光标叠加、单击层都用同一时刻的状态，
            // 避免"帧里光标在这儿、镜头已经跟到下一处"的帧内错位。
            // 单击放大把光标临时藏起来时不更新快照：本体偏移沿用上一次可见时的值，
            // 否则镜头圆心会跟着放大动画跳到热点（表现为"放大镜随着光标放大移位"）。
            const bool cursorHidden = dp.CursorHidden.load(std::memory_order_relaxed);
            const CursorDraw::Snapshot* shot = cursorHidden ? nullptr : cursorTracker.update(false);
            const CursorDraw::Snapshot emptyShot;
            const CursorDraw::Snapshot& cursorShot = shot ? *shot : emptyShot;
            POINT cursorPos{};
            if (!GetCursorPos(&cursorPos)) cursorPos = POINT{};

            // PTS 用本节拍的会话时间（tickPts），不是“处理完这一帧的现在”：
            // 采集节拍已和 1/fps 对齐，成片时间轴就和真实时间一致。
            int64_t framePts = tickPts >= 0 ? tickPts : clock.NowPts();
            if (framePts < 0)
                framePts = 0;
            if (mediaOriginPts < 0)
                mediaOriginPts = framePts;

            const unsigned long long relv = framePts > mediaOriginPts
                ? static_cast<unsigned long long>(framePts - mediaOriginPts)
                : 0ull;
            if (isFirstFrame)
            {
                isFirstFrame = false;
                resumeFrame = false;
                rtV = relv;
            }
            else
            {
                // 同一槽位重复进来时兜底 +1 帧，保证时间戳严格单调；
                // 正常情况 relv 就是真实间隔（画面静止会自然留出空档，播放器保持上一帧）。
                const unsigned long long minNext =
                    rtV + static_cast<unsigned long long>(frameDur100ns);
                rtV = relv > minNext ? relv : minNext;
            }
            ThisDurV = static_cast<unsigned long long>(frameDur100ns);
            last_frame_time_point = std::chrono::system_clock::now();


            int videoSlot = -1;
            CComPtr<IMFMediaBuffer> frameBuffer;
            CComPtr<IMFSample> frameSample;
            if (!dp.Framer && dp.HasVideo)
            {
                videoSlot = videoPool.Acquire();
                if (videoSlot < 0)
                    break;
                frameBuffer = videoPool.Buffer(videoSlot);
                frameSample = videoPool.Sample(videoSlot);
                if (!frameBuffer || !frameSample)
                {
                    videoPool.Release(videoSlot);
                    break;
                }
            }
            else
            {
                if (!pVideoBuffer)
                {
                    hr = MFCreateMemoryBuffer(VideoBufferSize, &pVideoBuffer);
                    if (FAILED(hr))
                        break;
                }
                frameBuffer = pVideoBuffer;
            }

            hr = frameBuffer->Lock(&pData, NULL, NULL);
            if (FAILED(hr))
                break;

            // 采集出口已经统一成 BGRA8：HDR 帧先按当前 SDR 白点做色调映射，
            // 再和普通帧一样缩放/拷贝——编码器只认这一种格式。
            const bool localMagnifier = dp.LocalMagnifierOn.load(std::memory_order_relaxed);
            const int frameOriginX = cap.gdiMode ? cap.gdiRect.left
                : cap.monRect.left + ((dp.rx.right && dp.rx.bottom) ? dp.rx.left : 0);
            const int frameOriginY = cap.gdiMode ? cap.gdiRect.top
                : cap.monRect.top + ((dp.rx.right && dp.rx.bottom) ? dp.rx.top : 0);
            const bool drawCursor = dp.Cursor && !cursorHidden && cursorShot.visible && cursorShot.valid;
            // 只取一次快照，保证 HDR/SDR 出口使用同一批单击位置和时间戳。
            MagnifierDraw::ClickOverlayFrame clickOverlay;
            {
                std::lock_guard<std::mutex> lock(dp.clickOverlayMutex);
                clickOverlay = dp.clickOverlay;
            }
            // 高亮提醒 / 线条跟随：同样来自排除捕获层，镜头之后、光标之前重画
            MouseFxDraw::Frame mouseFxFrame;
            {
                std::lock_guard<std::mutex> lock(dp.mouseFxMutex);
                mouseFxFrame = dp.mouseFx;
            }
            // 高亮圆必须和**这一帧里的光标**同位置：UI 侧同步过来的是最近一次 16ms 轮询的
            // 光标，比帧时刻晚一点；快速挥动时视频里的高亮会明显落在光标后面。
            if (mouseFxFrame.highlight) {
                const POINT anchor = cursorShot.valid ? cursorShot.pos : cursorPos;
                float ox = 0.f, oy = 0.f;
                cursorTracker.bodyOffset(ox, oy);
                mouseFxFrame.highlightCenter = POINT{ anchor.x + (LONG)ox, anchor.y + (LONG)oy };
            }
            const auto drawMouseFx = [&](std::vector<BYTE>& buf) {
                if (!mouseFxFrame.enabled || (!mouseFxFrame.trail && !mouseFxFrame.highlight))
                    return;
                std::vector<BYTE> fx;
                int fxX = 0, fxY = 0, fxW = 0, fxH = 0;
                if (!MouseFxDraw::render(fx, fxX, fxY, fxW, fxH, mouseFxFrame,
                        (int64_t)GetTickCount64()))
                    return;
                MouseFxDraw::blend(buf, wi, he, true, frameOriginX, frameOriginY,
                    fx.data(), fxX - frameOriginX, fxY - frameOriginY, fxW, fxH);
            };
            // 镜头：圆心取光标本体中心（不是热点尖角），尺寸/倍率由 UI 侧实时给。
            MagnifierDraw::Spec lens{};
            if (localMagnifier) {
                const POINT anchor = cursorShot.valid ? cursorShot.pos : cursorPos;
                float ox = 0.f, oy = 0.f;
                // 用采集线程缓存的「本体中心相对热点」偏移：单击放大把系统光标临时藏起来时
                // 这个值不会变，镜头圆心就不会跟着放大动画移位。
                cursorTracker.bodyOffset(ox, oy);
                lens.center = POINT{ anchor.x + (LONG)ox, anchor.y + (LONG)oy };
                lens.sizePx = (std::max)(32, dp.LocalMagnifierSize.load(std::memory_order_relaxed));
                lens.zoom = dp.LocalMagnifierZoom.load(std::memory_order_relaxed);
            }
            const float cursorZoom = (std::max)(1.f, cap.CursorZoom);
            // 先把这一帧整理成一份干净的 BGRA 输出缓冲（cap.sdrBuf）：HDR 走色调映射，
            // SDR 直接拷原图。之后所有叠画只写这份缓冲，抓到的原图（cap.buf）保持只读 ——
            // 遇到「这一拍没有新帧」（AcquireNextFrame 超时跳拍）重新合成时，才不会把上一拍
            // 已经画好的特效再叠一次；镜头也不会从自己刚画出来的结果取景（越拖越糊）。
            if (cap.InHDR != DXGI_FORMAT_UNKNOWN)
            {
                if (!cap.toneMapHdrToBgra(wi, he))
                    break;
            }
            else
            {
                if (cap.sdrBuf.size() != cap.buf.size())
                    cap.sdrBuf.resize(cap.buf.size());
                memcpy(cap.sdrBuf.data(), cap.buf.data(), cap.buf.size());
            }
            // 屏幕上那个圆形镜头也从这帧干净画面取景（见 LensSceneTap.h），
            // 它必须发生在叠光标/镜头之前，否则预览里会出现"镜头套镜头"。
            // 桌面复制那条已经在 Get 里按整屏取景；只有 GDI 兜底还只有裁剪块。
            if (cap.gdiMode && dp.lensTap)
                dp.lensTap->publish(cap.sdrBuf.data(), wi, he, frameOriginX, frameOriginY, true);
            if (localMagnifier)
                MagnifierDraw::draw(cap.sdrBuf, wi, he, frameOriginX, frameOriginY, lens, true);
            // 高亮/线条在镜头之上、光标之下（与屏幕上的层级一致）
            drawMouseFx(cap.sdrBuf);
            // 光标在镜头之后按 1:1 补画：屏幕上是系统光标、视频里是这一份，两边一致。
            if (drawCursor)
                CursorDraw::blend(cap.sdrBuf, wi, he, frameOriginX, frameOriginY, true,
                    cursorShot.pos, cursorShot, cursorZoom);
            // 单击层被排除在桌面捕获外，必须最后补画；旧系统回退时 enabled=false，不会重画。
            MagnifierDraw::drawClickOverlay(cap.sdrBuf, wi, he,
                frameOriginX, frameOriginY, clickOverlay, true);
            if (encW != wi || encH != he)
                // 「视频质量」缩到目标分辨率后再交给编码器
                scaleBGRABox(cap.sdrBuf.data(), wi, he, (BYTE*)pData, encW, encH);
            else
                memcpy(pData, cap.sdrBuf.data(), (size_t)VideoBufferSize);
            if (dp.Framer)
                hrf = dp.Framer(DXGI_FORMAT_B8G8R8A8_UNORM, wi, he, pData, (size_t)VideoBufferSize, dp.cb);
            hr = frameBuffer->Unlock();
            if (FAILED(hr))
            {
                if (videoSlot >= 0) videoPool.Release(videoSlot);
                break;
            }

            hr = frameBuffer->SetCurrentLength(VideoBufferSize);
            if (FAILED(hr))
            {
                if (videoSlot >= 0) videoPool.Release(videoSlot);
                break;
            }

            if (cap.lDeskDupl)
                cap.lDeskDupl->ReleaseFrame();

            if (frameSample && dp.HasVideo && !dp.Framer)
            {
                hr = frameSample->SetSampleTime(rtV);
                if (FAILED(hr))
                {
                    videoPool.Release(videoSlot);
                    break;
                }

                hr = frameSample->SetSampleDuration(ThisDurV);
                if (FAILED(hr))
                {
                    videoPool.Release(videoSlot);
                    break;
                }
                if (!mediaWriter.WriteVideo(frameSample, videoSlot, (size_t)VideoBufferSize))
                {
                    videoPool.Release(videoSlot);
                    break;
                }
                videoWritten = true;
                dp.framesWritten++;
            }
        }

        // 视频 sample 已经先入队，现在把这一拍排空的音频写进去。
        // 这一拍因为视频池满没写视频时，音频也一起丢掉：MP4 交错器等不到视频会堵。
        if (!dp.HasVideo || videoWritten)
        {
            if (!flushAudio())
                break;
        }
        else
        {
            audioBlocks.clear();
        }

        // EndMS 是毫秒，rtV 是 100ns，换算后再比
        auto rvx = rtV / 10000;
        if (dp.EndMS > 0 && rvx >= dp.EndMS)
            break;

        // 每 5 秒一条采集探针：录屏中 CPU 升高时用来区分采集/跟随与编码瓶颈
        const ULONGLONG statsNow = GetTickCount64();
        if (statsNow - lastCaptureStatsMs >= 5000)
        {
            lastCaptureStatsMs = statsNow;
            RunLog::info(wfmt(L"record: capture stats frames=%llu loops=%llu gdi=%d follow=%d elapsed=%llums",
                dp.framesWritten, captureLoops, cap.gdiMode ? 1 : 0,
                dp.followOn.load(std::memory_order_relaxed) ? 1 : 0,
                statsNow - captureStartMs));
        }

        if (dp.Framer && hrf == S_OK)
            break;
    }

    // 停止所有音频客户端，线程由 AINRELEASE 回收。
    for (auto& a6 : ains)
    {
        if (a6->ac)
            a6->ac->Stop();
    }

    // 轨迹效果在采集线程上建的 WIC / D2D 工厂：趁 COM 还活着先放开（见 MouseFxDraw::dispose）
    MouseFxDraw::dispose();

    videoPool.Stop();
    RunLog::info(wfmt(L"record: capture stop frames=%llu mustEnd=%d loopMs=%llu",
        dp.framesWritten, dp.MustEnd ? 1 : 0, GetTickCount64() - captureStartMs));
    if (pSinkWriter)
    {
        // 一帧视频都没有时不要走 Finalize：MP4 sink 会等视频流的第一帧来交错音频，
        // 一直等不到就卡住，stop() 里的 join 会把整个界面拖死。
        // 用户主动放弃（关闭窗口/ESC）时直接作废这条流，不排空积压、不等待 Finalize；
        // 收尾回调本来就会删除临时文件，继续等只会让采集线程长时间占着资源。
        if (dp.HasVideo && !dp.Framer && (dp.framesWritten == 0 || dp.UserAbort))
            mediaWriter.Abort();
        else if (!mediaWriter.Finish())
            return -14;
    }
    // 循环里每一处失败都是 break，跟"用户点了停止"走同一个出口，之后照样 Finalize ——
    // 而 Finalize 一个没写过样本的 MP4 是会成功的，于是调用方拿到 0 却得到个 0 字节文件，
    // 一句报错都没有。既然一帧都没写就不可能是有效视频，这里明确报错。
    // 但"刚开录就点了停止"同样是一帧都没有，那是用户自己清楚的操作，不该拿报错去打扰他 ——
    // 那种情况 MustEnd 已经立起来了，交给调用方照 framesWritten 静静收场
    if (dp.HasVideo && !dp.Framer && dp.framesWritten == 0 && !dp.MustEnd)
        return -15;
	return 0;
}

}
