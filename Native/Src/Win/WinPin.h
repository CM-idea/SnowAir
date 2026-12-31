#pragma once
#include "AnnotHost.h"
#include "PinShake.h"
#include "../Image/AnimatedImage.h"
#include "../Win/ImageTransform.h"

class ShapeText;
class ToolOcr;
struct OcrResult;
// 桌面钉图：AnnotHost 标注 + 拖移/缩放。框选阶段标注在 WinCap 上，不再 lockToCap。
// 非编辑态悬停显示锁/编辑/关闭；编辑态用精简 ToolCap（确认保留矢量 / 取消回滚本轮）。
// 另含：右键菜单、双击缩略图、滚轮/拖边缩放、不透明度、变换、专注/置顶、识别文字。
class WinPin : public AnnotHost
{
public:
	~WinPin();
	static void init(int x, int y, int w, int h, const std::wstring& initialTool = L"", std::unique_ptr<ToolCap> toolCap = nullptr);
	static WinPin* initFromData(int x, int y, int w, int h, std::vector<BYTE>& data,
		const std::wstring& sourcePath = L"");
	static bool hasWindow();
	static void dispose();
	// 全局热键「恢复历史贴图」：按「历史记录 > 贴图」顺序，每次恢复下一条（新的在前），
	// 只读历史文件重新贴出，删记录 / 文件丢失 / 已在桌面上的跳过
	// 返回本次是否真的从历史恢复出一张贴图
	static bool restoreLastClosed();
	// 全局热键「隐藏/显示贴图」：临时隐藏 / 放回全部贴图（不落盘，重启照常显示）
	static void toggleAllHidden();
	// 外观页改了贴图边框颜色 / 粗细 / 圆角后，让已经开着的贴图立即重绘
	static void refreshBorderAppearance();
	void layoutTools() override;
	void forwardKey(UINT key) override;
	// 标注 ↔ 客户区 的唯一映射：与 layout() 绘制取景同一个 cropSourceRect()，
	// 命中 / 拖拽 / 文字编辑 / 滚轮都走这里，不再用单独的一套 scale 换算。
	D2D1_POINT_2F annotToClientPt(float ax, float ay) const override;
	D2D1_POINT_2F clientToAnnotPt(float cx, float cy) const override;
	// 可编辑内容范围（底图像素坐标），不包含截图导出阴影烘焙出的透明边。
	// 水印/包浆/高亮都从这里取内容矩形，不再用“整张 screenImg”冒充内容本身。
	D2D1_RECT_F annotContentRect() const override;
	float annotContentCornerRadius() const override { return contentCornerRadius_; }
	bool annotShapeClip(D2D1_RECT_F& rect, float& radius) const override;
	void copyToClipboard();
	void saveToFile();
	// 接管从截图/其它宿主克隆来的矢量标注，并把标注坐标系平移到本贴图的底图像素坐标。
	void adoptShapes(std::vector<std::unique_ptr<ShapeBase>> shapes, float dx, float dy);
	// 截图导出直接回传的烘焙内容帧（真实边界 + 实际圆角半径）；描边与内容裁剪共用。
	void setBakedContent(const ImageTransform::PixelRect& content);
	// 保留未加贴图边框时的原始截图外观；之后边框开关/圆角变化可即时换回或重建。
	void setPinShadowSource(std::vector<BYTE> pixels, int width, int height,
		const ImageTransform::PixelRect& content);
	// 按当前边框显隐/圆角切换“源截图外观”或“贴图圆角重建外观”。
	void applyPinShadowAppearance();
	void bindToolChrome();
	void raiseToolChrome();
	void setEditing(bool on);
	void finishEditing(bool apply);
	void toggleBorderVisible();
	// 右键“销毁贴图”：关闭当前窗口并从贴图历史里移除，不删除原截图文件。
	void destroyPin();
	// 同一张图已经贴在桌面上：不再新建，把它抬到最前并抖动提示
	void pulseDuplicate();
	// 太小的贴图放不下悬停控件（锁/编辑/关闭），只保留右键菜单
	bool hidesHoverChrome() const;
	// 锁定 + 半透明 = 当参考图用：默认鼠标穿透，能直接操作贴图下面的内容；
	// 只把右上角的锁定按钮留出来，否则没法解锁。
	bool pinClickThrough() const;
	bool hidesEditClose() const;
	bool isEditing() const { return editing; }
	bool isBorderVisible() const { return borderVisible; }
	int getOpacityPercent() const { return opacityPercent; }
	// 编辑工具栏「透明度」按钮回写入口
	void setOpacityPercent(int percent);
	// AnnotHost 接口：供 ToolSub 的「透明度」属性栏读写画面不透明度
	int  pinOpacityPercent() const override { return getOpacityPercent(); }
	void setPinOpacityPercent(int percent) override { setOpacityPercent(percent); }
private:
	enum class HoverBtn { None, Lock, Edit, Close };
	enum class ZoomMode { Direct, Crop };
	WinPin(int x, int y, int w, int h, const std::vector<BYTE>* data = nullptr, const std::wstring& initialTool = L"", std::unique_ptr<ToolCap> toolCap = nullptr);
	void captureEditBaseline();
	void restoreEditBaseline();
	void clearEditBaseline();
	void onCreated() override;
	void layout() override;
	void onMinMaxInfo(MINMAXINFO* mmi) override;
	LRESULT onHitTest(const POINT pos) override;
	void onDown(POINT pos, BOOL isRight);
	void onMove(POINT pos);
	void onUp(POINT pos, BOOL isRight);
	void onKey(UINT key);
	void onTimerCB(UINT id);
	void onClosed();
	BOOL setCursor() override;
	void applyEmptyToolCursor() override;
	void restoreWindowState(HWND foregroundBeforeDialog, const RECT& before);
	void applyWinSize();
	void adoptMonitorDpi();
	D2D1_SIZE_U getImgSize() const;
	void syncContentRect(const BYTE* bgra, int width, int height);
	// 控件专用客户区坐标框：真实内容矩形经宿主取景变换后，再裁到可见窗口内。
	// 锁/编辑/关闭按钮、悬停显隐、拖边热区和缩放提示共用；阴影留白不参与。
	D2D1_RECT_F contentClientFrame() const;
	void applyScale(float newScale, POINT anchor);
	void paintScaleTip(ID2D1DeviceContext* ctx);
	void paintHoverChrome(ID2D1DeviceContext* ctx);
	// 悬停图标与缩放提示的字号/布局都乘了 dpi，是「建时定格」的资源：换屏后必须重建
	void refreshDpiResources();
	void refreshScaleTip();
	void refreshTip();                             // 按 tipKind 重建左下角胶囊文字（缩放 / 透明度共用）
	void showOpacityTip();
	void adjustOpacityByWheel(float space, float percentPerNotch);
	void persistPinPosition();        // 滚轮调透明度（5%/格，夹在 5%~100%）
	void paintHoverBtn(ID2D1DeviceContext* ctx, const D2D1_RECT_F& r, IDWriteTextLayout* icon, uint32_t iconColor,
		bool hovered, bool solid = false);
	D2D1_RECT_F lockBtnRect() const;
	D2D1_RECT_F closeBtnRect() const;
	D2D1_RECT_F editBtnRect() const;
	HoverBtn hitHoverBtn(POINT pos) const;
	HoverBtn hitHoverBtnAt(POINT pos) const;   // 不含"鼠标是否在窗口内"的判断（浮层转发用）
	// 按光标位置刷新悬停控件显隐（命中变了才重绘，识别浮层开着时同步重画它的控件）
	void syncHoverChrome(POINT pos);
	// 无条件收起悬停控件：拖动开始、鼠标离开时用；本来就没显示则什么也不做
	void hideHoverChrome();
	// 识别浮层在贴图之上：控件改画在浮层里，悬停/点击由浮层转发回来
	void pinChromeHover(POINT pos);
	bool pinChromeDown(POINT pos);
	// 点击贴图会把贴图抬到置顶组最前，识别浮层会被压住 —— 每次激活后重新把浮层抬回来
	void raiseOcrPanel();
	// 把当前贴图（含标注）导出成临时 PNG，交给图片编辑器导入
	void importToImageEditor();
	Microsoft::WRL::ComPtr<IDWriteTextLayout> makeHoverIcon(const wchar_t* code);
	bool sizePreviewOrigin(float& cx, float& cy, float& halfSpan) const override;
	bool annotRightClick() override;
	bool annotDoubleClick() override;
	bool annotEmptyToolDrag(POINT pos) override;
	void annotAfterEmptyToolUp() override;

