#pragma once
#include <include/Ling.h>
#include <fstream>
#include <array>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

// 一个被识别出来的二维码/条码：文本 + 格式名 + 在输入图里的包围盒（物理像素，相对输入图左上角）
struct CodeHit
{
	std::wstring text;
	RECT rect{};
};

// 图像输出相关的工具函数。data 一律要求 BGRA、top-down、行紧凑（步长 = w*4），
// 这也是 WinPin::getImagePixels 交出来的格式。
class Util
{
public:
	// 打开剪贴板；被其他进程（Win11 剪贴板历史 / 云同步、输入法、资源管理器等）短暂占用时
	// 有限次重试。默认 15 次 × 10ms（约 150ms），失败返回 false。
	static bool openClipboardWithRetry(HWND owner = nullptr, int attempts = 15, DWORD delayMs = 10);
	// 小图写 PNG 与 24bpp CF_DIB；PNG 始终是直通 alpha，透明图跳过 DIBV5 以避免 Win+V 变黑；
	// 大图（>=8MP，含 4K）若不透明只写一份 32bpp CF_DIB，避免大图三份拷贝拖慢复制；
	// 带透明/半透明像素的大图仍走完整格式，否则忽略 alpha 的接收端会把圆角/投影显示成黑块。
	// 24bpp CF_DIB 没有 alpha，会先按白底铺平；premultipliedAlpha 指明 data 是 D2D 预乘 BGRA
	// （截图导出/贴图合成）还是直通 BGRA（文件解码/剪贴板历史）。预乘输入编码 PNG 前会先
	// 还原为直通 alpha，否则查看器再次乘 alpha 会把圆角/投影的半透明边压成一圈暗描边。
	// append=true 时不清空现有剪贴板，只把图片格式追加进去 —— 用于「保存并复制文件」档：
	// 文件（CF_HDROP）已经在剪贴板里，再把位图补上，聊天窗口就能直接粘图而不是只认文件。
	static bool saveToClipboard(const int w, const int h, BYTE* data, bool append = false,
		bool premultipliedAlpha = false);
	// 按原始顺序保存「文字 / 多张图片」的富文本（HTML 按 parts 顺序写出），
	// 同时保留 CF_UNICODETEXT 与第一张图的位图格式。
	struct ClipboardRichPart
	{
		bool image{ false };
		std::wstring text;
		std::wstring imagePath;
	};
	static bool saveRichToClipboard(const std::wstring& plainText,
		const std::vector<ClipboardRichPart>& parts,
		const int w, const int h, BYTE* data);
	// qualityPercent：1..100 覆盖该格式的默认编码质量（JPEG / WebP 生效；PNG 的 1~99 色深量化
	// 只有图片编辑的合并导出会传）；0 = 默认质量，截图保存与剪贴板都固定走 0。
	// 1080×1080 以上的 PNG 自动走 fpng，小图仍用 WIC。
	// premultipliedAlpha：data 是 D2D 预乘 BGRA（如截图圆角/投影）。PNG/WebP 编码前还原直通
	// alpha；JPEG/BMP 不支持透明度，按白底铺平，避免半透明边写成暗线或黑块。
	static bool saveToFile(const std::wstring& path, const int w, const int h, BYTE* data,
		int qualityPercent = 0, bool premultipliedAlpha = false);
	// 写单张 32 位图标（.ico，内部放一张 PNG 压缩图像）。系统 WIC 不能编码 .ico，
	// 容器自己拼；边长超过 256 时先按比例缩到 256 以内（图标格式上限）。
	static bool saveIcoFile(const std::wstring& path, const int w, const int h, BYTE* data);
	// 大图判定统一按像素总量（不是文件大小）：>= 8MP（4K）走大图剪贴板快路径，
	// 只放一份 32bpp CF_DIB。文件大小要看内容，无法在编码前知道，所以不能用它当分界。
	static bool isLargeImage(const int w, const int h);
	// 弹系统另存为对话框，返回空串表示用户取消。defaultName 非空时作为默认文件名（不含扩展名），
	// defaultDir 非空时作为对话框的初始目录（每次都强制从这里开始，不留用"上次保存过的目录"）
	static std::wstring getSaveFilePath(HWND hwnd, const std::wstring& ext = L"png",
		const std::wstring& defaultName = L"", const std::wstring& defaultDir = L"");
	// 图片另存为：和 getSaveFilePath 同一个系统对话框，但「保存类型」下拉里列出全部
	// 受支持的图片格式（PNG / JPEG / WebP / BMP，与设置里的「截图保存格式」一致），
	// 初始选中 ext 对应的那一项（即用户设置的保存格式）。
	// 换类型后写回的文件名扩展名跟着所选类型走，保证编码格式与后缀一致。
	static std::wstring getImageSaveFilePath(HWND hwnd, const std::wstring& ext = L"png",
		const std::wstring& defaultName = L"", const std::wstring& defaultDir = L"");
	// 保存对话框的初始目录：首次用桌面，之后用这一类文件上次选过的目录（截图与录屏分开记）
	static std::wstring lastSaveDir(bool video);
	// 记住本次选定的目录，供下一次保存对话框使用
	static void rememberSaveDir(bool video, const std::wstring& filePath);
	// 以当前时间生成默认文件名，精确到毫秒，避免连续保存时重名
	static std::wstring createFileName(const std::wstring& ext);
	// GDI 抓屏。返回 BGRA、top-down、行紧凑（步长 = w*4），与本类其他函数的入参格式一致
	static std::vector<BYTE> captureScreen(const int x, const int y, const int w, const int h);
	// BGRA（自上而下、行紧凑）双线性缩放到目标尺寸；OCR 前放大/加边用
	static std::vector<BYTE> scaleBGRA(const BYTE* src, int sw, int sh, int dw, int dh);
	// 把文件路径以 CF_HDROP 写进剪切板，粘贴到资源管理器/聊天窗口就是一个文件
	static void addFileToClipboard(const std::wstring& filePath);
	// 同上，但带「剪切」语义（Preferred DropEffect = MOVE）：粘到资源管理器是移动文件
	static void addFileToClipboardCut(const std::wstring& filePath);
	// 多文件版本（剪切板历史里的「N 个文件」条目复制回剪切板）。
	// 只写入实际存在的路径；返回是否成功写入 CF_HDROP。
	static bool addFilesToClipboard(const std::vector<std::wstring>& paths, bool cut = false);
	// 剪切板里能当图片用的内容 → 文件路径列表：
	//   · 资源管理器里复制的图片文件 → 原路径（和拖放完全一样）；
	//   · 位图（PNG / CF_DIBV5 / CF_DIB / CF_BITMAP）→ 落到 %TEMP%\SnowAir 下的 PNG。
	// 图片编辑器的 Ctrl+V 用它，拿到路径后走和拖放同一条路。剪贴板里没有图片时返回 false。
	static bool clipboardImagePaths(std::vector<std::wstring>& paths);
	// WIC 从文件解码成 BGRA、top-down、行紧凑（步长 = w*4）；失败返回 {0,0,空}
	static std::tuple<int, int, std::vector<BYTE>> loadImagePixels(const std::wstring& path);
	// 只读图片头拿像素尺寸（不解码像素；失败返回 {0,0}）—— 停悬大图预览按宽高比定窗口用
	static std::pair<int, int> imageSize(const std::wstring& path);
	// 是否为动图文件（GIF / 动画 WebP / APNG）。只读文件头，不加载像素。
	static bool isAnimatedImage(const std::wstring& path);
	// 扩展名判断是不是图片文件（png / jpg / jpeg / bmp / gif / webp，含动图）：
	// 只看后缀，不访问文件系统。剪贴板分类与显示共用这一份口径。
	static bool isImagePath(const std::wstring& path);
	// 字节数 → "12.3 MB"（<1 KB 给 "512 B"）。文件大小为 0 时给 "0 B"。
	static std::wstring formatFileSize(uintmax_t bytes);
	// 时长（秒）→ "mm:ss"，超过 1 小时 "h:mm:ss"
	static std::wstring formatDuration(int seconds);
	// 视频元信息：宽 / 高（像素）与时长（秒）。走 Windows 属性系统，和资源管理器「详细信息」
	// 同源；读不到的字段留 0。结果按路径缓存，同一个文件不会问第二次。
	struct MediaInfo { int width{ 0 }; int height{ 0 }; int durationSec{ 0 }; };
	static MediaInfo mediaInfo(const std::wstring& path);
	// 文件夹的直接子项数量（不递归）：数到 cap 就停并返回 cap，避免大目录拖慢贴屏。
	static int folderItemCount(const std::wstring& path, int cap = 1000);
	// 解析 .lnk 的实际目标；非快捷方式或无法解析时原样返回路径。
	// 文件列表据此按目标类型显示：指向文件夹的快捷方式用文件夹图标，指向图片的用图片缩略图。
	static std::wstring resolveFileTarget(const std::wstring& path);
	// Shell 命名空间路径（如 "::{20D04FE0-…}" 的「此电脑」）：不是可写入 CF_HDROP 的文件。
	static bool isShellNamespacePath(const std::wstring& path);
	// 能否作为普通文件项记入剪贴板历史：磁盘上实际存在，且不是 Shell 命名空间项。
	static bool isSupportedClipboardFile(const std::wstring& path);
	// 系统「文件类型图标」：按「文件夹 / 扩展名」向 Shell 取一次图标，转成 PNG 缓存到数据目录，
	// 返回缓存文件路径（失败返回空）。同一类型只取一次，不逐个文件问 Shell。
	static std::wstring typeIconPng(const std::wstring& path, bool isDir);
	// 剪切板文本是不是一段 SVG 代码（<svg …>…</svg>）
	static bool isSvgText(const std::wstring& text);
	// 文字型剪贴板内容的细分：纯文字 / 色值 / 链接。
	// 剪切板浮层的「色值 / 链接」分类、历史页的类型标签、clipboard.db 的 textKind 列
	// 共用这一套判定；数值与库里的 textKind 一致（0/1/2），别再各写一份。
	enum class TextKind { Plain = 0, Color = 1, Link = 2 };
	static TextKind clipboardTextKind(const std::wstring& text);
	// 用 Direct2D 的 SVG 能力把代码渲染成 BGRA、top-down、行紧凑（步长 = w*4）；
	// 最长边不超过 maxDim。系统不支持 D2D SVG（Win10 1703 以前）或代码有误时返回 false
	static bool renderSvgText(const std::wstring& svg, int maxDim, int& w, int& h, std::vector<BYTE>& pixels);
	// 剪切板 SVG 代码 → PNG 预览缓存（放在剪贴板目录，文件名按记录 id）。
	// 历史页和插件共用这一份结果；渲染失败返回空串。
	static std::wstring svgPreviewPath(const std::wstring& id, const std::wstring& text);
	// —— History 操作 —— 根据条目 id 找到 Setting 的历史条目，然后执行对应动作
	static bool copyHistoryFileToClipboard(const std::wstring& historyId);
	static bool pinHistoryFile(const std::wstring& historyId);
	// 只认二维码 + 常见零售/书本条码（EAN-13/8、UPC-A/E、Code128、Code39、ITF），
	// 每个码单独返回文本与包围盒。thorough=true 时开 tryHarder / tryRotate（手动入口用），
	// false 时只要"屏幕上看得很清楚"的那一遍（框选定格后的自动预扫用，快一个量级）。
	// qrOnly=true 只扫二维码 —— 一维码是**逐行**扫的，混在同一次里会拖慢最常见的那种情况；
	// 自动预扫先用它跑一遍，没找到码再补一次带一维码的。
	// 输入超过 1080p 会先缩一次再解，坐标按比例换算回原图。
	static std::vector<CodeHit> readCodes(const int w, const int h, const BYTE* data, bool thorough,
		bool qrOnly = false);

