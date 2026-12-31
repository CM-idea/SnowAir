#pragma once
#include <include/Ling.h>
#include <string>
#include <vector>
#include <functional>

class ToolSub;

// 文字工具属性栏的「选择字体」下拉（截图工具栏用）：顶部搜索框 + 可滚动的系统字体列表。
// 外观是属性气泡：圆角矩形 + 指向字体框的尖角（与其它属性栏同一套外壳），
// 锚在字体框下方/上方并留出统一间距。
// 图片编辑器的右栏用窗口内下拉（ToolSub::openEmbedFontPopup），不走这个窗口。
class ToolFontPanel : public Ling::WinBase
{
public:
	explicit ToolFontPanel(ToolSub* owner);
	~ToolFontPanel();

	void open(const RECT& workArea);
	// 同一个下拉外观复用于翻译目标语言：顶部搜索 + 可滚动列表。
	struct LanguageOption { std::wstring code; std::wstring label; };
	void openLanguages(const RECT& workArea, const std::vector<LanguageOption>& options,
		const std::wstring& currentCode, std::function<void(const std::wstring&)> onPick);
	void closePanel();
	void updatePosition(const RECT& workArea);
	bool isOpen() const { return open_; }
	bool isLanguageMode() const { return languageMode_; }
	// 重新压到置顶组最前：主工具栏/悬停气泡被再次置顶后，调用它把下拉盖回最上面
	void raiseTopmost();
	void setBorderless(bool on) { borderless_ = on; if (open_) refresh(); }

private:
	void onCreated() override;
	void layout() override;
	void onMinMaxInfo(MINMAXINFO* mmi) override;
	void paintChrome(ID2D1DeviceContext* ctx);
	void paintList();
	void openInternal(const RECT& workArea);
	void applySearchText();
	void applyTipDirection(bool tipDown);
	void applyOwnerDpi();
	void refreshSize();
	void rebuildMatches();
	void scrollToCurrent();
	void moveCurrent(int delta);
	void pickCurrent();
	void setScroll(float y);
	float maxScroll() const;
	float viewH() const;
	float rowH() const;
	float rowStep() const;
	float rowRight() const;   // 选项行/文字允许到达的右边界（不含滚动条与右间距）
	int rowAt(POINT pos) const;
	bool inList(POINT pos) const;
	bool inScrollBar(POINT pos) const;
	float thumbY() const;
	float thumbH() const;
	void updateHover(POINT pos);
	// 「搜索字体」提示：没输入且没聚焦时才显示；一拿到光标就收掉，露出空框与插入符
	void updateSearchHint();
	void noteSearchFocus(bool focused);

private:
	ToolSub* owner{ nullptr };
	Ling::Canvas* chromeCanvas{ nullptr };
	Ling::Node* contentNode{ nullptr };
	Ling::TextBox* searchBox{ nullptr };
	// 搜索框有内容时右侧出现的「×」：单击清空搜索
	Ling::Button* searchClear{ nullptr };
	// 搜索框聚焦时空字符串不画 placeholder（TextBox 的既定行为），
	// 这里用一条覆盖在搜索框上的提示文字补上"搜索字体"的引导。
	Ling::Label* searchHint{ nullptr };
	Ling::Canvas* listCanvas{ nullptr };
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushBg;

	std::wstring query;
	std::vector<int> matches;   // 下标指向 SystemFonts::list()
	// 预先把每个字体族的显示名/族名转小写拼接，输入时只做 find，不再逐键重建
	std::vector<std::wstring> searchKeys;
	int current{ 0 };           // 键盘选中项（也是 Enter 要落下的那一项）
	int hover{ -1 };
	float scrollY{ 0.f };
	bool dragging{ false };
	float dragStartY{ 0.f };
	float dragStartScroll{ 0.f };
	bool syncingSearch{ false };
	bool open_{ false };
	// 打开后给焦点切换一个宽限期：open() 里要把根宿主拉到前台再把焦点给搜索框，
	// 这期间可能先收到一次 WM_KILLFOCUS；不设宽限期会在刚展开时立刻被 onBlur 收起。
	ULONGLONG openedAt_{ 0 };
	bool borderless_{ false };
	bool languageMode_{ false };
	bool searchFocusHeld_{ false };
	std::vector<LanguageOption> languageOptions_;
	std::wstring currentLanguage_;
	std::function<void(const std::wstring&)> languagePicked_;
	// 尖角方向与位置（与其它属性气泡同一套）：tipDown=true 表示面板在参考条上方、尖角朝下
	bool tipDown_{ false };
	float arrowX_{ 0.f };

	// 逻辑尺寸（物理像素 = 逻辑 × dpi）
	static constexpr float kContentW{ 200.f };   // 与颜色选择器同宽
	// 内容到气泡可见边缘留 4：气泡描边/抗锯齿会占掉约 2px，所以这里用 6。
	static constexpr float kPad{ 6.f };
	// 搜索框 / 选项 / 属性栏的字体框统一 24 高（与水印、序号输入框一致）
	static constexpr float kSearchH{ 24.f };
	static constexpr float kGap{ 4.f };
	static constexpr float kListH{ 220.f };   // 8 行 × 24 + 7 个 4 间距
	static constexpr float kRowH{ 24.f };
	static constexpr float kRowGap{ 4.f };    // 选项上下间距
	static constexpr float kScrollW{ 4.f };
	// 选项行右缘到滚动条固定 4px；滚动条右缘到面板边仍跟 kPad 一致
	static constexpr float kRowRightGap{ 4.f };
};
