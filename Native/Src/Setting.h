#pragma once
#include <include/Ling.h>
#include <filesystem>
#include <functional>
#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>
#include <winrt/Windows.Data.Json.h>
using namespace winrt::Windows::Data::Json;

class Setting
{
public:
	~Setting();
	static void init();
	static void dispose();
	// 托盘就绪后的非关键维护（清理/迁移/备份）：由事件循环逐步执行，不占用启动关键路径。
	// 与 init() 分开：init() 只做托盘/热键/剪贴板监听真正依赖的核心初始化。
	static void startDeferredMaintenance();
	static void stopDeferredMaintenance();
	// MCP stdio 子进程用的轻量初始化：只读配置，不跑迁移/清理、不挂剪贴板监听/数据库
	static void initMinimal();
	static void disposeMinimal();
	static Setting* get();
	// 命令行 --reset：把当前 config.json 备份后移走，让本次启动读默认配置。
	// 只动 config.json，不碰 local.json / 截图 / 剪贴板历史。返回 false 表示备份失败。
	static bool resetConfigFile(std::wstring* backupPath = nullptr);
	std::filesystem::path getDataPath();
	// 缓存根目录（默认 %LocalAppData%\SnowAir\Cache）：缩略图/录屏封面、剪贴板图片都在这里。
	// 用户可在「文件输出 → 保存路径 → 缓存文件路径」改成别的目录。
	std::filesystem::path getCacheRoot();
	std::wstring getCacheDir();
	bool setCacheDir(const std::wstring& dir);
	std::filesystem::path getDefaultCacheRoot();
	// 「关于」页：把当前配置另存为指定文件；把选中的配置文件导入并覆盖现有配置。
	// 导入后本次运行转入只读（不再回写内存里的旧配置），重启后生效。
	bool exportConfigTo(const std::filesystem::path& path);
	bool importConfigFrom(const std::filesystem::path& path);
	// 插件（OCR / 翻译模型等）根目录。留空 = 自动：exe 同目录下已有 plugin 文件夹就用它
	// （绿色包 / 不想占用 C 盘），否则退回 %AppData%\SnowAir\plugin。见 Ocr/PluginPaths.h。
	std::wstring getPluginDir();
	void setPluginDir(const std::wstring& dir);
	const JsonObject getConfigObj();
	void setShortcutKey(const std::wstring& type, const std::vector<std::wstring>& keys);
	std::wstring getShortcutKey(const std::wstring& type);
	// 当前真正配置的全部全局热键组合（含未注册的 feature_demo 行）。
	// 供功能演示的按键提示收集“快捷键本身”的键位，不读取用户普通打字。
	std::vector<std::wstring> getGlobalShortcutKeys();
	// 「全局热键」页的「恢复默认」：清掉用户设过的键位（清空后 getShortcutKey 逐条回落内置默认表），
	// 并按新键位整体重注册
	void restoreShortcutKeyDefaults();
	// 全局热键是否仍是出厂键位（没有任何覆盖项）
	bool shortcutKeyAtDefaults();
	// 全局热键「重复截图」：记住的上一块选区（屏幕坐标）。无记录返回 false。
	bool getLastCaptureRect(int& x, int& y, int& w, int& h);
	void setLastCaptureRect(int x, int y, int w, int h);
	// 最近一次截图完成的时刻（GetTickCount64）。用于「快速贴屏」判断剪贴板里的图
	// 是不是刚截的那张：是就贴回选区原位，而不是随便找块屏居中。
	unsigned long long getLastCaptureTick() const { return lastCaptureTick_; }
	// 全局热键「延时截图」：等待若干秒后进入区域截图（范围与默认值集中在这里，
	// 设置页的输入框和读取逻辑共用，避免各处再写一遍范围 / 默认值）
	static constexpr int kCaptureDelayMinSeconds{ 1 };
	static constexpr int kCaptureDelayMaxSeconds{ 13 };
	static constexpr int kCaptureDelayDefaultSeconds{ 3 };
	int getCaptureDelaySeconds();
	void setCaptureDelaySeconds(int seconds);
	void setAutoStart(bool autoStart);
	bool getAutoStart();
	// 启动时调用：开了「开机自启」就确保登记项指向当前这个 exe。换了安装目录 / 升级更换版本后，
	// 旧的自启（Run 项或计划任务）还指着老 exe，这里按当前 exe 重登记一次把它接管过来。
	void takeOverAutoStart();
	bool getRunAsAdmin();
	void setRunAsAdmin(bool on);
	std::wstring getLang();
	void setLang(const std::wstring& lang);
	bool getLangAuto();
	void setLangAuto(bool on);
	void initShortcutKeys();
	// 录制热键期间挂起/恢复全局热键：挂起后系统热键与低级键盘钩子都不再拦截按键，
	// 否则用户在设置页录入热键时，按键会先被全局热键消费而无法录入。
	void suspendShortcutKeys();
	void resumeShortcutKeys();
	// 全局热键归谁：完整版与 Lite 版可以并存，但热键只归完整版。
	// Lite 版发现完整版在跑时调 setHotkeysYielded(true) 交出热键（注销已注册的），
	// 完整版退出后调 setHotkeysYielded(false) 取回。
	void setHotkeysYielded(bool yielded);
	void purgeRemovedAiSettings();
	// 启动时清理旧版本留下的历史键位（`cap`，现用 id 为 capture）；见 Setting.cpp
	void purgeLegacyShortcutKeys();
	bool getToolFlag(const std::wstring& tool, const std::wstring& key, bool def);
	void setToolFlag(const std::wstring& tool, const std::wstring& key, bool val);
	float getToolNum(const std::wstring& tool, const std::wstring& key, float def);
	void setToolNum(const std::wstring& tool, const std::wstring& key, float val);
	UINT32 getToolUInt(const std::wstring& tool, const std::wstring& key, UINT32 def);
	void setToolUInt(const std::wstring& tool, const std::wstring& key, UINT32 val);
	std::wstring getToolStr(const std::wstring& tool, const std::wstring& key, const std::wstring& def);
	void setToolStr(const std::wstring& tool, const std::wstring& key, const std::wstring& val);
	// 删除 toolPin/<tool>/<key>（键不存在时什么都不做）。用于「恢复默认」时把覆盖项清掉。
	void removeToolKey(const std::wstring& tool, const std::wstring& key);
	long long getUpdateCheckDay();
	void setUpdateCheckDay(long long day);
	// 自动检查更新的频率：0=一天 1=一周 2=一月 3=从不
	int getUpdateCheckFreq();
	void setUpdateCheckFreq(int v);

