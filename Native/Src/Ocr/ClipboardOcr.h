#pragma once
#include <string>

// 已识别过（成功或确认无字）的隐藏标记；存在 searchTags 里，不显示。
inline constexpr wchar_t kClipboardOcrMarker[] = L"\x01ocr";

// 「图片自动识别」后台通道：
//   · 只处理新复制的一张图片（由剪贴板写入路径 enqueue），不扫描历史；
//   · 有轻量 PP-OCRv6 模型就用它，没有就回退系统 OCR；
//   · OCR 结果只提炼隐藏搜索标签（身份证 / 银行卡 / 银联），不保存全文、卡号或身份证号。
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
