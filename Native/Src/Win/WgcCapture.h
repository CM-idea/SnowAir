#pragma once
// WgcCapture —— 用 Windows.Graphics.Capture(WGC) 抓「屏幕上一块矩形」的 BGRA 帧。
//
// 为什么用它：长截图需要一条「不受桌面复制限制、且能把自己的遮罩窗口排除掉」的抓帧路径。
// 以前这条路径用的是系统「放大镜 API」（Magnification.dll）：
//   - 它让 exe 的**导入表**里多出一条 MAGNIFICATION.dll —— 精简版/Server/N 版系统缺这个组件，
//     进程在加载阶段就弹「找不到 MAGNIFICATION.dll」，连启动都做不到；
//   - 它本身也只是 DWM 抓帧的一个包装。
//
// WGC 是 Windows 自带的正式抓帧 API（Win10 1803+），通过 COM 激活使用：
// 不产生任何静态导入；系统上没有/被策略禁用时只是这条管线不可用，程序照常启动。
// 自身窗口的排除用 WDA_EXCLUDEFROMCAPTURE（WGC 认它；DXGI 桌面复制不认），
// 所以遮罩可以保持「非挖洞」状态被拍不到 —— 这正是「抓长图时悬停看大图」需要的前提。
//
// 线程：WGC 的帧池是跨线程的，这里自带一份专用 D3D11 设备，不和 D2D 那边共用。
// 调用线程必须已初始化 COM（UI 线程 STA 可以，抓帧线程用 initApartment() 切 MTA）。

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <vector>
#include <cstring>
#include <algorithm>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

class WgcCapture
{
public:
	~WgcCapture() { destroy(); }

	// 抓帧线程用：切成 MTA（帧池是跨线程的）。返回 false 表示本机/本线程用不了 WGC。
	static bool initApartment()
	{
		try {
			winrt::init_apartment(winrt::apartment_type::multi_threaded);
			return true;
		}
		catch (...) {
			return false;
		}
	}
	static void uninitApartment()
	{
		try { winrt::uninit_apartment(); } catch (...) {}
	}

