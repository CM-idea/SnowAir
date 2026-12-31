#pragma once
#include <windows.h>
#include <dxgi.h>
#include <algorithm>
#include <vector>
#include "../compat/CComPtr.h"

// 录制侧的 DXGI 输出选择：CapVideo 与 MCP 录制共用，避免各自维护一份同样的枚举逻辑。
namespace CaptureTargets
{
	// 可能管着录制区域那块屏的 (适配器, 输出) 组合
	struct DupTarget
	{
		CComPtr<IDXGIAdapter1> ad;
		UINT output{ 0 };
		RECT mon{}; // 这块屏在虚拟桌面里的位置
	};

	// 按 DXGI 枚举顺序收集所有报告了 rect 所在那块屏的 (适配器, 输出)。
	// 原来 dp.ad / dp.nOutput 全是 0，意思是"默认适配器的第 0 个输出"：双显卡笔记本上
	// 默认适配器可能是独显而内屏挂在核显上，独显的 EnumOutputs(0) 直接失败；
	// 多显示器时也永远只录得到枚举出来的第一块屏。
	// 收成一个列表而不是直接挑一个，是因为混合显卡笔记本上独显和核显会同时报告同一块屏，
	// 而 DuplicateOutput 只在真正拥有这块屏的那个适配器上成立，另一个返回
	// DXGI_ERROR_UNSUPPORTED(0x887A0004) —— 光看 desc 分不出来，只能一个个试
	inline void CollectDupTargets(const RECT& rect, std::vector<DupTarget>& targets)
	{
		HMONITOR hMon = MonitorFromRect(&rect, MONITOR_DEFAULTTONEAREST);
		if (!hMon) return;
		CComPtr<IDXGIFactory1> factory;
		if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory)) || !factory) return;
		for (UINT i = 0;; ++i) {
			CComPtr<IDXGIAdapter1> ad;
			if (FAILED(factory->EnumAdapters1(i, &ad)) || !ad) break;
			for (UINT j = 0;; ++j) {
				CComPtr<IDXGIOutput> output;
				if (FAILED(ad->EnumOutputs(j, &output)) || !output) break;
				DXGI_OUTPUT_DESC desc{};
				if (FAILED(output->GetDesc(&desc)) || desc.Monitor != hMon) continue;
				targets.push_back({ ad, j, desc.DesktopCoordinates });
			}
		}
	}

	// 把桌面坐标的录制区域换算成某块屏的局部坐标 —— DesktopCapture 的裁剪是相对复制出来
	// 那张纹理算的，纹理原点是这块屏的左上角，不是虚拟桌面的原点。
	// 宽高的对齐要求见 startMp4 里的注释，平移之后得重新对一遍
	inline RECT ToLocalRect(const RECT& rect, const RECT& mon)
	{
		long l = std::max(rect.left, mon.left) - mon.left;
		long t = std::max(rect.top, mon.top) - mon.top;
		long r = std::min(rect.right, mon.right) - mon.left;
		long b = std::min(rect.bottom, mon.bottom) - mon.top;
		l = (l + 3) & ~3l;
		t = (t + 1) & ~1l;
		return { l, t, l + std::max(4l, (r - l) & ~3l), t + std::max(2l, (b - t) & ~1l) };
	}
}
