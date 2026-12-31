#include "pch.h"
#include "ScreenCapture.h"
#include "../Util.h"
#include "../RunLog.h"
#include <d3d11.h>
#include <dxgi1_6.h>
#include <dwmapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------------------
// HDR 屏截图：DXGI 桌面复制 + 软件色调映射
//
// 关键点：
//  1. 向系统要 R16G16B16A16_FLOAT（scRGB 线性，1.0 = 80 尼特），8 位兼容表面在 HDR 下
//     会把 >1.0 的高光全部截成 255，这是"白成一片"的根源，所以 8 位通路一律不走。
//  2. 会话（设备 / 复制 / 暂存纹理）按显示器长驻并复用；建设和销毁都要几十到几百毫秒。
//  3. 复制出来的是"变化流"：新会话常常先给几张全黑空帧（DWM 还没把桌面图合成进去）。
//     全黑帧绝不当作截图返回：重建复制会话再等一帧，重建次数用完就返回失败，
//     由调用方回退 GDI —— 宁可多花几十毫秒，也不能给用户一张整屏黑图。
//     桌面静止时直接返回暂存纹理里的上一张好帧、ACCESS_LOST 就重建会话。
//  4. 色调映射用 64K 查表（half 只有 65536 种位模式），像素循环里没有 pow：
//     v / (SDR白点 / 80) → clamp → sRGB 编码。SDR 白点取 Windows 的"SDR 内容亮度"。
//  5. 只转换请求矩形覆盖到的行，选区截图不再为整屏买单。
//  6. 竖屏 / 翻转屏：AcquireNextFrame 给的表面永远是**未旋转**的（MS 文档「Rotating the desktop
//     image」），这里按 DXGI_OUTDUPL_DESC.Rotation 在像素拷贝时转回桌面方向 —— 不处理的话
//     竖屏截出来就是横的（甚至只截到左边一条）。
// ---------------------------------------------------------------------------

namespace {

constexpr ULONGLONG kGrabBudgetMs = 3000;    // 单块屏拿不到画面的最长等待
constexpr ULONGLONG kSessionIdleMs = 5000;   // 会话闲置多久释放（保住空载内存）
constexpr int kMaxRebuilds = 3;              // 设备丢失 / 复制失效 / 连续空帧的重建次数上限
constexpr float kSdrReferenceNits = 80.f;    // scRGB 的参考白：1.0 对应 80 尼特

struct DisplayInfo
{
	bool advanced{ false };              // 高级颜色（HDR / 广色域 / 自动颜色管理）
	float sdrWhiteNits{ kSdrReferenceNits };
};

struct MonitorEntry
{
	RECT rect{};
	std::wstring device;
};

BOOL CALLBACK collectMonitor(HMONITOR mon, HDC, LPRECT, LPARAM lp)
{
	MONITORINFOEXW mi{ sizeof(MONITORINFOEXW) };
	if (GetMonitorInfoW(mon, &mi))
		reinterpret_cast<std::vector<MonitorEntry>*>(lp)->push_back({ mi.rcMonitor, mi.szDevice });
	return TRUE;
}

// 每块屏是否处在高级颜色模式，以及 SDR 白点（Windows「SDR 内容亮度」）
std::vector<std::pair<std::wstring, DisplayInfo>> queryDisplays()
{
	std::vector<std::pair<std::wstring, DisplayInfo>> out;
	UINT32 pathCount = 0, modeCount = 0;
	if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
		return out;
	std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
	std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
	if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS)
		return out;

	for (UINT32 i = 0; i < pathCount; ++i) {
		DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
		src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
		src.header.size = sizeof(src);
		src.header.adapterId = paths[i].sourceInfo.adapterId;
		src.header.id = paths[i].sourceInfo.id;
		if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) continue;

		DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO color{};
		color.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
		color.header.size = sizeof(color);
		color.header.adapterId = paths[i].targetInfo.adapterId;
		color.header.id = paths[i].targetInfo.id;
		const bool advanced = DisplayConfigGetDeviceInfo(&color.header) == ERROR_SUCCESS
			&& color.advancedColorEnabled;

		DisplayInfo info{};
		info.advanced = advanced;
		if (advanced) {
			DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
			white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
			white.header.size = sizeof(white);
			white.header.adapterId = paths[i].targetInfo.adapterId;
			white.header.id = paths[i].targetInfo.id;
			if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel > 0)
				info.sdrWhiteNits = static_cast<float>(white.SDRWhiteLevel) * 80.f / 1000.f;
		}
		out.push_back({ src.viewGdiDeviceName, info });
	}
	return out;
}

DisplayInfo findDisplay(const std::vector<std::pair<std::wstring, DisplayInfo>>& map, const std::wstring& device)
{
	for (const auto& entry : map)
		if (entry.first == device) return entry.second;
	return {};
}