	// —— 光标 ——
	// 当前光标图形的"实体"中心相对热点的偏移，单位物理像素。
	// 热点落在图形的一个像素上（标准箭头在左上角尖角），把圆形色块直接画在热点上会偏离鼠标本体，
	// 故按当前光标位图的非透明包围盒中心换算；取不到位图时返回 0（退回热点）。
	// 结果按光标句柄缓存，可高频调用。
	static void cursorBodyOffset(float& dx, float& dy);

	// 取当前 exe 自身的版本号（X.Y.Z）。从【已加载进内存的模块资源】里读，
	// 不走磁盘文件路径 —— 否则运行期间磁盘上的 exe 一旦被替换/改名/删除
	// （自升级拷贝、重新构建等），同一进程里先后两次调用就会拿到不同的值，
	// 表现为设置页左下角版本号对、而「关于」页（每次打开都重新读）对不上。
	static std::array<int, 3> getAppVersion();
	// GitHub Releases Atom feed 里提取最新 tag（如 v0.1.12-lite）。
	// Atom 不受未认证 API 的 60 次/小时限流影响。
	static std::wstring parseGithubReleaseTag(const std::wstring& atom);

	// —— 管理员 / 提权判定 ——
	// 当前登录账户是否为内置 Administrator（域内 SID 的 RID == 500）。该账户默认不受 UAC 过滤，
	// 进程天然就是管理员：自启直接写 Run 键即可，既不需要 runas 提权、也不需要计划任务。
	static bool isBuiltinAdminAccount();
	// 当前进程是否已处于管理员提权状态。
	static bool isElevated();
	// 用 runas 拉起一个提权的新实例（params 为附加命令行，不含 exe 路径）。用户取消 UAC 时返回 false。
	static bool spawnElevated(const std::wstring& params);