	// —— 本次新增功能 ——
	void showContextMenu(POINT screenPt);          // 右键菜单
	void enterThumbnail(POINT cursorClientPos);    // 进入缩略图
	void exitThumbnail();                          // 退出缩略图
	float effectiveOpacity() const;                // 画面层不透明度（悬停按 100%）
	void applyTopMost(bool on);
	// 被「置顶守护」拦下一次降级后，把压在贴图上面的识别浮层重新抬回来（见 TopMostGuard.h）
	void onTopMostReasserted();
	void setFocusMode(bool on);
	void rotateImage90(bool clockwise);
	void mirrorImage(bool horizontal);
	void applyImageTransform(int quarterTurns, bool flipH, bool flipV = false); // 烘焙标注 + 变换底图（quarterTurns: +1=顺时针90, -1=逆时针90, 0=不转）
	void setZoomMode(ZoomMode m);
	D2D1_RECT_F cropSourceRect(float& f) const;    // 取景源矩形（图像像素）+ 缩放因子
	int hitResizeEdges(POINT pos) const;           // 命中的边位（0=无）
	void refreshOcrPanel();
	// 叠层跟着窗口重新对齐：先收起，停手 200ms 后按新尺寸重建（复用定时器 102）。
	// 逐帧重建太贵（每个文本框一套 swap chain），滚轮缩放和拖边框改尺寸都走这里。
	void deferOcrRelayout();
	void toggleOcrPanel();
	// 后台识别完成回主线程：gen 对不上（又点了一次 / 贴图已关）就整条丢弃。
	void applyOcrResult(unsigned gen, OcrResult result, std::vector<BYTE> px, int w, int h);
	// 识别期间贴图可能被关掉：后台线程只带 HWND 回来，按句柄找回对象，拿不到就丢弃
	static WinPin* findByHwnd(HWND h);
	// —— 动图贴图（GIF / 动画 WebP / APNG）——
	void loadPinAnimation(const std::wstring& sourcePath);
	void applyPinAnimationFrame(size_t index);
	void startPinAnimationTimer();
	void pausePinAnimation();
	void resumePinAnimation();
	void stopPinAnimation();
	bool hasPinAnimation() const { return pinAnimation && pinAnimation->valid(); }
	// 在所有开着的贴图里找同一张图（尺寸 + 像素指纹都相同、且还没被标注过）：
	// 命中就返回它，调用方不再新建窗口。
	static WinPin* findDuplicate(int w, int h, uint64_t hash);
private:
	Ling::Canvas* canvas{ nullptr };
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> borderBrush;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hoverBtnBg;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hoverIconBrush;
	Microsoft::WRL::ComPtr<IDWriteTextLayout> scaleTip;
	Microsoft::WRL::ComPtr<IDWriteTextLayout> iconLock, iconUnlock, iconEdit, iconClose;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushTipBg, brushTipText;
	Microsoft::WRL::ComPtr<ID2D1Layer> opacityLayer;
	Microsoft::WRL::ComPtr<ID2D1Layer> clipLayer;                    // 圆角裁剪层（边框开启且圆角>0）
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;  // 与边框外缘一致的圆角形状
	float clipGeoW{ -1.f }, clipGeoH{ -1.f }, clipGeoRad{ -1.f };    // clipGeo 对应的窗口尺寸/圆角（变了才重建）
	// 标注层的真实内容裁剪（只包住 paintShapes，边框/悬停按钮在它外面画）
	Microsoft::WRL::ComPtr<ID2D1Layer> shapeClipLayer;
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> shapeClipGeo;
	D2D1_RECT_F shapeClipGeoRect_{};
	float shapeClipGeoRad{ -1.f };
	// screenImg 是“展示用底图”，可能含导出效果加出的透明阴影边；这里才是实际图像内容。
	// 两者都在底图像素坐标里，只差一个裁切矩形，不再另建一套 DPI/缩放坐标。
	D2D1_RECT_F contentRect_{};
	float contentCornerRadius_{ 0.f };
	// 贴图自己的两种外观：无边框时用源截图原貌（源图直角就保持直角）；
	// 显示边框时按贴图圆角重建。两者像素尺寸相同，只是轮廓/阴影不同。
	std::vector<BYTE> pinShadowSource_;
	int pinShadowSourceW_{ 0 }, pinShadowSourceH_{ 0 };
	ImageTransform::PixelRect pinShadowSourceContent_{};
	bool showingRebuiltShadow_{ false };
	float rebuiltShadowRadius_{ 0.f };
	// 无边框时只在悬停显示投影：rest 图常驻，投影图按需从同一底图重建并缓存。
	Microsoft::WRL::ComPtr<ID2D1Bitmap1> pinRestImg_;
	Microsoft::WRL::ComPtr<ID2D1Bitmap1> pinShadowImg_;
	float pinShadowImgRadius_{ -1.f };
	bool pinHoverShadowVisible_{ false };
	bool isClosed{ false };
	bool dpiChanged{ false };
	float appliedDpi_{ 0.f };
	bool editing{ false };
	// MCP 贴图：使用无界面 ToolSub，不提供交互式编辑入口
	bool headless_{ false };
	std::unique_ptr<AnimatedImage::Animation> pinAnimation;
	size_t pinAnimFrame{ 0 };
	bool pinAnimPaused{ false };
	static constexpr UINT kPinAnimTimerId{ 104 };
	bool locked{ false };
	bool borderVisible{ true }; // 对齐当前始终画绿边；可用工具栏开关关闭
	bool hoverChromeVisible{ false };
	// 另存为对话框收尾期间吞掉 Esc / 回车：取消对话框的按键会落到贴图上，导致贴图被误关
	ULONGLONG suppressKeysUntil{ 0 };
	// 对话框关闭后的短暂窗口：系统可能把取消点击回放到贴图上，这段内的按下直接忽略
	ULONGLONG suppressMouseUntil{ 0 };
	HoverBtn hoverBtn{ HoverBtn::None };
	// —— 穿透态下的"长按锁定按钮 2 秒解锁" ——
	// 穿透时整窗收不到鼠标消息，只能定时器轮询左键状态与光标位置，够了就解锁。
	void ensureLockHoldTimer(bool on);
	void pollLockHold();
	// 鼠标是否正停在这张贴图上（且没被别的窗口盖住）。
	bool cursorOverPin() const;
	// 候选窗口是否属于本贴图（贴图本体或盖在其上的 OCR 文字层）。
	bool isPinWindow(HWND window) const;
	// 本贴图（含盖在其上的 OCR 文字层）是否为前台窗口。
	bool isPinForeground() const;
	// 鼠标悬停在贴图上时临时持有全局 Esc（移开/被遮挡/会话占用时释放）。
	void updateHoverEsc();
	// 按 pinClickThrough() 统一切换"整窗鼠标穿透"：WS_EX_TRANSPARENT + 长按检测定时器
	void syncClickThrough();
	bool lockHoldTimerOn_{ false };
	bool lockHoldActive_{ false };
	ULONGLONG lockHoldStart_{ 0 };
	float lockHoldProgress_{ 0.f };   // 0–1，画绿色进度环用
	static constexpr UINT kLockHoldTimerId{ 105 };
	static constexpr UINT kLockHoldPollMs{ 40 };
	static constexpr UINT kEscHoverTimerId{ 106 };
	static constexpr UINT kEscHoverPollMs{ 50 };
	static constexpr ULONGLONG kLockHoldMs{ 2000 };
	std::wstring pendingTool;
	// 进入编辑时的标注快照，取消时回滚
	size_t editBaselineSize{ 0 };
	std::vector<bool> editBaselineUndo;
	bool hasEditBaseline{ false };