bool sameRect(const RECT& a, const RECT& b)
{
	return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

// ---------------------------------------------------------------- 诊断
// 只在异常路径写，正常运行一行不打。要看现场数据就设环境变量 SNOWAIR_HDR_LOG=1，
// 日志落到 %TEMP%\SnowAir-hdr.log（UTF-8）。
void trace(const std::wstring& text)
{
	static auto* count = new std::atomic<int>(0);
	if (count->fetch_add(1) >= 80) return;
	const std::wstring line = L"[SnowAir/HDR] " + text + L"\n";
	OutputDebugStringW(line.c_str());

	static const bool toFile = [] {
		wchar_t value[8]{};
		return GetEnvironmentVariableW(L"SNOWAIR_HDR_LOG", value, _countof(value)) > 0;
	}();
	if (!toFile) return;

	wchar_t dir[MAX_PATH]{};
	if (!GetTempPathW(MAX_PATH, dir)) return;
	const std::wstring path = std::wstring(dir) + L"SnowAir-hdr.log";
	FILE* file = nullptr;
	if (_wfopen_s(&file, path.c_str(), L"ab") != 0 || !file) return;
	const int size = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(), nullptr, 0, nullptr, nullptr);
	if (size > 0) {
		std::string utf8(static_cast<size_t>(size), '\0');
		WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(), utf8.data(), size, nullptr, nullptr);
		fwrite(utf8.data(), 1, utf8.size(), file);
	}
	fclose(file);
}

// ---------------------------------------------------------------- 颜色
unsigned char linearToSrgbByte(float v)
{
	if (!(v > 0.f)) return 0;
	if (v >= 1.f) return 255;
	const float s = v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.f / 2.4f) - 0.055f;
	const int q = static_cast<int>(std::lround(std::clamp(s, 0.f, 1.f) * 255.f));
	return static_cast<unsigned char>(std::clamp(q, 0, 255));
}

float halfToFloat(unsigned short h)
{
	const unsigned int sign = (h & 0x8000u) << 16;
	unsigned int exp = (h >> 10) & 0x1Fu;
	unsigned int mant = h & 0x3FFu;
	unsigned int bits;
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
		bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
	}
	float out;
	memcpy(&out, &bits, sizeof(out));
	return out;
}

// ---------------------------------------------------------------- 会话
struct SessionKey
{
	LUID luid{};
	UINT outputIndex{ 0 };
	bool operator==(const SessionKey& other) const
	{
		return luid.LowPart == other.luid.LowPart && luid.HighPart == other.luid.HighPart
			&& outputIndex == other.outputIndex;
	}
};

struct DxgiSession
{
	std::mutex lock;                       // 同一块屏的抓取串行化（长截图 / 多入口并发）
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	ComPtr<IDXGIOutputDuplication> dupl;
	ComPtr<ID3D11Texture2D> staging;
	DXGI_FORMAT format{ DXGI_FORMAT_UNKNOWN };
	RECT monitor{};
	int width{ 0 };
	int height{ 0 };
	// 桌面复制给的永远是**未旋转**的表面，桌面方向由 DXGI_OUTDUPL_DESC.Rotation 描述
	//（MS 文档「Rotating the desktop image」）。rawRotation 是 GetDesc 的原值；
	// rotation 是拿到帧、按表面真实尺寸校验过的有效值 —— 桌面图 = 表面按它顺时针转过来。
	DXGI_MODE_ROTATION rawRotation{ DXGI_MODE_ROTATION_IDENTITY };
	DXGI_MODE_ROTATION rotation{ DXGI_MODE_ROTATION_IDENTITY };
	int desktopW{ 0 };                     // 桌面方向下这块屏的宽高（90/270 时与 width/height 互换）
	int desktopH{ 0 };
	bool haveFrame{ false };               // staging 里是否已有一张可信画面
	float whiteNits{ kSdrReferenceNits };
	bool lutValid{ false };
	float lutWhite{ 0.f };
	std::array<unsigned char, 65536> lut{};    // half 位模式 → 8 位 sRGB
	std::atomic<ULONGLONG> lastUse{ 0 };
};

// 抽查整块屏是不是「空的」（全黑 / 接近全黑）。
// 复制会话刚建起来时 DWM 还没把桌面图合成进去，头几帧常常是这种图；
// 把它当截图返回就是「按 F1 整屏黑，取消再按一次又正常」。
// 只抽样几千个点（整屏 4K 也只要零点几毫秒）；判据是「有没有任何一个看得见的像素」，
// 不按选区判断 —— 选区恰好落在黑色区域时不该误判。
// FP16(scRGB 线性)：任何通道 > 1e-3 就算有内容（1e-3 线性约等于 sRGB 3/255）。
// BGRA8：任何通道 > 8/255 就算有内容。
bool stagingLooksBlank(const DxgiSession& s, const BYTE* base, UINT rowPitch)
{
	if (!base || s.width <= 0 || s.height <= 0) return true;
	const bool halfFloat = s.format == DXGI_FORMAT_R16G16B16A16_FLOAT;
	const int rowStep = (std::max)(1, s.height / 64);
	const int colStep = (std::max)(1, s.width / 128);
	for (int y = 0; y < s.height; y += rowStep) {
		const BYTE* row = base + (size_t)y * rowPitch;
		if (halfFloat) {
			for (int x = 0; x < s.width; x += colStep) {
				const unsigned short* px = reinterpret_cast<const unsigned short*>(row) + (size_t)x * 4;
				if (halfToFloat(px[0]) > 1e-3f || halfToFloat(px[1]) > 1e-3f || halfToFloat(px[2]) > 1e-3f)
					return false;
			}
		}
		else {
			for (int x = 0; x < s.width; x += colStep) {
				const BYTE* px = row + (size_t)x * 4;
				if (px[0] > 8 || px[1] > 8 || px[2] > 8) return false;
			}
		}
	}
	return true;
}

