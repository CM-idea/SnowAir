#pragma once
#include <string>

namespace OcrBadge
{
	inline bool visible(bool modelInstalled, bool modelOutdated, bool runtimeInstalled, bool runtimeOutdated)
	{
		return (modelInstalled || modelOutdated) && (runtimeInstalled || runtimeOutdated);
	}

	// 更新时显示可升级到的目标版本，状态词放最前；正常时显示磁盘上实际安装的版本。
	inline std::wstring runtime(const std::wstring& title, const std::wstring& updatePrefix,
		const std::wstring& availableVersion, const std::wstring& installedVersion, bool outdated)
	{
		std::wstring text = title;
		const std::wstring& version = outdated ? availableVersion : installedVersion;
		if (!version.empty()) text += L" v" + version;
		return outdated ? updatePrefix + text : text;
	}

	inline std::wstring tier(const std::wstring& name, const std::wstring& updatePrefix, bool outdated)
	{
		return outdated ? updatePrefix + name : name;
	}
}
