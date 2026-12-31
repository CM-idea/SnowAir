#pragma once
#include <atomic>
#include <vector>
#include <include/Ling.h>
#include <imm.h>

class ToolCap;
class ToolSub;
class ShapeBase;
class ShapeText;
class ShapeLine;
class ShapeRect;
class History;

// 截图窗 / 桌面钉图共用的标注宿主（全屏纸或钉图纸）。Shape/History 只认这个，不再分两套。
class AnnotHost : public Ling::WinBase
{
public:
	~AnnotHost();
	// MCP/贴图无界面宿主：之后 ensureHistory 创建的 ToolSub 不创建工具栏窗口
	static void setHeadlessToolSub(bool on);
	std::wstring getCurToolId() const;
	// 手写笔笔尾橡皮：当前消息是否来自橡皮端；是否正处于临时擦除中
	bool penEraserDown() const;
	bool penEraseActive() const { return penErasing_; }
	// 水印是否输入过自定义文字（工具退出后水印仍留在画面上）。
	bool watermarkHasText() const;
	// 水印槽位是否算「在用」：当前工具是水印且属性栏真显示着，或已经输入过自定义文字。
	// 截图工具栏与图片编辑器工具栏共用这一条规则，避免两处判定漂移。
	bool watermarkActive() const;
	// 收起属性栏但保留水印内容（输入过文字时点同一按钮 / 点空白处走这里）。
	void collapseWatermarkBar();
	// 「清空画板」：只把标注整体清掉（不动宿主图片/拼图内容），且一次撤销即可全部恢复
	void clearCanvasUndoable();
	// 绘制中（钢笔点按未收笔）：按键只作用于"落点"，不作用在整条形状上。
	// 返回 true 表示这次按键已被绘制过程消化，不要再走整条形状的删除/撤销。
	bool penPendingActive() const { return penPendingAlive(); }
	bool penPendingDeleteAnchor();   // 删一个锚点（指针下的，没有则最后落的一个）
	bool penPendingUndoAnchor();     // 撤销最近一个落点
	// 属性栏/选中样式使用的工具 id：尺寸是独立工具 id，但界面与属性仍归在 arrow 家族
	std::wstring styleToolId() const;
	virtual void forwardKey(UINT key);
	// 嵌入到别的窗口时：鼠标捕获 / IME 用哪个 HWND（默认就是自己的窗口）。
	// 图片编辑器的标注宿主是一个隐藏窗口，需要把捕获与输入法都交给宿主窗口。
	virtual HWND annotInputHwnd() const { return hwnd; }
	// 非文字编辑时关闭截图窗口的输入法，避免 , / . 被输入法截走；进入文字编辑时再恢复。
	void setAnnotTextImeEnabled(HWND target, bool enabled);
	// 宿主窗口是否常驻输入法：图片编辑器这类带大量输入框的普通窗口要返回 true，
	// 否则退出文字编辑就把窗口输入法摘掉，右栏那些输入框只能打英文。
	virtual bool keepTextInputIme() const { return false; }
	// 属性栏输入框拿到焦点时调一次：确保宿主窗口有可用的输入法上下文（只对常驻窗口生效）。
	// 只保证"有上下文"，不改开/关状态 —— 否则会把用户刚在框里切好的中/英重置成
	// 上次文字编辑的记忆，表现就是"有时能打中文、有时打不了"。
	void ensureTextInputIme();
	// 属性栏文字输入框进入/退出编辑态。宿主可借此临时让出自己占用的系统按键
	// （例如截图会话的全局 Esc 热键），编辑结束后再收回来。
	virtual void onTextInputEditingChanged(bool /*editing*/) {}
	// 颜色面板吸色开始/结束：宿主可临时把压暗层排除出抓屏，让吸管读到原始颜色。
	virtual void onEyedropperPicking(bool /*on*/) {}
	// 吸管取色用的冻屏背景：导出当前冻结的整屏 BGRA（top-down）及其屏幕原点。
	// 返回 false 时吸管回退到实时屏幕取色（图片编辑器 / 贴图窗口等）。
	virtual bool copyFrozenSnapshot(POINT& /*origin*/, int& /*width*/, int& /*height*/,
		std::vector<BYTE>& /*bgra*/) { return false; }
	// 会话收工：把输入法还回窗口并清掉本宿主的状态（窗口销毁前调用，不进入编辑态）
	void restoreAnnotTextIme();
	// 供嵌入画布把标注画到自己的 D2D 上下文里（坐标系由调用方先设好）
	void paintAnnotPublic(ID2D1DeviceContext* ctx) { paintShapes(ctx); }
	// 线上文字「开洞」：用图层遮罩把宿主这条线在洞内的部分剪掉，洞外照常画。
	// 不能把底图铺进洞里 —— 那样会把该区域内别的标注（交叉的尺寸/箭头）一起盖掉，
	// 多个洞也叠不起来。返回 true 时调用方负责 PopLayer。
	bool pushPunchMask(ID2D1DeviceContext* ctx, const ShapeBase* host);
	Ling::TextBox* getTextBox();
	// 是否正在编辑画布上的文字（宿主派发命令键时要先让路）
	bool textEditingActive() const { return editingText != nullptr; }
	// 跨线程可读的同一状态：低级键盘钩子（另一条线程）要靠它决定「这颗键让给输入法还是当命令键」。
	// 只读一个 atomic，不碰形状对象。
	static bool textEditingAnywhere() { return s_textEditing.load(std::memory_order_relaxed); }
	void setEditingText(ShapeText* shape);
	// 属性滑条实时作用的形状：优先二次选中的；否则是刚画完、且仍属于当前工具的标注
	ShapeBase* liveStyleShape();
	// 新建文字气泡：等这次 mouseUp/annotUp 整条事件走完，再进文本编辑（避免输入框抢在
	// 形状这一帧提交前被 focus/合成，盖住标注和四周遮罩）
	void requestEditText(ShapeText* shape);
	// 自带文字编辑器：插入符定时刷新 + 字符/按键输入（不经过 TextBox 画布）
	void beginTextEdit();
	void endTextEdit();
	void annotChar(UINT ch);
	// 把输入法组字窗贴到插入符、候选框摆到插入符下方（见 .cpp 注释）
	// 文字编辑中：把系统剪贴板里的文本粘进正在编辑的文字
	void pasteTextFromClipboard();
	// 文字编辑中：把选中的文字写进系统剪贴板（cut=true 时同时删除选中内容 = 剪切）
	void copySelectedTextToClipboard(bool cut);
	void positionImeWindow();
	// 右栏「文字」输入框与画布上的编辑文字同源：
	// 编辑开始/内容变化时把文字推给输入框，结束后清空。
	void syncEditingTextPanel(bool editing, const std::wstring& text);
	// 反向：在输入框里打字 → 整段替换正在编辑的那条文字
	void applyEditingTextFromPanel(const std::wstring& text);
	void onToolStyleChanged();
	virtual void onToolChanged() {}
	// 清理已退出编辑状态的 editingText 残留（见 .cpp 注释）
	void dropStaleEditingText();
	// 切走工具时收掉正在进行的文字编辑：只落了插入符、还没打字的空文字要按
	// "一次空编辑会话"正常收尾（普通文字随之删掉、插入符消失），不能把光标留在画布上
	void finishTextEditOnToolSwitch();
	// 贴图「画面不透明度」（百分比）。仅 WinPin 有意义；ToolSub 的「透明度」属性栏通过它读写。
	// 基类默认无操作，非贴图宿主（截图等）调用不会有效果。
	virtual int  pinOpacityPercent() const { return 100; }
	virtual void setPinOpacityPercent(int /*percent*/) {}
	// 下层标注变了（拖动/改属性/撤销删除）→ 重新采样它上面盖着的模糊/马赛克。
	// changed 传 nullptr 表示"全部滤镜都重算"。z 序后面的才是盖在上面的。
	// includePatina=false 用于 annotUp 尾部：包浆留给函数退出时的 clearPatinaSkip
	// 统一按最终几何重烘一次，避免松手时连做两遍全屏取样。
	void refreshFiltersAbove(ShapeBase* changed, bool includePatina = true);
	// 拖动标注时：把压在这个标注上面的包浆标脏，并让 paintShapes 暂时跳过它们，
	// 否则旧包浆位图会把跟手的新位置盖回旧位置；松手后按新位置重烘。
	void invalidatePatinaAbove(ShapeBase* changed);
	// 拖动已有标注时，压着它的包浆要暂时把这个标注从位图里排除，
	// 标注由 paintShapes 画到包浆之上；松手后再按新位置重烘回去。
	ShapeBase* patinaSkipShape() const { return patinaSkipShape_; }
	// 拖拽结束/取消：解除排除并让包浆按最终位置重烘。
	void clearPatinaSkip();
	void syncViewportFilters();
	// shapePreview：预览形状本身（多边形边数、星形角数、圆角），否则预览笔迹粗细
	void setSizePreviewHold(bool hold, bool shapePreview = false);
	// 二次选中了"当前工具"的标注：改滑条会直接体现在本体上，不再画额外的画布预览
	bool sizePreviewSuppressed() const;
	// shapePreview：预览形状本身（多边形边数、星形角数、圆角），否则预览笔迹粗细
	void pulseSizePreview(bool shapePreview = false);
	// 丢弃未抬手的草稿形状及其交互状态（右键分层取消的公共路径）
	void discardDraft();
	bool hasSelectedAnnot() const;
	static std::wstring toolIdOfShape(ShapeBase* s);
	// 属性栏展示当前选中标注的主尺寸（线宽/字号等）
	void presentSelectedAnnotStyle();
	// 属性栏内容的**唯一映射**：工具 id → 属性栏。
	// 截图栏、录屏栏、长图栏都调这一个，不再各写一份 —— 两份映射一旦分叉，
	// 就会出现"按钮点亮的是箭头、属性栏却是标注"这种前后不一的界面。
	void showToolPanel(const std::wstring& toolId);
	// 二次选中后将标注属性载入工具与属性栏（延后一拍调用，避免在鼠标按下中重建属性栏）
	void applySelectedAnnotStyleToTool();
	// —— 多选（shapeHover 是主选中，extraSelection_ 是其余选中）——
	bool hasMultiSelection() const { return !extraSelection_.empty(); }
	// 当前选中的全部标注，主选中在前；已按历史表校验存活
	std::vector<ShapeBase*> selectedShapes() const;
	bool isShapeSelected(ShapeBase* s) const;
	// —— 标注的复制 / 粘贴 ——
	// 走应用内缓冲，不写系统剪贴板，因此不会进剪贴板历史。
	// 复制返回 false 表示没有选中任何可复制的标注；粘贴返回 false 表示缓冲是空的。
	bool copySelectedShapes();
	bool pasteShapes();
	// 图形设备要重建 / 退出前清空缓冲（缓冲里的形状可能还挂着设备资源）
	static void clearShapeClipboard();
	// 用画板像素矩形做框选（图片编辑器的橡皮筋同时选容器与标注）
	void selectShapesInRect(const D2D1_RECT_F& rect, bool additive);
	bool hasAnyAnnotSelection() const;
	void clearAnnotSelectionPublic() { clearAnnotSelection(true); }
	// 当前工具对应的目标集合：按工具 id + 形态（大箭头/普通箭头/线段/气泡…）过滤
	std::vector<ShapeBase*> selectedShapesForTool(const std::wstring& toolId) const;
	virtual void layoutTools() = 0;
	virtual void onHistoryChanged();
	// 标注批量选中框 / 分组框的高亮绿：默认官方绿，图片编辑器跟随 ImageEditTheme::accent。
	virtual uint32_t annotSelectionAccent() const { return 0x34C759FFu; }
	// 撤销/重做后：多选组框要按恢复后的几何重新包一遍（否则框停在旧位置）
	void onHistoryUndoRedo();
	// 属性栏锚定主工具条（截图 ToolCap / 录屏 ToolVideo）
	struct MainBarAnchor {
		float x{ 0 }, y{ 0 }, w{ 0 }, h{ 0 };
		float btnCenterX{ 0 };
		float dpi{ 1.f };
	};
	virtual bool queryMainBarAnchor(MainBarAnchor& out) const;
	// 指定属性栏跟随的按钮（白板等没有"当前工具"的栏）；空串表示跟随当前工具
	void setMainBarAnchorId(const std::wstring& id);
	// 录屏等场景：不走 ToolCap 时强制当前工具 id
	void setForcedToolId(const std::wstring& id) { forcedToolId = id; }
	void clearForcedToolId() { forcedToolId.clear(); }
	void requestFadeTick();
	// 用户拖过主工具条后，layout 不再把栏弹回默认位（属性栏仍跟主栏）
	void markMainToolUserPlaced() { mainToolUserPlaced = true; }
	void clearMainToolUserPlaced() { mainToolUserPlaced = false; }
	bool isMainToolUserPlaced() const { return mainToolUserPlaced; }
	// —— 标注坐标 ↔ 窗口客户区 的唯一缩放映射 ——
	// 宿主只需要实现 annotToClientPt / clientToAnnotPt；命中、文字编辑、视口滤镜范围
	// 全部从这一对函数推导，不再另写 w/scale、w/imgW、dpi 之类的第二套换算。
	// 默认：以原点为基准等比缩放 scale（细节由 WinCap 长图 / WinPin 取景 / 图片编辑器覆写）。
	virtual D2D1_POINT_2F annotToClientPt(float ax, float ay) const;
	virtual D2D1_POINT_2F clientToAnnotPt(float cx, float cy) const;
	// 由上面两个函数采样得到的「标注 → 客户区」D2D 变换：绘制与命中同源。
	D2D1::Matrix3x2F annotToClientMatrix() const;
	// 标注坐标下的底图范围：水印 / 包浆 / 高亮铺满的唯一依据。
	// 默认取 screenImg 的像素尺寸（标注坐标 = 底图像素）；截图选区与图片编辑器各自覆写。
	virtual D2D1_RECT_F annotContentRect() const;
	// 底图内容外沿的圆角半径（标注坐标）。只用于把视口滤镜裁在真实内容里；
	// 由透明导出效果包出的圆角由对应宿主报告，不在这里猜其它形状。
	virtual float annotContentCornerRadius() const { return 0.f; }
	// 宿主希望把标注/控点限制在真实内容区（含圆角）内时，返回内容矩形与圆角半径。
	// 贴图的窗口为了悬停投影预留了透明边，必须限制；截图会话默认不限制。
	virtual bool annotShapeClip(D2D1_RECT_F& rect, float& radius) const { (void)rect; (void)radius; return false; }
	// 滤镜（马赛克/油画）取样用的底图：默认是会话底图 screenImg。
	// 演示画布选中快照时覆盖为快照的冻结画面（见 WinCap）。
	virtual ID2D1Bitmap* annotSampleBitmap() const { return screenImg.Get(); }
	// 荧光笔固定用「强光」混合：以截图位图做背景、荧光色做前景，用 D2D1Blend 的
	// HARD_LIGHT 模式合成，再用笔迹形状做遮罩；roundCap = 两端圆头（跟着画笔的「圆头」）。
	// 返回 false 时回退普通半透明笔迹。
	bool paintHighlighterBlend(ID2D1DeviceContext* ctx, const D2D1_POINT_2F& a, const D2D1_POINT_2F& b,
		float width, const D2D1_COLOR_F& color, bool roundCap = false);
	// 当前宿主能否把截图位图当混合 backdrop（长图等底图与标注坐标不是 1:1 时为 false）
	virtual bool annotBlendBackdropAvailable() const { return annotSampleBitmap() != nullptr; }
	// 按当前工具/选中态设置光标（WinCap/WinPin::setCursor 调用）
	void applyAnnotCursor();
	void applyToolDrawCursor();
	// 白板「编辑背景」是否开启：决定新标注是否归入背景层、背景层能否被点选
	virtual bool boardBackgroundEditing() const { return false; }
	// 离屏合成底图+标注；crop 非空则只输出该矩形（全屏坐标）
	// includeShapes=false：只输出底图（不烘焙标注），用于把标注以矢量形式搬到图片编辑器
	bool getAnnotPixels(std::vector<BYTE>& pixels, D2D1_SIZE_U& size,
		const D2D1_RECT_F* crop = nullptr, bool includeShapes = true);
	// 长图：在已有 BGRA 底图上叠标注（形状已是长图像素坐标）
	bool composeAnnotOnImage(const BYTE* bgra, int imgW, int imgH, std::vector<BYTE>& out);
protected:
	virtual 	void applyEmptyToolCursor();
	void paintSerialCursor(ID2D1DeviceContext* ctx);
	// 「线段中间打字」：文本工具悬停在线段/箭头中间时，显示一块空白（底图抠回来）示意可以打字
	void updateTextMidHint(const POINT& imgPos, const std::wstring& tool);
	void paintTextMidHint(ID2D1DeviceContext* ctx);
	// 连线控点：矩形二次选中后，鼠标靠近边缘时出现控点，拖拽控点拉出箭头
	void updateLinkHints(const POINT& imgPos, const std::wstring& tool);
	void paintLinkHints(ID2D1DeviceContext* ctx);
public:
	// 新连线流程：从选中矩形的控点拖出箭头时，临时指定新箭头的起点绑定目标
	ShapeBase* pendingLinkSource{ nullptr };
protected:
	// 只在单个可连形状（矩形/椭圆/多边形/星形/菱形/自定义形状）被二次选中时返回
	ShapeBase* selectedLinkTarget() const;
	// 从形状的控点起笔拖出一条新的绑定箭头
	bool beginLinkArrowFromShape(ShapeBase* target, const D2D1_POINT_2F& dot);
	void paintSizePreview(ID2D1DeviceContext* ctx);
	// 尺寸预览中心：截图选区中心 / 钉图画面中心
	virtual bool sizePreviewOrigin(float& cx, float& cy, float& halfSpan) const { return false; }
	ShapeBase* probeShapeUnder(float x, float y, ShapeBase* preferFirst);
	// 滚轮当前应作用的标注：已选中的优先（保持原有行为）；没有选中时只认刚画完的 lastCreatedShape_，
	// 且鼠标确实悬停在它上面。只让新标注免点选直接滚轮调整，不会把其它未选中的旧标注也变成滚轮目标。
	ShapeBase* annotWheelTargetAt(float x, float y);
public:
	float scale{ 1.f };
	// 锚点模式（图片编辑器左上角按钮）：开启后自定义形状的锚点可直接拖拽/框选；
	// 关闭时二次选中只做整体拖移与选框缩放/旋转
	virtual bool anchorModeActive() const { return false; }
	// 正在拖动控件（旋转/缩放/移动）：光标字形不要每帧跟着角度重造
	bool annotDraggingNow() const { return annotMouseDown; }
	std::unique_ptr<ToolCap> toolCap;
	std::unique_ptr<ToolSub> toolSub;
	// 标注历史与属性栏按需初始化；截图的选区色彩入口等也要先调用它再使用 toolSub。
	void ensureHistory();
	ShapeBase* shapeHover{ nullptr };
	ShapeBase* newShape{ nullptr };
	// 拖动期间从包浆位图里排除的标注（见 patinaSkipShape）
	ShapeBase* patinaSkipShape_{ nullptr };
	// 刚画完的标注：滑条（角数/边数/圆角）仍可继续作用在它上面
	ShapeBase* lastCreatedShape_{ nullptr };
	// 角度三点式：基线画完后等第三点的形状（下一次点击/拖拽继续给它）
	ShapeLine* pendingAngle{ nullptr };
	// 钢笔式点按：箭头/线段已经落下锚点、等下一次左键或右键收笔
	ShapeBase* pendingPen{ nullptr };
	// 启动这支待收笔箭头时的工具形态指纹（ToolSub::multiFormKey）。
	// 点按状态属于具体形态：切到别的箭头形态后旧箭头必须自动收笔，
	// 否则残余的待收笔形状会继续把后续左键当成锚点，其他箭头都画不出来。
	int pendingPenFormKey_{ -1 };
	// 按下后锁定的控点索引；拖动全程强制使用，避免重探命中把旋转/缩放打断成移动
	int annotDragIndex{ -1 };
	// 结束文字编辑后短暂吞掉下一次点选/落笔（失焦可能先于 annotDown）
	ULONGLONG annotSuppressUntil{ 0 };
	bool hasDragged{ false };
	// 仅纯点选（无拖动 / 缩放 / 旋转）后载入该标注的样式；拖动几何时不影响工具默认值
	ShapeBase* styleLoadCandidate{ nullptr };
	std::unique_ptr<History> history;
	Microsoft::WRL::ComPtr<ID2D1Bitmap1> screenImg;
protected:
	AnnotHost();
	void paintShapes(ID2D1DeviceContext* ctx);
	void paintShapes(ID2D1DeviceContext* ctx, bool withChrome); // 预览条可关控点/序号跟手
	// skipEphemeral：离屏导出时跳过渐隐画笔等临时笔迹
	void paintShapes(ID2D1DeviceContext* ctx, bool withChrome, bool skipEphemeral);
	// 画笔交互（坐标 = 窗口客户区 / 底图像素，scale 由 toImgPos 处理）
	bool annotDown(POINT pos, BOOL isRight);
	void annotMove(POINT pos);
	void annotUp(POINT pos, BOOL isRight);
	// —— 钢笔式点按（箭头/线段）——
	bool penPendingAlive() const;
	// 当前工具是否走钢笔式点按：箭头组，或形状工具里的「自定义形状」
	bool penToolActive() const;
	void finalizePendingPen();
	// 右键收笔：不追加锚点，收在最后一次单击的落点；返回 true 表示这次右键已被收笔消费
	bool finishPenStroke(const POINT& pos);
	void annotKey(UINT key);
	void annotTimer(UINT id);
	virtual POINT toImgPos(const POINT& pos) const;
	// 按下时命中（优先当前选中的控点）
	ShapeBase* hitShapeAt(float x, float y);
	// 方向键微调当前选中的标注（dx/dy 为标注坐标增量）：没有可移动的选中标注时返回 false
	bool nudgeSelectedAnnot(float dx, float dy);
	// 尺寸/角度：在线上挂一句自动文字（已存在则直接返回）；拖拽过程中就调用 → 文字实时出现
	ShapeText* ensureShaftText(ShapeBase* host, const std::wstring& text, float px);
	// 尺寸自带文字：按屏幕 DPI 把线长换算成物理尺寸（cm）；用户双击改过之后不再自动改写
	std::wstring dimensionTextFor(ShapeBase* host) const;
	// 点按绘制尺寸标注时同步/刷新线上自动测量文字
	void updateDimensionPenLabel(ShapeBase* shape);
	void clearAnnotSelection(bool keepStylePreview = false);
	// —— 多选：框选 / 组变换 ——
	bool hasSelectableShapes() const;          // 有没有可被框选的标注（决定要不要起框）
	void beginMarquee(const POINT& imgPos);
	void updateMarquee(const POINT& imgPos);
	void finishMarquee();
	void toggleShapeInSelection(ShapeBase* s);
	void pruneAnnotSelection();                // 撤销/删除后丢掉悬空指针
	D2D1_RECT_F selectionBounds() const;
	// 组控件：和普通矩形控件同一套（8 个缩放柄 + 角外旋转圈），整体一个角度
	void syncGroupBoxFromSelection();
	bool groupBoxContains(float x, float y) const;
	int  hitGroupHandle(float x, float y) const;        // 0..7，未命中 -1
	int  hitGroupRotateCorner(float x, float y) const;  // 0/2/4/6，未命中 -1
	void beginGroupTransform(bool rotate, const POINT& imgPos);
	void updateGroupTransform(const POINT& imgPos, bool rotate);
	void finishGroupTransform();
	void beginGroupScale(int handle, const POINT& imgPos);
	void updateGroupScale(const POINT& imgPos);
	void finishGroupScale();
	void paintSelectionChrome(ID2D1DeviceContext* ctx);
	void paintMarquee(ID2D1DeviceContext* ctx);
	// 清空全部标注：**必须先断开 shapeHover / newShape / editingText 这些裸指针再释放**
	// （否则它们悬垂，下一次 hasSelectedAnnot()/paint 就会在已释放对象上做虚调用 → 闪退）
	// keepBackground：保留「背景层」标注（白板未开启编辑背景时的重置画布）
	void clearAllShapes(bool keepBackground = false);
	// 清空/重置前的公共动作：断开 shapeHover / newShape / editingText 这些裸指针与交互状态
	void resetInteractionForClear();
	bool shouldPaintAnnotHandles() const;
	void lockAnnotDragFromHover();
	void applyLockedAnnotDrag();
	// 右键切工具条、双击复制等钉图专属手势：返回 true 表示已处理
	virtual bool annotRightClick() { return false; }
	virtual bool annotDoubleClick() { return false; }
	virtual bool annotEmptyToolDrag(POINT /*pos*/) { return false; } // 无工具时拖窗等
	virtual void annotAfterEmptyToolUp() {}
	// 录屏等：工具启用时只落笔、不点选已有标注（避免画着被拖走）
	virtual bool annotSkipHitSelect() const { return false; }
	// 按住 Alt = 强制落笔：有工具时跳过"按下先命中已有标注"和悬停手型，让笔直接压在旧标注上。
	// 没有选中工具时不生效（此时仍按"点谁选谁"处理）。
	bool altForceDraw() const;
	// 尺寸工具（标注栏的「尺寸」形态）：只绘制尺寸线，不点选 / 拖动 / 连线已有标注
	bool dimensionToolActive() const;
	// 折线类的两个工具组（箭头 / 标注）：连线锚点、线上文字这些交互两边共用
	bool annotLineTool() const
	{
		const auto id = getCurToolId();
		return id == L"arrow" || id == L"line";
	}
protected:
	Ling::TextBox* textBox{ nullptr };
	ShapeText* editingText{ nullptr };
	// editingText 的镜像：只在 setEditingText / dropStaleEditingText 两处跟着改
	static std::atomic<bool> s_textEditing;
	ShapeText* pendingEditText{ nullptr };   // 等 213 定时器到点再进编辑
	bool annotMouseDown{ false };
	bool penErasing_{ false };               // 笔尾橡皮临时擦除中（不改当前工具与样式）
	bool prevPressCreatedShape{ false };
	bool sizePreviewHold{ false };
	ULONGLONG sizePreviewPulseUntil{ 0 };
	// 最近一次调整的是形状参数（边数/角数/圆角）还是笔迹粗细
	bool sizePreviewShape{ false };
	// 荧光笔强光混合：一次 paintShapes 内共用的一组效果（进入时重置，避免跨帧持有已销毁上下文的资源）
	Microsoft::WRL::ComPtr<ID2D1Effect> hiBlendCrop_, hiBlendFlood_, hiBlendFloodCrop_, hiBlendEffect_;
	ID2D1DeviceContext* hiBlendCtx_{ nullptr };
	// 拖动已有标注：记录编辑前的几何，抬手时补一条撤销步骤
	ShapeBase* editStepTarget{ nullptr };
	std::vector<float> editStepBefore;
	bool numberCursorFollow{ false }; // 序号工具跟手预览（系统光标隐藏时）
	// 文本工具落在线段中间：显示的空白位（图像坐标）
	bool textMidHintActive{ false };
	// 这条线上已经有文字了：不再挖空（悬停只需给工字型 + 点击进编辑）
	bool textMidHasLabel{ false };
	D2D1_RECT_F textMidHint{};	POINT annotPressPos{ 0, 0 };
	// 连线：箭头工具按进"没选中的矩形/椭圆"起笔时记下它 —— 若这一次只是单击（没拖），
	// annotUp 会把空线删掉并改成选中这个形状
	ShapeBase* linkPressTarget{ nullptr };
	// 连线：当前悬停着"叉"的那条线，以及叉的位置（图像坐标）
	ShapeBase* linkBtn{ nullptr };
	D2D1_POINT_2F linkBtnPos{ 0.f, 0.f };
	// 连线提示（起点"＋"只属于箭头工具；叉是"箭头工具 + 空工具"）：
	//   linkHoverTarget —— 起点所在的形状（悬停时的可连形状 / 拖动中=起点所属的形状）
	//   linkAnchorDot / linkShowDot —— 起点那个点（和控点同款）：悬停时画在形状边缘的落点上，
	//                                 拖动中一直跟着线起点。**目标形状上不画**
	ShapeBase* linkHoverTarget{ nullptr };
	D2D1_POINT_2F linkAnchorDot{ 0.f, 0.f };
	bool linkShowDot{ false };
	// 当前悬停的控点若是已有连线的起点，这里记下对应箭头：点击即选中它，随后 Delete 删除
	ShapeBase* linkSelectArrow{ nullptr };
	// 叉与提示点的画刷（懒建，和控点同一套配色）
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushLinkBtnFill;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushLinkBtnBorder;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushLinkBtnShadow;
	ULONGLONG annotLastDownTime{ 0 };
	POINT annotLastDownPos{ 0, 0 };
	// —— 多选状态 ——
	std::vector<ShapeBase*> extraSelection_;   // 不含 shapeHover
	bool marqueeActive_{ false };
	D2D1_POINT_2F marqueeStart_{ 0.f, 0.f };
	D2D1_RECT_F marqueeRect_{};
	bool groupMoveActive_{ false };
	bool groupRotateActive_{ false };
	bool groupScaleActive_{ false };
	int groupScaleHandle_{ -1 };
	D2D1_RECT_F groupBox_{};
	float groupAngle_{ 0.f };
	D2D1_RECT_F groupScaleStartRect_{};
	D2D1_POINT_2F groupScaleStartCenter_{ 0.f, 0.f };
	D2D1_POINT_2F groupScaleLastCenter_{ 0.f, 0.f };
	float groupScaleLastSx_{ 1.f }, groupScaleLastSy_{ 1.f };
	D2D1_POINT_2F groupTransformStart_{ 0.f, 0.f };
	D2D1_POINT_2F groupLastDelta_{ 0.f, 0.f };
	D2D1_POINT_2F groupPivot_{ 0.f, 0.f };
	float groupRotateStartAngle_{ 0.f };
	float groupRotateLastDelta_{ 0.f };
	std::vector<ShapeBase*> groupTargets_;
	std::vector<std::vector<float>> groupBefore_;
	// 组选框/框选的画刷（懒建）
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushGroupStroke;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushGroupHandleFill;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushGroupHandleShadow;
	Microsoft::WRL::ComPtr<ID2D1StrokeStyle> groupDashStyle;
	std::wstring forcedToolId;
	bool mainToolUserPlaced{ false };
	// —— 会话内输入法（见 setAnnotTextImeEnabled）——
	// 每个宿主只记自己那个窗口的上下文：WinCap / WinPin / 图片编辑器各有各的窗口，
	// 共用一个进程级 HIMC 会在切换宿主时把别人的上下文弄丢（表现就是"打不了中文"）。
	HWND imeTarget_{ nullptr };
	HIMC imeContext_{ nullptr };
	bool imeDetached_{ false };   // 上下文是否已被我们从窗口上摘下来（摘过才需要接回去）
	bool imeEditing_{ false };    // 当前是否处于文字编辑（用来判断什么时候记录用户的开/关选择）
};