bool isLost(HRESULT hr)
{
	return hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_ACCESS_DENIED
		|| hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET
		|| hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_SESSION_DISCONNECTED;
}

void resetSession(DxgiSession& s)
{
	s.dupl.Reset();
	s.staging.Reset();
	s.context.Reset();
	s.device.Reset();
	s.format = DXGI_FORMAT_UNKNOWN;
	s.monitor = {};
	s.width = s.height = 0;
	s.rawRotation = DXGI_MODE_ROTATION_IDENTITY;
	s.rotation = DXGI_MODE_ROTATION_IDENTITY;
	s.desktopW = s.desktopH = 0;
	s.haveFrame = false;
}

// 用"表面真实尺寸 vs 监视器桌面矩形"校验 Rotation 能不能用（详见 ScreenCapture.h 里的说明）：
// 90/270 必须横竖互换，180/无旋转必须完全相等；对不上就保持原样（不猜）。
// 也顺手兼容个别驱动：它们直接给桌面方向的图（表面尺寸已经等于桌面尺寸），这时不能再转。
void resolveRotation(DxgiSession& s)
{
	const int mw = (int)(s.monitor.right - s.monitor.left);
	const int mh = (int)(s.monitor.bottom - s.monitor.top);
	s.rotation = ScreenCaptureResolveRotation(s.rawRotation, s.width, s.height, mw, mh);
	const bool swapped = s.rotation == DXGI_MODE_ROTATION_ROTATE90 || s.rotation == DXGI_MODE_ROTATION_ROTATE270;
	s.desktopW = swapped ? s.height : s.width;
	s.desktopH = swapped ? s.width : s.height;
	trace(L"rotation=" + std::to_wstring((int)s.rotation) + L" surface=" + std::to_wstring(s.width)
		+ L"x" + std::to_wstring(s.height) + L" desktop=" + std::to_wstring(s.desktopW)
		+ L"x" + std::to_wstring(s.desktopH));
}

void ensureLut(DxgiSession& s)
{
	const float white = s.whiteNits > 1.f ? s.whiteNits : kSdrReferenceNits;
	if (s.lutValid && std::fabs(s.lutWhite - white) < 0.5f) return;

	// 撤掉系统对 SDR 白点的抬升，再编码回 sRGB；超过白点的高光先裁平，避免死白
	const float inv = 1.f / (std::max)(white / kSdrReferenceNits, 0.01f);
	for (int bits = 0; bits < 65536; ++bits) {
		float v = halfToFloat(static_cast<unsigned short>(bits)) * inv;
		if (!(v > 0.f)) v = 0.f;
		else if (v > 1.f) v = 1.f;
		s.lut[bits] = linearToSrgbByte(v);
	}
	s.lutWhite = white;
	s.lutValid = true;
}

