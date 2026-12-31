#pragma once
#include <include/Ling.h>
#include <functional>
#include <unordered_map>
#include "ToolbarTheme.h"
#include "ToolbarWindow.h"
#include "ToolColorPanel.h"

class AnnotHost;
class ShapeBase;
class Tip;
class ColorSwatchCanvas;
class ToolFontPanel;
class ToolNestedPanel;
namespace SettingUi { class HoverTip; class InlinePopup; }
class ToolSub : public ToolbarWindow
{
public:
	ToolSub(AnnotHost* win, bool headless = false);
	~ToolSub();
	void showRectTools();
	void showArrowTools();
	// 「标注」（原线段）：从箭头属性栏独立出来，只有虚线/圆头/颜色/粗细
	// forceKind >= 0 时强制使用该形态（图片编辑器的独立「尺寸」主按钮用），否则沿用记忆/初始属性
	void showLineTools(int forceKind = -1);
	// 标注的形态：直线 / 波浪线 / 气泡 / 角度 / 尺寸 / 爆裂 / 叉号 / 对勾 / 放大镜
	// 放大镜追加在末尾，保持已有数字值不漂移（旧配置里的形态编号才不乱）
	enum LineKind : int { LineStraight = 0, LineWave = 1, LineBubble = 2, LineAngle = 3, LineDimension = 4, LineBurst = 5, LineCross = 6, LineCheck = 7, LineMagnifier = 8 };
	int lineKind{ LineStraight };
	// 矩形工具形态：矩形 / 多边形 / 星形 / 菱形 / 自定义花形（椭圆是单独的 isEllipse 开关）
	enum RectKind : int { RectShape = 0, PolygonShape = 1, StarShape = 2, DiamondShape = 3, CustomShape = 4 };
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
	void showInvertTools();
	void showTranslateTools();
	bool translateToolsBuilt() const { return hasTools && curToolId == L"translate"; }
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
	// 属性栏当前显示的是哪个工具的属性（beginTool 记录）。用于「按钮 / 工具 / 属性栏」一致性自检
	const std::wstring& currentToolId() const { return curToolId; }
	void refreshBoardState();

