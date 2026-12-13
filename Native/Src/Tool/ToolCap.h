#pragma once
#include <include/Ling.h>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "IconCodes.h"
#include "ToolPicker.h"
#include "ToolbarTheme.h"
#include "ToolbarWindow.h"

class WinCap;
class WinPin;
class Tip;

// 截图统一工具条：标注 + 撤销 + 录屏/贴图/OCR/翻译/长截图/二维码 + 关闭/保存/完成。
// 框选与框选内标注都挂在 WinCap（遮罩）owned 链上；仅桌面钉图改绑 WinPin。
class ToolCap : public ToolbarWindow
{
public:
	ToolCap(WinCap* winCap);
	ToolCap(WinPin* winPin);
	~ToolCap();
	void attachToPin(WinPin* winPin, const std::wstring& initialTool = L"");
	// 钉图：隐藏截图专属钮、折叠相邻分隔线、切换确认/取消文案
	void applyPinLayout();
	// 演示模式（全屏画布）：按默认全屏布局的槽位重建工具条
	void applyDemoLayout();
	// 按设置页保存的布局（ToolbarStore）重排运行时槽位表。仅当用户确实存过该布局时才生效，
	// 未自定义过就保持内置默认，避免被动改变。
	void applyStoredLayout(int kind);
	// 演示模式：穿透开关按钮的选中态
	void setDemoThroughState(bool on);
	// 演示模式：快照编辑期间穿透按钮置灰（临时不可用）
	void setDemoThroughDisabled(bool on);
	void setDemoBoardState(bool on);
	void setDemoRecordState(bool on);
	void setDemoSnapshotState(bool on);
	float getBtnCenterX() const;
	// 属性栏跟随的按钮（默认跟随 curId）；白板这类"不是工具"的栏需要单独指定
	void setAnchorId(const std::wstring& id) { anchorId = id; }
	// dropFilters=false：只清选中态，不撤掉视口滤镜（退出贴图编辑用，滤镜算已提交的标注）
	void cancelSelect(bool dropFilters = true);
	// 只恢复工具选中态（不弹属性栏）：白板属性栏收起时还原被临时取消的渐隐画笔
	void restoreToolSelection(const std::wstring& id);
	void selectTool(const std::wstring& id);
	// 「工具循环」(系统按键 Tab)：在当前工具栏可见的绘图工具槽位之间循环切换一个。
	// 走 onClickCap（与点击按钮同一路径），不另写选中逻辑
	void cycleTool();
	// 「系统按键」点某个槽位：与鼠标点击**同一套**语义（含"再按一次 = 再点一次 = 关闭"）。
	// subTool 非空时先把该槽位切到指定子工具（包浆 / 水印 / 高亮），再按点击语义处理。
	// 这是命令键唯一的入口 —— 以前它直接调 startAnnotate，绕开了点击里的切换逻辑，
	// 于是"按一下打开、再按一下不会关闭"。
	void activateSlot(const std::wstring& slotId, const std::wstring& subTool = L"");
	// 这颗按钮此刻在不在栏上：槽位存在 **且** 没被「工具栏外观」隐藏。
	// 命令键生效与否只看这一条 —— 与"点得到"完全等价。
	bool slotAvailable(const std::wstring& slotId) const;
	// 框选同表面标注：选中工具并打开属性栏（不移交窗口）
	void selectAnnotTool(const std::wstring& id);
	void bindOwner(HWND ownerHwnd);
	void updateUndoEnabled();
	// 让「识别 / 翻译」两个按钮的选中态与当前浮层（识别 or 翻译 or 无）保持一致。
	// 浮层被 WinCap 收起（改选区等）时也要由宿主调一次，不能只靠点按钮那条路径。
	void syncOcrTranslateButtons();
	// 动作型按钮（识别 / 翻译 / 显示光标 / 鼠标穿透）的选中态统一从宿主状态推导。
	// 点按钮、按系统按键、面板被自动收起，全部走这一处 ——
	// 以前选中态是在点击处理器里手动设的，快捷键触发只跑了动作，按钮就不亮。
	void syncActionStates();
	// 水印槽位：亮 = 属性栏开着，或输入过自定义文字（见 .cpp 注释），与"是否选中该工具"分开
	void syncWatermarkState();
	std::wstring resolveToolId(const std::wstring& slotId) const;
	// 内置的停悬气泡候选（未经初始属性裁剪）：设置页「初始属性」编辑气泡内容时用
	static const std::vector<ToolPickItem>* getBuiltinSubTools(const std::wstring& slotId);
	// 当前槽位 id。演示模式下 laser / pen 是同级排他槽位，laser 经 resolveToolId
	// 映射到底层画笔工具（见 applyDemoLayout 的 pickedSub），所以标注引擎拿到的仍是 pen。
	std::wstring curId;
	std::wstring anchorId;   // 非空时属性栏按这个按钮居中（白板栏）
private:
	class AnnotHost* annotHost() const;
	void onCreated() override;
	// 盖住选区边角时把命中测试穿透给遮罩宿主
	WinCap* maskHost() const override;
	// 工具条外形：圆角条
	void drawChrome(ID2D1DeviceContext* ctx) override;
	// 收起附加悬停面板（形状选择器）
	void hideExtraHoverTips() override;
	void onClick(Ling::Button* btn);
	void onClickCap(Ling::Button* btn);
	void onClickPin(Ling::Button* btn);
	// 点击前后的三段，点击与命令键共用：收气泡 / 选中槽位 / 再点已选中的槽位
	void prepareClick(Ling::Button* btn);
	void clickSlot(Ling::Button* btn);
	void onClickSelected(Ling::Button* btn);
	// 「取消」：已画标注时按「功能设置 > “取消”弹窗」先确认，避免误触丢内容
	void requestCaptureClose();
	void onHoverMove(POINT pos);
	void onHoverMoveInner(POINT pos);
	// 悬停这一步可能会弹出/重置顶子工具气泡或提示条，它们会把主栏一并提到置顶组最前；
	// 之后把已经打开的属性浮层（字体下拉等）重新压回最上面。
	void raiseOpenPropPopups();
	void scheduleHidePicker();
	void cancelHidePicker();
	void onPickerHideTimer();
	void pickSub(const std::wstring& slot, const std::wstring& subId);
	void updateSlotButton(const std::wstring& slot);
	void showToolSubForEffective(const std::wstring& eff);
	void showComingSoon();
	void applyNormalStyle(Ling::Button* btn);
	void applySelectedStyle(Ling::Button* btn);
	void applyActionColors(Ling::Button* btn);
	void refreshSize();
	// 跨屏后按新显示器的缩放重算尺寸（ToolbarWindow::adoptMonitorDpi 的回调）
	void onDpiAdopted() override;
	void initDragHandle();
	void onDragDown(POINT pos, bool isRight);
	void onDragMove(POINT pos);
	void onDragUp(POINT pos, bool isRight);
	// 演示模式「工具栏贴边」：拖动结束后按设置吸附边缘 / 自动隐藏
	void applyDemoEdgeBehavior();
	void demoCollapseToEdge();
	void demoExpandFromEdge();
	void onDemoEdgeTimer();
	float contentLeadWidth() const;
	float dragMarginRight() const;
	float contentPadRight() const;
	float iconSideInset() const;
	float splitterSlotW() const;
	std::vector<bool> visibleSlots() const;
	void applySlotVisibility();
	static bool isAnnotationTool(const std::wstring& id);
	static bool isCapFeature(const std::wstring& id);
	static bool isPinHidden(const std::wstring& id);
	static bool isPinOnly(const std::wstring& id);
	static bool hasSubTools(const std::wstring& slotId);
	static const std::vector<ToolPickItem>* getSubTools(const std::wstring& slotId);
private:
	WinCap* winCap{ nullptr };
	WinPin* winPin{ nullptr };
	bool demoLayout{ false };   // 演示模式工具条（槽位见 applyDemoLayout）
	bool dpiChanged{ false };
	bool draggingBar{ false };
	POINT dragGrabOffset{};
	// 演示模式「工具栏贴边」（demoEdgeBehavior）：0 吸附边缘 / 1 自动隐藏（贴边收起、鼠标到边缘弹出）/ 2 无
	bool demoAutoHide{ false };
	bool demoCollapsed{ false };
	int demoEdge{ -1 };              // 0 上 / 1 下
	int demoExpandX{ 0 }, demoExpandY{ 0 };
	static constexpr UINT demoEdgeTimerId{ 211 };
	// 与录屏工具栏「贴边自动隐藏」同一套：缩进后只露 4px 的条，鼠标移出 150ms 后缩回
	static constexpr int demoPeekStripPx{ 4 };
	static constexpr UINT demoPeekHideDelayMs{ 150 };
	void scheduleDemoCollapse();
	std::unique_ptr<ToolPicker> picker;
	std::map<std::wstring, std::wstring> pickedSub;
	Ling::Button* hoverBtn{ nullptr };
	static constexpr UINT pickerHideTimerId{ 210 };
	Ling::Button* dragHandle{ nullptr };
	inline static float btnSize{ 42.f };
	static constexpr float toolbarRadius{ ToolbarTheme::borderRadius };
	static constexpr float hoverRadius{ ToolbarTheme::hoverRadius };
	static constexpr float hoverInset{ 4.f };
	static constexpr float spliterW{ 1.f };
	static constexpr float spliterH{ 18.f };
	void styleToolbarBtn(Ling::Button* btn);
	// 槽位按钮图标：默认形态是复合图标（模糊）时叠两层。
	// 换图标只摘掉自己加的那层，不能 removeAllChildren —— Button 内部还有一个文字子节点。
	void setSlotIcon(Ling::Button* btn, const std::wstring& toolId,
		const std::wstring& fallback, uint32_t color);
	void restyleSlotOverlay(Ling::Button* btn, const std::wstring& toolId, uint32_t color);
	// 停悬气泡：按「快捷键提示」开关决定是否追加当前键位（"形状" → "形状（1）"）。
	// lookup 留空 = 用 btn->id 再经 resolveToolId 取到已选子工具
	void bindTip(Ling::Button* btn, const std::wstring& text, const std::wstring& lookup = L"");
	std::vector<std::wstring> btnIds = {
		L"border",L"opacity",L"|",
		L"show-cursor",
		L"rect",L"arrow",L"pen",L"text",L"number",L"mosaic",L"eraser",L"|",
		L"undo",L"|",
		L"extra",L"pin",L"ocr",L"translate",L"long",
		L"save",L"close",L"clipboard"
	};
	std::vector<std::wstring> btnCodes = {
		Icon::DashRect,Icon::Opacity,L"|",
		Icon::Cursor,
		Icon::Rect,Icon::Arrow,Icon::Pen,Icon::Text,Icon::Number,Icon::Mosaic,Icon::Eraser,L"|",
		Icon::Undo,L"|",
		Icon::Video,Icon::Pin,Icon::Ocr,Icon::Translate,Icon::LongShot,
		Icon::Save,Icon::Cancel,Icon::Done
	};
	std::vector<std::wstring> btnTips = {
		L"pin.showBorder",L"pin.opacityTool",L"",
		L"tool.showCursor",
		L"tool.rect",L"tool.arrow",L"tool.pen",L"tool.text",L"tool.number",L"tool.mosaic",L"tool.eraser",L"",
		L"tool.undo",L"",
		L"cap.video",L"tool.pin",L"cap.ocr",L"tool.translate",L"cap.long",
		L"tool.save",L"tool.close",L"tool.clipboard"
	};
	std::vector<Ling::Button*> btns;
	std::vector<Ling::Node*> splitterNodes;
	std::vector<std::pair<Ling::Button*, Ling::Node*>> slotOverlays;   // 各槽位上的复合图标叠层
};