bool createSession(DxgiSession& s, IDXGIAdapter1* adapter, IDXGIOutput* output, const RECT& monitor, const DisplayInfo& info)
{
	resetSession(s);
	if (!adapter || !output) return false;
	s.monitor = monitor;

	const D3D_FEATURE_LEVEL levels[] = {
		D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
	const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
	HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
		levels, _countof(levels), D3D11_SDK_VERSION, &s.device, nullptr, &s.context);
	if (FAILED(hr)) {
		// 个别老驱动不支持 11_1，退到 11_0 再试
		hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
			levels + 1, _countof(levels) - 1, D3D11_SDK_VERSION, &s.device, nullptr, &s.context);
	}
	if (FAILED(hr) || !s.device || !s.context) {
		resetSession(s);
		trace(L"device create failed");
		return false;
	}

	ComPtr<IDXGIOutput5> out5;
	if (FAILED(output->QueryInterface(IID_PPV_ARGS(&out5))) || !out5) {
		resetSession(s);
		trace(L"IDXGIOutput5 unavailable");
		return false;
	}

	// 高级颜色屏要原生的 FP16(scRGB)；拿不到再退 8 位，让系统自己转
	DXGI_FORMAT want[2]{ DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM };
	UINT count = 1;
	if (info.advanced) {
		want[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
		want[1] = DXGI_FORMAT_B8G8R8A8_UNORM;
		count = 2;
	}
	hr = out5->DuplicateOutput1(s.device.Get(), 0, count, want, &s.dupl);
	if (FAILED(hr) && count == 2) {
		// FP16 拿不到就退 8 位（系统自己做 HDR→SDR）。这条退回路径有个已修的坑：
		// 8 位帧以前不做"空帧"校验，新会话的头一张全黑图会被直接当成截图。
		want[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
		hr = out5->DuplicateOutput1(s.device.Get(), 0, 1, want, &s.dupl);
		if (SUCCEEDED(hr)) {
			// 只在第一次记：这类机器每次重建会话都会走到这儿，别刷日志
			static std::atomic<bool> logged{ false };
			if (!logged.exchange(true))
				RunLog::info(L"capture: FP16 duplication unavailable, using BGRA8");
		}
	}
	if (FAILED(hr) || !s.dupl) {
		resetSession(s);
		trace(L"duplication failed, hr=" + std::to_wstring(static_cast<long>(hr)));
		return false;
	}

	// 旋转先原样记下：校验要等拿到帧、知道表面真实尺寸（见 resolveRotation）
	// 注意 IDXGIOutputDuplication::GetDesc 返回 void，不是 HRESULT
	DXGI_OUTDUPL_DESC duplDesc{};
	s.dupl->GetDesc(&duplDesc);
	s.rawRotation = duplDesc.Rotation;

	// 新会话的第一帧要等 DWM 合成一次才有内容
	DwmFlush();
	return true;
}

bool ensureStaging(DxgiSession& s, const D3D11_TEXTURE2D_DESC& source)
{
	if (s.staging && s.width == (int)source.Width && s.height == (int)source.Height && s.format == source.Format)
		return true;

	s.staging.Reset();
	s.haveFrame = false;
	s.width = (int)source.Width;
	s.height = (int)source.Height;
	s.format = source.Format;
	resolveRotation(s);

	D3D11_TEXTURE2D_DESC desc = source;
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.MiscFlags = 0;
	desc.ArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.SampleDesc.Quality = 0;
	if (FAILED(s.device->CreateTexture2D(&desc, nullptr, &s.staging)) || !s.staging) {
		s.staging.Reset();
		return false;
	}
	trace(L"format=" + std::to_wstring((int)s.format)
		+ L" size=" + std::to_wstring(s.width) + L"x" + std::to_wstring(s.height));
	return true;
}

// 把暂存纹理里与请求矩形相交的部分转成 BGRA8。blank 供调用方判断"是不是空帧"。
// 竖屏 / 翻转屏时表面是未旋转的，这里按 session.rotation 把像素转回桌面方向。
bool readStaging(DxgiSession& s, std::vector<BYTE>& dst, int dstW, int dstH, int dstX, int dstY, bool& blank)
{
	blank = false;
	if (!s.staging || !s.context) return false;

	D3D11_MAPPED_SUBRESOURCE map{};
	if (FAILED(s.context->Map(s.staging.Get(), 0, D3D11_MAP_READ, 0, &map)) || !map.pData)
		return false;

	const bool halfFloat = s.format == DXGI_FORMAT_R16G16B16A16_FLOAT;
	const BYTE* base = reinterpret_cast<const BYTE*>(map.pData);
	const int sw = s.width, sh = s.height;

	// 抽查整块屏是否全黑（不是只看选区）：选区恰好落在黑色区域时不该误判，
	// 而整屏突然全黑说明复制表面已经死了 / 会话刚建还没出图（休眠恢复后也常见）
	blank = stagingLooksBlank(s, base, map.RowPitch);

	// 目标图里这块屏占的区域（桌面方向，即 desktopW/desktopH）
	const int x0 = (std::max)(dstX, 0);
	const int y0 = (std::max)(dstY, 0);
	const int x1 = (std::min)(dstX + s.desktopW, dstW);
	const int y1 = (std::min)(dstY + s.desktopH, dstH);

	if (!blank && x1 > x0 && y1 > y0) {
		if (s.rotation == DXGI_MODE_ROTATION_IDENTITY) {
			// 未旋转（绝大多数情况）：整行 memcpy，不必为每个像素算一遍坐标
			const int sx = (std::max)(x0 - dstX, 0);
			const int sy = (std::max)(y0 - dstY, 0);
			const int ex = (std::min)(sw, x1 - dstX);
			const int ey = (std::min)(sh, y1 - dstY);
			if (ex > sx && ey > sy) {
				if (halfFloat) {
					ensureLut(s);
					const unsigned char* lut = s.lut.data();
					for (int y = sy; y < ey; ++y) {
						const unsigned short* src = reinterpret_cast<const unsigned short*>(
							base + (size_t)y * map.RowPitch) + (size_t)sx * 4;
						BYTE* dp = dst.data() + ((size_t)(dstY + y) * dstW + (dstX + sx)) * 4;
						for (int x = sx; x < ex; ++x, src += 4, dp += 4) {
							dp[0] = lut[src[2]];
							dp[1] = lut[src[1]];
							dp[2] = lut[src[0]];
							dp[3] = 0xFF;
						}
					}
				}
				else {
					const int bytes = (ex - sx) * 4;
					for (int y = sy; y < ey; ++y) {
						const BYTE* src = base + (size_t)y * map.RowPitch + (size_t)sx * 4;
						BYTE* dp = dst.data() + ((size_t)(dstY + y) * dstW + (dstX + sx)) * 4;
						memcpy(dp, src, (size_t)bytes);
						// 桌面复制的 alpha 不保证是 255，统一成不透明
						for (int x = 0; x < ex - sx; ++x) dp[x * 4 + 3] = 0xFF;
					}
				}
			}
		}
		else {
			// 旋转过（竖屏 / 翻转屏）：逐像素反查表面坐标。转 90°/270° 时目标图的一行对应表面的一列，
			// 没法整行 memcpy；只有这类屏幕才走这条路。
			if (halfFloat) ensureLut(s);
			const unsigned char* lut = s.lut.data();
			// FP16 表面一像素 8 字节（RGBA 各 2 字节）。这里按字节算地址，不能沿用 4：
			// 用 4 会取到像素中间的半通道 —— sp[1] 变成 alpha(≈1.0)、sp[2] 变成下一像素的 R，
			// 色调映射后绿通道恒饱和、R/B 取自错位像素，整屏（压暗区最明显）发绿。
			// 非旋转分支用的是 unsigned short* + sx*4（等于 8 字节），所以只有竖屏会踩到。
			const size_t pixelBytes = halfFloat ? 8u : 4u;
			for (int Y = y0; Y < y1; ++Y) {
				BYTE* dp = dst.data() + ((size_t)Y * dstW + x0) * 4;
				for (int X = x0; X < x1; ++X, dp += 4) {
					int sx = 0, sy = 0;
					ScreenCaptureSurfacePoint(s.rotation, X - dstX, Y - dstY, sw, sh, sx, sy);
					if ((unsigned)sx >= (unsigned)sw || (unsigned)sy >= (unsigned)sh) continue;
					const BYTE* src = base + (size_t)sy * map.RowPitch + (size_t)sx * pixelBytes;
					if (halfFloat) {
						const unsigned short* sp = reinterpret_cast<const unsigned short*>(src);
						dp[0] = lut[sp[2]];
						dp[1] = lut[sp[1]];
						dp[2] = lut[sp[0]];
					}
					else {
						dp[0] = src[0];
						dp[1] = src[1];
						dp[2] = src[2];
					}
					dp[3] = 0xFF;
				}
			}
		}
	}

	s.context->Unmap(s.staging.Get(), 0);
	return true;
}

bool grabMonitor(DxgiSession& s, IDXGIAdapter1* adapter, IDXGIOutput* output, const RECT& monitor,
	const DisplayInfo& info, std::vector<BYTE>& dst, int dstW, int dstH, int dstX, int dstY)
{
	std::lock_guard<std::mutex> guard(s.lock);
	s.lastUse = GetTickCount64();
	s.whiteNits = info.sdrWhiteNits;

	// 显示器排列变化后，LUID+索引可能指向另一块屏：对不上就重建
	if (s.dupl && !sameRect(s.monitor, monitor)) resetSession(s);
	if (!s.dupl || !s.device || !s.context) {
		if (!createSession(s, adapter, output, monitor, info)) return false;
	}

	const ULONGLONG deadline = GetTickCount64() + kGrabBudgetMs;
	bool flushed = false;
	int blanks = 0;
	int rebuilds = 0;

	for (;;) {
		// 有缓存帧时不等待：有新帧就取，没有就直接用暂存纹理里的上一张（静止桌面 0ms）
		ComPtr<IDXGIResource> res;
		DXGI_OUTDUPL_FRAME_INFO fi{};
		HRESULT hr = s.dupl->AcquireNextFrame(s.haveFrame ? 0u : 200u, &fi, &res);

		if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
			if (s.haveFrame && s.staging) {
				// haveFrame 只会在一张有内容的帧上置位，这里读到的暂存帧一定是好帧
				bool blank = false;
				return readStaging(s, dst, dstW, dstH, dstX, dstY, blank);
			}
			if (GetTickCount64() >= deadline) {
				trace(L"acquire timeout, no frame");
				return false;
			}
			if (!flushed) { flushed = true; DwmFlush(); }
			else Sleep(10);
			continue;
		}

		if (isLost(hr)) {
			if (++rebuilds > kMaxRebuilds) return false;
			trace(L"duplication lost, hr=" + std::to_wstring(static_cast<long>(hr)));
			resetSession(s);
			if (!createSession(s, adapter, output, monitor, info)) return false;
			continue;
		}
		if (FAILED(hr)) {
			resetSession(s);
			trace(L"acquire failed, hr=" + std::to_wstring(static_cast<long>(hr)));
			return false;
		}

		bool copied = false;
		if (res) {
			ComPtr<ID3D11Texture2D> tex;
			if (SUCCEEDED(res.As(&tex)) && tex) {
				D3D11_TEXTURE2D_DESC td{};
				tex->GetDesc(&td);
				if (ensureStaging(s, td)) {
					s.context->CopyResource(s.staging.Get(), tex.Get());
					copied = true;
				}
			}
		}
		s.dupl->ReleaseFrame();

		if (!copied) {
			if (++rebuilds > kMaxRebuilds) return false;
			resetSession(s);
			if (!createSession(s, adapter, output, monitor, info)) return false;
			continue;
		}

		bool blank = false;
		if (!readStaging(s, dst, dstW, dstH, dstX, dstY, blank)) return false;

		if (blank) {
			// 全黑帧绝不能当截图返回。
			// 以前的做法是「新会话重试 3 帧后接受这张黑图」—— 复制会话刚建起来时 DWM
			// 往往还没把桌面合成进去，头几帧就是全黑的（只动鼠标也会来帧），于是首次截图
			// 偶尔整屏黑、取消再按一次又正常。热会话突然全黑则是复制表面死了（休眠恢复）。
			// 两种都按同一个做法处理：重建会话再等一帧；重建次数用完就返回失败，
			// 由 captureOrGdi 回退 GDI —— 至少不会把一张黑图当截图交给用户。
			++blanks;
			// 第一次遇到就记一条：真机上再出现「整屏黑」时，运行日志能直接看出走没走过这里
			if (blanks == 1) RunLog::info(L"capture: desktop duplication returned a blank frame, rebuilding");
			trace(L"blank frame #" + std::to_wstring(blanks) + L", rebuilding session ("
				+ std::to_wstring(rebuilds + 1) + L"/" + std::to_wstring(kMaxRebuilds + 1) + L")");
			if (++rebuilds > kMaxRebuilds) {
				RunLog::warn(L"capture: desktop duplication keeps returning blank frames, falling back to GDI");
				trace(L"blank frames persist, giving up");
				return false;
			}
			resetSession(s);
			if (!createSession(s, adapter, output, monitor, info)) return false;
			continue;
		}

		s.haveFrame = true;
		return true;
	}
}

