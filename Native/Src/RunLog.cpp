#include "pch.h"
#include "RunLog.h"
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>
#include <algorithm>
#include <dxgi1_6.h>
#include <shellscalingapi.h>
#include <wrl/client.h>
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "shcore.lib")

namespace
{
	std::mutex g_mutex;
	std::ofstream g_out;
	std::wstring g_dir;
	std::wstring g_day;

	std::wstring localAppDataDir()
	{
		wchar_t buf[MAX_PATH]{};
		const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
		if (n > 0 && n < MAX_PATH) return buf;
		// 环境变量异常时退到临时目录，至少别让日志功能把程序卡住
		wchar_t tmp[MAX_PATH]{};
		const DWORD m = GetTempPathW(MAX_PATH, tmp);
		if (m > 0 && m < MAX_PATH) return tmp;
		return L".";
	}

	std::wstring logDirPath()
	{
		const std::wstring base = localAppDataDir();
		if (base.empty()) return {};
		std::filesystem::path p{ base };
		p.append(L"SnowAir");
		p.append(L"Logs");
		return p.wstring();
	}

	// 只在持锁时调用；目录只建一次。
	void ensureLogDirLocked()
	{
		if (!g_dir.empty()) return;
		g_dir = logDirPath();
		if (g_dir.empty()) return;
		std::error_code ec;
		std::filesystem::create_directories(g_dir, ec);
	}