	// —— 截图输出路径 ——
	// 默认输出根目录：图片\SnowAir；取不到「图片」文件夹时退回空路径（不建目录）
	static std::filesystem::path defaultOutputDir();
	// 手动保存（工具栏「保存」）对话框的起始目录：桌面；取不到时退回空路径（对话框用系统默认位置）
	static std::filesystem::path desktopDir();
	// 截屏输出根目录：用户在「文件输出」自定义了截图目录就用它，否则用 defaultOutputDir()；不存在就建
	static std::filesystem::path outputDir();
	// 文件名模板 → 绝对路径。
	//   {{YYYY}}/{{MM}}/{{DD}}/{{HH}}/{{mm}}/{{ss}} 按当前时间展开，{{FOCUS_WINDOW_APP_NAME}} 换成传入的应用名；
	//   模板里出现的 / 或 \ 会被当成子目录（逐级建目录），非法字符替换成 '_'；
	//   format 为空时用 fallbackFormat；文件名没带扩展名时补上 ext。
	static std::wstring buildSavePath(const std::wstring& format, const std::wstring& fallbackFormat,
		const std::wstring& ext = L"png", const std::wstring& focusAppName = L"");
	// 文件名模板 → 展开后的示例名（只做占位符展开，**不建目录、不落盘**）。
	// 供「文件输出」格式输入框的悬停预览用。
	static std::wstring previewFileName(const std::wstring& format, const std::wstring& fallbackFormat,
		const std::wstring& focusAppName = L"");
	// 「保存格式」设置（如 "JPEG (*.jpg)"）→ 扩展名；认不出来一律 png
	static std::wstring extensionFromSaveFormat(const std::wstring& fmt);
	// 录制收尾：把临时目录里的成片移到「录屏文件路径」（未设置时退回图片\SnowAir），
	// 按「视频录制文件名格式」命名、重名自动加序号。返回最终路径（空 = 失败，源文件原样保留）
	static std::wstring commitRecordedFile(const std::wstring& tempPath);
	// 当前前台窗口所属进程名（不含扩展名），本进程自己（截图覆盖窗等）返回空。
	// 供文件名模板里的 {{FOCUS_WINDOW_APP_NAME}} 用，需在覆盖窗出现前调用。
	static std::wstring foregroundAppName();
	// 一个窗口的「身份」：剪贴板黑名单要按这三项一起判断才不会被改标题绕过去。
	struct WindowIdentity {
		std::wstring title;        // 窗口标题（软件可能随当前对话/模式实时改写）
		std::wstring process;      // 任务管理器里的进程名（不含 .exe），本进程自己为空
		std::wstring description;  // exe 版本信息里的文件说明/产品名（开始菜单显示名通常就是它）
		std::wstring imagePath;    // 源进程 exe 完整路径（取来源图标用，取不到为空）
	};
	// 取窗口（自动提升到根窗口）的身份；取不到的部分留空，不抛异常。
	static WindowIdentity windowIdentity(HWND hwnd);
	// 带超时的窗口标题读取。跨进程 GetWindowTextW 会同步发 WM_GETTEXT 给目标窗口的
	// UI 线程（开机首次启动的微信/输入法等可能暂时不处理消息），调用方若在 UI 线程
	// 就会被一起卡成“未响应”。这里用 SendMessageTimeoutW + SMTO_ABORTIFHUNG：
	// 超时只返回空标题，不影响按进程名识别来源。
	static std::wstring windowTitle(HWND hwnd, UINT timeoutMs = 50);
	// 指定窗口所属进程名（不含扩展名，即任务管理器里显示的名字）；本进程或取不到时返回空
	static std::wstring windowProcessName(HWND hwnd);
	// 删除文件到系统回收站（失败才退回永久删除），避免用户误删
	static bool moveToRecycleBin(const std::wstring& path);
	// 自动落盘（取消/退出截图用）：用「自动保存文件名格式」+「保存格式」写到截图目录
	static std::wstring saveAutoCapture(const std::vector<BYTE>& bgra, const int w, const int h,
		const std::wstring& focusAppName = L"", bool premultipliedAlpha = false);
	// 正常完成截图落盘：用「手动保存文件名格式」+「保存格式」写到截图目录
	static std::wstring saveCompletedCapture(const std::vector<BYTE>& bgra, const int w, const int h,
		const std::wstring& focusAppName = L"", bool premultipliedAlpha = false);
	// 「截取焦点窗口」（全局热键）落盘：文件名固定为「焦点窗口_<时间>」（格式不可设置，
	// 由「保存窗口名」开关决定是否使用），扩展名取「保存格式」写到截图目录
	static std::wstring saveFocusedWindowCapture(const std::vector<BYTE>& bgra, const int w, const int h,
		bool premultipliedAlpha = false);
	// 用户主动退出截图时按「截图自动保存」开关决定是否落盘（不弹对话框、不进剪贴板）
	static std::wstring quietSaveCapture(const std::vector<BYTE>& bgra, const int w, const int h,
		const std::wstring& focusAppName = L"", bool premultipliedAlpha = false);

	// —— 文字 / 底色可读性 ——
	// OCR 结果要按原文颜色重绘，就必须同时回答两个问题：底色是什么、字色在它上面看不看得清。
	// 颜色都按 Ling 的打包约定 0xRRGGBBAA（低 8 位是 alpha）。
	// 相对亮度（WCAG / sRGB 线性化），0（黑）~1（白）
	static float relativeLuminance(uint32_t rgba);
	// 两个颜色的对比度，1（相同）~21（黑白）
	static float contrastRatio(uint32_t a, uint32_t b);
	// 让 fg 在 bg 上一定读得清：
	//   · 彩色文字保留原色，对比度不足时沿同一色相朝底色反方向提亮/压暗；
	//   · 中性文字本来就够清楚就保留原色，否则按底色明暗吸附到近黑/近白。
	// 关键点：黑白方向由**底色**决定，不能按文字自身亮度判断 —— 深色主题里的中灰字
	// 若按"亮度 < 210 就当深色字"，会被画成近黑，落在深色底上完全看不见。
	static uint32_t readableTextColor(uint32_t bg, uint32_t fg, float minRatio = 3.0f);
};