// ---------------------------------------------------------------- 会话缓存
std::vector<std::pair<SessionKey, std::shared_ptr<DxgiSession>>>& sessionStore()
{
	static auto* store = new std::vector<std::pair<SessionKey, std::shared_ptr<DxgiSession>>>;
	return *store;
}

std::mutex& sessionMutex()
{
	static auto* mutex = new std::mutex;
	return *mutex;
}

std::atomic<bool>& purgePending()
{
	static auto* pending = new std::atomic<bool>(false);
	return *pending;
}

std::shared_ptr<DxgiSession> acquireSession(const SessionKey& key)
{
	std::lock_guard<std::mutex> lock(sessionMutex());
	for (auto& entry : sessionStore()) {
		if (entry.first == key) {
			entry.second->lastUse = GetTickCount64();
			return entry.second;
		}
	}
	auto session = std::make_shared<DxgiSession>();
	session->lastUse = GetTickCount64();
	sessionStore().emplace_back(key, session);
	return session;
}

void purgeIdleSessions(ULONGLONG now)
{
	std::vector<std::shared_ptr<DxgiSession>> dying;
	{
		std::lock_guard<std::mutex> lock(sessionMutex());
		auto& store = sessionStore();
		for (auto it = store.begin(); it != store.end();) {
			if (now > it->second->lastUse.load() + kSessionIdleMs) {
				dying.push_back(std::move(it->second));
				it = store.erase(it);
			}
			else {
				++it;
			}
		}
	}
	// 抓屏工具是常驻进程，闲置后必须把设备/复制/暂存（4K 下几十 MB）还给系统
	for (auto& session : dying) {
		std::lock_guard<std::mutex> lock(session->lock);
		resetSession(*session);
	}
}

