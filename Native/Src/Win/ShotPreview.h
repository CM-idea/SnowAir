#pragma once
#include <windows.h>
#include <memory>
#include <string>
#include <vector>

// 停悬预览窗（历史记录页 / 剪切板面板共用同一套）：鼠标停在可预览的卡片上时，
// 在卡片旁边弹出大图（1:1）或文字气泡 / 文件卡片。窗口不抢焦点、鼠标穿透。
class ShotPreview
{
public:
	// gapLogical：预览窗与锚点（卡片 / 面板）之间的间距（逻辑像素），默认 8。
	explicit ShotPreview(float dpi, float gapLogical = 8.f);
	~ShotPreview();
	ShotPreview(const ShotPreview&) = delete;
	ShotPreview& operator=(const ShotPreview&) = delete;

	// cellScreen：被停悬卡片的屏幕矩形，预览贴在它右侧（放不下翻左侧）。
	void showImage(const std::wstring& path, int imgW, int imgH, const RECT& cellScreen);
	void showText(const std::wstring& text, const RECT& cellScreen);
	void showFiles(const std::vector<std::wstring>& files, const RECT& cellScreen);
	void hideNow();

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};