	int getOcrEngine();
	void setOcrEngine(int v);
	// 离线 OCR 模型档位：0 = 轻量（最快，不含日文假名），1 = 标准（默认，支持日文）。
	// 默认选中的档位没装时运行期回退到另一档；两档都没装再回退系统 OCR。
	int getOcrPackVariant();
	void setOcrPackVariant(int v);
	// OCR 结果版式：0 = 原位覆盖（默认，截图按原位显示识别文字；贴图只叠透明选区），
	// 1 = 文本重排（整段可编辑文本框）
	int getOcrResultMode();
	void setOcrResultMode(int v);
	// OCR/翻译有结果后，完成/回车/双击空白/无选区的 Ctrl+C 自动复制结果文字（默认开启）。
	// 关闭后这些动作只复制截图本身；结果面板右上角的复制按钮不受影响。
	bool getOcrAutoCopyResult();
	void setOcrAutoCopyResult(bool on);
	// MCP stdio 服务开关（模型服务 → MCP 服务）。关闭后外部客户端调用工具会被拒绝
	bool getMcpEnabled();
	void setMcpEnabled(bool on);
	// 贴图时同时复制 OCR/翻译面板里的文字（默认关闭）
	bool getPinCopyOcrText();
	void setPinCopyOcrText(bool on);

	// 前台窗口里拖选的文字（UIA TextPattern，不碰剪贴板）。
	// hasTextPattern 回传前台元素是否提供 TextPattern：false 表示"这个程序读不到"，
	// 与"提供了 Pattern 但当前没选中"是两回事（后者不该再模拟 Ctrl+C）。
	std::wstring getForegroundSelectedText(bool* hasTextPattern = nullptr);

	std::wstring getTranslateProvider();
	void setTranslateProvider(const std::wstring& v);
	std::wstring getTranslateSourceLang();
	void setTranslateSourceLang(const std::wstring& v);
	std::wstring getTranslateTargetLang();
	void setTranslateTargetLang(const std::wstring& v);
	// 截图翻译的目标语言：仅本次截图有效、不落盘；每次新截图重置为 auto，由自动方向决定。
	std::wstring getCapTranslateTargetLang();
	void setCapTranslateTargetLang(const std::wstring& v);
	bool getTranslateDictMode();
	void setTranslateDictMode(bool on);
	// 翻译完成（截图里的「完成」）时复制译文画面而不是文字
	bool getTranslateCopyImage();
	void setTranslateCopyImage(bool on);
	// 每次打开快捷翻译页都从空白会话开始（默认关）
	bool getQuickTranslateNewSession();
	void setQuickTranslateNewSession(bool on);
	std::wstring getTranslateMsTone();           // 微软翻译语气：standard / informal / formal
	void setTranslateMsTone(const std::wstring& v);
	// 「功能提示」总开关：开则在设置项旁显示说明问号（默认开）
	bool getFeatureTips();
	void setFeatureTips(bool on);
	// 「快捷键提示」：工具栏停悬文字后追加当前键位（"形状" → "形状（1）"）。默认关闭
	bool getHotkeyTip();
	void setHotkeyTip(bool on);
	// 「全屏参考线」：开启后截图框选时在十字光标后面显示贯穿全屏的 1px 十字参考线。默认关闭
	bool getCaptureGuideLines();
	void setCaptureGuideLines(bool on);
	// 「鼠标模拟」：0 = 全局开启，1 = 场景开启（仅录屏/演示），2 = 关闭（默认）。
	// 旧版本只有布尔 keySimulation：true 迁移为场景开启，false/缺失为关闭。
	static constexpr int kKeySimGlobal{ 0 };
	static constexpr int kKeySimScene{ 1 };
	static constexpr int kKeySimOff{ 2 };
	int getKeySimulationMode();
	void setKeySimulationMode(int mode);