	// WDA_EXCLUDEFROMCAPTURE 在 2004(19041) 之前不可靠：老系统上调用会"成功"，
	// 但窗口会在抓到的画面里变成一整块黑（实测 18363）。口径与 App::supportsCaptureExclusion 一致。
	static bool supportsCaptureExclusion()
	{
		static const bool supported = []() {
			OSVERSIONINFOW vi{ sizeof(vi) };
			auto rtlGetVersion = (LONG(WINAPI*)(OSVERSIONINFOW*))GetProcAddress(
				GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
			return rtlGetVersion && rtlGetVersion(&vi) == 0 && vi.dwBuildNumber >= 19041;
			}();
		return supported;
	}

	// sel：虚拟屏幕坐标（物理像素）。exclude：要排除出画面的自身窗口（遮罩、工具条）。
	bool create(const RECT& sel, std::initializer_list<HWND> exclude)
	{
		destroy();
		sel_ = sel;

		// 专用设备：只需要 CopySubresourceRegion + Map
		D3D_FEATURE_LEVEL fl{};
		if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
			D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
			device_.GetAddressOf(), &fl, context_.GetAddressOf())))
			return false;

		HMONITOR mon = MonitorFromRect(&sel, MONITOR_DEFAULTTONEAREST);
		MONITORINFO mi{ sizeof(mi) };
		if (!mon || !GetMonitorInfoW(mon, &mi)) return false;
		monRect_ = mi.rcMonitor;

		try {
			auto interop = winrt::get_activation_factory<
				winrt::Windows::Graphics::Capture::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();

			winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{ nullptr };
			winrt::check_hresult(interop->CreateForMonitor(mon,
				winrt::guid_of<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>(),
				winrt::put_abi(item)));
			if (!item) return false;

			// D3D11 设备 → WinRT 设备
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
			if (FAILED(device_.As(&dxgiDevice))) return false;
			winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice rtDevice{ nullptr };
			winrt::check_hresult(::CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(),
				reinterpret_cast<::IInspectable**>(winrt::put_abi(rtDevice))));

			// 跨线程帧池 + 会话
			pool_ = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
				rtDevice,
				winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
				2, item.Size());
			session_ = pool_.CreateCaptureSession(item);

			// 先把自身窗口排除出画面，再开始抓帧（避免头几帧里带着遮罩）
			excluded_ = true;
			for (HWND hwnd : exclude) {
				if (!hwnd || !IsWindow(hwnd)) continue;
				if (!supportsCaptureExclusion()
					|| !SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE)) {
					excluded_ = false;
					continue;
				}
				owned_.push_back(hwnd);
			}

			// 光标不要进画面（长截图拼接不需要光标；与原来放大镜路径一致）
			try { session_.IsCursorCaptureEnabled(false); } catch (...) {}
			session_.StartCapture();
		}
		catch (...) {
			// 没有 WGC（老系统）、被策略禁用、或显示器不支持：当作这条管线不可用
			destroy();
			return false;
		}
		return true;
	}

	// 自身窗口是否真的被排除出画面。false 时调用方不能把遮罩恢复成非挖洞状态。
	bool ownWindowsExcluded() const { return excluded_; }

	std::vector<BYTE> capture(const RECT& sel, UINT timeoutMs = 150)
	{
		if (!session_ || !device_ || !context_) return {};

		winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame frame{ nullptr };
		const ULONGLONG deadline = GetTickCount64() + timeoutMs;
		while (!frame && GetTickCount64() < deadline) {
			try { frame = pool_.TryGetNextFrame(); } catch (...) { return {}; }
			if (!frame) Sleep(2);
		}
		if (!frame) return {};

		Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
		{
			auto access = frame.Surface().as<
				::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
			if (FAILED(access->GetInterface(IID_PPV_ARGS(tex.GetAddressOf())))) {
				frame.Close();
				return {};
			}
		}

		D3D11_TEXTURE2D_DESC desc{};
		tex->GetDesc(&desc);

		const int w = static_cast<int>((std::max)(1L, sel.right - sel.left));
		const int h = static_cast<int>((std::max)(1L, sel.bottom - sel.top));
		const int x = sel.left - monRect_.left;
		const int y = sel.top - monRect_.top;
		if (w <= 0 || h <= 0 || x < 0 || y < 0
			|| x + w > static_cast<int>(desc.Width) || y + h > static_cast<int>(desc.Height)) {
			frame.Close();
			return {};
		}

		if (!staging_ || stagingW_ != w || stagingH_ != h) {
			staging_.Reset();
			D3D11_TEXTURE2D_DESC sd{};
			sd.Width = static_cast<UINT>(w);
			sd.Height = static_cast<UINT>(h);
			sd.MipLevels = 1;
			sd.ArraySize = 1;
			sd.Format = desc.Format;
			sd.SampleDesc.Count = 1;
			sd.Usage = D3D11_USAGE_STAGING;
			sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			if (FAILED(device_->CreateTexture2D(&sd, nullptr, staging_.GetAddressOf()))) {
				frame.Close();
				return {};
			}
			stagingW_ = w;
			stagingH_ = h;
		}

		// 只把选区那一块搬下来（GPU 侧裁剪，不用整屏回读）
		const D3D11_BOX box{ static_cast<UINT>(x), static_cast<UINT>(y), 0,
			static_cast<UINT>(x + w), static_cast<UINT>(y + h), 1 };
		context_->CopySubresourceRegion(staging_.Get(), 0, 0, 0, 0, tex.Get(), 0, &box);

		D3D11_MAPPED_SUBRESOURCE map{};
		if (FAILED(context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &map))) {
			frame.Close();
			return {};
		}
		std::vector<BYTE> out(static_cast<size_t>(w) * h * 4);
		const size_t rowBytes = static_cast<size_t>(w) * 4;
		for (int r = 0; r < h; ++r)
			memcpy(out.data() + static_cast<size_t>(r) * rowBytes,
				static_cast<const BYTE*>(map.pData) + static_cast<size_t>(r) * map.RowPitch, rowBytes);
		context_->Unmap(staging_.Get(), 0);

		frame.Close();
		return out;
	}

	void destroy()
	{
		// 还原被我们改过 affinity 的窗口
		for (HWND hwnd : owned_) {
			if (hwnd && IsWindow(hwnd)) SetWindowDisplayAffinity(hwnd, WDA_NONE);
		}
		owned_.clear();
		excluded_ = false;

		if (session_) { try { session_.Close(); } catch (...) {} session_ = nullptr; }
		if (pool_) { try { pool_.Close(); } catch (...) {} pool_ = nullptr; }
		staging_.Reset();
		stagingW_ = stagingH_ = 0;
		context_.Reset();
		device_.Reset();
	}

private:
	RECT sel_{};
	RECT monRect_{};
	Microsoft::WRL::ComPtr<ID3D11Device> device_;
	Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_;
	int stagingW_{ 0 }, stagingH_{ 0 };
	winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool pool_{ nullptr };
	winrt::Windows::Graphics::Capture::GraphicsCaptureSession session_{ nullptr };
	std::vector<HWND> owned_;
	bool excluded_{ false };
};
