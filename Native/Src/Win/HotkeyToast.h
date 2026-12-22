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
	static void dispose();

private:
	void onCreated() override;
	void layout() override;
	void showState(bool off);
	void hideNow();
	void paintToast();

private:
	Ling::Canvas* canvas_{ nullptr };
	Microsoft::WRL::ComPtr<IDWriteTextLayout> textLayout_;
	Microsoft::WRL::ComPtr<IDWriteTextLayout> iconLayout_;
	bool showing_{ false };
	bool muted_{ false };
	static constexpr UINT kHideTimerId{ 0x5A2C };
	static constexpr UINT kShowMs{ 1800 };
};
