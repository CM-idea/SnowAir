#pragma once
#include <include/Ling.h>
#include <functional>
#include <unordered_map>
#include "ToolbarTheme.h"
#include "ToolbarWindow.h"

class AnnotHost;
class ShapeBase;
class Tip;
class ToolColorPanel;
class ToolNestedPanel;
class ToolSub : public ToolbarWindow
{
public:
	ToolSub(AnnotHost* win);
	~ToolSub();
	void showRectTools();
	void showArrowTools();
	// 「标注」（原线段）：从箭头属性栏独立出来，只有虚线/圆头/颜色/粗细
	// forceKind >= 0 时强制使用该形态（图片编辑器的独立「尺寸」主按钮用），否则沿用记忆/初始属性
	void showLineTools(int forceKind = -1);
	// 标注的形态：直线 / 波浪线 / 气泡 / 角度 / 尺寸 / 爆裂
	enum LineKind : int { LineStraight = 0, LineWave = 1, LineBubble = 2, LineAngle = 3, LineDimension = 4, LineBurst = 5 };
	int lineKind{ LineStraight };
	// 矩形工具形态：矩形 / 多边形 / 星形（椭圆是单独的 isEllipse 开关）
	enum RectKind : int { RectShape = 0, PolygonShape = 1, StarShape = 2 };
	int rectKind{ RectShape };
	int polygonSides{ 3 };   // 多边形边数（3–20）
	int starPoints{ 5 };     // 星形角数（3–20）
	// 多边形/星形滑条：拖动时让当前选中的同形态标注实时跟着变
	void applyShapeSidesLive(bool star, int sides);
	// 圆角滑条：拖动时让当前选中的矩形/多边形/星形实时跟着变
	void applyCornerRadiusLive();
	// 多边形/星形二级滑条：悬停/拖动时在画布上显示形状预览
	void setShapePreviewHold(bool hold);
	void pulseShapePreview();
	// 荧光笔透明度气泡打开期间：画布上显示半透明笔迹预览；有本体（选中/刚画完）时直接看本体
	void setPenOpacityPreview(bool on);
	// 透明度等属性实时作用到「刚画完、还没选中」的荧光笔本体（选中的由 onToolStyleChanged 统一下发）
	void applyLiveHighlighterStyle();
	void showPenTools();
	void showNumberTools();
	void showTextTools();
	void showMosaicTools();
	void showPatinaTools();
	void showWatermarkTools();
	void showHighlightTools();
	void showEraserTools();
	void showOpacityTools();   // 贴图「透明度」：仅滑条，无图标/色板
	// 演示画布「白板」属性栏：无色 / 调整背景 / 选择背景 + 颜色预设
	void showBoardTools();
	bool boardToolsVisible() const { return isVisible && hasTools && curToolId == L"board"; }
	// 演示画布内的屏幕录制属性栏
	void showDemoRecTools();
	void refreshDemoRecState();
	bool demoRecToolsBuilt() const { return hasTools && curToolId == L"demo-rec"; }
	// 演示画布内的快照属性栏（第一行三个动作，下面是缩略图网格）
	void showDemoSnapshotTools();
	void refreshDemoSnapshot();
	bool demoSnapToolsBuilt() const { return hasTools && curToolId == L"demo-snapshot"; }
	bool demoRecGifMode() const { return demoRecGif_; }
	// 白板背景透明度（二级面板滑条调用）
	void setBoardOpacity(int percent);
	// 白板栏已构建但可能还没 show（isVisible=false）时也要允许布局放行
	bool boardToolsBuilt() const { return hasTools && curToolId == L"board"; }
	void refreshBoardState();