bool sessionStoreEmpty()
{
	std::lock_guard<std::mutex> lock(sessionMutex());
	return sessionStore().empty();
}

// 抓屏结束后起一个后台清理线程：会话闲置够久就释放，全部释放完自己退出。
// 不能只在下次抓屏时才清理 —— 那意味着用户截完图后几十 MB 会一直挂着。
void scheduleIdlePurge()
{
	std::atomic<bool>& pending = purgePending();
	if (pending.exchange(true)) return;
	std::thread([] {
		for (;;) {
			Sleep(1000);
			purgeIdleSessions(GetTickCount64());
			if (sessionStoreEmpty()) {
				purgePending() = false;
				return;
			}
		}
	}).detach();
}

bool findOutput(IDXGIFactory1* factory, const RECT& monitor,
	ComPtr<IDXGIAdapter1>& adapter, ComPtr<IDXGIOutput>& output, UINT& outputIndex)
{
	UINT index = 0;
	for (UINT a = 0;; ++a) {
		ComPtr<IDXGIAdapter1> candidate;
		if (factory->EnumAdapters1(a, &candidate) == DXGI_ERROR_NOT_FOUND || !candidate) break;
		for (UINT o = 0;; ++o) {
			ComPtr<IDXGIOutput> out;
			if (candidate->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND || !out) break;
			DXGI_OUTPUT_DESC desc{};
			if (SUCCEEDED(out->GetDesc(&desc)) && sameRect(desc.DesktopCoordinates, monitor)) {
				adapter = candidate;
				output = out;
				outputIndex = index;
				return true;
			}
			++index;
		}
	}
	return false;
}