	std::wstring todayStamp()
	{
		SYSTEMTIME st{};
		GetLocalTime(&st);
		wchar_t buf[24]{};
		swprintf_s(buf, L"%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
		return buf;
	}

	std::wstring logPathForDay(const std::wstring& day)
	{
		std::filesystem::path p{ g_dir };
		p.append(L"SnowAir-" + day + L".log");
		return p.wstring();
	}

	void pruneOldLogsLocked()
	{
		if (g_dir.empty()) return;
		std::error_code ec;
		const auto now = std::filesystem::file_time_type::clock::now();
		for (std::filesystem::directory_iterator it(g_dir, ec), end; !ec && it != end; it.increment(ec)) {
			std::error_code fec;
			if (!it->is_regular_file(fec)) continue;
			const auto path = it->path();
			std::wstring name = path.filename().wstring();
			for (auto& c : name) c = (wchar_t)towlower(c);
			if (name.rfind(L"snowair-", 0) != 0) continue;
			if (name.substr(name.size() - 4) != L".log") continue;
			const auto ft = it->last_write_time(fec);
			if (fec) continue;
			if (now - ft > std::chrono::hours(48)) {
				std::error_code rec;
				std::filesystem::remove(path, rec);
			}
		}
	}

	void writeLineLocked(const wchar_t* level, const std::wstring& message)
	{
		if (!g_out.is_open()) return;
		SYSTEMTIME st{};
		GetLocalTime(&st);
		std::wstring line;
		line.reserve(message.size() + 64);
		wchar_t ts[64]{};
		swprintf_s(ts, L"[%04d-%02d-%02d %02d:%02d:%02d.%03d] [%s] ",
			st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, level);
		line.append(ts);
		line.append(message);
		line.append(L"\r\n");

		const int need = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(),
			nullptr, 0, nullptr, nullptr);
		if (need <= 0) return;
		std::string utf8(static_cast<size_t>(need), '\0');
		WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(),
			utf8.data(), need, nullptr, nullptr);
		g_out.write(utf8.data(), (std::streamsize)utf8.size());
		g_out.flush();
	}

	bool openCurrentDayLocked(bool sessionHeader)
	{
		if (g_dir.empty()) return false;
		const std::wstring day = todayStamp();
		if (g_out.is_open() && day == g_day) return true;
		g_out.close();
		g_day = day;
		pruneOldLogsLocked();
		const std::filesystem::path path{ logPathForDay(day) };
		std::error_code sizeEc;
		const auto existingSize = std::filesystem::file_size(path, sizeEc);
		const bool newFile = sizeEc || existingSize == 0;
		g_out.open(path, std::ios::binary | std::ios::app);
		if (!g_out.is_open()) return false;
		if (newFile) {
			// 带 BOM：记事本 / 微信文件预览都能正确识别 UTF-8
			const char bom[] = "\xEF\xBB\xBF";
			g_out.write(bom, 3);
		}
		if (sessionHeader) {
			wchar_t exe[MAX_PATH]{};
			GetModuleFileNameW(nullptr, exe, MAX_PATH);
			writeLineLocked(L"I", wfmt(L"==== SnowAir session start pid=%lu exe=%s ====",
				(unsigned long)GetCurrentProcessId(), exe));
		}
		return true;
	}

	void logImpl(const wchar_t* level, const std::wstring& message)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		ensureLogDirLocked();
		if (!openCurrentDayLocked(false)) return;
		writeLineLocked(level, message);
	}

	bool processElevated()
	{
		HANDLE token = nullptr;
		if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
		TOKEN_ELEVATION elevation{};
		DWORD size = sizeof(elevation);
		const bool ok = GetTokenInformation(token, TokenElevation, &elevation,
			sizeof(elevation), &size) != 0;
		CloseHandle(token);
		return ok && elevation.TokenIsElevated != 0;
	}

	// 进程完整性级别（Low / Medium / High / System）。托盘图标由 Shell_NotifyIcon 注册：
	// Explorer 跑在 High 而本进程只是 Medium 时会被 UIPI 拒绝 → 能启动但托盘没有图标。
	// 写进启动日志，以后再遇到「打开没有图标」能一眼看清是不是完整性不匹配。
	std::wstring processIntegrity()
	{
		HANDLE token = nullptr;
		if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return L"unknown";
		DWORD size = 0;
		GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &size);
		std::vector<BYTE> buf(size);
		std::wstring result = L"unknown";
		if (size && GetTokenInformation(token, TokenIntegrityLevel, buf.data(), size, &size)) {
			const auto* label = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf.data());
			const DWORD count = *GetSidSubAuthorityCount(label->Label.Sid);
			const DWORD rid = count ? *GetSidSubAuthority(label->Label.Sid, count - 1) : 0;
			if (rid == SECURITY_MANDATORY_LOW_RID) result = L"low";
			else if (rid == SECURITY_MANDATORY_MEDIUM_RID) result = L"medium";
			else if (rid == SECURITY_MANDATORY_HIGH_RID) result = L"high";
			else if (rid >= SECURITY_MANDATORY_SYSTEM_RID) result = L"system";
			else result = wfmt(L"0x%lx", (unsigned long)rid);
		}
		CloseHandle(token);
		return result;
	}

	std::wstring windowsSummary()
	{
		OSVERSIONINFOW vi{};
		vi.dwOSVersionInfoSize = sizeof(vi);
		if (auto fn = (LONG(WINAPI*)(OSVERSIONINFOW*))GetProcAddress(
				GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")) {
			fn(&vi);
		}
		const wchar_t* name = vi.dwBuildNumber >= 22000 ? L"Windows 11"
			: (vi.dwBuildNumber > 0 ? L"Windows 10" : L"Windows");
		return wfmt(L"%s build %lu (%lu.%lu)", name,
			(unsigned long)vi.dwBuildNumber,
			(unsigned long)vi.dwMajorVersion, (unsigned long)vi.dwMinorVersion);
	}

	std::wstring archSummary(const SYSTEM_INFO& si)
	{
		const wchar_t* arch = L"unknown";
		switch (si.wProcessorArchitecture) {
		case PROCESSOR_ARCHITECTURE_AMD64: arch = L"x64"; break;
		case PROCESSOR_ARCHITECTURE_ARM64: arch = L"ARM64"; break;
		case PROCESSOR_ARCHITECTURE_INTEL: arch = L"x86"; break;
		case PROCESSOR_ARCHITECTURE_ARM: arch = L"ARM"; break;
		default: break;
		}
		return wfmt(L"%s, %lu logical cores", arch, (unsigned long)si.dwNumberOfProcessors);
	}

	std::wstring localeSummary()
	{
		wchar_t buf[LOCALE_NAME_MAX_LENGTH]{};
		if (GetUserDefaultLocaleName(buf, LOCALE_NAME_MAX_LENGTH) > 0) return buf;
		return L"unknown";
	}

	std::wstring dpiAwarenessSummary()
	{
		PROCESS_DPI_AWARENESS awareness{};
		if (SUCCEEDED(GetProcessDpiAwareness(nullptr, &awareness))) {
			switch (awareness) {
			case PROCESS_DPI_UNAWARE: return L"unaware";
			case PROCESS_SYSTEM_DPI_AWARE: return L"system";
			case PROCESS_PER_MONITOR_DPI_AWARE: return L"per-monitor";
			default: break;
			}
		}
		return L"unknown";
	}

	struct MonitorSummary
	{
		std::vector<std::wstring> lines;
	};

	BOOL CALLBACK collectMonitorSummary(HMONITOR monitor, HDC, LPRECT, LPARAM param)
	{
		auto* summary = reinterpret_cast<MonitorSummary*>(param);
		MONITORINFOEXW mi{};
		mi.cbSize = sizeof(mi);
		if (!GetMonitorInfoW(monitor, &mi)) return TRUE;
		UINT dpiX = 0, dpiY = 0;
		if (FAILED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY))) {
			dpiX = dpiY = 0;
		}
		const int percent = dpiX > 0 ? (int)(dpiX * 100 / 96) : 0;
		DEVMODEW mode{};
		mode.dmSize = sizeof(mode);
		const bool haveMode = EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &mode) != 0;
		const unsigned long modeW = haveMode ? (unsigned long)mode.dmPelsWidth
			: (unsigned long)(mi.rcMonitor.right - mi.rcMonitor.left);
		const unsigned long modeH = haveMode ? (unsigned long)mode.dmPelsHeight
			: (unsigned long)(mi.rcMonitor.bottom - mi.rcMonitor.top);
		const RECT& r = mi.rcMonitor;
		const RECT& w = mi.rcWork;
		summary->lines.push_back(wfmt(
			L"  #%d primary=%d monitor=%ld,%ld %ldx%ld work=%ld,%ld %ldx%ld "
			L"mode=%lux%lu@%luHz bpp=%lu orient=%lu dpi=%u (%d%%) device=%s",
			(int)summary->lines.size() + 1, (mi.dwFlags & MONITORINFOF_PRIMARY) ? 1 : 0,
			r.left, r.top, r.right - r.left, r.bottom - r.top,
			w.left, w.top, w.right - w.left, w.bottom - w.top,
			modeW, modeH, haveMode ? (unsigned long)mode.dmDisplayFrequency : 0ul,
			haveMode ? (unsigned long)mode.dmBitsPerPel : 0ul,
			haveMode ? (unsigned long)mode.dmDisplayOrientation : 0ul,
			dpiX, percent, mi.szDevice));
		return TRUE;
	}

	struct GpuSummary
	{
		std::vector<std::wstring> lines;
		int count{ 0 };
	};

	void collectGpuSummary(GpuSummary& summary)
	{
		Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
		if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) {
			summary.lines.push_back(L"  unavailable (DXGI factory creation failed)");
			return;
		}
		std::vector<LUID> seenLuid;
		std::vector<std::wstring> seenKeys;
		for (UINT i = 0;; ++i) {
			Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
			if (factory->EnumAdapters1(i, adapter.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
			if (!adapter) break;
			DXGI_ADAPTER_DESC1 desc{};
			if (FAILED(adapter->GetDesc1(&desc))) continue;
			// 某些虚拟显示器/驱动会把同一块卡枚举两次：同名同厂商同显存只记一条。
			// LUID 仍参与去重：真正的双卡即使型号相同、LUID 也不同。
			bool duplicate = false;
			for (const auto& seen : seenLuid) {
				if (seen.HighPart == desc.AdapterLuid.HighPart
					&& seen.LowPart == desc.AdapterLuid.LowPart) {
					duplicate = true;
					break;
				}
			}
			const std::wstring key = wfmt(L"%s|%04X|%04X|%llu", desc.Description,
				(unsigned)desc.VendorId, (unsigned)desc.DeviceId,
				(unsigned long long)(desc.DedicatedVideoMemory / (1024ull * 1024ull)));
			if (!duplicate && std::find(seenKeys.begin(), seenKeys.end(), key) != seenKeys.end())
				duplicate = true;
			if (duplicate) continue;
			seenLuid.push_back(desc.AdapterLuid);
			seenKeys.push_back(key);
			const bool software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
			const unsigned long long vramMb = (unsigned long long)(desc.DedicatedVideoMemory / (1024ull * 1024ull));
			++summary.count;
			summary.lines.push_back(wfmt(
				L"  #%u %s (vendor=0x%04X device=0x%04X, vram=%llu MB, %s)",
				summary.count, desc.Description, (unsigned)desc.VendorId, (unsigned)desc.DeviceId,
				vramMb, software ? L"software" : L"hardware"));
		}
		if (summary.lines.empty()) summary.lines.push_back(L"  none");
	}
}

