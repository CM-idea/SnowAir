#pragma once
#include "AnnotHost.h"
#include "CutMask.h"
#include "../Shape/LaserStroke.h"
#include "MouseFxParams.h"
#include "CapVideo.h"

class CapLong;
class ToolbarWindow;
class ToolOcr;
class ToolQrcode;
namespace ImageTransform { struct PixelRect; }
// 录制期的选框层：独立的透明置顶窗，只画选框描边/控点/标签，并用 WDA_EXCLUDEFROMCAPTURE
// 排除在录制画面之外（主窗口还要录标注/鼠标高亮，不能整窗排除）。定义见 WinCap.cpp。
class SelectionChrome;
// 截图主窗口：全屏底图上框选 + 同表面标注；导出/贴图再按选区裁切。
class WinCap : public AnnotHost
{
public:
	static constexpr uint64_t kTag = 1ull << 0;
	virtual uint64_t typeMask() const override { return kTag | AnnotHost::kTag; }
	~WinCap();
	// 进入截图会话时的起始形态（决定建窗后要不要接着切到录屏/演示画布）
	enum class StartMode { Normal, Record, Demo };
	// simulatedSession：功能演示模式下由热键启动的“模拟会话”：
	// 本会话里的截图/长截图/录屏/演示画布输出只模拟反馈，不落盘、不写剪贴板/历史。
	static void init(StartMode mode = StartMode::Normal, bool simulatedSession = false);
	// 功能演示的可视辅助宿主：独立于主截图会话的全屏点击穿透层，复用本类的按键/鼠标效果组件。
	static void beginFeatureDemoEffects();
	static void endFeatureDemoEffects();
	static WinCap* effectsHost();
	static WinCap* effectsKeyHost();
	bool isEffectsHost() const { return effectsHostMode_ || effectsKeyHostMode_; }
	// 本次会话是否功能演示的模拟会话（会话级标记，随会话对象生命周期）。
	bool isSimulatedSession() const { return simulatedSession_; }
	// init 的第二段：抓屏在工作线程做完后回 UI 线程建窗（见 init 的实现注释）。
	// enterArg：命令行 --enter=... 的一次性入口，只对本次会话生效（见 init）。
	static void initNow(StartMode mode, std::shared_ptr<std::vector<BYTE>> grab,
		const std::wstring& enterArg, bool simulatedSession = false);
	static WinCap* get();
	static void dispose();
	static void stopIfRecording();
	// 托盘「屏幕录制」：照常进截图态（悬停找元素 → 拖框选），框完直接换成录屏工具栏
	static void beginRecordPick(bool simulatedSession = false);
	// 托盘「演示画布」：整屏实时画布 + 顶部居中工具栏（全屏画布/演示模式）
	static void beginDemoCanvas(bool simulatedSession = false);
	// 静默截图关闭时：跳过框选，按给定屏幕矩形直接进入标注并显示截图工具栏，由用户手动完成。
	// focusWindow=true 表示这次是「截取焦点窗口」热键带进来的：开着「保存窗口名」时用固定文件名。
	static void beginWithRect(const RECT& screenRect, bool focusWindow = false,
		bool simulatedSession = false);
	// 启动后的一次性预热：建一个隐藏小窗 + Tip，把 comctl32/tooltip 首次初始化提前付掉。
	// tip（默认）只热 tooltip；tipd2d 还把 D3D/D2D 设备热掉；off 关闭。
	// requestedMode 为空时读 SNOWAIR_WARMUP；再为空则默认 "tip"。
	static void warmupOnce(const std::wstring& requestedMode = L"");
	// 演示模式：选画笔（fade=true 为渐隐画笔/laser），并同步工具条按钮选中态
	void startPenSlot(bool fade);
	// 演示模式：穿透开关（让出鼠标给桌面，标注仍留在屏幕上）
	void toggleDemoThrough();
	// —— 演示画布：白板（背景）——
	void toggleDemoBoard();                       // 首次开启（白色铺满）/ 已开启则收展属性栏
	bool demoBoardActive() const { return demoBoard_.mode != DemoBoard::Mode::None; }
	bool demoBoardAdjusting() const { return demoBoard_.adjust; }
	// 白板「编辑背景」期间画的标注归入背景层（见 ShapeBase::backgroundLayer）
	bool boardBackgroundEditing() const override { return demoMode && demoBoard_.adjust; }
	// 白板属性栏是否处于"打开"意图：选别的工具只是临时把它替换掉，
	// 取消工具后要恢复回来（见 ToolCap::cancelSelect）
	bool demoBoardBarOpen() const { return demoBoardBarOpen_; }
	void restoreDemoBoardBar();
	bool demoBoardPpt() const { return demoBoard_.mode == DemoBoard::Mode::Ppt; }
	bool demoBoardImages() const { return demoBoard_.mode == DemoBoard::Mode::Images; }
	UINT32 demoBoardColor() const { return demoBoard_.color; }
	int demoBoardOpacity() const { return demoBoard_.opacity; }
	void demoBoardSetOpacity(int percent);       // 纯色背景不透明度 0–100
	int demoBoardPageCount() const { return (int)demoBoard_.pages.size(); }
	void demoBoardClear();                        // 无色：清背景（PPT 同时结束放映）
	void demoBoardSetColor(UINT32 color);
	void demoBoardPickColor(Ling::Button* anchor);   // 「自定义」取色：自绘取色板，锚定到触发色块
	void demoBoardPickBackground();               // 选择背景（图片多选 / PPT）
	void demoBoardToggleAdjust();                 // 调整背景开关（PPT 时不可用）
	void demoBoardStepPage(int delta);            // PgUp/PgDn
	// 背景尺寸的撤销/重做：page<0 表示纯色背景，否则是图片页码
	int demoBoardPageIndex() const;
	void demoBoardRestoreRect(int page, const D2D1_RECT_F& r);
	// —— 演示画布：屏幕录制 ——
	// 点工具栏「屏幕录制」：展开/收起专用属性栏（录制中再点只是重新摆出来）
	void toggleDemoRecorder();
	void demoRecToggle();          // 开始 / 暂停 / 继续
	void demoRecToggleAudio();
	void demoRecToggleMic();
	void demoRecToggleGif();
	void demoRecSaveAs();          // 停止 → 保存对话框 → 留在演示
	void demoRecCancel();          // 停止 → 丢弃 → 留在演示
	void demoRecFinish();          // 停止 → 文件进剪贴板 → 退出演示
	bool demoRecRunning() const { return demoRecRunning_; }
	bool demoRecPaused() const { return demoRecPaused_; }
	bool demoRecGifMode() const { return demoRecGif_; }
	bool demoRecAudioOn() const { return demoRecAudio_; }
	bool demoRecMicOn() const { return demoRecMic_; }
	int demoRecElapsed() const { return demoRecElapsed_; }
	// 已点完成/另存为，后台还在编码收尾：期间禁止重开录屏、退出画布，
	// 等回调清掉标记后再继续，避免旧回调作用到新录制。
	bool demoRecFinishing() const { return demoRecFinishing_; }
	// —— 演示画布：快照 ——
	// 点工具栏「快照」：展开/收起快照属性栏
	void toggleDemoSnapshotBar();
	void closeDemoSnapBar();
	void createDemoSnapshot();       // 把当前画面 + 标注固化为一个新快照
	void deleteDemoSnapshot();       // 删除当前选中的快照
	void saveDemoSnapshots();        // 按顺序批量导出为 base-1、base-2…
	void selectDemoSnapshot(int index);   // 选中；再点同一个 = 回到实时
	void moveDemoSnapshot(int from, int to);
	int demoSnapshotCount() const { return (int)demoSnaps_.size(); }
	int demoSnapshotSelected() const { return demoSelSnap_; }
	bool demoSnapshotActive() const { return demoSelSnap_ >= 0; }
	Microsoft::WRL::ComPtr<ID2D1Bitmap1> demoSnapshotBitmap(int index) const;
	// 取样源：快照选中时返回冻结画面（马赛克/油画取样用），否则走基类（screenImg）
	ID2D1Bitmap* annotSampleBitmap() const override;
	// 演示模式：重置画布（清掉所有标注）
	void resetDemoCanvas();
	// 演示模式：退出演示（清掉标注并关掉窗口）
	void exitDemoCanvas();
	// 退出演示的统一入口：有未保存快照时先弹确认，避免 ✕ / Esc 误触把快照一起清掉
	void requestExitDemoCanvas();
	Microsoft::WRL::ComPtr<ID2D1Bitmap1> getCutImg();
	// alignOverride：-1 = 用「工具栏对齐」设置；0/1/2 = 强制左/右/居中（长截图栏固定右对齐）
	void layoutTool(ToolbarWindow* tool, int alignOverride = -1);
	// 计算工具栏（录屏工具栏）的默认摆放位置：选框下方优先，其次上方/选框内。
	bool computeToolbarDefaultPosition(ToolbarWindow* tool, int& outX, int& outY, int alignOverride = -1) const;
	void layoutTools() override;
	void onToolChanged() override;
	void onHistoryChanged() override;
	bool queryMainBarAnchor(MainBarAnchor& out) const override;
	void forwardKey(UINT key) override;
	// 属性栏输入框开始/结束编辑：编辑期间临时让出全局 Esc，结束后再收回。
	void onTextInputEditingChanged(bool editing) override;
	void onEyedropperPicking(bool on) override;
	bool copyFrozenSnapshot(POINT& origin, int& width, int& height,
		std::vector<BYTE>& bgra) override;
	// 点完工具栏 / 属性栏后把键盘焦点拉回会话窗口：浮栏是 WS_EX_NOACTIVATE，
	// 点完焦点会留在栏上，窗口内按键要转发一圈才回来，字符键还会先被输入法吃掉一次。
	void refocusSessionWindow(bool reclaimForeground = false);
	void setMouseTransparent(bool transparent);
	bool mouseTransparent() const { return isMouseTransparent; }
	// 会话开始那一刻前台窗口的应用名（不含扩展名）；供 {{FOCUS_WINDOW_APP_NAME}} 用
	const std::wstring& focusAppName() const { return focusAppName_; }
	// 「录制中显示按键」：全局键盘钩子把按键组合写进来（钩子回调在 UI 线程，可直接调用）。
	// plainKey = 未形成组合键的普通单键，极短间隔内可与上一个普通键并排到同一行（各占独立气泡）。
	void onGlobalKeyCombo(const std::wstring& text, bool plainKey = false);
	// 「鼠标单击效果」：全局鼠标钩子把左/右/中键按下写进来（同样在 UI 线程）
	void onGlobalMouseDown(WPARAM msg, POINT screenPt);
	// 「显示光标」工具按钮：截图/导出时把会话开始那一刻的系统光标一起拍进去
	void toggleShowCursor();
	// 「系统按键」派发：按键 → 命令表 → 与工具栏点击**同一批**入口。true = 已处理
	bool commandKey(UINT key);
	// 已拼好的 chord 版本：全局热键在会话进行中被按下时，先问会话里有没有命令接这个键位
	bool commandFromChord(const std::wstring& chord);
	// 执行一条命令（窗口内按键与全局钩子**共用**这一段）；查表在 commandKey
	bool runCommand(const std::wstring& id);
	// 查找元素阶段沿用上次截图的选区，直接进入调整阶段（上次选区从 local.json 读取）
	bool reuseLastSelection();
	// 当前界面掩码（截图 / 录屏 / 全屏画布）
	unsigned currentSurface() const;
	// 会话期间把「系统按键」里的临时全局键挂到钩子上；surface=0 表示撤掉。
	// static：调用方 beginDemoCanvas() 本身就是静态的；钩子回调也靠 get() 现取会话实例，
	// 不捕获 this（免得会话销毁后回调撞到悬空指针）。
	// includeLongScroll：长截图会话期间额外把「开始/暂停滚动」挂到全局钩子
	static void syncGlobalCommandKeys(unsigned surface, bool includeLongScroll = false);
	// 按最近一次会话界面重新挂系统按键（功能演示开始/结束时调用，保留已开会话的绑定）。
	static void refreshGlobalCommandKeys();
	bool showCursorEnabled() const { return showCursor; }
	void hollowWin();
	void restoreWin();
	// 长截图：禁止选区挖洞 / WS_EX_TRANSPARENT 鼠标穿透
	void ensureNoMousePierce();
	// 识别/翻译结果栏长按看原图（结果面板覆盖不到的大片空白由宿主补上）
	void beginOcrLongPress(POINT pos);
	void cancelOcrLongPress();
	// 选区被挪动（拖拽 / 鼠标跟随 / 方向键 / 滚轮）后由 CutMask 回调：
	// 录制中把平移同步给采集线程的裁剪框，否则画面里选区挪了、录出来还是原地
	void onMaskRectChanged();
	void startAnnotate(const std::wstring& toolId);
	void startPin(const std::wstring& toolId = L"");
	// 当前会话能否把选区直接贴图（框选/调整阶段、且不是长截图/录屏/演示画布）。
	// 全局「快速贴屏」热键在截图会话里按下时据此改为贴当前选区。
	bool canPinSelection() const;
	void startLong();
	void startVideo();
	void startOcr();
	void startTranslate();
	// 目标语言切换后：用当前选区按新方向重新翻译（识别结果走缓存）。
	void retranslateSelection();
	void clearOcrPanel();
	// 识别/翻译浮层是后建的 TOPMOST 窗口，会压在工具栏/属性栏上；
	// 把它重新压到这两扇窗下面（点击浮层后也要保持）。
	void raiseToolsAboveOcr();
	// 文字识别面板是否开着（工具栏据此决定该按钮是否显示选中态）
	bool hasOcrPanel() const { return toolOcr != nullptr; }
	// 当前浮层是「翻译」还是「文字识别」（无浮层时都返回 false）—— 工具栏据此点亮对应按钮
	bool isTranslatePanel() const;
	bool isOcrPanel() const;
	void startQrcode();
	void syncQrcodePanel();
	// 点开某个码的卡片（badgeIndex 是 cutMask->codeBadges() 的下标）
	void openCodeCard(int badgeIndex);
	// 按锚点建卡片窗口（anchor 是按钮/码的客户区物理矩形）
	void showQrCardAt(const D2D1_RECT_F& anchor, const std::wstring& text, bool url);
	// 卡开着时的"完成/复制 / Enter / Ctrl+C"：复制二维码文本并退出截图（卡片按钮也会调它）
	void finishWithQrCard();
	// 卡片正文（网址）被单击：先关会话，再交给默认浏览器
	void openQrCardLink();
	// 收起码卡片（不抢焦点的浮层窗口；不刷新，调用方自己 refresh）
	void closeQrcodeCard();
	bool qrCardOpen() const;
	void syncOcrPanel();
	// keepOpen：演示画布用 —— 复制/保存后不关窗（画布只由 ✕ / Esc 退出）
	void saveToFile(bool keepOpen = false);
	void copyToClipboard(bool keepOpen = false);
	// 「以图片复制」：把当前选区的实时画面（底图 + 识别/翻译浮层 + 标注）直接抓成图片；
	// 抓图前临时收掉选框描边/控点/尺寸标签与浮层按钮，避免它们进图。
	bool captureTranslatedView(std::vector<BYTE>& pixels, int& cw, int& ch);
	// 图片收工：按「截图完成执行」存盘，并统一处理剪贴板/历史/回溯/关窗。
	// forceImageClipboard=true 时即使设置是「复制文件」也把图片本身放进剪贴板。
	void finishImageCopy(std::vector<BYTE>& pixels, int cw, int ch, bool keepOpen,
		bool forceImageClipboard, ULONGLONG actionStart = 0);
	// 落盘放后台：剪贴板已经就绪后，把 PNG 编码/写盘/历史录入交给工作线程，不阻塞完成
	void saveImageInBackground(std::vector<BYTE> pixels, int cw, int ch, bool focusedName,
		ULONGLONG actionStart = 0);
	// 本次会话是否用固定「焦点窗口_<时间>」文件名：
	// 必须是「截取焦点窗口」热键带进来的会话，且「其他功能 → 保存窗口名」已打开。
	bool useFocusedWindowSaveName() const;
	// 用户主动退出截图（Esc / 关闭按钮）：开启「截图自动保存」时先把当前选区落盘再关
	void closeByUser();
	// 功能演示主录制结束时，把仍在窗口里的模拟截图/录屏会话一并收掉（不输出任何文件）。
	void abortForFeatureDemo();
	bool isAnnotating() const { return annotLive; }
	bool startMp4(bool useSpeaker, bool useMic);
	bool startGif();
	// 录屏 ✓ 收尾的提前信号：让采集线程在收选框/工具栏之前就开始结束，缩短到剪贴板就绪的等待。
	void requestStopRecord();
	// 异步收尾：UI 线程不等待录制线程，结果在回调里回到 UI 线程
	void stopRecordAsync(RecordFinishCallback cb, bool userAbort = false);
	// 判断这次录制的保存收尾是否达到慢导出提示阈值（按实际编码方式与录制时长）。
	bool shouldShowRecordSaveProgress(int durationSeconds) const;
	// 录屏收工（点 ✓ / 保存）时先隐藏屏幕上的那层：编码收尾要 join 采集线程，
	// 避免用户在选框与遮罩上多停留数百毫秒
	void hideRecordOverlay();
	void layoutLongTool();
	void longToggle();
	void toggleLongOffset();
	bool longSaveToFile();
	bool longCopyToClipboard();
	bool longPinToScreen();
	// 真正开录：藏信息栏、洞穿选区、鼠标穿透
	void beginVideoCapture();
	// 开录前同步重绘选框层并等一帧合成（动图第一帧不残留旧选框）
	void syncVideoOverlay();
	void setRecordPaused(bool on);
	// 返回 false = 现在不处于录屏阶段，这次切换被拒。
	// 调用方（工具栏）**先问结果再点亮按钮**：否则会出现"按钮亮的是箭头、工具/属性栏还是标注"。
	bool startVideoAnnotate(const std::wstring& toolId);
	void clearVideoAnnotTool();
	void toggleLongEdit();
	bool startLongAnnotate(const std::wstring& toolId);   // 同上：false = 不在长图编辑阶段
	// 截图 / 长图 / 录屏共用：按工具 id 打开属性栏并刷新布局
	void showAnnotToolBar(const std::wstring& toolId);
	void clearLongAnnotTool();
	// 右键分层退出；fromToolbar=true 时最多退到未选工具。
	// 返回 true 表示应退出截图（由调用方在右键抬起后再 close，避免桌面再吃一次右键）
	bool handleLayerCancel(bool fromToolbar = false);
public:
	std::unique_ptr<CutMask> cutMask;
	// 局部放大滚轮调倍率（全局鼠标钩子需要调用）
	bool magnifierActive() const;
	// 「局部放大」是否开启：设置里选的就是它，或本次录制中用快捷键临时叠加（override）
	bool localMagnifierOn() const;
	// 设置页改了「鼠标轨迹效果」：临时叠加状态作废，按新选择来
	void onTrailEffectChanged();
	bool adjustMagnifierZoom(int wheelDelta);
	// 「鼠标模拟」避让用：截图取景放大镜此刻可见时，返回它的屏幕坐标外壳矩形。
	bool screenshotMagnifierScreenRect(RECT& out) const;
	// 有没有未撤销的标注：长截图导出时用来判断能否跳过整张合成（省一次上百 MB 的拷贝）
	bool hasAnnotShapes() const;
	// 有没有"真正的标注"：视口滤镜（水印 / 包浆 / 高亮）是"开启的功能"，不算标注。
	// 拖动/调边选框时用它判断——只开了水印、没画任何东西时，选框照常可以拖。
	bool hasRealAnnotShapes() const;
private:
	friend class SelectionChrome;
	friend class CapVideo;
	WinCap();
	void onCreated() override;
	void layout() override;
	BOOL setCursor() override;
	LRESULT onHitTest(const POINT pos) override;
	bool annotRightClick() override;
	bool annotSkipHitSelect() const override;
	bool annotEmptyToolDrag(POINT pos) override;
	void annotAfterEmptyToolUp() override;
	void applyEmptyToolCursor() override;
	void enterReselect();
	void requestExitAfterRightUp();
	void setPixPos(POINT pos);
	// 外壳按 pos 避让、取样中心用 focus（拖边时传边上的点，见 CutMask::edgePointNear）
	void setPixPosAt(POINT pos, POINT focus);
	// 选区相关的调用统一走这里：拖边/拖角时自动把取样中心挪到边线上
	void setPixForMask(POINT cur);
	// 放大镜此刻是否可见（绘制与 Ctrl+C 取色共用同一判据，避免"看得到提示却复制不到色值"）
	bool magnifierVisible() const;
	void paintPix(ID2D1DeviceContext* ctx);
	void samplePixColor();
	// 放大镜里的色值文本：Hex 模式是 #RRGGBB，RGB 模式只显示分量（255,0,0）
	std::wstring pixColorText() const;
	// Ctrl+C 复制用的色值文本：RGB 模式下补全成 rgb(255,0,0)
	std::wstring pixColorCopyText() const;
	void onKey(UINT key);
	// 中文输入法激活时，字符键会被投递成 WM_KEYDOWN + VK_PROCESSKEY（真实按键只剩在
	// lParam 的扫描码里）。这里在 Ling 派发 onKeyDown 之前还原，否则「系统按键」里所有
	// 不带修饰键的键（`、W/Q/F、1~9）在中文状态下都命中不了。
	static LRESULT CALLBACK keySubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
		UINT_PTR id, DWORD_PTR ref);
	// 录屏中（未穿透）按 Esc：先弹确认框，确认才结束并放弃本次录制
	void confirmExitRecording();
	void onWheel(POINT pos, float space);
	void copyCurrentStage();
	void onDown(POINT pos, bool isRight);
	void startOcrInternal(bool translateMode);
	void showTranslateLangBar();
	void hideTranslateLangBar();
	// —— 框选后自动扫码 ——
	// 选区停稳一小会儿才扫（拖动过程中每一下都扫纯属浪费）；结果回投时用代际号丢弃过期的。
	// immediate=true：框选定格那一下直接开扫，不等去抖 —— 这是用户感知最强的一步。
	void scheduleCodeScan(bool immediate = false);
	void startCodeScan();
	void applyCodeScan(uint64_t gen, std::vector<CodeBadge> badges);
	void clearCodeBadges();
	void finishOcrTranslate(const struct OcrResult& merged, const struct TranslateResult& tr);
	// 记录"上一次识别结果"缓存（只允许在 UI 线程调用：后台识别线程通过 toUi 回投）
	void storeOcrCache(const struct OcrResult& r, const D2D1_RECT_F& rect);
	// 记录"上一次译文"缓存（同上，只在 UI 线程调用；只缓存成功的结果）
	void storeTranslateCache(const struct OcrResult& merged, const D2D1_RECT_F& rect,
		const std::wstring& key, const struct TranslateResult& tr);
	// 把选区设成整屏（演示画布用），并进入"已框选"阶段、弹出工具栏
	void selectFullScreenRect();
	// 演示模式专用：建工具条（Fullscreen 布局）并摆到屏幕顶部居中
	void makeDemoToolCap();
	void onMove(POINT pos);
	void onUp(POINT pos, bool isRight);
	void onClosed();
	void makeToolCap();
	bool enterByArg();
	void relayoutTool();
	void enterLiveStage();
	// applyEffects=false：不要「选区圆角/阴影」这类导出效果，拿原始选区像素（OCR 叠加层等要 1:1 坐标）
	bool exportSelection(std::vector<BYTE>& pixels, int& cw, int& ch, bool includeAnnot = true,
		bool applyEffects = true, ImageTransform::PixelRect* exportedContent = nullptr);
	// 记住本次选区（屏幕坐标），供全局热键「重复截图」重新抓同一块
	void rememberLastRegion();
	bool beginMaskResize(POINT pos);
	// 当前工具下选区还能不能拖移 / 拖边：
	// 没选工具 = 能；选了水印 / 包浆 / 高亮且画面上没有真正的标注 = 也能（滤镜跟着选区走）。
	// 画了任何真正的标注之后就和原来一样，按下先归标注层。
	bool selectionAdjustAllowedWithTool() const;
	// 拖边/拖角只受"工具是否允许碰选区"限制，不受已有标注限制：
	// 包浆/水印/高亮开启且画面上有标注时，仍然可以拖边框缩放选区。
	bool selectionResizeAllowedWithTool() const;
	// 拖动 / 调边过程中让"便宜的"视口滤镜实时跟手（水印只改几何）。
	// 包浆要按新矩形整块重新取样，每帧重建会卡，留到松手后的 syncViewportFilters() 统一更新。
	void syncViewportFiltersGeometry();
	void applyMaskHitCursor(MaskHit hit);
	// 双击空白处是否等于「复制并退出」：仅截图 Adjust；命中标注/控点、选区边角、
	// 信息栏（onDown 里已先返回）、编辑/绘制中都不算空白。
	bool canFinishOnBlankDoubleClick(POINT pos);
	void setToolChromeHidden(bool hidden);
	// 把当前可见的主工具栏 / 属性栏换算成宿主客户区矩形，回灌给 CutMask
	// 作为信息栏避让障碍；工具栏定位、显隐或换阶段后调用。
	void syncInfoBarAvoidRects();
	bool nudgeSelectionByOutsideWheel(POINT pos, int dir);
	bool nudgeSelectionByArrow(int dx, int dy);
	// 按住选框拖动（isPress + maskDragging）时的微调：WASD / 方向键 / 滚轮都走它
	// 键盘归属：鼠标正按在选区上时，键盘属于选区（微调 + 不参与命令表）。
	// 判据只看按下点是否落在选区，不看是否真的开始了拖拽 —— 有工具选中/面板开着时
	// 按下不会起拖拽，但用户意图仍然是在动这个选区。
	bool selectionOwnsKeyboard() const;
	bool nudgeSelectionNow(int dx, int dy);
	bool nudgeSelectionWhilePressed(int dx, int dy);
	bool handleSelectionAdjustKey(UINT key);
	bool sizePreviewOrigin(float& cx, float& cy, float& halfSpan) const override;
	// 荧光笔混合的 backdrop：长图预览底图与标注坐标不是 1:1，暂不做混合
	bool annotBlendBackdropAvailable() const override;
	POINT toImgPos(const POINT& pos) const override;
	D2D1_POINT_2F annotToClientPt(float ax, float ay) const override;
	D2D1_POINT_2F clientToAnnotPt(float cx, float cy) const override;
	D2D1_RECT_F annotContentRect() const override;
	void updateInfoBarTip(POINT pos);
	// 录屏工具条已出、尚未点「开始」：与 Adjust 一样可拖/缩放选区
	bool videoCanAdjust() const;
	// 选区画幅是否已锁定（不许拖边/拖角改大小）：
	//   · 录屏已开录 —— 仍允许整体挪动（见 maskMoveLocked）
	//   · 长图已开始滚动（含暂停 / 编辑态）
	bool maskSizeLocked() const;
	// 连整体挪动是否也锁定：仅长图滚动中。录屏开录后不在其中，故与上面分开判定
	bool maskMoveLocked() const;
	// 「显示光标」：会话开始抓一次系统光标位图；屏幕上/导出图里按开关叠加
	void captureCursorSnapshot();
	// 单色光标里"背景反色"的那部分像素：用截图底图的真实背景取反（工字光标全靠它）
	void invertCursorXorPixels(const std::vector<BYTE>& xorMask, int cw, int ch);
	void paintCursor(ID2D1DeviceContext* ctx);
	// 「录制中显示按键」：装/摘全局键盘钩子 + 画浮层
	void startKeyOverlay();
	void stopKeyOverlay();
	void paintKeyOverlay(ID2D1DeviceContext* ctx);
	void onKeyOverlayTimer();
	void compositeCursor(std::vector<BYTE>& pixels, int w, int h, int originX, int originY);