bool sameLuid(const LUID& a, const LUID& b)
{
	return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

// 这块矩形就是主屏本身？（主屏必然挂在主适配器上，GDI 一定读得到）
bool isPrimaryMonitorRect(const RECT& r)
{
	MONITORINFO mi{ sizeof(MONITORINFO) };
	if (!GetMonitorInfoW(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi))
		return false;
	return sameRect(mi.rcMonitor, r);
}

// 只把**这一块屏**用 GDI 抓下来贴进整张图（别的屏仍然走桌面复制）。
// 桌面 DC（GetDC(NULL)）只保证覆盖主适配器带的那块屏：副屏接在另一块显卡上时
// （笔记本核显 + 独显、显卡坞、部分虚拟显示器），BitBlt 取到的可能是黑块或花屏，
// 所以它只能当兜底 —— 以前一块屏失败就把整张图推回 GDI，HDR 屏的颜色也跟着一起坏。
bool blitGdiMonitor(const RECT& monitor, std::vector<BYTE>& dst, int dstW, int dstH, int dx, int dy)
{
	const int mw = (int)(monitor.right - monitor.left);
	const int mh = (int)(monitor.bottom - monitor.top);
	if (mw <= 0 || mh <= 0) return false;
	std::vector<BYTE> px = Util::captureScreen((int)monitor.left, (int)monitor.top, mw, mh);
	if (px.size() < (size_t)mw * (size_t)mh * 4) return false;

	const int x0 = (std::max)(dx, 0);
	const int y0 = (std::max)(dy, 0);
	const int x1 = (std::min)(dx + mw, dstW);
	const int y1 = (std::min)(dy + mh, dstH);
	if (x1 <= x0 || y1 <= y0) return true;
	for (int y = y0; y < y1; ++y) {
		const BYTE* src = px.data() + ((size_t)(y - dy) * (size_t)mw + (size_t)(x0 - dx)) * 4;
		BYTE* dp = dst.data() + ((size_t)y * (size_t)dstW + (size_t)x0) * 4;
		memcpy(dp, src, (size_t)(x1 - x0) * 4);
	}
	return true;
}

// 抓屏日志的节流：长截图每滚一步就抓一次，不能每帧刷一行。
// 同一类日志 2 秒内只记一条，但每类各有自己的闸门 —— 回退告警不能把管线摘要挤掉。
bool logDue(std::atomic<ULONGLONG>& last)
{
	const ULONGLONG now = GetTickCount64();
	const ULONGLONG prev = last.load(std::memory_order_relaxed);
	if (prev != 0 && now >= prev && now - prev < 2000) return false;
	last.store(now, std::memory_order_relaxed);
	return true;
}

std::atomic<ULONGLONG> g_lastPipelineLog{ 0 };
std::atomic<ULONGLONG> g_lastFallbackLog{ 0 };

} // namespace

