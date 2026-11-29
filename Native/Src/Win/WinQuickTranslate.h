#pragma once
#include <include/Ling.h>
#include <Windows.h>
#include <memory>
#include <string>

class WinSettingQuickTranslate;
class QuickTipWindow;

// 快捷翻译浮层（默认全局热键 Alt+C，与剪切板浮层 Alt+V 同一套窗口模型）：
//   · 独立置顶小窗（360×520，与剪切板同尺寸），贴在光标的**右上角**；可拖边/拖角缩放
//     （无原生边框，6px 边缘自定义命中；只在本次呼出内有效，下次呼出回到默认大小）；展开翻译历史时
//     窗口加宽到 550（180 历史卡 + 10 缝 + 360 正文卡）：默认向右加宽，右侧没空间才向左；
//     正文位置不动；淡入淡出与剪切板一致；
//   · 标题栏：绿 LOGO +「SnowAir 快捷翻译」/ 翻译历史 + 窗口固定 + 关闭，空白处可拖动；
//   · 标题栏下是语言切换，中间消息区，底部与设置页「快捷翻译」同款输入框；
//   · 呼出时若前台另有选中的文字，直接送进对话并翻译（UIA 优先，读不到时模拟一次 Ctrl+C 兜底）；
//   · 关闭：标题栏 ×、Esc、点浮层外、再按一次热键；「窗口固定」后点外 / 其它热键都不收，
//     固定状态持久化（features.quickTranslatePinned）。
class WinQuickTranslate : public Ling::WinBase
{
public:
	~WinQuickTranslate();

	// 全局热键入口：已打开就关掉，否则以光标旁展开
	static void toggle();
	static void closeIfOpen();
	static void closeIfOpenUnlessPinned();
	static bool isOpen();

private:
	WinQuickTranslate();

	void onCreated() override;

	// —— 窗口生命周期 ——
	void OpenPanel();
	void ShowNearCursor();
	// 历史卡展开/收起：只在开始/结束时一次性加宽/收回窗口，正文卡位置保持不动
	void SetHistoryLayout(bool expanded, float extraLogical);
	// 拖边/拖角缩放（无原生边框：自己接管边缘命中，保留圆角卡片外观）
	int EdgeAt(POINT pos) const;
	void StartResize(int edge);
	void UpdateResize();
	void EndResize();
	void RequestClose(bool restoreFocus);
	void StartFadeIn();
	void StartFadeOut(bool restoreFocus);
	void DoClose(bool restoreFocus);
	void ActivateForInput(bool focusInput);
	void RestorePreviousFocus();
	void InstallHooks();
	void UninstallHooks();
	void TogglePin();
	void RefreshPinButton();
	// 标题栏按钮的悬停提示（与剪切板同一套气泡）
	void updateTip(POINT pos);
	void hideTip();

	// —— 呼出时的选区读取 ——
	void ProbeSelection();
	void StepCaptureFallback();
	void SubmitCaptured(const std::wstring& text);
	bool IsImeComposing() const;

	static LRESULT CALLBACK KeyboardHookProc(int code, WPARAM wParam, LPARAM lParam);
	static LRESULT CALLBACK MouseHookProc(int code, WPARAM wParam, LPARAM lParam);

private:
	unsigned long long uid_{ 0 };
	Ling::Node* titleBar_{ nullptr };
	Ling::Button* histBtn_{ nullptr };   // 标题栏里的「翻译历史」展开按钮（在窗口固定左边）
	Ling::Button* pinBtn_{ nullptr };
	Ling::Button* closeBtn_{ nullptr };
	WinSettingQuickTranslate* page_{ nullptr };

	// 悬停提示气泡（懒创建；面板关闭时随之销毁）
	std::unique_ptr<QuickTipWindow> tip_;
	std::wstring tipText_;
	RECT tipAnchor_{};
	// 点过标题栏按钮后先别急着再弹：直到光标离开这三个按钮再允许显示，
	// 否则点击过程中的 mousedown / 布局刷新会把气泡 hide→show 闪一下。
	bool tipDismissed_{ false };
	Ling::Button* tipDismissedBtn_{ nullptr };
	ULONGLONG tipSuppressUntil_{ 0 };   // 点击后的一小段静默期，避开布局刷新引发的假 mouse move

	// 窗口锚点：正文（360 宽）左上角的屏幕坐标。展开历史侧栏时窗口向左长宽，
	// 正文位置保持不变；拖动窗口时同步更新。
	int baseX_{ 0 };
	int baseY_{ 0 };
	float extraLogical_{ 0.f };   // 当前侧栏额外占用的逻辑宽度（侧栏 + 缝）
	bool historyOnRight_{ true }; // 历史卡在正文右侧（右侧放不下时翻到左侧）

	bool pinned_{ false };
	bool closeQueued_{ false };
	bool activated_{ false };
	bool fadeIn_{ true };
	float fadeValue_{ 1.f };
	bool pendingRestoreFocus_{ false };

	bool titleDragging_{ false };
	POINT titleDragStart_{};
	int titleDragWinX_{ 0 };
	int titleDragWinY_{ 0 };

	bool resizing_{ false };
	int resizeEdge_{ 0 };          // 1 左 / 2 右 / 4 上 / 8 下（可组合成角）
	POINT resizeStart_{};
	RECT resizeStartRect_{};

	HWND prevForeground_{ nullptr };

	// 选区兜底：等热键修饰键松开 → 模拟 Ctrl+C → 读剪贴板
	enum class CaptureStage { None, WaitModifiers, WaitClipboard };
	CaptureStage captureStage_{ CaptureStage::None };
	ULONGLONG captureStart_{ 0 };
	ULONGLONG modsUpAt_{ 0 };   // 第一次观察到修饰键全部松开的时刻（用于 40ms 稳定窗口）
	DWORD captureSeq_{ 0 };

	static HHOOK keyHook_;
	static HHOOK mouseHook_;
	static WinQuickTranslate* hookOwner_;
};