	bool getFindWindowElements();
	void setFindWindowElements(bool on);
	int getTrayClickAction();
	void setTrayClickAction(int v);
	// 贴图上滚动中键（滚轮）执行的动作：0 光标中心缩放 / 1 对向边缘缩放 / 2 调整透明度（默认 0）
	int getPinWheelAction();
	void setPinWheelAction(int v);
	// 截图工具栏相对选区的横向对齐：0 左 / 1 右 / 2 居中（默认左）
	int getCaptureToolbarAlign();
	void setCaptureToolbarAlign(int v);
	int getToolbarSize();
	void setToolbarSize(int v);
	// 静默截图：开启时全屏/重复/焦点窗口截图直接完成；关闭后跳过框选、显示工具栏，需手动完成
	bool getSilentCapture();
	void setSilentCapture(bool on);
	// 功能演示：设置开关；仅由独立插件 DLL 的存在决定是否显示入口。
	bool getFeatureDemoEnabled();
	void setFeatureDemoEnabled(bool on);
	// 全屏窗口时关闭全局热键：检测到其他程序全屏（游戏/视频/演示）时暂停热键，退出后恢复
	bool getPauseHotkeysFullscreen();
	void setPauseHotkeysFullscreen(bool on);
	// 由全屏检测驱动：暂停 / 恢复其他全局热键（「开关热键」始终保留，可临时打开它们）
	void setHotkeysSuppressed(bool on);
	// 热键开关（临时停用其他全局热键）：true 时只保留 toggle_hotkeys 这一条；不落盘，重启恢复
	bool isHotkeysMuted() const { return hotkeysMuted_; }
	void toggleHotkeysMuted();
	bool getPinAutoOcr();
	void setPinAutoOcr(bool on);
	bool getPinAutoFit();
	void setPinAutoFit(bool on);
	// 双击贴图时执行的动作。数值直接写入 config.json，必须保持稳定：
	// 设置页「双击后执行」的展示顺序与这里不同（切换缩略图 / 关闭并复制贴图 / 关闭贴图 / 销毁贴图），
	// 映射见 WinSettingFeatures.cpp。CopyAndClose 只新增值，不影响老配置里的 1 / 2。
	enum class PinDoubleClickAction : int
	{
		ToggleThumbnail = 0,
		Close = 1,
		Destroy = 2,
		CopyAndClose = 3,
	};
	int getPinDoubleClickAction();
	void setPinDoubleClickAction(int v);
	int getPinOpacity();
	void setPinOpacity(int v);
	int getDemoDefaultTool();
	void setDemoDefaultTool(int v);
	int getDemoEdgeBehavior();
	void setDemoEdgeBehavior(int v);
	// 线迹标注类工具（矩形/箭头/画笔/高亮）的默认宽度，1–10
	int getToolDefaultWidth();
	void setToolDefaultWidth(int v);
	// —— 初始属性（外观 > 工具栏外观）：每个工具的默认形态 / 数值 ——
	// 存在 features.toolDesign/{工具 id}/{键}；没存过就返回默认值，运行时可据此回落
	bool hasToolDesign(const std::wstring& toolId);
	// 是否有任意工具存过初始属性（「恢复默认」的可用态用）
	bool hasAnyToolDesign();
	int getToolDesignInt(const std::wstring& toolId, const std::wstring& key, int def);
	void setToolDesignInt(const std::wstring& toolId, const std::wstring& key, int value);
	// 初始属性里的字符串项（目前用于停悬气泡的子工具清单，逗号分隔）
	std::wstring getToolDesignStr(const std::wstring& toolId, const std::wstring& key, const std::wstring& def);
	void setToolDesignStr(const std::wstring& toolId, const std::wstring& key, const std::wstring& value);
	void clearToolDesign();
	// —— 初始颜色（外观 > 工具栏外观 > 初始属性 > 色块）——
	// 各工具打开时的默认颜色（RGBA，默认 = 截图属性栏色板首色）。alpha 由初始颜色行的「%」决定。
	UINT32 getToolInitColor();
	void setToolInitColor(UINT32 rgba);
	// 「颜色跟随」：截图中改了颜色后，把这个色值写回初始颜色（其它工具下次打开也跟着变）
	bool getToolColorLink();
	void setToolColorLink(bool on);
	// 记忆工具样式：记住上次选中的标注工具样式（如箭头样式），不记忆滑动条
	bool getRememberToolStyle();
	void setRememberToolStyle(bool on);
	// 记忆工具样式：上次实际用过的「形态 + 粗细」存在 features.toolLast/{工具 id}/{键}
	// 只在 getRememberToolStyle() 开启时读写；没存过返回 def
	int getToolLastInt(const std::wstring& toolId, const std::wstring& key, int def);
	void setToolLastInt(const std::wstring& toolId, const std::wstring& key, int value);
	// 悬停预览：历史记录 / 剪切板卡片停悬时弹出预览（默认关闭）
	bool getHoverPreview();
	void setHoverPreview(bool on);
	// 记住浮窗尺寸：拖过快捷翻译 / 剪切板的边角后，下次呼出沿用上次的尺寸（默认关闭）。
	// 关闭后不记录也不沿用：旧尺寸立即清空，下次打开恢复默认尺寸。
	bool getRememberFloatSize();
	void setRememberFloatSize(bool on);
	// 快捷浮窗呼出位置：0 默认（鼠标居中）/ 1 中下 ↓ / 2 中上 ↑ / 3 右上 ↗ / 4 右下 ↘
	int getClipboardFloatPosition();
	void setClipboardFloatPosition(int v);
	// 快捷剪贴板浮窗每页加载条数：首屏一页，滚动到底按同一数量继续取下一页；默认 100，范围 5-3333。
	int getClipboardFloatPageSize();
	void setClipboardFloatPageSize(int v);
	// 记住的浮窗尺寸（逻辑像素）；<= 0 = 没存过 / 开关关闭。只在上面开关打开时读写。
	int getClipboardPanelW();
	int getClipboardPanelH();
	void setClipboardPanelSize(int w, int h);
	int getQuickTranslateW();
	int getQuickTranslateH();
	void setQuickTranslateSize(int w, int h);
	// 剪切板浮层「窗口固定」：持久保存，下次呼出仍是固定的（默认不固定）
	bool getClipboardPinned();
	void setClipboardPinned(bool on);
	// 快捷翻译浮层「窗口固定」：与剪切板同一套语义，独立记忆
	bool getQuickTranslatePinned();
	void setQuickTranslatePinned(bool on);
	// Rack plugin config lives under features.rack.<key>.
	bool getRackFlag(const wchar_t* key, bool def);
	void setRackFlag(const wchar_t* key, bool on);
	int getRackInt(const wchar_t* key, int def);
	void setRackInt(const wchar_t* key, int value);
	int getLastArrowHead();
	void setLastArrowHead(int v);
	bool getAutoSaveAfterCapture();
	void setAutoSaveAfterCapture(bool on);
	// 「保存窗口名」：截取焦点窗口时用固定「焦点窗口_<时间>」文件名（默认关闭）。
	// 关闭时焦点窗口截图仍按「手动保存文件名格式」命名。
	bool getSaveWindowName();
	void setSaveWindowName(bool on);
	// 剪切板输出设置（两个维度合存在一个值里）：
	// bit0 输出模式：0 连续 / 1 合并；bit1 双击输出：0 关（单击输出）/ 1 开（双击输出）。
	// 即 0 单击连续 / 1 单击合并 / 2 双击连续 / 3 双击合并。
	// 连续 = 图片/文字分两次粘；合并 = 图片/文字一次粘。
	int getClipboardOutputMode();
	void setClipboardOutputMode(int v);
	std::wstring getSaveFormat();
	void setSaveFormat(const std::wstring& v);
	// 截图完成时做什么：0 保存并复制图片 / 1 保存并复制文件 / 2 仅复制图片（不落盘）
	int getCaptureFinishAction();
	void setCaptureFinishAction(int v);
	bool getCancelConfirmDialog();
	void setCancelConfirmDialog(bool on);
	void restoreFunctionScreenshotDefaults();
	// 「功能设置」各子页的「恢复默认」：逐项写回该子页的出厂值（清掉用户覆盖项）
	void restoreFunctionRecordDefaults();     // 视频录制
	void restoreFunctionQuickFloatDefaults(); // 快捷浮窗
	void restoreFunctionOutputDefaults();     // 文件输出
	void restoreFunctionOcrDefaults();        // 文本识别
	void restoreFunctionTranslateDefaults(); // 翻译
	void restoreFunctionOtherDefaults();      // 其他功能（原「其他外观」的开关）
	// 与上面的 restore 成对：该子页是否仍是出厂值（供「恢复默认」按钮置灰）
	bool functionScreenshotAtDefaults();
	bool functionRecordAtDefaults();
	bool functionQuickFloatAtDefaults();
	bool functionOutputAtDefaults();
	bool functionOcrAtDefaults();
	bool functionTranslateAtDefaults();
	bool functionOtherAtDefaults();

	int getVideoQuality();
	void setVideoQuality(int v);
	int getVideoFps();
	void setVideoFps(int v);
	int getGifQuality();
	void setGifQuality(int v);
	int getGifFps();
	void setGifFps(int v);
	int getGifFormat();
	void setGifFormat(int v);
	int getRecordMic();
	void setRecordMic(int v);
	int getVideoEncoder();
	void setVideoEncoder(int v);
	int getEncodeSpeed();
	void setEncodeSpeed(int v);
	bool getHwAccel();
	void setHwAccel(bool on);
	// 软件编码 worker 线程数：0 = 不限制（由 MFT 自动选择），1–64 = 指定线程数。
	static constexpr int kMaxSoftwareEncoderThreads{ 64 };
	int getSoftwareEncoderThreads();
	void setSoftwareEncoderThreads(int v);
	bool getHideToolbarInRecord();
	void setHideToolbarInRecord(bool on);
	// 「记录操作按键」：录制中把按键/鼠标操作显示在录制画面里。
	// 0 = 视窗左侧，1 = 视窗右侧，2 = 不显示（关闭，默认），3 = 视窗中心（底部中心）
	// 老配置只有布尔 showKeystrokes：开过的按「视窗左侧」迁移，没开过就是关闭
	static constexpr int kKeyOverlayLeft{ 0 };
	static constexpr int kKeyOverlayRight{ 1 };
	static constexpr int kKeyOverlayNone{ 2 };
	static constexpr int kKeyOverlayCenter{ 3 };
	int getKeyOverlayPos();
	void setKeyOverlayPos(int pos);
	// 「选框鼠标跟随」（视频录制）：录制中处于穿透态时，光标贴近选区边缘就让选区自动平移跟随
	bool getSelFollowMouse();
	void setSelFollowMouse(bool on);
	// 录屏默认开启鼠标穿透：开录即穿透，录制中可用快捷键/工具条按钮临时开关
	bool getRecordDefaultPierce();
	void setRecordDefaultPierce(bool on);
	// 「鼠标轨迹效果」（视频录制）：0 = 高亮提醒，1 = 线条跟随，2 = 无（默认），
	// 3 = 局部放大（跟随光标的圆形放大镜）。2 保持为「无」是为了兼容旧配置。
	static constexpr int kMouseTrailHighlight{ 0 };
	static constexpr int kMouseTrailLine{ 1 };
	static constexpr int kMouseTrailNone{ 2 };
	static constexpr int kMouseTrailMagnifier{ 3 };
	int getMouseTrailEffect();
	void setMouseTrailEffect(int effect);
	// 兼容旧配置：旧版只有布尔 mouseHighlight（开 = 高亮提醒）
	bool getMouseHighlight();
	void setMouseHighlight(bool on);
	// 「鼠标单击效果」（视频录制）：0 = 单色波纹，1 = 光标放大，2 = 无（默认），
	// 3 = 光标波纹组合。2 保持为「无」是为了兼容旧配置；组合效果追加在最后。
	static constexpr int kMouseClickRipple{ 0 };
	static constexpr int kMouseClickZoom{ 1 };
	static constexpr int kMouseClickNone{ 2 };
	static constexpr int kMouseClickCombo{ 3 };
	int getMouseClickEffect();
	void setMouseClickEffect(int effect);
	// 轨迹颜色（0xRRGGBBAA，取色存不透明值）：高亮色块 / 跟随线条 / 单击波纹共用；
	// 绘制时再按各自的固定透明度做半透明效果
	UINT32 getMouseHighlightColor();
	void setMouseHighlightColor(UINT32 rgba);

