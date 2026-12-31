#pragma once
#include <include/Ling.h>
#include <d2d1_1.h>
#include <dwrite_3.h>
#include <wrl/client.h>

// 全局热键开关的右下角提示：深色圆角胶囊 + 图标 + 文字，短暂显示后自动收起。
// 不抢焦点、鼠标穿透；非全屏只弹提示不发声，全屏前台窗口只播放提示音不弹提示。
class HotkeyToast : public Ling::WinBase
{
public:
	HotkeyToast();
	~HotkeyToast();

	// off=true：已停用热键（关闭图标）；false：已开启热键（完成图标）。
	// 非全屏只显示窗口提示；全屏只播放系统默认提示音，二选一。
	static void notify(bool off);
	// 通用文字提示，复用同一套 Toast 外观/位置；success=false 用关闭图标和强调色。
	static void notifyText(const std::wstring& text, bool success = true);
	static void dispose();

private:
	void onCreated() override;
	void layout() override;
	void showState(bool off);
	void showMessage(const std::wstring& text, bool success);
	void hideNow();
	void paintToast();

private:
	Ling::Canvas* canvas_{ nullptr };
	Microsoft::WRL::ComPtr<IDWriteTextLayout> textLayout_;
	Microsoft::WRL::ComPtr<IDWriteTextLayout> iconLayout_;
	bool showing_{ false };
	bool muted_{ false };
	static constexpr UINT kHideTimerId{ 0x5A2C };
	static constexpr UINT kShowMs{ 1000 };
};

// 录屏结束后的右下角保存指示：编码封装的最终耗时不可预知，使用进度条与百分比
// 明确告诉用户后台仍在工作；不抢焦点、鼠标穿透，且不会被录进正在收尾的视频。
class RecordSaveToast : public Ling::WinBase
{
public:
	// likelyLong：录制时长是否已达到所选视频/动图编码方式的慢收尾阈值。
	// 未达到的最快收尾不弹提示；达到则从保存一开始立即显示。
	static void showSaving(bool likelyLong);
	static void completeSaving();
	static void hideSaving();
	static void dispose();
	~RecordSaveToast();

private:
	RecordSaveToast();
	void onCreated() override;
	void layout() override;
	void showNow();
	void paintToast();
	void updateProgress();

private:
	Ling::Canvas* canvas_{ nullptr };
	Microsoft::WRL::ComPtr<IDWriteTextLayout> titleLayout_;
	Microsoft::WRL::ComPtr<IDWriteTextLayout> percentLayout_;
	bool showing_{ false };
	bool success_{ false };
	float opacity_{ 1.f };
	float successMix_{ 0.f };
	bool highResTimer_{ false };
	ULONGLONG startedMs_{ 0 };
	ULONGLONG successStartedMs_{ 0 };
	ULONGLONG pendingSinceMs_{ 0 };
	float percentSlotWidth_{ 0.f };
	int percent_{-1};
	int successPercentFrom_{ 100 };
	static constexpr UINT kTickTimerId{ 0x5A2D };
	static constexpr float kSuccessMs{ 700.f };
	static constexpr float kSuccessTintMs{ 180.f };
	static constexpr float kSuccessFadeOutMs{ 180.f };
};
