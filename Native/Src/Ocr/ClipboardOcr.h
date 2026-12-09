#pragma once
#include <string>

// 已识别过（成功或确认无字）的隐藏标记；存在 searchTags 里，不显示。
inline constexpr wchar_t kClipboardOcrMarker[] = L"\x01ocr";

// 「图片自动识别」后台通道：
//   · 只处理新复制 / 新截图的图片（由写入路径 enqueue），不扫描历史；
//   · 优先用设置里选中的模型档位，另一档兜底，都没有就回退系统 OCR；
//   · OCR 结果只写进隐藏搜索数据（特征标签 + 全文索引），不显示、不复制。
class ClipboardOcr
{
public:
	static ClipboardOcr& instance();
	void enqueue(const std::wstring& id, const std::wstring& path, bool hasQr, bool history = false);
	void dispose();
private:
	ClipboardOcr();
	~ClipboardOcr();
	ClipboardOcr(const ClipboardOcr&) = delete;
	ClipboardOcr& operator=(const ClipboardOcr&) = delete;
	struct Impl;
	Impl* impl_;
};
