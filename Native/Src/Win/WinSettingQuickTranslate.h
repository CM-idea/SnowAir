#pragma once
#include <include/Ling.h>
#include <functional>
#include "SettingWidgets.h"

struct DictEntry;

/**
 * 快捷翻译 (Section 1)：
 *   输入/粘贴文本 → 选源语言与目标语言 → 立即翻译；带翻译历史侧栏（本地持久化）。
 *   翻译引擎只使用非 AI 的在线免费接口（微软/谷歌/Yandex/有道）与离线 Bergamot。
 */
class WinSettingQuickTranslate : public Ling::Node
{
public:
	// compact = 浮层模式：隐藏历史侧栏与展开按钮、收紧内边距、缩窄语言下拉与气泡宽度；
	// 设置页仍用默认（false）保持原样。
	WinSettingQuickTranslate(Ling::WinBase* parent, bool compact = false);
	~WinSettingQuickTranslate();
	// —— 浮层入口（WinQuickTranslate 用）——
	void focusInput();                              // 激活窗口后把焦点交给输入框
	void submitText(const std::wstring& text);      // 外部文字（热键取到的选区）直接翻译
	bool busy() const { return anyBusy(); }
	// 语言/服务下拉与页面同属一个 HWND；宿主 Esc 只收下拉，不关闭整个快捷翻译面板。
	bool hasOptionsPopup() const { return optionsPopup != nullptr || optionsPopupTop != nullptr; }
	void dismissOptionsPopup() { hideOptionsBox(); restoreFocusAfterPopup(); }
	// 浮层模式：历史卡展开/收起时通知宿主（expanded, extraLogical = 卡宽 + 与正文的缝）。
	// 宿主只在开始/结束时**一次性**调整窗口宽度；动画期间窗口不动，正文卡因此不会抖动/闪烁。
	std::function<void(bool expanded, float extraLogical)> onHistoryLayout;
	// 历史卡开合（图标同步）：浮层的展开按钮在标题栏里，图标由宿主按这个状态切换
	std::function<void(bool open)> onHistoryToggled;
	void toggleHistoryFromHost() { toggleHistory(); }
	bool historyOpen() const { return histOpen; }
	// 历史卡在正文右边（浮层默认）还是左边（右边放不下时）
	void setHistoryOnRight(bool on);
	// 浮层正文卡宽度（窗口拖边/拖角缩放时同步；设置页忽略）
	void setChatWidth(float w);
	// 浮层模式：右侧正文卡顶部的空槽，宿主把标题栏（LOGO / 固定 / 关闭）塞进来，
	// 这样标题栏只属于正文卡，左侧历史卡从顶部就是独立的一张卡。
	Ling::Node* chromeSlot() const { return chromeSlot_; }
private:
	// —— 语言选项弹层 ——
	// maxRows > 0：弹层只露这么多行，其余滚轮查看（语言栏用：语种多、还要能搜）。
	// searchable：顶部加搜索框，输入即按语言名 / 拼音首字母 / 语种代码过滤。
	void showOptionsBox(Ling::Button* anchor, const std::vector<std::wstring>& options,
		int current, float boxW, std::function<void(int)> onPick,
		int maxRows = 0, bool searchable = false,
		const std::wstring& placeholder = L"",
		const std::vector<std::wstring>& searchKeys = {});
	void hideOptionsBox();
	// 再次点击当前展开下拉的触发按钮：收起并把焦点还回原处。true=这次点击已处理。
	bool closeOptionsBoxFor(Ling::Button* btn);
	// 弹层（带搜索框）会把键盘焦点接到自己身上：关闭后把焦点还给宿主；
	// 浮层模式再把输入框重新聚焦，用户可以接着打字。
	void restoreFocusAfterPopup();
	// —— 翻译主面板 ——
	void buildTranslateTab(Ling::Node* p);
	void refreshTopBar();                 // 同步源/目标语言按钮文本
	void ensureTargetWhenSrcZh();         // 源为中文/自动识别时把目标纠到英语
	void refreshProviderBtn();            // 同步翻译服务下拉按钮文本
	void showLangBox(Ling::Button* btn, bool target);
	void showProviderBox(Ling::Button* btn);
	void showToneBox(Ling::Button* btn);       // 微软翻译语气下拉
	void updateToneDdl();                    // 按当前服务显示/隐藏并刷新语气值
	void doTranslate(const std::wstring& text);
	Ling::Node* appendBubble(const std::wstring& role, const std::wstring& text, bool loading = false);
	void appendCopyButton(Ling::Node* bubble, const std::wstring& text);   // 在译文气泡右侧加复制按钮
	// —— 字典模式（单击译文英文单词，于该条下方展开释义）——
	bool dictModeOn() const;
	void buildResultContent(Ling::Node* bubble, Ling::Node* block, const std::wstring& text);   // 词元流 + 隐藏释义卡
	Ling::Label* makeSelectableText(Ling::Node* parent, const std::wstring& text,
		float fontSize, uint32_t color);
	void appendWrappedText(Ling::Node* bubble, const std::wstring& text, uint32_t color);
	void onDictTextClicked(Ling::Node* block, Ling::Label* box, int textIndex);
	void onDictWordClicked(Ling::Node* block, Ling::Label* box,
		int start, int end, const std::wstring& word, int index);
	Ling::Node* makeDictCard(Ling::Node* block);   // 在该条消息下方新建释义卡
	void setWordActive(Ling::Label* box, int start, int end, bool active);   // 选中的词变绿
	void fillDictCard(Ling::Node* card, const DictEntry& e);
	void resetDictState();                // 消息列表重建时清掉选中态
	void scrollToBottom();
	void syncFollowFromScroll();          // 用户滚动后更新“是否跟随最新”
	void layout() override;
	void clearMessageView();
	void renderCurrentSession(bool scrollBottom = true);
	bool isRequestPending(int reqId) const;
	void startTranslatingAnimation();
	void stopTranslatingAnimation();
	void animateTranslating();
	void reflowMessages();
	void installCursorHandler();
	void updateCursor(bool* handled);
	void updateWelcome();                 // 无记录时显示居中提示语
	void updateSendBtn();                 // 发送按钮：无输入或当前服务正在翻译时置灰，否则绿底白图标
	bool canSendNow();                    // 现在能不能发送（有输入 + 当前服务不在翻）
	// —— 输入框撤销 / 重做 ——
	void setInputTextProgrammatic(const std::wstring& text, bool clearHistory);
	void applyInputHistory(bool redo);
	bool handleInputHistoryShortcut(UINT key);
	void defer(std::function<void()> fn);
	// —— 历史侧栏 ——
	void toggleHistory();
	void animateHistory();                // onTimer 单帧步进侧栏宽度
	void refreshHistoryList();
	void deleteSession(const std::wstring& id);
	void loadSessions();
	void loadSession(const std::wstring& id);
	void saveSessions();
	void clearSessions();
	void startNewSession();
	// —— 工具 ——
	static std::wstring trim(std::wstring s);
	struct Session;
	Session* currentSession();
	static std::wstring newId();
private:
	bool compact_{ false };      // 浮层模式（见公开构造函数注释）
	float bubbleMaxW_{ 340.f };  // 气泡最大逻辑宽度：设置页 340、浮层 280（360 宽面板）
	float histW_{ 200.f };       // 历史侧栏展开宽度：设置页 200、浮层 150
	float histGap_{ 16.f };      // 侧栏与正文之间的缝：设置页 16、浮层 10
	Ling::Node* chromeSlot_{ nullptr };   // 浮层：正文卡顶部的标题栏槽（设置页为空）
	Ling::Node* rightCol_{ nullptr };     // 浮层：正文卡（固定宽度 chatW_）
	float chatW_{ 360.f };                // 浮层正文卡宽度
	Ling::Node* host_{ nullptr };         // buildTranslateTab 的根（浮层里用于切 Row / RowReverse）
	bool histOnRight_{ false };           // 历史卡在正文右侧（RowReverse）
	// 下拉是宿主窗口内的绝对定位层，搜索框直接使用真实键盘焦点和 IME。
	std::unique_ptr<SettingUi::InlinePopup> optionsPopup;
	// 非搜索型下拉用独立顶层窗承载：默认贴着触发按钮向下展开，屏幕底部放不下才上翻。
	// 宿主窗口自身的底部边界不能限制它，否则位于页面底部的翻译服务下拉只能永远向上弹。
	std::unique_ptr<SettingUi::Popup> optionsPopupTop;
	// —— 翻译面板 ——
	Ling::ScrollerBox* msgScroll{ nullptr };
	Ling::Node* msgList{ nullptr };
	// 消息区的阅读意图：true = 贴底跟随最新内容，false = 用户向上翻看、保持当前阅读位置。
	// 它由用户滚动（syncFollowFromScroll）和显式动作（新会话 / 发送 / 译文到达）更新，
	// 而滚动定位统一在 layout() 里、按内容与视口的最新几何结算。
	bool followBottom_{ true };
	bool syncingScroll_{ false };         // 布局/程序性滚动期间不把位置变化当成用户滚动
	Ling::TextBox* input{ nullptr };
	Ling::Node* sendBtn{ nullptr };        // 发送按钮用普通 Node：置灰时不该带按钮的手型光标
	SettingUi::SoftCircleCanvas* sendBg{ nullptr };   // 4× 超采样圆底（替代 1× Composition 圆角裁剪）
	Ling::Label* sendIcon{ nullptr };
	Ling::Node* welcomeWrap{ nullptr };    // 空态居中提示语
	Ling::Button* srcLangBtn{ nullptr };
	Ling::Label* srcLangVal{ nullptr };    // 源语言下拉的选中值
	Ling::Button* tgtLangBtn{ nullptr };
	Ling::Label* tgtLangVal{ nullptr };    // 目标语言下拉的选中值
	Ling::Button* swapBtn{ nullptr };
	bool tgtPinnedZh{ false };   // 用户在「源为中文/自动」时手动把目标改回中文 → 不再自动纠偏
	Ling::Button* providerBtn{ nullptr };
	Ling::Label* providerVal{ nullptr };   // 翻译服务下拉的选中值
	Ling::Button* toneBtn{ nullptr };      // 微软翻译语气下拉（仅微软时显示）
	Ling::Label* toneVal{ nullptr };
	Ling::Label* counterLab{ nullptr };    // 输入字数 "n / 5000"
	// —— 历史侧栏 ——
	Ling::Button* histToggleBtn{ nullptr };  // 侧栏切换按钮（展开/折叠图标随状态切换）
	Ling::Node* historyShell{ nullptr };
	Ling::Node* histInner{ nullptr };
	Ling::ScrollerBox* histScroll{ nullptr };
	Ling::Node* histList{ nullptr };
	winrt::event_token timerTok;          // onTimer 订阅（仅注册一次）
	winrt::event_token mouseDownTok;      // 窗口内点击：点侧栏外空白处收起历史侧栏
	winrt::event_token mouseMoveTok;      // 鼠标移动：停悬结果时显示复制按钮
	winrt::event_token cursorTok;         // 光标：发送按钮的箭头/手型由这里统一决定
	bool cursorSubscribed_{ false };
	winrt::event_token sendClickTok;      // 点击：发送按钮的鼠标点击
	winrt::event_token keyDownTok;        // 输入框 Ctrl+Z / Ctrl+Y 撤销重做
	// 记录「本次按下之前输入框是否聚焦」：TextBox 点到框外会先 blur，
	// 语言下拉的 onClick 再读就已经是 false 了。订阅必须早于 input 的 TextBox 注册。
	winrt::event_token inputFocusWatchTok;
	bool inputFocusedBeforePress_{ false };
	// 打开下拉前输入框是聚焦态：下拉关闭（选择 / Esc / 点外部）后要把焦点还回去；
	// 打开前本来没聚焦则不要凭空把输入框激活。
	bool restoreInputFocusAfterPopup_{ false };
	std::vector<std::wstring> undoStack_, redoStack_;
	std::wstring lastInputText_;
	bool suppressUndoRecord_{ false };
	bool histAnimRunning{ false };
	float histAnimW{ 0.f };
	bool histOpen{ false };
	// —— 会话与记录 ——
	struct Msg {
		std::wstring role;      // "user" 原文 / "assistant" 译文
		std::wstring content;
		int reqId{ 0 };         // 翻译请求号（仅本轮内存有效；结果回填时按它找消息）
	};
	struct Session {
		std::wstring id;
		std::wstring title;
		long long ts{ 0 };
		std::vector<Msg> msgs;
	};
	std::vector<Session> sessions;
	std::wstring curId;
	// 正在翻译的请求：按**服务**区分 —— 同一服务同时只允许一条（发送按钮对它置灰），
	// 换到别的服务可以并行再发一条，互不影响（旧请求继续跑，结果按会话 id 回填）。
	// 不保存气泡指针：新建会话、切换会话或按新宽度重排会重建界面节点。
	struct PendingReq {
		int id{ 0 };
		std::wstring provider;
		std::wstring sessionId;
	};
	std::vector<PendingReq> pending;
	int nextReqId{ 1 };
	struct LoadingView {
		Ling::Label* dots[3]{ nullptr, nullptr, nullptr };
		std::weak_ptr<bool> alive;
	};
	std::vector<LoadingView> loadingViews;   // 当前可见的“翻译中”标签；切换会话时重新收集
	bool loadingAnimRunning_{ false };
	ULONGLONG loadingAnimStart_{ 0 };
	// 宽度连续变化时只更新这些正文标签的换行，不重建整个消息树。
	struct ReflowText {
		Ling::Label* label{ nullptr };
		float naturalWidth{ 0.f };
		std::weak_ptr<bool> alive;
	};
	std::vector<ReflowText> reflowTexts;
	bool reflowScheduled_{ false };
	bool providerBusy(const std::wstring& provider) const;
	bool anyBusy() const { return !pending.empty(); }
	// —— 结果复制按钮 ——
	// 复制按钮默认隐藏，鼠标停悬到该条译文所在行时才显示（行内包含气泡与按钮之间的间距）。
	// 每次重建气泡都会生成新按钮，旧记录靠 weak 指针在下次鼠标移动时清掉。
	struct CopyHost {
		Ling::Node* bubble{ nullptr };
		Ling::Button* btn{ nullptr };
		std::weak_ptr<bool> bubbleAlive;
		std::weak_ptr<bool> btnAlive;
	};
	std::vector<CopyHost> copyHosts;
	// 历史条目：行尾按钮平时显示相对时间，悬停整行时变成删除键
	struct HistRow {
		Ling::Node* row{ nullptr };
		Ling::Button* tail{ nullptr };
		std::wstring timeText;
		bool selected{ false };
		bool hovered{ false };
	};
	std::vector<HistRow> histRows;
	// —— 字典模式 ——
	Ling::Node* dictCard{ nullptr };        // 当前显示的释义卡（同一时刻只显示一张）
	struct DictWordRange {
		int start{ 0 };
		int end{ 0 };
		int index{ 0 };
		std::wstring word;
	};
	struct DictTextView {
		Ling::Node* block{ nullptr };
		Ling::Label* box{ nullptr };
		std::vector<DictWordRange> words;
	};
	std::vector<DictTextView> dictViews;    // 每条译文的词位置表
	Ling::Label* dictActiveBox{ nullptr };
	int dictActiveStart{ 0 };
	int dictActiveEnd{ 0 };
	std::wstring dictActiveWord;            // 当前展开的词
	int dictActiveIndex{ -1 };              // 词在译文里的序号（再点同词 = 收起）
};