	std::wstring getManualSaveFormat();
	void setManualSaveFormat(const std::wstring& v);
	std::wstring getAutoSaveFormat();
	void setAutoSaveFormat(const std::wstring& v);
	std::wstring getVideoRecordFormat();
	void setVideoRecordFormat(const std::wstring& v);
	// 文件输出目录：空串表示用默认目录（图片\SnowAir）
	std::wstring getScreenshotDir();
	void setScreenshotDir(const std::wstring& v);
	std::wstring getRecordDir();
	void setRecordDir(const std::wstring& v);

	static std::wstring defaultManualSaveFormat();
	static std::wstring defaultAutoSaveFormat();
	static std::wstring defaultVideoRecordFormat();
	// 「截取焦点窗口」的固定文件名格式：格式本身没有设置项，改不了，
	// 只在「其他功能 → 保存窗口名」打开时使用，内容固定为「焦点窗口_<时间>」。
	static std::wstring focusedWindowSaveFormat();
	int getHistoryRetentionDays();
	// 文件保留天数：-1 = 永久保留（默认），1-3333 = 自定义天数。
	void setHistoryRetentionDays(int days);
	// 剪切板记录保留天数：-1 = 永久保留（默认），1-3333 = 自定义天数（7 / 30 / 60 为预设档位）。
	int getClipboardRetentionDays();
	void setClipboardRetentionDays(int days);
	// 图片自动识别：复制 / 截图后在本机 OCR，把特征标签和全文写进隐藏搜索数据，
	// 搜剪切板时能按图里的文字找到这张图（不在卡片显示、不参与复制）。
	bool getClipboardAutoOcr();
	void setClipboardAutoOcr(bool on);
	// 给指定剪贴板条目追加隐藏搜索标签（去重；不写标签行，只参与搜索）。
	bool addClipboardSearchTags(const std::wstring& id, const std::vector<std::wstring>& tags,
		const std::wstring& ocrText = {});
	// 移除一个隐藏搜索标签（例如发票自动识别后不再保留「二维码」）。
	bool removeClipboardSearchTag(const std::wstring& id, const std::wstring& tag);
	// 读取指定条目的隐藏搜索标签（后台 OCR 写完后的最终值，供面板刷新）。
	std::vector<std::wstring> getClipboardSearchTags(const std::wstring& id);
	void pruneExpiredClipboard();
	// 呼出剪切板时用：按时间节流，避免每次打开都把整份剪切板历史拷一遍。
	void pruneExpiredClipboardIfDue();
	// 截图回溯深度：0 无 / 3 / 5 / 10 / 自定义 1-3333 / -1 不限制。
	// 表示当前截图之外还能向前回溯的条数。
	int getCaptureTrailDepth();
	void setCaptureTrailDepth(int depth);
	// 「停用截图历史」：开启后设置中心不再显示「截图历史」菜单（不影响已生成的文件与索引）
	bool getDisableCaptureHistory();
	void setDisableCaptureHistory(bool on);
	int getAppTheme();
	void setAppTheme(int v);

	// —— 新增 (贴图边框 / 浮动按钮 / 窗口黑名单) ——
	bool getPinBorderDefaultEnabled();
	void setPinBorderDefaultEnabled(bool on);
	int getPinBorderWidth();
	void setPinBorderWidth(int v);
	int getPinBorderRadius();
	void setPinBorderRadius(int v);
	UINT32 getPinBorderColor();
	void setPinBorderColor(UINT32 argb);

	// —— 托盘图标（开关 + 样式 + 自定义路径）——
	bool getTrayEnabled();
	void setTrayEnabled(bool on);
	int getTrayIconStyle();               // 0 跟随系统 / 1 主题 / 2 自定义颜色 / 3 自定义图标
	void setTrayIconStyle(int v);
	UINT32 getTrayCustomColor();          // 「自定义颜色」的字形颜色（RGBA）
	void setTrayCustomColor(UINT32 rgba);
	std::wstring getTrayCustomIconPath();
	void setTrayCustomIconPath(const std::wstring& path);

	bool getFloatingCaptureButtonShow();
	void setFloatingCaptureButtonShow(bool on);
	int getFloatingCaptureButtonClick();   // 0 截图/1 录屏/2 快捷翻译/3 无操作
	void setFloatingCaptureButtonClick(int v);
	int getFloatingLongPressMs();
	void setFloatingLongPressMs(int ms);

	std::vector<std::wstring> getWindowBlacklist();
	void setWindowBlacklist(const std::vector<std::wstring>& titles);
	// 黑名单匹配：窗口标题、进程名（任务管理器里的名字）、程序文件说明任一命中都算。
	// 有些软件标题会随当前对话/模式实时改写，只比标题会漏。
	bool isWindowBlacklisted(const std::wstring& windowTitle,
		const std::wstring& processName = L"", const std::wstring& fileDescription = L"");