	// —— 缩略图 ——
	bool thumbnail{ false };
	int preThumbX{ 0 }, preThumbY{ 0 }, preThumbW{ 0 }, preThumbH{ 0 };
	float preThumbScale{ 1.f };
	// —— 缩放模式 ——
	ZoomMode zoomMode{ ZoomMode::Direct };
	float cropScale{ 1.f };
	float cropCenterX{ -1.f }, cropCenterY{ -1.f };
	// 缩放中识别结果被暂时收起（只隐藏不销毁），停手后由定时器恢复（见 onTimerCB 的 102）
	bool ocrHiddenByZoom{ false };
	// 后台识别：ocrPending_ = 有一次识别在跑；ocrGen_ 换代让在途结果作废（取消 / 关窗）
	bool ocrPending_{ false };
	unsigned ocrGen_{ 0 };
	// —— 外观/状态 ——
	int opacityPercent{ 100 };
	int tipKind{ 0 };                 // 左下角胶囊内容：0 缩放百分比 / 1 透明度
	// 本次悬停期间用滚轮调过透明度：期间按设定值绘制（不被"悬停显示原图"盖掉），鼠标移出即复位
	bool opacityWheelShown{ false };
	float opacityWheelRemainder_{ 0.f };   // 高精度滚轮 / 触摸板的小数余量，实现连续微调
	bool topMost{ true };
	bool focusMode{ false };
	bool hiddenByFocus{ false };
	// —— 拖边缩放 ——
	int edgeResize{ 0 };
	POINT edgeStartGlobal{ 0, 0 };
	int edgeStartX{ 0 }, edgeStartY{ 0 }, edgeStartW{ 0 }, edgeStartH{ 0 };
	float edgeStartScale{ 1.f };
	// —— 识别文字 ——
	std::unique_ptr<ToolOcr> toolOcr;
	// —— 重复贴图 ——
	uint64_t contentHash{ 0 };        // 底图像素指纹（0 = 未知，不参与重复判定）
	// 这张贴图在「历史记录 → 贴图」里的条目 id；删除历史记录后恢复热键不再恢复它
	std::wstring pinHistoryId;
	PinShake::State shakeState;       // 「重复」抖动提示
	// 窗口短边小于这个值就收起悬停控件；控件本身按 dpi 缩放，阈值也跟着缩放
	static constexpr float kChromeMinSide{ 50.f };
	// 小贴图只保留锁按钮：编辑/关闭在右键菜单里都有，悬停按钮会挡住内容
	static constexpr float kEditCloseMinWidth{ 200.f };
	static constexpr float kEditCloseMinHeight{ 120.f };

	static constexpr float kBtn{ 32.f };
	static constexpr float kBtnGap{ 8.f };
	static constexpr float kBtnInset{ 10.f };
};