std::vector<BYTE> ScreenCapture::capture(int x, int y, int w, int h, bool forceDxgi)
{
	if (w <= 0 || h <= 0) return {};

	std::vector<MonitorEntry> all;
	EnumDisplayMonitors(nullptr, nullptr, collectMonitor, reinterpret_cast<LPARAM>(&all));
	if (all.empty()) return {};

	// 只保留与请求矩形真正相交的屏（整块虚拟桌面之外的屏不参与，也不为它们建会话）
	std::vector<MonitorEntry> mons;
	mons.reserve(all.size());
	for (const auto& mon : all) {
		if (mon.rect.right <= x || mon.rect.left >= x + w
			|| mon.rect.bottom <= y || mon.rect.top >= y + h) continue;
		mons.push_back(mon);
	}
	if (mons.empty()) return {};

	const auto displays = queryDisplays();

	bool anyAdvanced = forceDxgi;
	for (const auto& mon : mons) {
		if (findDisplay(displays, mon.device).advanced) {
			anyAdvanced = true;
			break;
		}
	}
	// 纯 SDR 且只截主屏自己：它必然在主适配器上，GDI 一定对。
	// 这条早退保住了原快路径（放大镜、单屏小区域抓取每帧都要走这里），不建 DXGI 工厂。
	if (!anyAdvanced && mons.size() == 1 && isPrimaryMonitorRect(mons[0].rect)) return {};

	ComPtr<IDXGIFactory1> factory;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) factory = nullptr;

	// 主适配器：桌面 DC（GDI）只保证覆盖它带的屏。
	// 别的适配器上的屏必须单独走桌面复制，否则 BitBlt 拿到的可能是黑块/花屏 ——
	// 这就是「截图里主屏正常、只有副屏颜色不对」的来源（副屏常接在独显/显卡坞上）。
	LUID primaryLuid{};
	bool havePrimaryLuid = false;
	if (factory) {
		ComPtr<IDXGIAdapter1> primary;
		DXGI_ADAPTER_DESC1 desc{};
		if (factory->EnumAdapters1(0, primary.GetAddressOf()) == S_OK && primary
			&& SUCCEEDED(primary->GetDesc1(&desc))) {
			primaryLuid = desc.AdapterLuid;
			havePrimaryLuid = true;
		}
	}

	// 每块屏各用哪条管线：有高级颜色（HDR / 广色域）时整张照旧走桌面复制（同一条色彩管线）；
	// 纯 SDR 时只有「不在主适配器上」的屏才需要桌面复制，其余仍交给 GDI（更快）。
	struct Plan
	{
		MonitorEntry mon;
		DisplayInfo info;
		bool dxgi{ false };
	};
	std::vector<Plan> plans;
	plans.reserve(mons.size());
	bool needDxgi = false;
	for (const auto& mon : mons) {
		Plan plan{ mon, findDisplay(displays, mon.device), anyAdvanced };
		if (!plan.dxgi && factory && havePrimaryLuid) {
			ComPtr<IDXGIAdapter1> adapter;
			ComPtr<IDXGIOutput> output;
			UINT outputIndex = 0;
			DXGI_ADAPTER_DESC1 desc{};
			if (findOutput(factory.Get(), mon.rect, adapter, output, outputIndex)
				&& SUCCEEDED(adapter->GetDesc1(&desc)) && !sameLuid(desc.AdapterLuid, primaryLuid)) {
				plan.dxgi = true;   // 不在主适配器上：GDI 不可靠，必须单独复制
			}
		}
		needDxgi = needDxgi || plan.dxgi;
		plans.push_back(std::move(plan));
	}
	// 纯 SDR、且都在主适配器上：交给调用方的 GDI（更快，也不需要色调映射）
	if (!needDxgi || !factory) return {};

	purgeIdleSessions(GetTickCount64());

	std::vector<BYTE> dst((size_t)w * h * 4, 0);
	for (size_t i = 3; i < dst.size(); i += 4) dst[i] = 0xFF;

	int viaDxgi = 0, viaGdi = 0, failed = 0;
	for (const auto& plan : plans) {
		const RECT& rect = plan.mon.rect;
		const int dx = (int)rect.left - x;
		const int dy = (int)rect.top - y;
		bool ok = false;

		if (plan.dxgi) {
			ComPtr<IDXGIAdapter1> adapter;
			ComPtr<IDXGIOutput> output;
			UINT outputIndex = 0;
			DXGI_ADAPTER_DESC1 desc{};
			if (findOutput(factory.Get(), rect, adapter, output, outputIndex)
				&& SUCCEEDED(adapter->GetDesc1(&desc))) {
				const auto session = acquireSession({ desc.AdapterLuid, outputIndex });
				ok = grabMonitor(*session, adapter.Get(), output.Get(), rect, plan.info,
					dst, w, h, dx, dy);
				if (ok) ++viaDxgi;
				else {
					trace(L"grab failed on " + plan.mon.device
						+ L", advanced=" + std::to_wstring(plan.info.advanced ? 1 : 0)
						+ L" white=" + std::to_wstring((int)plan.info.sdrWhiteNits));
				}
			}
		}
		// 复制不出来只让这一块屏退回 GDI：别的屏还走桌面复制，颜色管线是对的。
		// （整张一起退回会让 HDR 屏的颜色跟着一起坏，还会把好屏一起降级。）
		if (!ok) {
			ok = blitGdiMonitor(rect, dst, w, h, dx, dy);
			if (ok) {
				++viaGdi;
				if (logDue(g_lastFallbackLog))
					RunLog::warn(L"capture: monitor " + plan.mon.device + L" fell back to GDI");
			}
		}
		if (!ok) ++failed;
	}
	if (viaDxgi + viaGdi == 0) {
		trace(L"all monitors failed, falling back to whole-desktop GDI");
		return {};
	}

	if (logDue(g_lastPipelineLog))
		RunLog::info(L"capture: monitors=" + std::to_wstring((int)plans.size())
			+ L" dxgi=" + std::to_wstring(viaDxgi) + L" gdi=" + std::to_wstring(viaGdi)
			+ L" failed=" + std::to_wstring(failed) + L" advanced=" + std::to_wstring(anyAdvanced ? 1 : 0));

	scheduleIdlePurge();
	return dst;
}

std::vector<BYTE> ScreenCapture::captureOrGdi(int x, int y, int w, int h)
{
	auto data = capture(x, y, w, h);
	if (data.empty()) {
		if (logDue(g_lastPipelineLog)) RunLog::info(L"capture: pipeline=GDI");
		data = Util::captureScreen(x, y, w, h);
	}
	return data;
}

void ScreenCapture::dropCachedFrames()
{
	// 先在会话表锁里把会话捞出来，再逐个加自己的锁，避免和抓帧线程反向持锁
	std::vector<std::shared_ptr<DxgiSession>> sessions;
	{
		std::lock_guard<std::mutex> lock(sessionMutex());
		for (auto& entry : sessionStore()) sessions.push_back(entry.second);
	}
	for (auto& session : sessions) {
		std::lock_guard<std::mutex> guard(session->lock);
		session->haveFrame = false;
	}
}