namespace RunLog
{
	void init()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_out.is_open()) return;
		ensureLogDirLocked();
		if (g_dir.empty()) return;
		// openCurrentDayLocked 内部会做 prune，这里不要再调一次
		openCurrentDayLocked(true);
	}

	void shutdown()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (!g_out.is_open()) return;
		writeLineLocked(L"I", L"==== SnowAir session end ====");
		g_out.close();
	}

	void environment(int verMajor, int verMinor, int verPatch)
	{
		const ULONGLONG envTick = GetTickCount64();
		info(L"==== environment ====");
		info(wfmt(L"app: %d.%d.%d", verMajor, verMinor, verPatch));

		SYSTEM_INFO si{};
		GetNativeSystemInfo(&si);
		info(L"os: " + windowsSummary() + L", " + archSummary(si));

		MEMORYSTATUSEX mem{};
		mem.dwLength = sizeof(mem);
		if (GlobalMemoryStatusEx(&mem)) {
			info(wfmt(L"memory: %.1f GB total, %.1f GB available",
				(double)mem.ullTotalPhys / (1024.0 * 1024.0 * 1024.0),
				(double)mem.ullAvailPhys / (1024.0 * 1024.0 * 1024.0)));
		}
		info(wfmt(L"session: remote=%d elevated=%d integrity=%s",
			GetSystemMetrics(SM_REMOTESESSION) ? 1 : 0, processElevated() ? 1 : 0,
			processIntegrity().c_str()));
		info(L"locale: " + localeSummary());

		const UINT systemDpi = GetDpiForSystem();
		info(L"dpi awareness: " + dpiAwarenessSummary());
		info(wfmt(L"dpi: system=%u (%d%%)", systemDpi, systemDpi > 0 ? (int)(systemDpi * 100 / 96) : 0));
		info(wfmt(L"virtual screen: %d,%d %dx%d",
			GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
			GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN)));

		MonitorSummary monitors;
		EnumDisplayMonitors(nullptr, nullptr, collectMonitorSummary, reinterpret_cast<LPARAM>(&monitors));
		info(wfmt(L"monitors: %d", (int)monitors.lines.size()));
		for (const auto& line : monitors.lines) info(line);

		GpuSummary gpus;
		const ULONGLONG gpuTick = GetTickCount64();
		collectGpuSummary(gpus);
		const ULONGLONG gpuMs = GetTickCount64() - gpuTick;
		info(wfmt(L"gpus: %d", gpus.count));
		for (const auto& line : gpus.lines) info(line);
		info(wfmt(L"environment: done (+%llu ms, gpus +%llu ms)",
			(unsigned long long)(GetTickCount64() - envTick), (unsigned long long)gpuMs));
	}

	void info(const std::wstring& message) { logImpl(L"I", message); }
	void warn(const std::wstring& message) { logImpl(L"W", message); }
	void error(const std::wstring& message) { logImpl(L"E", message); }

	std::wstring dir()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		ensureLogDirLocked();
		return g_dir;
	}
}