private:
	enum class CapStage { Select, Adjust, Long, Video };
	CapStage stage{ CapStage::Select };
	// 截图回溯：只有「手动区域截图」或「关闭静默截图后的全屏/重复/焦点窗口」进入回溯栈
	bool captureTrailEligible_{ false };
	void initCaptureTrail();
	void storeCaptureTrailCurrent();
	void captureTrailSessionClosed();
	void captureTrailAbandon();
	bool commitCaptureTrail();
	bool navigateCaptureTrail(int delta);
	std::unique_ptr<CapLong> capLong;
	std::unique_ptr<CapVideo> capVideo;
	std::unique_ptr<ToolOcr> toolOcr;
	uint64_t ocrRunId_{ 0 };   // 识别/翻译请求代次：结果回来时代次变了就丢弃
	std::unique_ptr<ToolQrcode> toolQrcode;
	std::unique_ptr<SelectionChrome> chrome_;
	// 选区控件（压暗/描边/控点/标签）的渲染归属，由会话阶段唯一决定：
	//   InHost    = 主窗口绘制，普通截图交互态；
	//   Separate  = 独立排除捕获层（SelectionChrome）绘制，录制态；
	//   Suppressed= 临时整帧不画（抓「译文实时画面」进图的那一瞬）。
	// 不再由 chrome_ / hideSelChromeForCopy_ 这些其他功能的临时状态反推，
	// 避免视觉选区与逻辑选区（maskRect + hitTest）被拆开。
	enum class SelChrome { InHost, Separate, Suppressed };
	SelChrome selChrome_{ SelChrome::InHost };
	void setSelChrome(SelChrome mode);
	// 进入普通选区调整态的唯一入口：同步 stage / 输入态 / 渲染归属 / 控件显示标志
	void enterAdjustSelection();
	// 抓「译文实时画面」期间临时抑制选框控件，离开作用域必还原
	struct SelChromeSuppressGuard {
		WinCap* win;
		explicit SelChromeSuppressGuard(WinCap* w) : win(w) { win->setSelChrome(SelChrome::Suppressed); }
		~SelChromeSuppressGuard() { if (win && win->hwnd) win->setSelChrome(SelChrome::InHost); }
	};
	Ling::Canvas* canvas{ nullptr };
	POINT pixPos{}, pixFocus{};
	// 取景放大镜的唯一缩放来源：取样点所在显示器。setPixPosAt 写入，paintPix 复用，
	// 保证外壳、内容倍率、十字与字号永远由同一个 dpi 推导。
	float pixLensDpi_{ 0.f };
	// 放大镜画面区的圆角裁切缓存：几何/图层按「设备上下文 + dpi」复用，
	// 拖动时每帧只 Push/Pop，不重建几何（不拖慢跟手感）。
	Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> pixClipGeom_;
	Microsoft::WRL::ComPtr<ID2D1Layer> pixClipLayer_;
	ID2D1DeviceContext* pixClipCtx_{ nullptr };
	float pixClipRadius_{ 0.f };
	float pixClipDpi_{ 0.f };
	bool isPress{ false }, isClosed{ false }, isMouseTransparent{ false };
	bool effectsHostMode_{ false };
	bool effectsKeyHostMode_{ false };
	// 功能演示的模拟会话：本会话的截图/长截图/录屏/演示画布输出只模拟，不产生实际输出。
	bool simulatedSession_{ false };
	// 本次 WinCap 对象的唯一身份；关闭时清零。异步录制回调必须同时核对
	// WinCap::get() 与此值，避免旧会话/旧录制的回调命中新对象或新录制。
	uint64_t sessionToken_{ 0 };
	bool isRecordSessionCurrent(uint64_t token) const { return token != 0 && sessionToken_ == token; }
	// 「隐藏/显示工具栏」的当前状态（系统按键 F1，只有命令键能触发）。随会话重建，不落盘
	bool toolHidden{ false };
	// 托盘「屏幕录制」：本次会话框选完成后直接进录屏（不再弹截图工具栏）
	bool pendingRecord{ false };
	// 命令行 --enter=... 的一次性入口：建会话时从 args 取走，只保留在本次会话里。
	// （若一直留在 args 中，进程生命周期内每次框选都会再次进入录屏/长截图等模式）
	std::wstring enterArg_;
	// 演示模式（全屏实时画布）：不画静帧、不画遮罩/选框，工具栏在顶部居中
	bool demoMode{ false };
	// —— 演示画布：白板背景 ——
	struct DemoBoardPage {
		std::wstring path;
		Microsoft::WRL::ComPtr<ID2D1Bitmap> bmp;
		D2D1_RECT_F rect{};              // 客户区坐标（原始尺寸居中）
		UINT32 srcW{ 0 }, srcH{ 0 };
	};
	struct DemoBoard {
		enum class Mode { None, Color, Images, Ppt } mode{ Mode::None };
		UINT32 color{ 0xFFFFFFFF };      // RRGGBBAA（默认白色）
		int opacity{ 100 };              // 纯色背景不透明度（0–100）
		D2D1_RECT_F rect{};              // 纯色背景矩形
		std::vector<std::shared_ptr<DemoBoardPage>> pages;
		int page{ 0 };
		bool adjust{ false };
		bool dragging{ false };
		int dragEdge{ 0 };               // 1 左 / 2 上 / 4 右 / 8 下
		POINT dragStart{};
		D2D1_RECT_F dragRect{};
		HWND pptWnd{ nullptr };          // PowerPoint 放映窗口（转发按键 / 结束放映）
		Microsoft::WRL::ComPtr<IDispatch> pptApp;   // PowerPoint / WPS 应用（晚绑定）
		Microsoft::WRL::ComPtr<IDispatch> pptShow;  // 当前放映窗 SlideShowWindow
		std::vector<D2D1_RECT_F> chips;  // 底部页码命中区
	};
	DemoBoard demoBoard_;
	bool demoBoardBarOpen_{ false };   // 白板属性栏是否应保持打开（选工具时只是临时替换）
	bool restoreLaserOnBoardBarClose_{ false };  // 开栏时临时取消了渐隐画笔，收起时还原
	// —— 演示画布：屏幕录制 ——
	bool demoRecBarOpen_{ false };     // 属性栏是否展开过（选别的工具会临时替换它）
	bool demoRecRunning_{ false };
	bool demoRecFinishing_{ false };
	bool demoRecPaused_{ false };
	bool demoRecGif_{ false };
	bool demoRecAudio_{ true };
	bool demoRecMic_{ false };
	int demoRecElapsed_{ 0 };          // 已录秒数（暂停时不累加）
	static constexpr UINT demoRecTickTimerId{ 0x5601 };
	void startDemoRecording();
	// 停止采集并复位状态；cb 为空或 userAbort=true 时把临时文件删掉（取消）
	void stopDemoRecordingAsync(
		std::function<void(const RecordFinishResult&, int durationSec)> cb, bool userAbort = false);
	// 录屏入历史：历史只记视频路径，封面取收工这一刻的选区画面
	void addRecordHistory(const std::wstring& path, int durationSec);
	void closeDemoRecBar();
	// —— 演示画布：快照 ——
	struct DemoSnapshot {
		std::vector<std::unique_ptr<ShapeBase>> shapes;   // 该快照的标注（选中后就地编辑）
		Microsoft::WRL::ComPtr<ID2D1Bitmap1> bg;          // 冻结的整屏画面（含白板）
	};
	std::vector<std::unique_ptr<DemoSnapshot>> demoSnaps_;
	std::vector<std::unique_ptr<ShapeBase>> demoLiveShapes_;  // 进入快照时暂存的实时标注
	int demoSelSnap_{ -1 };          // 当前选中快照，-1 = 实时画布
	bool demoSnapBarOpen_{ false };  // 快照属性栏是否展开过
	// 快照按钮的绿色选中态：快照栏开着，或选中了某个快照（栏收起也不取消）
	void refreshDemoSnapshotButton();
	// 快照编辑期间穿透不可用：进入快照时临时关掉穿透并置灰按钮，回到实时再恢复原状态
	void suspendDemoThroughForSnapshot();
	void restoreDemoThroughAfterSnapshot();
	bool demoThroughBeforeSnap_{ false };
	// 抢前台 + 键盘焦点（SetForegroundWindow 被前台锁拒绝时用置顶/AttachThreadInput 兜底）
	void takeForegroundFocus();
	// 有没有"未保存"的快照改动：创建/删除/换序/编辑快照都置 true，全部导出成功后清掉。
	// 退出演示时只有它为 true 才弹确认（保存过且没改就直接退）。
	bool demoSnapsDirty_{ false };
	bool snapshotCapturing_{ false }; // 抓冻结画面时跳过标注/光标/高亮/按键层
	// 结果栏长按看原图（OCR 浮层透明的大片空白由宿主处理）
	static constexpr UINT ocrLongPressTimerId{ 0x5801 };
	static constexpr UINT ocrLongPressMs{ 250 };
	bool ocrLongPressArmed_{ false };
	bool ocrOriginalShown_{ false };
	POINT ocrLongPressPos_{};
	Microsoft::WRL::ComPtr<ID2D1Bitmap1> grabDemoSnapshotBg();
	void demoSnapshotReturnToLive();   // 选中快照 → 实时（标注各回各家）
	void demoSnapshotDetachSelection(); // 切换前断开裸指针
	void endDemoSnapshotSession();     // 退出演示时清空快照
	bool renderDemoSnapshot(int index, std::vector<BYTE>& out, int& w, int& h);
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushBoard_;
	void paintDemoBoard(ID2D1DeviceContext* ctx);
	D2D1_RECT_F demoBoardCurrentRect() const;
	bool demoBoardContains(POINT client) const;
	int demoBoardEdgeAt(POINT client) const;
	void demoBoardUpdateResize(POINT client);
	void demoBoardLoadImages(const std::vector<std::wstring>& paths);
	void demoBoardStartPpt(const std::wstring& path);
	void demoBoardStopPpt();
	HWND demoBoardPptWindow();
	void demoBoardForwardKey(UINT key);
	bool dpiChanged{ false };
	// 「显示光标」：会话开始那一刻的系统光标位图 + 热点 + 屏幕位置（物理像素）
	bool showCursor{ false };
	bool cursorValid{ false };
	std::vector<BYTE> cursorPix;   // 直立 BGRA，straight alpha
	int cursorW{ 0 }, cursorH{ 0 };
	POINT cursorHotspot{ 0, 0 };
	POINT cursorScreenPos{ 0, 0 };
	Microsoft::WRL::ComPtr<ID2D1Bitmap1> cursorBmp;
	// 框选：仅真正拖动后才显示放大镜（单击不触发）
	bool selectDragging_{ false };
	// 「查找元素」点选到的窗口元素（无拖拽即确认）→ 用 {{FOCUS_WINDOW_APP_NAME}} 与历史来源 focused
	bool selectionFromElement_{ false };
	// 会话开始前记录的前台应用名（用于 {{FOCUS_WINDOW_APP_NAME}}）
	std::wstring focusAppName_;
	// 本次会话由「截取焦点窗口」热键带进来：配合「保存窗口名」开关决定是否用固定文件名
	bool focusWindowCapture_{ false };
	// 「录制中显示按键」浮层：文本 + 过期时刻；约 1.5s 后自动清掉
	// 最多保留最近 3 行。一行里可以并排放多个独立气泡：普通单键极短间隔连打时
	// 追加到同一行，避免打字时每个键各占一行、瞬间把前面的内容挤出可见范围。
	struct KeyOverlayToken {
		std::wstring text;
		int count{ 1 };     // 同一动作连续出现的次数，仅组合键/鼠标等非普通单键使用
	};
	struct KeyOverlayRow {
		std::vector<KeyOverlayToken> tokens;
		bool plainKeys{ false };   // 普通单键行：极短间隔内可在行尾继续追加独立气泡
	};
	std::vector<KeyOverlayRow> keyOverlayRows_;
	ULONGLONG keyOverlayTick_{ 0 };          // 上一次计入的时刻（判断是否属于同一串连续操作）
	bool keyOverlayComboRestart_{ false };   // 组键已退回前缀形态：补全时数量要 +1
	ULONGLONG keyOverlayUntil_{ 0 };
	static constexpr UINT keyOverlayTimerId{ 0x5301 };
	static constexpr UINT pptRaiseTimerId{ 0x5401 };   // PPT 放映出窗后把画布抬回最上层
	// 白板"按点穿透"：窗口一旦带 WS_EX_TRANSPARENT 就收不到鼠标消息，
	// 只能定时轮询光标，按当前位置决定这一帧是让鼠标过去还是自己接收。
	static constexpr UINT boardPierceTimerId{ 0x5402 };
	static constexpr UINT boardPierceTickMs{ 30 };
	void demoBoardApplyPierce();               // 按光标位置切换整窗穿透样式
	void restoreTemporaryLaser();              // 白板属性栏收起时还原临时取消的渐隐画笔
	// 视频录制期间的光标覆盖物。穿透后本窗口收不到鼠标移动事件，故统一用定时器轮询光标：
	//   · 「选框鼠标跟随」：录制中且处于穿透态时，光标贴近选区边缘自动平移选区
	//   · 「鼠标轨迹效果」：高亮圆 / 会变短渐隐的跟随线条
	//   · 「鼠标单击效果」：单击波纹 / 光标放大（单击由全局鼠标钩子写进来）
	static constexpr UINT recCursorTimerId{ 0x5302 };
	static constexpr UINT demoMagnifierTimerId{ 0x5303 };
	// 还没框选时 Ctrl+C 只取色：成功提示显示一会儿后自动退出截图
	static constexpr UINT colorCopyCloseTimerId{ 0x5501 };
	// 框选定格后的自动扫码去抖：只有「拖边/挪选区」这种连续动作才需要，定格那一下直接扫
	static constexpr UINT codeScanTimerId{ 0x5701 };
	static constexpr UINT codeScanDelayMs{ 140 };
	uint64_t codeScanGen_{ 0 };   // 选区每变一次 +1；后台结果回来时对不上就丢弃
	// 上一次"安排过扫码/已扫过"的选区：选区未变则无需重扫（点击也会触发一次 onUp，避免角标被刷掉）
	D2D1_RECT_F codeScanRect_{};
	// 码卡片是按哪个选区开的：选区真变了才收卡（同一个 rect 上的普通点击不该收掉它）
	D2D1_RECT_F codeCardRect_{};
	// 卡片正对着哪个角标（-1 = 手动入口开的 / 没开）。再点同一个角标 = 收起
	int qrCardBadge_{ -1 };
	static constexpr UINT recCursorTickMs{ 16 };
	static constexpr float selFollowMargin{ 24.f };   // 判定"贴近边缘"的带宽（逻辑像素）
	// 跟随平移的平滑参数：每帧只走剩余越界距离的 ease 倍，并限制单帧最大位移
	static constexpr float selFollowEase{ 0.35f };
	static constexpr float selFollowMaxStep{ 24.f };  // 逻辑像素/帧
	static constexpr float mouseHlRadius{ MouseFx::highlightRadius };  // 逻辑像素（直径 50）
	static constexpr float kMouseHlAlpha{ MouseFx::highlightAlpha };   // 高亮圆的透明度（固定）
	// 「线条跟随」：一段会变短、渐隐的画笔轨迹（复用演示画布的 LaserStroke，
	// 笔宽随点龄收细、队尾锥形收尖）
	static constexpr float mouseTrailWidth{ 5.f };        // 笔迹直径（逻辑像素）
	// 「鼠标单击效果」：波纹 / 光标放大
	static constexpr ULONGLONG clickRippleLifeMs{ MouseFx::rippleLifeMs };
	static constexpr ULONGLONG clickZoomLifeMs{ 320 };
	static constexpr float clickZoomScale{ 1.8f };        // 放大峰值倍率
	// 返回本拍是否真的重绘了覆盖层：定时器合并两者，一拍最多 refresh 一次
	bool updateSelFollowCursor();
	bool updateMouseFx();                             // 高亮/轨迹/单击效果统一轮询（原 updateMouseHighlight）
	// 高亮/线条的状态推进：普通录屏与演示画布录制共用（lineAllowed=false 时让位给渐隐画笔）
	bool updateTrailFx(POINT screenCur, bool haveCursor, int trailMode, bool lineAllowed, int64_t nowMs);
	void paintMouseHighlight(ID2D1DeviceContext* ctx);
	void updateDemoMagnifier();
	// 功能演示宿主：把本拍轨迹/单击/镜头/鼠标状态发布给主录制线程。
	void publishDemoOverlaySnapshot();
	// 按键提示宿主：显示「双击修饰键」手势（如 Ctrl ×2）。
	void showDoubleModifierGesture(const std::wstring& label);
	void updateDemoClickFx();
	bool magnifierModifierDown() const;
	void paintMouseTrail(ID2D1DeviceContext* ctx);
	// 点击放大动画期间隐藏系统光标。点击穿透窗口（功能演示效果层 / 鼠标穿透录屏）下
	// 本线程的 ShowCursor 对下层其他程序的窗口无效，需要临时替换系统标准光标。
	void hideZoomCursor();
	void restoreZoomCursor();
	void paintClickRipple(ID2D1DeviceContext* ctx);
	void paintZoomCursor(ID2D1DeviceContext* ctx);   // 放大动画期间由覆盖层画实时光标
	// 「全屏参考线」：在十字光标后面显示贯穿全屏的 1px 十字参考线
	void paintGuideLines(ID2D1DeviceContext* ctx);
	ID2D1Bitmap1* ensureCursorBitmap();               // 延迟建光标位图（paintCursor / 单击放大共用）
	ID2D1SolidColorBrush* ensureMouseFxBrush();       // 轨迹/波纹共用笔刷（颜色变了才重建）
	struct MouseClickFx { POINT pt; ULONGLONG t; int button{ 0 }; UINT32 color{ 0 }; };
	LaserStroke::Trail mouseTrail_;
	std::vector<MouseClickFx> mouseClicks_;
	// 鼠标按键沿检测（左/右/中）：16ms 轮询，不依赖全局鼠标钩子是否安装成功
	bool mouseBtnDown_[3]{ false, false, false };
	bool zoomCursorHidden_{ false };
	// 本次隐藏是否是靠“临时替换系统标准光标”实现的（用于退出/切换时按引用恢复）
	bool zoomCursorSystemBlank_{ false };
	// 演示画布里用快捷键临时开关局部放大（不改设置；录制时设置开了也会自动显示）
	bool demoMagnifierTemp_{ false };
	// 录屏中按「局部放大」快捷键：-1 跟随设置、0 本次会话强制关、1 临时叠加（线条/高亮照常画）
	int magnifierOverride_{ -1 };
	bool lensAboveOverlay_{ true };
	float magnifierZoom_{ 1.5f };
	// 镜头圆心相对光标热点的偏移（光标本体中心）：只在光标可见时更新。
	// 单击放大动画会把系统光标临时藏起来，此时不能重新取偏移，否则镜头会跟着放大动画移位。
	POINT magBodyOffset_{ 0, 0 };
	POINT mouseHlPos_{ -1, -1 };   // 上次画高亮时的圆心（客户区，已含光标本体偏移）；没动就不重画
	UINT32 mouseHlColor_{ 0 };     // 笔刷对应的色号（颜色改了要重建笔刷）
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> mouseHlBrush_;
	UINT32 mouseFxColor_{ 0 };
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> mouseFxBrush_;
	// 全屏参考线的笔刷：颜色固定，建一次即可
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> guideBrush_;
	ULONGLONG lastDownTime{ 0 };
	POINT lastDownPos{ 0, 0 };
	bool hideScreenImg{ false };
	// 工作线程抓好的 BGRA（top-down）：onCreated 用它建 screenImg，免去 UI 线程同步抓屏
	std::shared_ptr<std::vector<BYTE>> pendingGrab_;
	bool annotLive{ false };
	// 标注中拖选区边/角（与落笔分离，视窗可调）
	bool maskDragging{ false };
	bool pressOnSelection_{ false };   // 本次按下是否落在选区（内部/边框），见 selectionOwnsKeyboard
	COLORREF pixColor_{ 0 };
	bool pixColorRgb_{ false };   // 色值显示口径：false = #RRGGBB（默认），true = rgb(r, g, b)
	// 「切换色值」绑成纯修饰键时，按住会随系统自动重复：记下已处理过的那个键，松开前不再切
	UINT modToggleHeld_{ 0 };
	int pixSampleX_{ -1 }, pixSampleY_{ -1 };
	Microsoft::WRL::ComPtr<ID2D1Bitmap1> pixSampleBmp_;
	ULONGLONG pixCopiedUntil_{ 0 };   // 色值复制成功提示的截止时间（放大镜提示行变绿）
	// 右键将退出：等 RBUTTONUP 再 close，避免抬起落到桌面弹出系统菜单
	bool deferExitAfterRightUp{ false };
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushBg, brushShadow, brushText, brushMuted, brushHint, crossBrush;
	std::unique_ptr<class Tip> tip;
	InfoHit infoTipHit_{ InfoHit::None };
};