	// —— 历史：只索引真实存在的输出文件，不复制内容 ——
	struct HistoryItem {
		std::wstring id;
		// 真实文件路径（截图/长图/静默截图在截图目录，录屏在用户保存的位置）
		std::wstring filePath;
		// "fullscreen" / "focused" / "capture" / "long" / "record" / "clipboard" / "pin"
		std::wstring source;
		int width{ 0 };
		int height{ 0 };
		// 贴图记录窗口上次所在位置（物理屏幕像素）。旧记录没有该字段时 hasPinPosition=false，
		// 恢复历史贴图回退到主屏工作区中心。
		int pinX{ 0 };
		int pinY{ 0 };
		bool hasPinPosition{ false };
		int durationSec{ 0 };      // 录屏时长（秒）；截图/未知为 0
		long long createdAt{ 0 };  // ms epoch
		// 隐藏 OCR 标签（身份证/银行卡/合同/发票等）：不显示，只参与历史搜索
		std::vector<std::wstring> searchTags;
		// 隐藏 OCR 全文：不显示，只在搜索时做包含匹配（截图里的任意文字都能搜到这张图）
		std::wstring ocrText;
		// 仅剪切板条目的界面数据（不落盘）
		std::wstring text;
		std::vector<std::wstring> files;
	};
	// 录屏封面缩略图缓存目录（只存小图，不是历史副本）
	std::filesystem::path getHistoryThumbDir();
	// 索引里的条目（只含登记过的真实文件）
	std::vector<HistoryItem> getHistoryItems();
	// 历史页用：索引 + 扫描截图/录屏目录里已有的文件（可见即所得）
	std::vector<HistoryItem> getHistoryItemsForUi(bool forceRescan = false);
	// 文件名是否由本软件的保存模板生成（手动 / 自动保存前缀）：
	// 这类磁盘扫描条目仍算「截图」，不归到「其他」
	bool isOwnHistoryFile(const std::wstring& filePath);
	// 登记一条已落盘的历史文件；文件不存在则不登记。返回条目 id。
	// bgra 可选：给了就顺手在 ThumbCache 写一张小缩略图，历史页直接读小图，
	// 不再每次刷新都把整张 2K/3K 原图读进内存再解码。premultipliedAlpha 表示 bgra 是
	// D2D 预乘结果（截图圆角/投影），缩略图写 PNG 前会还原直通 alpha。
	std::wstring addHistoryFile(const std::wstring& filePath, int width, int height,
		const std::wstring& source, const std::vector<BYTE>* bgra = nullptr,
		bool premultipliedAlpha = false);
	// 历史页用：保证 ThumbCache 里有这条目的小缩略图，返回小图路径；不适用/失败返回空。
	// 老条目没有缩略图时首次访问补生成一次，之后都走小图。
	std::wstring ensureHistoryThumb(const std::wstring& id, const std::wstring& srcPath);
	// 录屏：登记视频路径，coverBgra 只写进缩略图缓存当网格缩略图
	std::wstring addHistoryMedia(const std::wstring& mediaPath, int width, int height,
		const std::wstring& source, int durationSec = 0,
		const std::vector<BYTE>& coverBgra = {});
	// 贴图历史：有源文件时只引用、不复制；没有源文件时按内容去重存一份 PinHistory 缓存。
	// 同一路径的贴图记录只保留最新一条。
	std::wstring addPinHistory(const std::wstring& sourcePath, int width, int height,
		const std::vector<BYTE>& bgra = {});
	// 记住/读取贴图窗口位置。位置缺失或不在当前任一显示器工作区时由调用方回退居中。
	void setPinHistoryPosition(const std::wstring& id, int x, int y);
	bool getPinHistoryPosition(const std::wstring& id, int& x, int& y);
	// 清空贴图历史：只删记录，不动源图片
	void clearPinHistory();
	// 自定义标签：按真实文件路径存（目录扫描出来、未登记的条目也能打标签）
	std::vector<std::wstring> getHistoryTags(const std::wstring& filePath);
	// 批量取标签：一次读盘，按传入顺序逐条返回（信封面板批量填标签用，
	// 避免每条都调 getHistoryTags 把整份索引重读一遍）。
	std::vector<std::vector<std::wstring>> getHistoryTagsForPaths(
		const std::vector<std::wstring>& paths);
	void setHistoryTags(const std::wstring& filePath, const std::vector<std::wstring>& tags);
	// 隐藏 OCR 结果：按真实文件路径写进历史条目，只参与搜索，不在卡片/标签面板显示。
	// tags 是特征词（身份证/银行卡等），ocrText 是识别全文（只用于包含匹配）。
	void addHistorySearchTags(const std::wstring& filePath, const std::vector<std::wstring>& tags,
		const std::wstring& ocrText = {});
	// 所有可用标签（去重 + 字典序，只保留文件仍存在的条目）
	std::vector<std::wstring> getAllHistoryTags();
	void pruneExpiredHistory();
	// 收藏：收藏项不参与保留天数清理，也不参与「清空」。
	bool isFavoriteItem(const HistoryItem& item);
	void setItemFavorite(const HistoryItem& item, bool on);
	// 置顶（剪切板面板里把任意卡片固定到面板顶部）：和收藏同一套 key，存在历史索引的
	// pinned 数组里。图片 / 截图这类只在历史里的卡片也能置顶，不参与保留天数清理。
	bool isHistoryItemPinned(const HistoryItem& item);
	void setHistoryItemPinned(const HistoryItem& item, bool on);
	// 视频/录屏文件已删除（或历史条目已删）时，清掉 ThumbCache 里对应的封面缓存。
	void pruneOrphanThumbCache();
	// deleteFile=false：只删历史记录/索引，不动磁盘上的文件（设置页单条删除用）；
	// 目录扫描出来的用户文件没有索引，改为记入隐藏列表（同样不删文件）。
	void removeHistoryItem(const std::wstring& id, bool deleteFile = true);
	// sourceTab：0 全部 / 1 只清截图 / 2 只清录屏（与历史页导航一致）
	void clearAllHistory(int sourceTab = 0);
	// 「其他」：只清目录里用户自己放进去的图片/视频（移入回收站），不碰索引里的软件产物
	void clearOtherFiles();

