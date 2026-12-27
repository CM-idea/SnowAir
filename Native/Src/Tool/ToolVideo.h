#pragma once
#include <include/Ling.h>
#include "ToolbarTheme.h"
#include "ToolbarWindow.h"

class WinCap;
// 录屏工具条（单一布局）：
// 拖拽 | 穿透 | 播放/暂停 | 时间 | 音频 | 麦 | 矩形…橡皮 | 撤销 | GIF | 保存 | 取消 | 完成
class ToolVideo : public ToolbarWindow
{
public:
	ToolVideo(WinCap* win);
	~ToolVideo();
	bool onSaveKey(bool toClipboard);
	// —— 「系统按键」用：与点击该按钮**共用同一段实现**（按钮的 onClick 也调用此处，不要重复实现）——
	void cmdTogglePierce() { togglePierce(); }
	void cmdToggleRecord() { togglePlayPause(); }
	void cmdToggleGif() { onGifClick(); }
	void cmdToggleSystemAudio();
	void cmdToggleMic();
	// —— 「系统按键」用：绘图工具命令键。录屏阶段的绘图工具在本条工具条上（非截图条），
	//    故工具键与工具循环必须走这里。——
	void cmdAnnotTool(const std::wstring& id);   // 选中某件绘图工具（等同点击该按钮）
	void cycleAnnotTool();                       // 工具循环（Tab）
	void updateUndoEnabled();
	void cancelAnnotSelect();
	void syncPierce(bool on);
	// 「这颗按钮在不在本栏上」：被「工具栏外观」删掉的槽位根本不会建控件。
	// 命令键 = 点那颗按钮 —— 只看这一点，不看工具条此刻是否收起 / 被快捷键藏起来
	//（栏的显隐和按键是两码事）。
	bool slotPresent(const std::wstring& slot) const;
	float getBtnCenterX() const;
	const std::wstring& curAnnotId() const { return curAnnotId_; }
private:
	void onCreated() override;
	void onDpiAdopted() override;
	void drawChrome(ID2D1DeviceContext* ctx) override;
	void buildBar();
	void makeSlot(const std::wstring& id);          // 按槽位 id 建一个控件（分隔符走 makeSpliter）
	std::vector<std::wstring> resolveSlots() const; // 运行时槽位顺序（自定义布局优先）
	void onTimerCB(UINT id);
	void togglePlayPause();
	void togglePierce();
	void startRecord();
	void setPaused(bool on);
	void saveFile();
	void finishRecord(bool toClipboard);
	// 录屏入历史：历史只记视频路径，封面取收工这一刻的选区画面
	static void addRecordHistory(WinCap* win, const std::wstring& path, int durationSec);
	void updateTimerText();
	void updateGifIcon();
	void applyToggleStyle(Ling::Button* btn, bool selected);
	void applyAnnotSelect(const std::wstring& id);
	void onAnnotClick(const std::wstring& id);
	void onGifClick();
	void updateAudioButtons();
	Ling::Button* makeIconBtn(const std::wstring& code, const std::wstring& id = L"");
	Ling::Node* makeSpliter();
	float iconSideInset() const;
	float dragMarginRight() const;
	float contentPadRight() const;
	float contentWidth() const;
	void refreshSize();
	void onDragDown(POINT pos, bool isRight);
	void onDragMove(POINT pos);
	void onDragUp(POINT pos, bool isRight);
	// —— 工具栏贴边（与基本功能 → 演示组共用设置）——
	// 只有手动拖动后松手贴近屏幕上/下边缘才触发；吸附在 onDragUp 立即完成，
	// 自动隐藏下面用 peek 状态：藏到边缘外，鼠标移到露出的边上滑出，移开再缩回。
	void peekCollapse();
	void peekReveal();
	void schedulePeekCollapse();
	enum class PeekEdge { None, Top, Bottom };
	PeekEdge peekEdge_{ PeekEdge::None };
	bool peekHidden_{ false };
	bool dragMoved_{ false };
	static constexpr UINT peekTimerId{ 101 };
	static constexpr int peekStripPx{ 4 };          // 缩进后露出的条高（逻辑像素）
	static constexpr UINT peekHideDelayMs{ 150 };   // 鼠标移出后多久缩回
	static constexpr float defaultSnapRadiusPx{ 24.f };   // 靠近选框默认位置多少逻辑像素时磁吸
private:
	void beginRecordFinish();
	WinCap* win;
	bool dpiChanged{ false };
	bool draggingBar{ false };
	POINT dragMouseScreen{};
	int dragWinX{ 0 }, dragWinY{ 0 };

	Ling::Button* dragHandle{ nullptr };
	Ling::Button* btnPierce{ nullptr };
	Ling::Button* btnPlay{ nullptr };
	Ling::Button* btnAudio{ nullptr };
	Ling::Button* btnMic{ nullptr };
	Ling::Button* btnGif{ nullptr };
	Ling::Button* btnUndo{ nullptr };
	Ling::Label* timerLabel{ nullptr };
	std::vector<Ling::Button*> annotBtns;
	std::wstring curAnnotId_;
	int selectIndex{ 0 }; // 0=mp4 1=gif
	int totalSeconds{ 0 };
	// 开录 1 秒后把工作集里的空闲页换出去一次（采集/编码缓冲已分配、开场截图已释放）
	bool trimmedAfterStart_{ false };
	bool selectSpeaker{ true }, selectMic{ false };
	bool isRecording{ false };
	bool isPaused{ false };
	bool pierceOn{ false };
	static constexpr float btnSize{ 42.f };
	static constexpr float toolbarRadius{ ToolbarTheme::borderRadius };
	static constexpr float hoverRadius{ ToolbarTheme::hoverRadius };
	static constexpr float hoverInset{ 4.f };
	static constexpr float timerW{ 56.f };
	static constexpr UINT tickTimerId{ 100 };
};
