#pragma once
// OCR 插件安装流程共用的小工具：多镜像下载、隐藏解压、递归找文件。
// 模型包（OcrModelManager）与运行时（OcrRuntimeManager）都从 lw.PPOCR.C 的 GitHub Release
// 取 zip，流程一样，所以抽到一处。只被 .cpp 包含，且调用方先包含 pch.h。
#include "../Net/HttpClient.h"
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

namespace OcrPackFetch {

	// GitHub 直链及多个加速镜像：部分网络环境下镜像可能整体不可用，依次尝试后回退到直链。
	inline std::vector<std::wstring> githubMirrors(const std::wstring& url)
	{
		const wchar_t* prefixes[] = {
			L"https://gh-proxy.com/",
			L"https://gh.llkk.cc/",
			L"https://ghfile.geekertao.top/",
			L"https://gh.jasonzeng.dev/",
			L"https://ghfast.top/",
			L"https://ghproxy.net/",
		};
		std::vector<std::wstring> out;
		for (auto p : prefixes) out.push_back(std::wstring(p) + url);
		out.push_back(url);
		return out;
	}

	// 镜像可能返回 200 + HTML 错误页，或连接中断留下半截文件：两种都解不开，
	// 先在这里判掉，换下一个镜像。
	inline bool looksLikeZip(const std::filesystem::path& file)
	{
		std::error_code ec;
		const auto size = std::filesystem::file_size(file, ec);
		if (ec || size < 1024 * 1024) return false;   // 最小的包也有 7MB，1MB 以下必是错误页
		std::ifstream in(file, std::ios::binary);
		if (!in) return false;
		char sig[4]{};
		in.read(sig, 4);
		if (in.gcount() != 4) return false;
		const bool head = sig[0] == 'P' && sig[1] == 'K'
			&& ((sig[2] == 3 && sig[3] == 4)    // 普通 zip
				|| (sig[2] == 5 && sig[3] == 6) // 空 zip
				|| (sig[2] == 7 && sig[3] == 8)); // 分卷/流式头
		if (!head) return false;
		// 再找文件尾的中央目录结束标记（PK\x05\x06），半截下载/被截断的 zip 会缺它
		const uintmax_t tailLen = (std::min)(size, (uintmax_t)66000);
		in.seekg(-(std::streamoff)tailLen, std::ios::end);
		std::string tail((size_t)tailLen, '\0');
		in.read(tail.data(), (std::streamsize)tail.size());
		tail.resize((size_t)in.gcount());
		return tail.find("PK\x05\x06", 0, 4) != std::string::npos;
	}

	// 依次尝试各地址，任一成功即返回；下到的不是完整 zip 时删掉并换下一个地址。
	inline bool tryDownload(const std::vector<std::wstring>& urls, const std::filesystem::path& dest,
		std::function<void(float)> progress)
	{
		for (const auto& u : urls) {
			if (!SnowHttp::downloadFile(u, dest, [&](uint64_t got, uint64_t total) {
				if (progress && total) progress((float)got / (float)total);
			}))
				continue;
			if (looksLikeZip(dest)) return true;
			std::error_code ec;
			std::filesystem::remove(dest, ec);
			if (progress) progress(0.f);
		}
		return false;
	}

	// 隐藏窗口执行命令；到 timeoutMs 直接终止，避免超时后进程仍在后台写文件。
	inline bool runHidden(const std::wstring& cmdLine, DWORD timeoutMs = 600000)
	{
		STARTUPINFOW si{ .cb = sizeof(si) };
		PROCESS_INFORMATION pi{};
		std::wstring cmd = cmdLine;
		if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
			nullptr, nullptr, &si, &pi))
			return false;
		const DWORD wait = WaitForSingleObject(pi.hProcess, timeoutMs);
		DWORD code = 1;
		if (wait == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		return wait != WAIT_TIMEOUT && code == 0;
	}

	// PowerShell 单引号字符串里，路径带 ' 时要写成两个单引号（用户名里偶见）
	inline std::wstring psQuote(std::wstring s)
	{
		std::wstring out;
		out.reserve(s.size() + 8);
		for (wchar_t c : s) {
			if (c == L'\'') out += L"''";
			else out += c;
		}
		return out;
	}

	// 解压 zip 到 dir：优先系统 tar.exe（绝对路径，不依赖 PATH，且比 Expand-Archive 快）；
	// 不可用再回落 PowerShell，同样用绝对路径（PATH 里可能没有 WindowsPowerShell）。
	inline bool extractZip(const std::filesystem::path& zip, const std::filesystem::path& dir)
	{
		std::error_code ec;
		std::filesystem::create_directories(dir, ec);

		wchar_t sys[MAX_PATH]{};
		const UINT sysLen = GetSystemDirectoryW(sys, MAX_PATH);
		const std::filesystem::path sysDir = (sysLen > 0) ? std::filesystem::path(sys) : std::filesystem::path{};
		if (sysDir.empty()) return false;

		auto tar = sysDir / L"tar.exe";
		if (std::filesystem::is_regular_file(tar, ec)) {
			std::wstring cmd = L"\"" + tar.wstring() + L"\" -xf \"" + zip.wstring()
				+ L"\" -C \"" + dir.wstring() + L"\"";
			if (runHidden(cmd)) return true;
		}

		// 回落：Expand-Archive（绝对路径调用，路径里的单引号做转义）
		auto ps = sysDir / L"WindowsPowerShell" / L"v1.0" / L"powershell.exe";
		if (std::filesystem::is_regular_file(ps, ec)) {
			std::wstring cmd = L"\"" + ps.wstring() + L"\" -NoProfile -NonInteractive -Command \""
				L"Expand-Archive -LiteralPath '" + psQuote(zip.wstring()) + L"' -DestinationPath '"
				+ psQuote(dir.wstring()) + L"' -Force\"";
			if (runHidden(cmd)) return true;
		}
		return false;
	}

	// 递归找文件名匹配、且路径含 need 的第一个文件（need 为空则不筛选目录）
	inline std::filesystem::path findFile(const std::filesystem::path& root,
		const std::wstring& name, const std::wstring& need)
	{
		std::error_code ec;
		for (auto it = std::filesystem::recursive_directory_iterator(root, ec);
			it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
			if (ec) break;
			if (!it->is_regular_file(ec)) continue;
			if (_wcsicmp(it->path().filename().c_str(), name.c_str()) != 0) continue;
			if (!need.empty() && it->path().wstring().find(need) == std::wstring::npos) continue;
			return it->path();
		}
		return {};
	}

} // namespace OcrPackFetch