	// —— 剪切板历史 ——
	// 只记录文本与图片；图片落盘到 dataPath\Clipboard，文本直接存索引（不限条数）
	// 图文卡里的一个内容块：纯文字，或一张图片。按原始复制顺序排列，
	// 让卡片 / 悬停预览 / 整体复制都按真实顺序还原 [文字、图片、文字] 这类混排内容。
	struct ClipboardPart {
		bool image{ false };
		std::wstring text;
		std::wstring imagePath;
		int imageW{ 0 };
		int imageH{ 0 };
	};
	// 采集剪贴板时用的临时结构：图片先以像素形式交给 Setting 落盘。
	struct ClipboardPartInput {
		bool image{ false };
		std::wstring text;
		int width{ 0 };
		int height{ 0 };
		std::vector<BYTE> pixels;
	};
	struct ClipboardItem {
		std::wstring id;
		std::wstring type;      // "text" / "image" / "files"
		std::wstring text;      // 文本内容（type=text）
		std::wstring filePath;  // 位图落盘文件（type=image）
		std::vector<std::wstring> files;   // 文件列表（type=files，可能多个；只记路径）
		int width{ 0 };
		int height{ 0 };
		long long createdAt{ 0 };
		unsigned hash{ 0 };     // 去重用（图片像素 / 文件路径串的 FNV-1a）
		std::vector<std::wstring> tags;   // 自定义标签（筛选「全部」时可把剪切板条目筛出来）
		// 只参与搜索、不在卡片上显示的隐藏关键词（如二维码图片加「二维码」）。
		// 搜索框命中它即可找到条目，但标签行 / 标签筛选面板都不显示。
		std::vector<std::wstring> searchTags;
		// 隐藏 OCR 全文：只参与搜索的包含匹配，不在卡片/标签面板显示。
		std::wstring ocrText;
		// 文字条目附带的一张图：同一次复制里既有文字又有位图（Office 表格、网页、聊天工具常见）。
		// 卡片上显示缩略图 —— 点缩略图只复制图、点正文只复制文字、点卡片其余部分两者一起复制。
		std::wstring imagePath;
		int imageW{ 0 };
		int imageH{ 0 };
		// 原始复制里图片在文字前面（true）还是文字在图片前面（false）：
		// 点卡片整体输出 / 复制成富文本时按这个顺序排。
		bool imageFirst{ true };
		// 多个图文块的原始顺序；imagePath/imageW/imageH/imageFirst 仍保存第一张图，
		// 供旧逻辑、OCR 与老数据兼容。空 = 老的单图 / 纯文字条目。
		std::vector<ClipboardPart> parts;
		// 来源进程的 exe 完整路径（仅剪贴板条目；用来在卡片上显示来源应用图标）。
		// 老数据 / 取不到来源时为空。
		std::wstring sourceApp;
		// 置顶：固定在列表最上面（仅剪贴板条目；置顶卡片顶部画绿线）
		bool pinned{ false };
		// —— 轻量分页（ClipboardQuery 列表）——
		// 卡片只画前三行正文：列表页只读 text 的前 N 个字符，真实全文在复制 / 悬停预览时
		// 才按 id 用 clipboardDbGetText() 补取（text 列可能非常大，不随每页 100 条一起搬进内存）。
		bool textTruncated{ false };
		// 全文 UTF-8 字节数：SQLite 在轻量分页里顺带算出，卡片显示大小时不用再扫全文。
		unsigned long long textBytes{ 0 };
		// 库里的文字细分类型（0 纯文字 / 1 色值 / 2 链接；-1 = 未读，按已加载的正文现算）
		int textKind{ -1 };
	};
	std::filesystem::path getClipboardDir();
	std::filesystem::path getPinHistoryDir();
	std::filesystem::path getRackQuickDir();
	std::filesystem::path getIconCacheDir();
	std::vector<ClipboardItem> getClipboardItems();
	// 最新一条文字条目的 id（取缓存第一行，不复制整份列表；新建便签后取 id 用）
	std::wstring clipboardLatestTextId();
	// 整份只读快照：分页/插件分页不能覆盖时（加密模式、库不可用、旧调用方）才用；
	// 正常路径下浮层/信封/历史页都走 ClipboardQuery 按页取，不再整份加载。
	std::shared_ptr<const std::vector<ClipboardItem>> clipboardSnapshot();
	// 剪贴板数据版本：每次写入 +1（历史页/信封用它判断分页窗口是否过期）
	unsigned long long clipboardGeneration() const { return clipboardGeneration_; }
	// —— 剪贴板 SQLite 存储（未开启「剪贴板加密」时使用）——
	// 一条记录一行：复制只 INSERT/UPDATE 一行，不再整份重写 local.json；
	// 库文件 clipboard.db 与 local.json 同目录，退出时 checkpoint 回单文件。
	//
	// 列表按页查（见 ClipboardQuery）：浮层/历史页/信封都只读第一页，滚到底再取下一页，
	// 搜索/分类/标签都在 SQL 里过滤，不需要把全部行读进内存。
	struct ClipboardQuery
	{
		int kind{ 0 };                    // 0 全部 / 2 文字 / 3 图片 / 4 文件 / 9 色值 / 10 链接
		std::wstring tag;                 // 自定义分类名
		bool favoritesOnly{ false };
		std::vector<std::wstring> favoriteIds;   // 收藏分类用的条目 id
		std::wstring search;              // 关键词（空 = 不过滤）
		// 关键词顺带命中的「分类名」（含拼音首字母）：搜索框输入 tp → 图片、wz → 文字。
		// UI 层按当前分类名匹配好塞进来，SQL 把这些分类下的条目和正文命中一起 OR 出来。
		// 标签名不在这里：标签是逐条存的，SQL 里用 snowair_initials(tags) 直接匹配缩写。
		bool searchAll{ false };                 // 命中「全部」：不再按关键词过滤
		std::vector<int> searchKinds;            // 命中的内置分类（2/3/4/9/10）
		std::vector<std::wstring> searchFavoriteIds;   // 命中「收藏」时的收藏条目 id
		long long createdAfter{ 0 };      // 只取这个时间之后（ms；0 = 不限）
		long long createdBefore{ 0 };     // 只取这个时间之前（ms；0 = 不限）
	};
	// 历史页 / 信封每次从剪贴板库取 50 条，滚到底再取下一页（快捷浮窗使用独立的可配置条数）。
	static constexpr size_t kClipboardPageSize{ 50 };
	bool clipboardDbQueryCount(const ClipboardQuery& query, size_t& total);
	// 自检（--selftest）：搜索 WHERE 子句 + snowair_initials 在临时内存库上跑一遍。
	// 返回 0 = 通过，非 0 = 失败步骤号（写进自检日志便于定位）
	static int selfTestClipboardSearchSql();
	// 自检：HTML 富文本按原始顺序拆块 + parts JSON 往返。返回 0 = 通过，非 0 = 失败步骤号。
	static int selfTestClipboardRichParts();
	bool clipboardDbQueryPage(const ClipboardQuery& query, size_t offset, size_t limit,
		std::vector<ClipboardItem>& out, size_t* rawCount = nullptr,
		size_t textPreviewChars = 0);
	// 轻量分页里 text 只有前 N 个字符：按 id 取回完整正文（复制 / 悬停预览用）。
	bool clipboardDbGetText(const std::wstring& id, std::wstring& out);
	bool clipboardDbAllIds(std::set<std::wstring>& out);
	// 所有标签 → 条目数（只读 tags 列，不读正文；标签筛选面板用）
	bool clipboardDbTagCounts(std::map<std::wstring, int>& out);
	// 「收藏」分类：把收藏里的剪贴板条目 id 找出来（存在历史索引里）
	std::vector<std::wstring> getFavoriteClipboardIds();
	std::filesystem::path getClipboardDbPath();
	bool openClipboardDb(std::wstring* error);
	void closeClipboardDb();
	bool clipboardDbReady();
	bool clipboardDbLoadAll(std::vector<ClipboardItem>& out);
	bool clipboardDbLoadIntoCache();
	bool clipboardDbUpsert(const ClipboardItem& item);
	bool clipboardDbDelete(const std::wstring& id);
	// 批量删行（死行清理用，单事务）
	bool clipboardDbDeleteMany(const std::vector<std::wstring>& ids);
	bool clipboardDbApplyDiff(const std::vector<ClipboardItem>& items);
	bool clipboardDbReplaceAll(const std::vector<ClipboardItem>& items);
	bool clipboardDbHasMarker();
	void clipboardDbSetMarker();
	void clipboardDbMigrateFromLocalJson();
	void clipboardDbFinishWrite();
	void clipDbCloseAndRemove();
	bool clipboardDbTryImportFromJson(std::vector<ClipboardItem>& out);
	std::vector<std::wstring> getClipboardTags(const std::wstring& id);
	// 插件本地数据（local.json）：key 用点分路径，如 "rack.items"，值为 JSON 对象。
	std::wstring getLocalDataText(const std::wstring& key);
	bool setLocalDataText(const std::wstring& key, const std::wstring& json);
	void setClipboardTags(const std::wstring& id, const std::vector<std::wstring>& tags);
	void addClipboardText(const std::wstring& text, bool dedup = true,
		const std::wstring& sourceApp = L"");
	// 插件便签：按 id 改写文本（挪到最前）；id 不存在或不是文本返回 false
	bool setClipboardText(const std::wstring& id, const std::wstring& text);
	void addClipboardImage(int w, int h, const std::vector<BYTE>& bgra,
		const std::wstring& sourceApp = L"");
	// 同一次复制里按原始顺序排列的文字 / 多张图片，合成一条图文卡。
	// text 是 CF_UNICODETEXT 的纯文字全文（搜索与「只复制文字」用）。
	void addClipboardRich(const std::wstring& text,
		const std::vector<ClipboardPartInput>& parts,
		const std::wstring& sourceApp = L"");
	// 文件列表（资源管理器 / Word / PPT 等复制的文件）：只记路径，可以一次多个
	void addClipboardFiles(const std::vector<std::wstring>& files,
		const std::wstring& sourceApp = L"");
	// 置顶 / 取消置顶（仅剪贴板条目；列表按 pinned 优先排序）
	bool setClipboardPinned(const std::wstring& id, bool pinned);
	// 启动时收敛旧数据里同内容的重复条目（文本 / 图片 / 文件组）
	void dedupeClipboardItems();
	void removeClipboardItem(const std::wstring& id);
	// 历史文件被删除后调用：把引用了同一路径的剪贴板条目裁掉该路径（空了就删条目）。
	// 不联动的话，「复制历史截图 → 删除截图」会留下一条永远不可用的死行。
	void removeClipboardReferencesToPath(const std::wstring& filePath);
	// 复制历史里的剪切板条目：把该条挪到最前面（更新时间），不生成重复条目。返回是否真的挪动了
	bool touchClipboardItem(const std::wstring& id);
	void clearClipboardHistory();
	// —— 剪切板独立存储（local.fow）——
	// 打开后剪切板条目整体搬进 dataPath\local.fow（仅本机 + 当前账户可读），
	// local.json 里不再保留 clipboard 节；关掉则搬回 local.json。
	// 默认关闭；切换失败时原数据不变，error 里是日志原因。
	bool getClipboardEncrypt();
	bool setClipboardEncrypt(bool on, std::wstring* error = nullptr);
	std::filesystem::path getClipboardStorePath();
	// local.fow 存在但读不出来（换机 / 换账户 / 文件被改过）
	bool clipboardStoreUnreadable() const { return clipboardUnreadable_.load(); }
	// 本软件自己往剪切板写入内容后调用：记住当前序列号，监听端不再把这次写入记成新条目
	void markOwnClipboardWrite();
	// 同上，针对图片再记一份像素指纹：输入法 / 剪贴板工具等第三方程序随后重写剪贴板会让
	// 序列号变化，只靠序列号挡不住；监听端按指纹确认"这就是本软件刚放上去的那张图"，
	// 这类图只进落盘的历史记录，不在剪贴板历史里重复记一条。
	void markOwnClipboardImage(int w, int h, const BYTE* bgra);
	bool isOwnClipboardImage(int w, int h, const std::vector<BYTE>& bgra) const;
	// 剪切板历史变化通知：设置页停在「剪切板」页时据此即时刷新列表。
	// 删除 / 改标签 / 置顶 / 复制历史条目等任何写入都会触发。
	std::function<void()> clipboardChanged;
	// 系统剪贴板监听到新内容并写入历史后触发：浮层据此即时刷新。
	// 面板自己的复制 / 改标签 / 删除不走这里，避免无谓重建。
	winrt::event<winrt::delegate<>> clipboardContentAdded;
	std::vector<std::function<void()>> toolbarSizeListeners;
	void addToolbarSizeListener(std::function<void()> listener);
private:
	explicit Setting(bool headless = false);
	static void runDeferredMaintenanceStep();
	static void scheduleDeferredMaintenance(DWORD delayMs);
	// 剪切板索引写回（含上限裁剪）：新条目在前
	void writeClipboardItems(std::vector<ClipboardItem>& items);
	// 本机数据（剪贴板历史、截图历史、上次选区）统一保存在 dataPath\local.json。
	// config.json 保存用户设置，可能位于同步盘；local.json 仅属于本机。
	std::filesystem::path getLocalDataPath();
	JsonObject loadLocalData();
	bool saveLocalData(const JsonObject& data);
	std::wstring getLocalStateString(const wchar_t* key);
	void setLocalStateString(const wchar_t* key, const std::wstring& value);
	long long getLocalStateInt(const wchar_t* key, long long def);
	void setLocalStateInt(const wchar_t* key, long long value);
	void migrateLocalDataToFile();
	void normalizeConfigSections();
	void purgeNonUserConfig();
	bool writeClipboardItemsToFile(const std::vector<ClipboardItem>& items);
	// —— 剪切板独立存储：local.fow 与 local.json 两条落盘路径 ——
	bool writeClipboardToLocalJson(const std::vector<ClipboardItem>& items);
	bool writeClipboardToFow(const std::vector<ClipboardItem>& items, std::wstring& error);
	bool loadClipboardFromFow(std::vector<ClipboardItem>& out, std::wstring& error);
	// 把 local.json 里的 clipboard 节删掉（迁移的最后一步；失败可下次重试）
	bool stripClipboardFromLocalJson();
	// 开关的实现：toFow=true 搬进 local.fow，false 搬回 local.json
	bool moveClipboardStore(bool toFow, std::wstring& error);
	void invalidateClipboardCache();
	// .fow 读取缓存：历史页一次刷新会读 2–3 次，而 DPAPI 30 KB 约 3–4 ms。
	// 用「文件修改时间 + 大小」做键；本进程写盘后直接刷新。
	std::atomic<bool> clipboardUnreadable_{ false };
	// 本软件最近放进剪贴板的图片（尺寸 + RGB 像素指纹 + 时间戳），见 markOwnClipboardImage。
	// 可能从后台线程写入，监听端在 UI 线程读，所以用原子量分开存。
	std::atomic<unsigned> ownClipImageHash_{ 0 };
	std::atomic<int> ownClipImageW_{ 0 };
	std::atomic<int> ownClipImageH_{ 0 };
	std::atomic<unsigned long long> ownClipImageTick_{ 0 };
	bool clipboardCacheValid_{ false };
	unsigned long long clipboardCacheStamp_{ 0 };
	std::vector<ClipboardItem> clipboardCacheItems_;
	// 旧路径（local.json 的 clipboard 节）同样缓存，键为文件「修改时间 + 大小」。
	bool legacyClipboardCacheValid_{ false };
	unsigned long long legacyClipboardStamp_{ 0 };
	// 共享快照（见 clipboardSnapshot）：generation 每次数据变化 +1。
	std::shared_ptr<const std::vector<ClipboardItem>> clipboardSnapshot_;
	unsigned long long clipboardGeneration_{ 0 };
	unsigned long long clipboardSnapshotGeneration_{ ~0ull };
	// SQLite 剪贴板库（未加密模式）；加密模式仍走 local.fow，两者互斥
	void* clipboardDb_{ nullptr };
	bool clipboardDbLoaded_{ false };
	// 打开库时文件是否已经存在：只有「库文件整个不见了」才从备份救数据；
	// 用户主动清空后的空库不能被恢复逻辑重新灌回旧条目。
	bool clipboardDbExisted_{ false };
	bool localJsonClipboardStripped_{ false };
	long long lastClipboardPruneMs_{ 0 };
	// local.json 读取缓存（见 loadLocalData）：剪贴板历史很大时，一次刷新会重复取标签/分区，
	// 每次都整文件解析会让「呼出剪贴板」变成秒级。用「修改时间 + 大小」做键。
	bool localDataCacheValid_{ false };
	unsigned long long localDataCacheStamp_{ 0 };
	JsonObject localDataCache_;   // 注意：WinRT JsonObject 是引用语义，写盘成功后整份替换
	JsonObject loadHistoryStore();
	bool saveHistoryStore(const JsonObject& store);
	// 把 BGRA 缩到 ≤512 px 写进 ThumbCache\<id>.png（失败静默）
	void writeHistoryThumb(const std::wstring& id, int w, int h, const BYTE* bgra,
		bool premultipliedAlpha = false);
	// 历史页目录扫描缓存：鼠标移动/滚动会频繁取列表，不能每次都遍历目录
	std::vector<HistoryItem> historyUiCache_;
	std::vector<std::wstring> favoriteCache_;
	bool favoriteCacheLoaded_{ false };
	unsigned long long favoriteCacheStamp_{ 0 };
	// 首次访问收藏时从历史索引加载 favoriteCache_
	void ensureFavoriteCache();
	std::vector<std::wstring> pinnedCache_;
	bool pinnedCacheLoaded_{ false };
	unsigned long long pinnedCacheStamp_{ 0 };
	void ensurePinnedCache();
	unsigned long long historyUiCacheAt_{ 0 };
	bool historyUiCacheDirty_{ true };
	// —— 全局热键 ——
	// 全局热键是否已让给同机的完整版（Lite 版专用）：为 true 时不注册任何全局热键
	bool hotkeysYielded_{ false };
	// 重装全部全局热键：所有生效项都交给低级键盘钩子接管（钩子会抢占链头并重装），
	// 同时尽量保留 RegisterHotKey 作为钩子不可用时的备用通道
	void applyHotkeys();
	// 定时重试只补注册此前失败的热键，不注销已成功注册的热键；钩子绑定每次整体重建
	void retryFailedHotkeys();
	// 执行一条全局热键的动作（id 取自 Setting.cpp 的 kHotkeys）
	void runHotkeyAction(const std::wstring& id);
	// 注册失败时的低频重试（一旦 RegisterHotKey 成功就移出失败集合），由消息泵上的定时器驱动
	static void CALLBACK onHotkeyRetry(HWND, UINT, UINT_PTR id, DWORD);
	void startHotkeyRetry();
	void stopHotkeyRetry();
	// 「延时截图」使用 UI 线程的无窗口一次性定时器，不依赖设置窗口存活
	static void CALLBACK onCaptureDelay(HWND, UINT, UINT_PTR id, DWORD);
	void startCaptureDelay(bool simulated = false);
	void cancelCaptureDelay();
	JsonObject featuresObj();
	// 清掉已记录的快捷翻译 / 剪切板浮窗尺寸；返回是否确实清理了旧记录。
	bool forgetFloatSizeKeys();
	JsonObject getToolObj(const std::wstring& tool);
	std::filesystem::path initDataPath();
	std::filesystem::path initConfigPath();
	std::filesystem::path initCachePath();
	std::filesystem::path resolveCachePath();
	// 旧版把缩略图放 Roaming\ThumbCache、剪贴板图片放 Roaming\Clipboard；
	// 统一搬到 %LocalAppData%\SnowAir\Cache 下（Thumb / Clipboard），并改写 local.json
	// 以及晾衣架数据里的旧绝对路径。只做一次，迁移前备份 local.json。
	void migrateCacheDirs();
	void save();
	// config.json 的兜底：读失败不覆盖、解析失败留现场并回退到上一份可用配置
	void backupConfigFile();
	bool restoreFromBackup();
	void preserveBrokenConfig();
	// 启动时若发现 OneDrive 等生成的冲突副本（config-电脑名.json / config (1).json）比主配置新，
	// 采用较新版本（原 config.json 已由 backupConfigFile 保存为 .bak），避免设置回退。
	void adoptNewerConflictCopy();
	bool featBool(const wchar_t* key, bool def);
	void setFeatBool(const wchar_t* key, bool v);
	int featInt(const wchar_t* key, int def);
	void setFeatInt(const wchar_t* key, int v);
	std::wstring featStr(const wchar_t* key, const wchar_t* def);
	void setFeatStr(const wchar_t* key, const std::wstring& v);
	JsonArray featArray(const wchar_t* key);
	void setFeatArray(const wchar_t* key, const JsonArray& arr);
private:
	const std::filesystem::path dataPath;
	const std::filesystem::path configPath;
	std::filesystem::path cachePath;
	JsonObject configObj;
	// 上次成功写入的配置文本；内容未变化时跳过写入
	std::wstring lastSavedConfig;
	// 写入失败仅提示一次，避免重复弹窗
	bool configSaveWarned{ false };
	// config.json 这一次没读出来：本次会话只读不写，别拿默认值把用户的文件覆盖掉
	bool configReadOnly{ false };
	// MCP stdio 子进程的最小初始化：只读取配置，不提示、不备份、不写盘
	bool headlessInit_{ false };
	UINT_PTR hotkeyRetryTimer{ 0 };
	// 尚未被 RegisterHotKey 接管的全局热键（msgId）。非空才需要定时重试注册；
	// 钩子绑定本身始终包含全部生效的全局热键，与这个集合无关。
	std::set<UINT> hotkeyFallbackIds_;
	// 构建并安装当前生效的全部全局热键绑定；retryOnly=true 时只对上次注册失败的项
	// 补一次 RegisterHotKey（已成功注册的保持不动），钩子绑定始终整体重建。
	void reinstallHotkeys(bool retryOnly);
	// 见 getLastCaptureTick()：只存在进程内，截图完成时刷新，不落盘。
	unsigned long long lastCaptureTick_{ 0 };
	UINT_PTR captureDelayTimer{ 0 };
	// 本次延时截图是否由功能演示热键触发：定时到期后仍按模拟会话启动。
	bool captureDelaySimulated_{ false };
	// 全屏窗口检测把全局热键临时摘掉了（退出全屏后自动恢复）
	bool hotkeysSuppressed_{ false };
	// 在「全屏停用热键」生效期间，用「开关热键」临时打开热键（退出全屏后清掉）
	bool hotkeysFullscreenOverride_{ false };
	// 用户用「热键开关」临时停用了其他全局热键（只保留这个开关热键）
	bool hotkeysMuted_{ false };
};