	void hideTools();
	// 是否有属性栏文字输入框正在编辑。WinCap 的窗口内快捷键钩子据此让路，
	// 避免退格 / 空格 / 数字被快捷键吞掉。
	static bool textInputActive();
	// 字体/语言下拉的搜索框等独立浮层文字输入也算文本编辑态；进入/退出成对调用。
	static void setAuxTextInputActive(bool active);
	// 显示属性栏但不抢激活（宿主是普通窗口时保持宿主标题栏/焦点不变灰）
	void showNoActivate();
	// 图片编辑器等嵌入场景：固定位置的无箭头平底板属性栏（不画气泡尖角/描边）
	void setFlatPopup(bool on);
	bool isFlatPopup() const { return flatPopup_; }
	// 图片编辑器右栏：按固定宽度折行（4 列网格）排布，窗口贴在右栏指定栏位里。
	// 控件、图标、交互与截图属性栏完全同一套，只把「横向铺开」换成「折行」。
	void setEmbedWidth(float logicW);
	bool embedded() const { return embedW_ > 0.f; }
	// 真正内嵌：属性栏的控件直接建进宿主窗口的节点树（不再是独立窗口）。
	// host 属于 hostWin；传 nullptr 恢复成自窗口内容。
	void setEmbedHost(Ling::Node* host, Ling::WinBase* hostWin);
	// 右栏双缓冲：切工具时新内容先建在隐藏层（beginTool），全部建完调用这里一次性换上
	void commitEmbedContent();
	// 嵌入右栏的视觉规格
	struct EmbedStyle {
		float card{ 42.f };      // 卡片本体边长
		float gapX{ 11.33f };    // 卡片之间的水平间距 = (202 - 4×42) / 3
		float gapY{ 10.f };      // 卡片上下间距
		float radius{ 10.f };    // 卡片圆角
		float iconSize{ 22.f };  // 卡片里的图标字号
		UINT32 cardBg{ 0 };      // 卡片常态底
		UINT32 cardHover{ 0 };   // 卡片悬停底
		UINT32 icon{ 0 };        // 图标常态色
		UINT32 iconHover{ 0 };   // 图标悬停色
		UINT32 active{ 0 };      // 选中图标色
		UINT32 panelBg{ 0 };     // 面板底（0 = 用工具栏主题色）
		// 整行滑条：轨道底 / 亮色本体 / 标签字 / 数值字
		UINT32 sliderTrack{ 0 };
		UINT32 sliderFill{ 0 };
		UINT32 sliderLabel{ 0 };
		UINT32 sliderText{ 0 };
		UINT32 sliderUnit{ 0 };   // 单位（Px / % / n）的暗色
		// 右栏窗口内下拉（字体）：面板底 / 选项悬停与选中底；0 = 沿用 sliderTrack / cardHover
		UINT32 menuBg{ 0 };
		UINT32 menuHover{ 0 };
	};
	void setEmbedStyle(const EmbedStyle& s);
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
	// 色块显示用：当前颜色 + 当前工具的透明度（色板本身只存 RGB）
	UINT32 getSelectedColorDisplayValue() const;
	// 文字描边
	bool isTextStroke{ false };
	float textStrokeWidth{ 2.f };          // 逻辑像素，滑条值
	// 描边颜色自己的透明度（%）：与文字颜色的 % 相乘，描边可以比文字更淡
	int textStrokeOpacity{ 100 };
	// 右栏「文字」输入框与画布上的这条文字双向同步：
	// editing=true 时输入框变成正在编辑的那条文字的输入框（内容/编辑都实时同步），
	// editing=false 时恢复只读（它不再是"下一次落笔的默认文字"）。
	void bindEditingText(bool editing, const std::wstring& text);
	// 图片编辑器右栏的字体下拉（窗口内浮层）是否展开：展开期间宿主窗口的
	// 整行拖动 / 图层选中 / 滚轮微调都要让位给它
	bool embedFontPopupOpen() const { return embedFontPopup_ != nullptr; }
	// 右栏内嵌表情框：鼠标在它上面时滚轮归它自己（表情列表滚动），宿主别再滚右栏
	bool embedEmojiWheelHit(POINT pos)
	{
		return embedEmojiBox_ && embedEmojiBox_->visual.IsVisible() && embedEmojiBox_->isPosIn(pos);
	}
	// —— 内嵌（图片编辑器）自绘取色窗 ——
	// 由宿主设置后，点击右栏颜色行 / 描边颜色行都改走宿主的自绘取色窗；
	// 截图工具栏不设置，由 ToolColorPanel 复用同一取色窗。
	std::function<void(bool stroke, Ling::Button* anchor)> embedColorPickerHandler;
	// 截图工具栏颜色面板：当前是否在改描边色 / 从面板内部请求收起
	bool colorPanelIsForStroke() const { return colorPanelForStroke_; }
	bool colorPanelIsOpen() const;
	// 选区投影等非工具栏项复用自绘取色窗（回调由调用方提供，不污染标注工具色板）。
	bool openExternalColorPanel(ToolColorPanel::ExternalRequest request, const RECT& workArea);
	bool externalColorPanelOpen() const;
	void closeExternalColorPanel();
	void dismissColorPanelFromPicker();
	// 截图颜色面板吸色开始/结束：通知宿主临时让出抓屏内容（忽略压暗层）。
	void setEyedropperActive(bool on);
	// 吸管取色用的冻屏背景（截图会话才有；贴图/图片编辑器返回 false 回退实时取色）。
	bool copyFrozenSnapshot(POINT& origin, int& width, int& height,
		std::vector<BYTE>& bgra);
	// 画布开始绘制标注时收起颜色面板（避免面板一直悬在画布上）。
	void closeColorPanelForDrawing();
	// 颜色面板的“点外面关闭”轮询：判断按下点是否落在属性栏/二级面板（它们自己处理开关）。
	bool colorPanelClickInsideBars(POINT screenPos) const;
	// 右栏颜色行 % 表示的透明度（画笔 = 颜色透明度 / 水印 = 水印不透明度 / 其它 = 形状不透明度）
	int embedColorOpacity() const;
	// 上面的透明度量程（统一 10–100），自绘取色窗按它映射滑条
	void embedColorOpacityRange(int& mn, int& mx) const;
	// 设置上面的透明度（按各工具量程夹取并记忆），随后刷新颜色行并通知样式变化
	void setEmbedColorOpacity(int percent);
	// 自绘取色窗落值：颜色（RRGGBBAA）+ 透明度一起应用到当前工具
	void applyEmbedColor(bool stroke, UINT32 rgba, int percent);
	// 文字字体：传给 DWrite 的族名（见 SystemFonts）。空 = 用 D2D 默认字体。
	std::wstring textFontFamily;
	// 下拉选中字体 / 选中标注回填字体后调用：刷新属性栏字体框文字与混选态
	void updateFontTrigger();
	void onFontPicked(const std::wstring& family);
	void getFontTriggerRect(float& left, float& top, float& w, float& h) const;
	// 翻译目标语言下拉（属性栏复用文字字体选择的外观）
	void refreshTranslateLangTrigger();
	void getTranslateLangTriggerRect(float& left, float& top, float& w, float& h) const;
	UINT32 getTextStrokeColorValue() const;
	// 色块显示用：描边色 + 文字透明度 × 描边自身透明度
	UINT32 getTextStrokeColorDisplayValue() const;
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
	// 标注样式的两个单位口径（唯一入口）：
	//   getSliderLogicalVal() = 属性栏显示/持久化的逻辑值；
	//   getSliderVal() = 按本属性栏 DPI 换成的物理像素，供标注在宿主坐标中落笔。
	// 需要回填滑条时只用逻辑值，不要拿像素值再除某个宿主/工具栏 DPI。
	float getSliderLogicalVal() const;
	float getSliderVal() const;
	float setShapeSliderVal(const std::wstring& tool, float px);
	// MCP / 无界面渲染：直接设置当前样式滑条的物理像素值（不依赖属性栏 UI）。
	void setHeadlessSliderPx(float px) { sliderVal = px; }
	bool isHeadless() const { return headless_; }
	static constexpr float mainGap{ 2.f };
	void bindOwner(HWND ownerHwnd);
	// 是否置顶：截图/钉图里属性栏要压在遮罩之上；图片编辑器里它属于普通窗口，
	// 不能浮在别的应用上面（切走时必须跟着窗口一起隐藏）
	void setTopmost(bool on);
	// 把当前打开的浮层（字体下拉 / 表情等气泡）重新压到置顶组最前。
	// 主工具栏或悬停气泡被再次置顶后调用 —— 规则是"后弹出来的永远盖前面"。
	void bringOpenPopupsTop();
	// 复用属性栏的「颜色」色块组件（主栏填充色与二级描边色共用）
	struct ColorTriggerUi {
		Ling::Button* btn{ nullptr };
		Ling::Node* ring{ nullptr };
		ColorSwatchCanvas* swatch{ nullptr };
	};
	ColorTriggerUi makeColorTrigger(Ling::Node* parent);
	// 供 ToolColorPanel 读写色板
	const std::vector<UINT32>& colorPalette() const { return colors; }
	size_t customColorIdx() const { return customColorIndex; }
	size_t selectedColorIdx() const { return colorPanelForStroke_ ? strokeColorIndex : selectColorIndex; }
	// 把色板指到指定颜色（二次选中标注时同步它的颜色）；不在预设里就落到自定义色块
	void selectColorByValue(UINT32 rgba);
	void getColorTriggerAnchor(float& screenCenterX, float& screenBottom) const;
	void notifyStyleChanged();
	void refreshNestedTrigger();
	// 二次选中同步属性后，把各开关按钮的选中态刷成当前工具状态
	void refreshStyleToggles();
	// 全局属性控件回刷：把主滑条 / 二级气泡滑条 / 右栏嵌入滑条及颜色/文字描边
	// 控件同步到当前 ToolSub 成员值（由 refreshStyleToggles 统一调用）。
	// 抑制控件回调，避免刷新过程反过来把刚选中的标注样式改掉。
	void syncOpenStyleControls();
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
		bool isLineDash{}, isLineRound{};
		bool isLine{}, isPenDash{}, isPenSoft{}, isPenMarker{}, isPenFade{};
		bool isPenRound{};
		bool isTextBold{}, isTextItalic{}, isTextUnderline{}, isTextStroke{};
		bool isHighlightBorder{}, isHighlightEllipse{}, isMosaicBlur{};
		bool isArrowFill{}, isNumberFill{}, isNumberNoTail{};
		int rectKind{}, polygonSides{}, starPoints{}, arrowHead{}, lineKind{}, numberStyle{};
		int arrowEnd{};   // 线端装饰：0 无 / 2 圆点（随样式一起回填/下发）
		float cornerRadius{}, lastCornerRadius{};
		int rectOpacity{};
		int penMarkerOpacity{};   // 荧光笔透明度也随「二次选中」载入/还原
		float sliderVal{}, sliderMin{}, sliderMax{};
		std::wstring curSliderKey;
		UINT selectColorIndex{};
		UINT32 sessionCustomColor{}, customColor{};
		float textStrokeWidth{};
		UINT strokeColorIndex{};
		std::wstring textFontFamily;
		std::unordered_map<std::wstring, float> sliderMem;
		std::unordered_map<std::wstring, UINT> colorIndexMem;
	};
	struct MultiStyleFlags {
		bool size{}, color{}, dash{}, round{}, fill{};
		bool bold{}, italic{}, underline{}, textStroke{}, font{};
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
	// 鼠标进入画布前调用：让其它属性栏输入框失焦并释放残留鼠标捕获；
	// 序号 / 水印的常态编辑不在这里结束（与鼠标移动无关）。
	void blurInputs();
	// 序号输入框的「常态编辑」：点进输入框即持续编辑（鼠标移出不退出），
	// 只有点画布（左键照常生效）、右键、点别的工具栏、回车 / Esc 才结束。
	bool numberEditActive() const;
	void endNumberEdit();
	// 水印输入框的常态编辑：与序号一致，鼠标移出属性栏不退出，点画布/工具栏才结束。
	bool watermarkEditActive() const;
	void endWatermarkEdit();
	// 鼠标滚轮停在序号输入框上（未处于编辑态）时加减序号，返回是否消费了这次滚轮
	bool wheelNumberAt(int dir);
	// 右栏颜色条右侧的百分比：悬停滚轮 ±1%（与图片编辑器固定属性行的颜色行同一套交互）
	bool wheelEmbedColorAlpha(POINT pos, int dir);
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
	// 属性栏内容的屏幕原点：内嵌时是宿主窗口里的容器原点，弹窗按它换算锚点
	POINT panelScreenOrigin() const;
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
	// 右栏嵌入：内容折行后按实际占位回写窗口高度
	void syncEmbedHeight();
	// 右栏嵌入：整行滑条（深轨 + 亮色本体可拖 + 左侧标签 + 右侧数值）。
	// outValue / outFill 交回给调用方做数值回填与本体宽度同步；返回覆盖整行的透明滑条。
	Ling::Slider* mountEmbedSlider(float minV, float maxV, float val,
		std::function<void(float)> onChange, const wchar_t* labelKey, const wchar_t* unitText,
		Ling::Label** outValue, Ling::Node** outFill, Ling::Label** outLabel = nullptr,
		Ling::Node** outRow = nullptr);
	const wchar_t* sliderUnitText() const;
	// 右栏：边数/角数与圆角的整行滑轨（与其它滑条同一套样式），随形态显隐
	void initCornerSlider();
	void syncCornerSlider();
	void updateEmbedFormRows();
	// 右栏形状属性栏：8 张卡片（椭圆/多边形/星形/自定义/菱形 + 填充/虚线/圆角）
	void buildEmbedRectCards();
	// 右栏箭头属性栏：8 张卡片（线段/大箭头/趣味箭头/左右箭头/标记箭头/圆点箭头/虚线/圆头）
	void buildEmbedArrowCards();
	// 右栏标注属性栏：8 张卡片（气泡/爆裂/角度/波浪线/错误/正确/虚线/圆头）
	void buildEmbedLineCards();
	// 右栏画笔属性栏：4 张卡片（荧光笔/软笔/虚线/圆头）
	void buildEmbedPenCards();
	// 右栏文字属性栏：4 张卡片（加粗/倾斜/下划线/描边）
	void buildEmbedTextCards();
	// 右栏序号属性栏：4 张卡片（字母序号 / Emoji / 取消填充 / 关闭尾巴）
	void buildEmbedNumberCards();
	// 右栏包浆属性栏：4 张卡片（绿幕 / 三个水印位置）
	void buildEmbedPatinaCards();
	// 包浆水印位置卡片的选中态刷新（非内嵌时回落到二级面板触发卡）
	void refreshPatinaBtns();
	// 右栏包浆第二条滑条：水印大小（8–80）
	void initEmbedPatinaSizeSlider();
	// 右栏水印第一条滑条：倾斜角度（0–360°）
	void initEmbedWmAngleSlider();
	// 右栏水印：202×90 输入框（平铺水印文字）
	void initEmbedWatermarkBox();
	// 右栏序号最下面一行：上一个 / 当前序号 / 下一个（42 + 98 + 42，间距 10）
	void initEmbedNumberValueRow();
	// 右栏 Emoji 序号：202×180 内嵌表情选择框（替代颜色条与「当前序号」行）
	void initEmbedEmojiGrid();
	// 表情框里高亮当前选中的表情（不重建节点，滚动位置不动）
	void refreshEmbedEmojiSelection();
	// 右栏文字：描边颜色整行（插在正常颜色下面，随描边开关显隐）
	void initEmbedStrokeColorRow();
	void updateEmbedStrokeColorRow();
	// 右栏文字：220×100 输入框（下一次落笔的文字）
	void initEmbedTextBox();
	// 荧光笔透明度那一行：只在荧光笔开启时出现
	void updateMarkerOpacityRow();
	// 右栏标注：气泡/爆裂的文字输入框（202×90，随形态显隐）
	void initEmbedFrameTextBox();
	void updateEmbedFrameTextBox();
	// 右栏分组标题（形状 / 背景）
	void addEmbedSectionTitle(const wchar_t* textKey);
	// 右栏颜色条：左边颜色（色块 + #RRGGBB），右边透明度（%）
	void initEmbedColorRow();
	void updateEmbedColorRow();
	// 置灰：右栏卡片保留底色，只把图标本体变灰
	void grayBtn(Ling::Button* b);
	// 悬停提示：右栏嵌入用图片编辑器那套自绘气泡，截图栏仍用系统 tooltip
	void bindTip(Ling::Button* b, const std::wstring& text);
	std::unique_ptr<SettingUi::HoverTip> hoverTip_;
	// 内嵌宿主：内容直接挂在宿主的节点里，属性栏自己的窗口只做样式状态源（不显示）
	Ling::Node* embedHost_{ nullptr };
	Ling::WinBase* embedHostWin_{ nullptr };
	bool textInputMode_{ false };
	// 双缓冲：正在构建的新内容层（隐藏状态），commitEmbedContent 时替换旧内容
	Ling::Node* embedStage_{ nullptr };
	// 滑条的左右箭头光标：控件挂在宿主节点树里，鼠标事件归宿主窗口，光标也得注到宿主上
	void bindEmbedCursor(Ling::WinBase* hostWin);
	// 进入/退出属性栏文字编辑：首次点击就要真正激活属性栏并拿到键盘焦点，
	// 同时通知宿主让出全局按键；退出时恢复 NOACTIVATE 并把焦点还给宿主。
	void beginTextInputMode();
	void endTextInputMode();
	bool hitTextInput(POINT pos) const;
	winrt::event_token embedCursorTok_{};
	Ling::WinBase* embedCursorWin_{ nullptr };
	// 属性栏整块在屏幕上的矩形（内嵌时取宿主节点）
	RECT panelScreenRect() const;
	// 右栏标注：气泡/爆裂文字输入框
	Ling::TextBox* embedFrameText_{ nullptr };
	bool updatingFrameText_{ false };
	Ling::Node* ownContent_{ nullptr };   // initChrome 建的自窗口内容根
	Ling::Button* customBtn{ nullptr };
	Ling::Button* diamondBtn{ nullptr };
	Ling::Button* dotEndBtn{ nullptr };   // 箭头属性栏：圆点端点
	ColorSwatchCanvas* embedColorSwatch{ nullptr };
	Ling::TextBox* embedColorHex{ nullptr };
	Ling::TextBox* embedColorAlpha{ nullptr };
	bool updatingEmbedColor_{ false };
	// 右栏文字：描边颜色整行（只有描边开启时出现）、文字输入框、下划线卡片
	Ling::Node* embedStrokeColorRow_{ nullptr };
	ColorSwatchCanvas* embedStrokeSwatch_{ nullptr };
	Ling::TextBox* embedStrokeHex_{ nullptr };
	Ling::TextBox* embedStrokeAlpha_{ nullptr };
	bool updatingEmbedStroke_{ false };
	Ling::TextBox* embedTextBox_{ nullptr };
	bool updatingEmbedText_{ false };
	// 输入框当前是否绑在画布上正在编辑的文字（false = 只读的空框）
	bool editingTextBound_{ false };
	Ling::Button* underBtn{ nullptr };
	// 值 → 整行滑条的亮色本体宽度
	void syncEmbedSliderFill(Ling::Slider* s, Ling::Node* fill);
	Ling::Node* sliderFill{ nullptr };
	Ling::Node* sidesFill{ nullptr };
	Ling::Node* markerOpacityFill{ nullptr };
	Ling::Slider* cornerSlider{ nullptr };
	Ling::Label* sidesEmbedLabel{ nullptr };
	bool suppressCorner{ false };
	// 形态选择的「记忆」取值：嵌入右栏时不预选任何形态卡片，一律用初始属性的配置款
	int formRememberInt(const wchar_t* tool, const wchar_t* key, int def);
public:
	// numberStyle: 0 数字 / 1 字母 / 2 Emoji（三种序号，无中文）
	enum NumberStyle : int { NumberDigit = 0, NumberLetter = 1, NumberEmoji = 2 };
	// arrowHead: 0 普通 / 1 大箭头 / 2 双箭头 / 3 标注箭头 / 4 趣味箭头（对齐产品属性气泡）
	enum ArrowHead : int { ArrowDefault = 0, ArrowBig = 1, ArrowBoth = 2, ArrowAnnot = 3, ArrowFun = 4 };
	bool isRectFill{ false }, isEllipse{ false }, isRectDash{ false };
	bool isArrowFill{ true }, isNumberFill{ true };
	// 序号「停用尾巴」：数字/字母序号画成纯圆徽章；Emoji 形态下该属性置灰不可用
	bool isNumberNoTail{ false };
	bool isLine{ false }; // 箭头属性栏内切换「线段」（只属于箭头组，与标注无关）
	bool isArrowDash{ false }, isArrowRound{ false };
	// 标注组自己的线型：虚线 / 圆头（与箭头组互不影响）
	bool isLineDash{ false }, isLineRound{ false };
	// 箭头杆身打弯（曲线箭头）
	bool isArrowCurve{ false };
	// 线端样式：0 = 无 / 1 = 平头（端部加一道垂直线）/ 2 = 圆点
	int arrowEnd{ 0 };
	// 标注：气泡 / 爆裂内部文字（右栏输入框写这里，落笔时带进形状）
	std::wstring lineFrameText;
	bool isPenDash{ false }, isPenSoft{ false }, isPenFade{ false };
	// 画笔笔迹（含荧光笔）两端的收头：圆头 / 平头（默认平头）
	bool isPenRound{ false };
	// 荧光笔：与普通画笔共用同一个粗细滑条（显示 4 时实际 28）、半透明
	bool isPenMarker{ false };
	int penMarkerOpacity{ 30 };   // 荧光笔不透明度（10–100）
	bool isLineTransparent{ false }, isTextBold{ false }, isTextItalic{ false };
	// 文字下划线
	bool isTextUnderline{ false };
	bool isMosaicBlur{ false };
	bool isPatinaGreen{ true }, isPatinaWatermark{ true };
	bool isHighlightEllipse{ false }, isHighlightBorder{ false };
	int numberStyle{ NumberDigit };
	int arrowHead{ ArrowDefault };
	int patinaPlan{ 0 }; // 0 右下 / 1 右下角 / 2 中下
	int patinaWmSize{ 20 };
	float watermarkAngle{ 45.f };
	// 水印不透明度（10–100，默认 10）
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
	void closeFontPanel();
	void initFontTrigger();
	void initTranslateLangTrigger();
	void onTranslateLangPicked(const std::wstring& code);
	// 字体行底色：展开期间常亮"悬停色"，收起回到常态（下拉面板与它连成一整块）
	void setFontTriggerActive(bool on);
	// 图片编辑器（内嵌右栏）的字体下拉：外观照合并文档的【文件格式下拉】，
	// 交互照快捷翻译的语言栏（展开时触发框变成搜索框）；窗口内层，不另开窗口所以不抢焦点
	void openEmbedFontPopup();
	void closeEmbedFontPopup();
	// 搜索过滤后重建右栏字体下拉的列表
	void rebuildFontList();
	// 字体行在「显示当前字体」与「搜索框」之间切换（同一个控件，几何不变）
	void setFontFieldSearch(bool on);
	// 搜索态占位提示「搜索字体」：TextBox 聚焦时不画自己的 placeholder，用一条覆盖文字补上
	void updateFontSearchHint();
	// 展开时下拉箭头垂直镜像（同一个字形，不换图标），收起时复位
	void setFontArrowExpanded(bool on);
	// 选中某个系统字体（下标指向 SystemFonts::list()）并收起下拉
	void applyFontAt(int fontIndex);
	std::unique_ptr<SettingUi::InlinePopup> embedFontPopup_;
	Ling::ScrollerBox* fontScroll_{ nullptr };
	Ling::Node* fontListHost_{ nullptr };
	std::vector<int> fontMatches_;   // 过滤后的字体下标（指向 SystemFonts::list()）
	int fontCurrentIndex_{ 0 };   // 当前字体在 SystemFonts::list() 里的下标
	bool updatingFontField_{ false };
	Ling::Button* fontArrow_{ nullptr };   // 字体行右侧箭头（自己可点：展开时点它收起）
	bool fontArrowGuard_{ false };         // 展开那一下同时落在箭头上：吃掉箭头自己的点击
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
	// 退出荧光笔：把颜色透明度还原成打开前的值（荧光笔的 30 只是临时值）
	void restorePenAlphaAfterMarker();
	// 打开荧光笔前的颜色透明度（临时值还原用）
	int penAlphaBeforeMarker{ 100 };
	// 荧光笔 / 软笔不支持虚线：把虚线按钮置灰并强制关闭
	void updateDashAvailability();
	// 序号输入框：日常显示下一个序号，点进去可改成数字或任意文字（含中文）
	void buildNumberInput();
	// 「停用尾巴」开关：紧挨在序号输入框右侧
	void makeNumberNoTailBtn();
	// 「停用填充」开关：排在「停用尾巴」前面（截图工具栏与右栏共用）
	void makeNumberNoFillBtn();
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
	void beginTool(const std::wstring& id, const wchar_t* titleKey = nullptr);
	// 「初始属性 > 初始颜色」：把设置里的颜色落到色板（没记过颜色的工具用它开局）
	void applyInitialColor();
	// 「颜色跟随」：把当前工具实际在用的颜色写回初始颜色（换工具 / 收栏时落盘）
	void flushInitialColorLink();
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
	ColorSwatchCanvas* colorTriggerSwatch{ nullptr };
	std::unique_ptr<ToolColorPanel> colorPanel;
	// 文字工具：字体下拉框（属性栏最前面）
	Ling::Button* fontTrigger{ nullptr };
	Ling::TextBox* fontFieldBox{ nullptr };   // 字体行：显示当前字体的只读框
	Ling::Button* translateLangTrigger{ nullptr };
	Ling::TextBox* translateLangField{ nullptr };
	Ling::Label* fontSearchHint_{ nullptr };  // 展开态「搜索字体」占位（点进搜索行后收掉）
	std::unique_ptr<ToolFontPanel> fontPanel;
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
	// 右栏包浆：第二条滑条「大小」（水印尺寸 8–80）
	Ling::Slider* patinaSizeSlider_{ nullptr };
	Ling::Label* patinaSizeValue_{ nullptr };
	Ling::Node* patinaSizeFill_{ nullptr };
	// 右栏包浆：三个水印位置卡片（与 patinaPlan 的 2/1/0 一一对应）
	std::vector<Ling::Button*> patinaPlanBtns_;
	// 右栏水印：第一条滑条「角度」与 202×90 水印输入框
	Ling::Slider* wmAngleSlider_{ nullptr };
	Ling::Label* wmAngleValue_{ nullptr };
	Ling::Node* wmAngleFill_{ nullptr };
	Ling::TextBox* embedWmBox_{ nullptr };
	// 右栏：荧光笔透明度整行（随形态显隐）
	Ling::Node* markerOpacityRow_{ nullptr };
	// 右栏画笔：圆头卡片
	Ling::Button* penRoundBtn{ nullptr };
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
		bool isLineDash{}, isLineRound{};
		bool isLine{}, isPenDash{}, isPenSoft{}, isPenMarker{};
		bool isPenRound{};
		bool isTextBold{}, isTextItalic{}, isTextUnderline{}, isTextStroke{}, isHighlightBorder{}, isHighlightEllipse{}, isMosaicBlur{};
		bool isNumberNoTail{};
		int rectKind{}, polygonSides{}, starPoints{}, arrowHead{}, lineKind{}, numberStyle{};
		int arrowEnd{};
		int rectOpacity{}, penMarkerOpacity{};
		float cornerRadius{}, lastCornerRadius{}, sliderVal{}, sliderMin{}, sliderMax{}, textStrokeWidth{};
		UINT strokeColorIndex{};
		std::wstring curSliderKey;
		std::wstring textFontFamily;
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
	// 会话内开关记忆（按工具）：填充 / 虚线 / 圆头 / 文字样式等，换工具回来沿用
	struct SessionToggleState {
		bool rectFill{}, rectDash{};
		bool arrowDash{}, arrowRound{};
		int arrowEnd{};
		bool lineDash{}, lineRound{};
		bool penDash{}, penRound{};
		bool textBold{}, textItalic{}, textUnderline{}, textStroke{};
		bool highlightBorder{}, highlightEllipse{};
		bool numberFill{}, numberNoTail{};
		bool mosaicBlur{};
		float cornerRadius{}, lastCornerRadius{};
	};
	std::unordered_map<std::wstring, SessionToggleState> toggleMem_;
	void saveSessionToggles();
	void applySessionToggles(const std::wstring& toolId);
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
	bool headless_{ false };
	bool isVisible{ false };
	// 切工具重建内容时窗口先 hide 起来，等新箭头/尺寸算好再 show；
	// isVisible 仍保持 true，避免宿主在 layout 前把「属性栏已显示」判成 false。
	bool pendingShow_{ false };
	bool hasTools{ false };
	bool flatPopup_{ false };
	// > 0 = 嵌入图片编辑器右栏：窗口宽度锁成该逻辑值，内容折行，高度按内容量出来
	float embedW_{ 0.f };
	// 嵌入时的卡片外观规格（由宿主的主题色填）
	EmbedStyle embedStyle_{};
	// 量高度后回写窗口尺寸期间置位，避免 layout → setSize → layout 递归
	bool embedResizing_{ false };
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
	bool syncingOpenControls_{ false };   // syncOpenStyleControls 执行中：各滑条 onChange 让路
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
	Ling::Button* numberNoFillBtn_{ nullptr };   // 右栏序号的「停用填充」卡片（Emoji 形态置灰）
	Ling::Node* embedEmojiBox_{ nullptr };   // 右栏 Emoji 序号的内嵌表情选择框（202×180）
	Ling::ScrollerBox* embedEmojiScroll_{ nullptr };   // 框内滚动区（一排 4 个，滚轮翻，不画滚动条）
	Ling::Node* embedEmojiList_{ nullptr };            // 表情按钮的容器（高亮遍历用）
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