	void hideTools();
	// 显示属性栏但不抢激活（宿主是普通窗口时保持宿主标题栏/焦点不变灰）
	void showNoActivate();
	// 图片编辑器等嵌入场景：固定位置的无箭头平底板属性栏（不画气泡尖角/描边）
	void setFlatPopup(bool on);
	bool isFlatPopup() const { return flatPopup_; }
	// 图片编辑器专用：气泡保持尖角但去掉外描边
	void setBubbleBorderless(bool on);
	// 气泡优先摆到主栏上方（图片编辑器：主栏贴窗口底部，下方是桌面，不该往下弹）
	void setBubbleAbove(bool on) { bubbleAbove_ = on; }
	// 拖选区时临时藏起（不拆内容）；抬手 resume 再跟新位置
	void suspendChrome();
	void resumeChrome(const RECT& workArea);
	bool hasContent();
	// 属性栏窗口当前是否真的显示着（区别于 hasContent：拖选区挂起时内容还在但窗是隐藏的）
	bool chromeVisible() const { return isVisible; }
	float getDesiredHeight();
	void updatePosition(const RECT& workArea);
	D2D1_COLOR_F getSelectedColor() const;
	UINT32 getSelectedColorValue() const;
	// 文字描边
	bool isTextStroke{ false };
	float textStrokeWidth{ 2.f };          // 逻辑像素，滑条值
	UINT32 getTextStrokeColorValue() const;
	D2D1_COLOR_F getTextStrokeColor() const;
	UINT strokeColorIndexValue() const { return strokeColorIndex; }
	void setStrokeColorIndex(size_t index);
	float getTextStrokeWidthPx() const;
	void setTextStrokeWidthPx(float px);
	void selectStrokeColorByValue(UINT32 rgba);
	void updateTextStrokeControls();
	// 二级描边栏里的色块被点击：复用主颜色面板，锚到该色块下方；
	// parentRect 是二级栏的窗口矩形，颜色面板只在它外侧展开，不盖住它
	void openStrokeColorPanel(float screenCenterX, float screenBottom, const RECT& parentRect);
	// 三级颜色面板的参考矩形：去掉父气泡的箭头本体，保证换向后间距仍一致
	RECT colorPanelParentBodyRect() const;
	// 二级气泡的参考矩形：同样去掉属性栏箭头本体，与颜色面板共用一套间距口径
	RECT popupParentBodyRect() const;
	bool colorPanelPreferBelow() const;
	bool colorPanelAnchoredToNested() const { return colorParentOverride_; }
	// 二级栏互斥：新二级栏打开前，先收起颜色面板
	void closeColorPopup();
	// 取消选中标注时把「边数/角数」这类二级属性栏一并收起：
	// 否则取消选中后那条角数滑条还挂在属性栏上，和"属性栏跟选中走"的预期不符。
	void closeNestedPopup();
	float getSliderVal() const;
	float setShapeSliderVal(const std::wstring& tool, float px);
	static constexpr float mainGap{ 2.f };
	void bindOwner(HWND ownerHwnd);
	// 是否置顶：截图/钉图里属性栏要压在遮罩之上；图片编辑器里它属于普通窗口，
	// 不能浮在别的应用上面（切走时必须跟着窗口一起隐藏）
	void setTopmost(bool on);
	// 复用属性栏的「颜色」色块组件（主栏填充色与二级描边色共用）
	struct ColorTriggerUi {
		Ling::Button* btn{ nullptr };
		Ling::Node* ring{ nullptr };
		Ling::Label* swatch{ nullptr };
	};
	ColorTriggerUi makeColorTrigger(Ling::Node* parent);
	// 供 ToolColorPanel 读写色板
	const std::vector<UINT32>& colorPalette() const { return colors; }
	size_t customColorIdx() const { return customColorIndex; }
	size_t selectedColorIdx() const { return colorPanelForStroke_ ? strokeColorIndex : selectColorIndex; }
	void onColorPicked(size_t index);
	// 把色板指到指定颜色（二次选中标注时同步它的颜色）；不在预设里就落到自定义色块
	void selectColorByValue(UINT32 rgba);
	void getColorTriggerAnchor(float& screenCenterX, float& screenBottom) const;
	bool pickCustomColor();
	void notifyStyleChanged();
	void refreshNestedTrigger();
	// 二次选中同步属性后，把各开关按钮的选中态刷成当前工具状态
	void refreshStyleToggles();
	// 属性栏中按创建顺序登记的可回退选项：右键时从右到左依次关闭，不按工具硬编码顺序
	struct StyleToggle {
		std::function<bool()> active;
		std::function<void()> reset;
	};
	void registerStyleToggle(std::function<bool()> active, std::function<void()> reset);
	// 二次选中展示标注属性：进入时快照工具状态，取消选中或关闭工具时还原。
	// 标注自身的属性只作用于它自己，不写入下一次落笔的默认值。
	void beginShapeStylePreview();
	void endShapeStylePreview();
	// 用选中的标注属性真正画了一个新标注：样式被采纳，丢弃快照（不再回退）
	void commitShapeStylePreview();
	bool stylePreviewActive() const { return stylePreviewActive_; }
	// —— 多选批量属性 ——
	// 目标集合里每个标注的样式做逐项比较：一致的可改，不一致的置灰不生效。
	struct StyleState {
		bool isEllipse{}, isRectFill{}, isRectDash{}, isArrowDash{}, isArrowRound{};
		bool isLine{}, isPenDash{}, isPenSoft{}, isPenMarker{}, isPenFade{};
		bool isTextBold{}, isTextItalic{}, isTextStroke{};
		bool isHighlightBorder{}, isHighlightEllipse{}, isMosaicBlur{};
		bool isArrowFill{}, isNumberFill{}, isNumberNoTail{};
		int rectKind{}, polygonSides{}, starPoints{}, arrowHead{}, lineKind{}, numberStyle{};
		float cornerRadius{}, lastCornerRadius{};
		int rectOpacity{};
		int penMarkerOpacity{};   // 荧光笔透明度也随「二次选中」载入/还原
		float sliderVal{}, sliderMin{}, sliderMax{};
		std::wstring curSliderKey;
		UINT selectColorIndex{};
		UINT32 sessionCustomColor{}, customColor{};
		float textStrokeWidth{};
		UINT strokeColorIndex{};
		std::unordered_map<std::wstring, float> sliderMem;
		std::unordered_map<std::wstring, UINT> colorIndexMem;
	};
	struct MultiStyleFlags {
		bool size{}, color{}, dash{}, round{}, fill{};
		bool bold{}, italic{}, textStroke{};
		bool form{}, corner{}, sides{};
		bool blur{}, border{}, ellipse{}, numberStyle{}, numberNoTail{};
	};
	StyleState captureStyleState() const;
	void restoreStyleState(const StyleState& s);
	bool multiStyleActive() const { return multiStyleActive_; }
	// 进入多选展示：targets 已按当前工具/形态过滤，这里只负责比较与置灰
	void beginMultiStyle(const std::vector<ShapeBase*>& targets);
	void endMultiStyle();
	// 一次属性变化后，把"一致的属性"批量应用到目标集合，混合属性保留各自原值
	void applyMultiStyle();
	const MultiStyleFlags& multiStyleFlags() const { return multiMixed_; }
	bool styleToggleMixed(const std::wstring& key) const;
	// 当前工具形态指纹：多选时形态按钮一变，目标集合就换了，需要重新比较而不是套用旧值
	int multiFormKey() const;
	// 关闭工具再打开：属性栏回到「初始属性」（形态/虚线/填充/圆角/颜色/粗细）
	void resetStyleToDefaults();
	// 属性栏里是否有开着的属性开关（虚线/填充/圆头/圆角/粗斜体/形态…）：右键分层回退用
	bool hasActiveStyleOption() const;
	// 关闭最右侧一个处于开启状态的选项（按登记顺序倒序查找）；返回是否发生改动。
	bool resetStyleOptions();
	void updateEmojiTriggerGlyph();
	// 序号工具的「当前序号」：落笔时取值。autoVal = 按已有形状推算的下一个值；
	// label 非空表示这一次直接用这段文字（支持中文）
	int takeNumberValue(int style, int autoVal, std::wstring& label);
	// 属性栏里的序号输入框当前应显示的文字（供外部刷新）
	std::wstring numberInputDisplay() const;
	// 二次选中序号标注后，输入框显示该标注当前文字；编辑时回写选中标注
	void showSelectedNumberValue(const std::wstring& text);
	void clearSelectedNumberValue();
	// 鼠标进入画布前调用：让属性栏输入框失焦并释放它可能占着的鼠标捕获
	void blurInputs();
	// 序号输入框的「常态编辑」：点进输入框即持续编辑（鼠标移出不退出），
	// 只有点画布（左键照常生效）、右键、点别的工具栏才结束；Esc 不参与。
	bool numberEditActive() const;
	void endNumberEdit();
	// 鼠标滚轮停在序号输入框上（未处于编辑态）时加减序号，返回是否消费了这次滚轮
	bool wheelNumberAt(int dir);
	void stepNumber(int delta);
	// 记忆工具样式：多边形边数 / 星形角数变化时保存
	void rememberShapeSides(bool star, int v);
	// 记忆工具样式（会话内）：透明度 / 圆角变化时记录，换工具回来还接着用
	void rememberOpacity(int percent);
	void rememberCornerRadius(float radius);
	// 选中标注把它的样式载入工具之后调用（AnnotHost）：记下「载入时」的值，
	// 收栏/取消选中时只保留用户真正改过的项，没动过的仍还原成工具原来的默认。
	void markShapeStyleSynced();
	// 记忆工具样式：把当前工具的粗细 / 字号落盘（换工具、收栏时调；滑动过程中不写盘）
	void flushRememberedSize();
	RECT workAreaRect() const;
	// 去掉父气泡箭头本体后的内容区矩形（二级栏/颜色面板共用）
	RECT bodyRectForChildPopup(const RECT& parent, bool parentAbove) const;
	// 视窗内滚轮：按工具量程微调主滑条
	bool adjustPrimarySize(int dir);
	// 属性栏是否在主栏上方（箭头朝下）；二级弹窗据此决定默认开向
	bool tipDown() const { return tipDown_; }
public:
	// 「渐隐画笔 / 画笔」是同级一级槽位，底层工具同为 pen，只差 isPenFade
	void setPenSlotMode(const std::wstring& slotId);
private:
	// 盖住选区边角时把命中测试穿透给遮罩宿主；属性栏宿主可能是 WinCap 或 WinPin
	WinCap* maskHost() const override;
	// 属性栏外形：带尖角的气泡
	void drawChrome(ID2D1DeviceContext* ctx) override;
	// 收起色板与二级气泡
	void hideExtraHoverTips() override;
	// 外形画完后再重画自定义色块的渐变
	void layout() override;
public:
	// numberStyle: 0 数字 / 1 字母 / 2 Emoji（三种序号，无中文）
	enum NumberStyle : int { NumberDigit = 0, NumberLetter = 1, NumberEmoji = 2 };
	// arrowHead: 0 普通 / 1 大箭头 / 2 双箭头 / 3 标注箭头 / 4 趣味箭头（对齐产品属性气泡）
	enum ArrowHead : int { ArrowDefault = 0, ArrowBig = 1, ArrowBoth = 2, ArrowAnnot = 3, ArrowFun = 4 };
	bool isRectFill{ false }, isEllipse{ false }, isRectDash{ false };
	bool isArrowFill{ true }, isNumberFill{ true };
	// 序号「停用尾巴」：数字/字母序号画成纯圆徽章；Emoji 形态下该属性置灰不可用
	bool isNumberNoTail{ false };
	bool isLine{ false }; // 箭头属性栏内切换直线（无独立主栏按钮）
	bool isArrowDash{ false }, isArrowRound{ false };
	bool isPenDash{ false }, isPenSoft{ false }, isPenFade{ false };
	// 荧光笔：与普通画笔共用同一个粗细滑条（显示 4 时实际 28）、半透明
	bool isPenMarker{ false };
	int penMarkerOpacity{ 30 };   // 荧光笔不透明度（10–100）
	bool isLineTransparent{ false }, isTextBold{ false }, isTextItalic{ false };
	bool isMosaicBlur{ false };
	bool isPatinaGreen{ true }, isPatinaWatermark{ true };
	bool isHighlightEllipse{ false }, isHighlightBorder{ false };
	int numberStyle{ NumberDigit };
	int arrowHead{ ArrowDefault };
	int patinaPlan{ 0 }; // 0 右下 / 1 右下角 / 2 中下
	int patinaWmSize{ 20 };
	float watermarkAngle{ 45.f };
	// 水印不透明度（5–50，默认 15）
	int watermarkOpacity{ 10 };
	std::wstring watermarkText;
	std::wstring serialEmoji; // Emoji 序号当前表情
	float cornerRadius{ 0.f }; // 0–100：0 = 直角，100 = 该形状能到的最大圆角
	float lastCornerRadius{ 10.f }; // 关圆角后再开时恢复
	// 矩形/椭圆/多边形/星形不透明度（10–100）
	int rectOpacity{ 100 };
private:
	void onCreated() override;
	void applyUniformStyle(const StyleState& desired);
	void applyMultiStyleUi();
	void initColorTrigger();
	void updateColorTriggerSwatch();
	void toggleColorPanel(bool stroke);
	void closeColorPanel();
	void closeNestedPanel();
	void initSlider();
	// 默认形态是多边形/星形时，主栏里的「边数/角数」滑条（挂在宽度滑条前面）
	void initSidesSlider(bool star);
	// 当前形态是否支持这条边数/角数滑条（只有默认形态本身支持）
	bool sidesSliderActive() const;
	// 不支持时把边数/角数滑条置灰（悬停也不出提示/预览）
	void refreshSidesSliderStyle();
	// 把边数/角数滑条同步到当前 polygonSides / starPoints（样式回退、二次选中标注时调）
	void syncSidesSlider();
	// 荧光笔是默认形态时，主栏里的「颜色透明度」滑条
	void initMarkerOpacitySlider();
	bool markerOpacityActive() const;
	void refreshMarkerOpacityStyle();
	void syncMarkerOpacitySlider();
	void updateSliderValueLabel();
	void loadStrokeSlider(const std::wstring& toolId);
	std::wstring getSliderTipKey() const;
	void applyToggleStyle(Ling::Button* btn, bool selected);
	Ling::Button* makeToggleBtn(const std::wstring& text, bool* flag, const std::wstring& tipKey, const std::wstring& cfgKey);
	// 复合图标开关：一个 Node 里叠两个字形的 Label
	Ling::Button* makeOverlayToggleBtn(const std::wstring& baseGlyph, const std::wstring& overlayGlyph,
		float overlayAlpha, bool* flag, const std::wstring& tipKey);
	void applyOverlayToggleStyle(bool selected);
	void makeNumberStyleBtns();
	void refreshNumberStyleBtns();
	// 切换荧光笔（与画笔共用粗细滑条，只是画出来按倍数加宽）
	void applyPenMarkerState(bool on);
	// 荧光笔 / 软笔不支持虚线：把虚线按钮置灰并强制关闭
	void updateDashAvailability();
	// 序号输入框：日常显示下一个序号，点进去可改成数字或任意文字（含中文）
	void buildNumberInput();
	// 「停用尾巴」开关：紧挨在序号输入框右侧
	void makeNumberNoTailBtn();
	void syncNumberInput();
	void applyNumberInputEdited();
	float measureNumberInputW(const std::wstring& text) const;
	// 属性栏单行输入框统一外观：固定 24 高、文字上下居中（序号 / 水印共用）
	static void stylePropInput(Ling::TextBox* box);
	int autoNextNumber(int style) const;
	static std::wstring formatNumberLabel(int style, int val);
	void makeArrowHeadBtn(const wchar_t* icon, int style, const wchar_t* tipKey);
	void makeArrowHeadBtns();
	void refreshArrowHeadBtns();
	void makeRectStyleBtns();
	// 矩形/多边形/星形三个形态按钮的选中态（椭圆走 makeToggleBtn 自己的 flag）
	void refreshRectKindBtns();
	// 圆角按钮：椭圆没有圆角 → 置灰
	void refreshRoundBtnStyle();
	// —— 标注属性栏形态按钮的选中态 ——
	void refreshLineKindBtns();
	void beginTool(const std::wstring& id);
	void initSize(int btnCount, bool withColors, bool centerOnBtn = false, float extraLogicW = 0.f);
	void refreshSize();
	// 跨屏后按新显示器的缩放重算尺寸（ToolbarWindow::adoptMonitorDpi 的回调）
	void onDpiAdopted() override;
	void applyToolbarSize();
	float toPx(float logical) const;
	void styleToolbarBtn(Ling::Button* btn);
	void applyTipDirection(bool tipDown);
	float rememberedSlider(const std::wstring& key, float def, float mn, float mx) const;
	void rememberSlider(const std::wstring& key, float val);
private:
	Ling::Button* noTailBtn{ nullptr };
	Ling::Button* colorTrigger{ nullptr };
	Ling::Node* colorTriggerRing{ nullptr };
	Ling::Label* colorTriggerSwatch{ nullptr };
	std::unique_ptr<ToolColorPanel> colorPanel;
	std::unique_ptr<ToolNestedPanel> nestedPanel;
	Ling::Slider* slider{ nullptr };
	Ling::Label* sliderValue{ nullptr };
	// 多边形 / 星形是默认形态时，属性栏在主滑条前再放一条「边数 / 角数」滑条：
	// 默认形态的按钮不再出现在属性栏里，没有它就没有入口调边数/角数。
	Ling::Slider* sidesSlider{ nullptr };
	Ling::Label* sidesValue{ nullptr };
	bool sidesSliderStar{ false };
	bool sidesHover{ false };
	bool suppressSidesSlider{ false };
	bool hasSidesSliderBar{ false };
	// 荧光笔是默认形态时：主栏额外的「颜色透明度」滑条（替代被省略的荧光笔形态按钮）
	Ling::Slider* markerOpacitySlider{ nullptr };
	Ling::Label* markerOpacityValue{ nullptr };
	bool markerOpacityHover{ false };
	bool suppressMarkerOpacity{ false };
	bool hasMarkerOpacityBar{ false };
	// —— 文字描边 ——
	Ling::Button* strokeBtn{ nullptr };
	UINT strokeColorIndex{ 5 };            // 默认白色（调色板第 6 项）
	bool colorPanelForStroke_{ false };    // 当前颜色面板改的是描边色而非填充色
	float colorAnchorCX_{ -1.f }, colorAnchorBottom_{ -1.f };   // 二级栏色块锚点（屏幕坐标）
	bool colorParentOverride_{ false };
	RECT colorParentRect_{};
	Ling::TextBox* wmTextBox{ nullptr };
	// —— 序号工具：属性栏输入框与「下一次落笔」的取值 ——
	Ling::TextBox* numberInput{ nullptr };
	int numberStartVal{ 0 };              // >0 = 手动指定的起始序号（落笔后自增）
	std::wstring numberCustomLabel;       // 非空 = 下一次落笔直接使用这段文字
	bool numberShowsSelected_{ false };   // 输入框当前显示的是选中序号标注
	std::wstring selectedNumberLabel_;
	bool numberApplying_{ false };        // 防止输入回调重入
	bool numberInputSyncing{ false };     // 程序回写输入框时屏蔽 onTextChanged
	std::vector<StyleToggle> styleToggles;   // 按属性栏创建顺序登记（左→右）
	struct StylePreviewSnapshot {
		bool isEllipse{}, isRectFill{}, isRectDash{}, isArrowDash{}, isArrowRound{};
		bool isLine{}, isPenDash{}, isPenSoft{}, isPenMarker{};
		bool isTextBold{}, isTextItalic{}, isTextStroke{}, isHighlightBorder{}, isHighlightEllipse{}, isMosaicBlur{};
		bool isNumberNoTail{};
		int rectKind{}, polygonSides{}, starPoints{}, arrowHead{}, lineKind{}, numberStyle{};
		int rectOpacity{}, penMarkerOpacity{};
		float cornerRadius{}, lastCornerRadius{}, sliderVal{}, sliderMin{}, sliderMax{}, textStrokeWidth{};
		UINT strokeColorIndex{};
		std::wstring curSliderKey;
		UINT selectColorIndex{};
		UINT32 sessionCustomColor{}, customColor{};
		std::unordered_map<std::wstring, float> sliderMem;
		std::unordered_map<std::wstring, UINT> colorIndexMem;
	};
	bool stylePreviewActive_{ false };
	StylePreviewSnapshot stylePreview_;
	// 选中标注载入样式后的快照：endShapeStylePreview 时用它判断“用户改了哪几项”
	StylePreviewSnapshot shapeSynced_;
	bool shapeSyncedValid_{ false };
	// 会话内数值记忆（按工具）：透明度 / 圆角；新一次截图（ToolSub 重建）时清空
	std::unordered_map<std::wstring, int> opacityMem_;
	std::unordered_map<std::wstring, float> cornerMem_;
	void capturePreviewSnapshot(StylePreviewSnapshot& s) const;
	void restorePreviewSnapshot();
	void mergePreviewSnapshot();
	// —— 多选批量属性 ——
	bool multiStyleActive_{ false };
	MultiStyleFlags multiMixed_;
	int multiFormKey_{ 0 };
	bool resettingMultiSlider_{ false };
	inline static float btnSize{ ToolbarTheme::propBtnSize };
	static constexpr float hoverRadius{ ToolbarTheme::hoverRadius };
	static constexpr float hoverInset{ 4.f };
	inline static float iconInner{ ToolbarTheme::propIconInner };
	static constexpr float marginTop{ ToolbarTheme::caretSize };
	static constexpr float swatchSize{ ToolbarTheme::swatchSize };
	static constexpr float swatchRing{ ToolbarTheme::swatchRing };
	static constexpr float swatchRadius{ ToolbarTheme::swatchRadius };
	static constexpr size_t customColorIndex{ 6 };
	float arrowX{0.f};
	bool tipDown_{ false }; // false=在主栏下方（尖朝上）；true=上方（尖朝下）
	AnnotHost* win;
	bool isVisible{ false };
	bool hasTools{ false };
	bool flatPopup_{ false };
	bool bubbleBorderless_{ false };
	bool bubbleAbove_{ false };
	bool centerOnBtn{ false };
	bool dpiChanged{ false };
	bool sliderHover{ false };
	int sizeBtnCount{ 0 };
	bool sizeWithColors{ false };
	UINT selectColorIndex{ 0 };
	float sliderVal{ 2.f };
	float sliderMin{ 1.f }, sliderMax{ 20.f };
	bool suppressSliderStyleNotify{ false };
	std::wstring curToolId, curSliderKey;
	static constexpr float numberMin{ 6.f }, numberMax{ 86.f };
	std::vector<UINT32> colors = { 0xFF272CFF, 0x00FF40FF, 0x1677FFFF, 0xFFCC00FF, 0x000000FF, 0xFFFFFFFF, 0xFF272CFF };
	std::vector<Ling::Button*> numberStyleBtns;
	std::vector<int> numberStyleVals;   // 与 numberStyleBtns 一一对应
	std::vector<Ling::Button*> arrowHeadBtns;
	std::vector<int> arrowHeadStyles;   // 与 arrowHeadBtns 一一对应（默认形态会换成「基础箭头」）
	std::vector<std::pair<Ling::Button*, int>> lineKindBtns;   // 标注形态按钮（气泡/角度/波浪线/尺寸）
	Ling::Button* bubbleKindBtn{ nullptr };
	Ling::Button* angleKindBtn{ nullptr };
	Ling::Button* waveKindBtn{ nullptr };
	Ling::Button* dimKindBtn{ nullptr };
	Ling::Button* fillBtn{ nullptr };
	Ling::Button* dashBtn{ nullptr };
	Ling::Button* softBtn{ nullptr };
	Ling::Button* boldBtn{ nullptr };
	Ling::Button* italicBtn{ nullptr };
	Ling::Button* hiEllipseBtn{ nullptr };
	Ling::Button* hiRectBtn{ nullptr };
	Ling::Button* hiBorderBtn{ nullptr };
	Ling::Button* arrowDashBtn{ nullptr };
	Ling::Button* arrowRoundBtn{ nullptr };
	Ling::Button* lineBtn{ nullptr };   // 箭头属性栏的「线段」临时开关
	Ling::Button* markerBtn{ nullptr };
	Ling::Button* penBaseBtn{ nullptr };   // 画笔形态默认不是常规笔时，属性栏里的「常规画笔」
	Ling::Button* roundBtn{ nullptr };
	// 矩形工具的形态按钮（椭圆 / 多边形 / 星形；矩形是默认态）
	Ling::Button* ellipseBtn{ nullptr };
	Ling::Button* rectBtn{ nullptr };   // 形态默认不是矩形时，属性栏里的「基础矩形」
	Ling::Button* polyBtn{ nullptr };
	Ling::Button* starBtn{ nullptr };
	Ling::Button* rectOpacityBtn{ nullptr };
	Ling::Button* angleBtn{ nullptr };
	Ling::Button* wmOpacityBtn{ nullptr };
	Ling::Button* patinaWmBtn{ nullptr };
	Ling::Button* emojiTrigger{ nullptr };
	// 白板属性栏
	Ling::Button* boardAdjustBtn{ nullptr };
	Ling::Button* boardPickBtn{ nullptr };
	Ling::Button* boardNoColorBtn{ nullptr };
	std::vector<Ling::Button*> boardSwatches;   // 7 个常驻色块（含自定义）
	std::vector<Ling::Node*> boardRings;        // 选中态画在环上
	Ling::Canvas* boardCustomCanvas{ nullptr }; // 自定义色块的七彩渐变（与颜色面板共用绘制）
	Ling::Button* boardOpacityBtn{ nullptr };   // 「透明度」二级属性触发按钮（纯色背景可用）
	// —— 演示画布录屏属性栏 ——
	Ling::Button* recPlayBtn{ nullptr };
	Ling::Button* recAudioBtn{ nullptr };
	Ling::Button* recMicBtn{ nullptr };
	Ling::Button* recGifBtn{ nullptr };
	Ling::Button* recSaveBtn{ nullptr };
	Ling::Button* recCancelBtn{ nullptr };
	Ling::Button* recDoneBtn{ nullptr };
	Ling::Label* recTimerLabel{ nullptr };
	// 属性栏里选择的录制模式/音频开关（开录前可改，开录后锁定）
	bool demoRecGif_{ false };
	bool demoRecAudio_{ true };
	bool demoRecMic_{ false };
	// 复合图标按钮（马赛克模糊）：底字形 + 半透明叠字形
	Ling::Button* overlayBtn{ nullptr };
	Ling::Label* overlayBaseLabel{ nullptr };
	Ling::Label* overlayTopLabel{ nullptr };
	float overlayAlpha{ 0.25f };
	bool* overlayFlag{ nullptr };
	float sizeExtraW{ 0.f };
	float sizeExtraH{ 0.f };   // 额外高度（快照属性栏的缩略图网格）
	// —— 演示画布：快照属性栏 ——
	Ling::Node* snapRow{ nullptr };      // 第一行：创建 / 弹簧 / 删除 / 保存为
	Ling::Button* snapDeleteBtn{ nullptr };
	Ling::Button* snapSaveBtn{ nullptr };
	Ling::ScrollerBox* snapScroll{ nullptr };
	Ling::Canvas* snapCanvas{ nullptr };
	std::vector<Ling::Label*> snapBadges;
	// 拖拽排序：跟手预览挂在窗口 body 上，不受网格滚动裁剪（与图片编辑器图层拖拽同一套手感）
	Ling::Canvas* snapGhost{ nullptr };
	POINT snapPressPos{};
	int snapDropSlot{ -1 };       // 插入位置（0..n）
	int snapDragFrom{ -1 };       // 按下时命中的缩略图下标
	bool snapDragging{ false };
	bool snapDragMoved{ false };
	// 快照栏宽高由缩略图数量决定：refreshSize() 遇到它时改走 refreshDemoSnapshot()，
	// 不能套用通用「图标 + 滑条」宽度公式（否则宽度被固定）。
	bool snapRefreshing_{ false };
	// 新建快照后滚到底部（超过 3 行时让用户马上看到刚创建的那张）
	int snapLastCount_{ 0 };
	bool snapScrollToEnd_{ false };
	int snapIndexAt(POINT pos) const;   // 窗口坐标 → 缩略图下标（-1 = 不在格子上）
	int snapSlotAt(POINT pos) const;    // 窗口坐标 → 插入位置（0..n）
	void paintSnapshotThumbs();
	void paintSnapshotGhost();
	void updateSnapshotButtons();
	// 仅本会话记忆；不写盘
	std::unordered_map<std::wstring, float> sliderMem;
	std::unordered_map<std::wstring, UINT> colorIndexMem;
	UINT32 sessionCustomColor{ 0xFF272CFF };
};
