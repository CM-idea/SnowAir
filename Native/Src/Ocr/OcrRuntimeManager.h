#pragma once
#include "OcrPackVariant.h"
#include <functional>
#include <string>

class OcrRuntimeManager {
public:
	static OcrRuntimeManager& instance();
	bool isInstalled(OcrPackVariant v) const;
	// 已装但发布号不是当前内置版本（需要重新下载覆盖）
	bool hasOutdated(OcrPackVariant v) const;
	// 读取磁盘上实际安装的运行时发布号；未安装或标记缺失时为空。
	std::wstring installedVersion() const;
	// 当前客户端要求并可下载的运行时发布号。
	std::wstring availableVersion() const;
	void download(OcrPackVariant v,
		std::function<void(float)> progress,
		std::function<void(bool ok, std::wstring err)> done);
	/** 卸载：删除 PP-OCRv6 运行时目录（含老版本遗留的 RapidOCR/ONNX 依赖目录） */
	void uninstall(OcrPackVariant v);
private:
	OcrRuntimeManager() = default;
};
