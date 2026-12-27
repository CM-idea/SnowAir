#pragma once
#include <cstdint>
// 轻雪图标字码（字体族名 font_family）。
// 字库是全集：这里列出全部码点，当前 UI 只用到一部分，其余留给后续功能。
namespace Icon
{
	inline constexpr const wchar_t* Family = L"font_family";
	// 24×24 设计网格：字形高度约等于 font-size
	inline constexpr float Size{ 22.f };
	inline constexpr float SizeSm{ 20.f }; // 信息栏图标（槽 24）
	inline constexpr float DropSize{ 16.f }; // 下拉箭头（略小于 SizeSm）

	// ColorNormal / ColorDisabled 会被 ToolbarTheme::refresh() 按主题重写（工具栏图标随深浅色反转），
	// 故为运行时变量而非 constexpr；其余语义色（选中/取消/完成）保持常量。
	inline uint32_t ColorNormal{ 0x515151FFu }; // 默认图标
	inline uint32_t ColorDisabled{ 0x51515166u }; // 不可用（半透明，光标仍用普通箭头）
	inline constexpr uint32_t ColorActive{ 0x34C759FFu }; // 选中
	inline constexpr uint32_t ColorCancel{ 0xFF383CFFu }; // 取消
	inline constexpr uint32_t ColorDone{ 0x34C759FFu };   // 完成

	// —— 当前工具栏 / 属性栏会用到的 ——
	inline constexpr const wchar_t* DragHandle = L"\ue640"; // 拖拽（工具栏左侧手柄）
	inline constexpr const wchar_t* Lock = L"\ue641";           // 锁定
	inline constexpr const wchar_t* Unlock = L"\ue643";         // 解锁
	inline constexpr const wchar_t* UnlockAlt = L"\ue642";      // 解锁2
	inline constexpr const wchar_t* Top = L"\ue695";            // 置顶（图层移到最上层）
	inline constexpr const wchar_t* PinTop = L"\ue69c";         // 顶部（新字库 e69c：卡片标签行置顶按钮）
	inline constexpr const wchar_t* Artboard = L"\ue696";       // 画板
	inline constexpr const wchar_t* Layer = L"\ue697";          // 图层
	inline constexpr const wchar_t* Play = L"\ue646";           // 开始 / 播放
	inline constexpr const wchar_t* Pause = L"\ue645";          // 暂停
	inline constexpr const wchar_t* ScrollStart = L"\ue678";    // 开始滚动（长截图）
	inline constexpr const wchar_t* ScrollPause = L"\ue679";    // 暂停滚动（长截图）
	inline constexpr const wchar_t* Offset = L"\ue6a8";        // 偏移（长截图：上下移动截图选框补截顶部/底部）
	inline constexpr const wchar_t* Audio = L"\ue644";          // 音频（系统声）
	inline constexpr const wchar_t* Rect = L"\ue632";           // 矩形
	inline constexpr const wchar_t* Ellipse = L"\ue605";        // 椭圆
	inline constexpr const wchar_t* Arrow = L"\ue637";          // 箭头
	inline constexpr const wchar_t* ArrowBig = L"\ue63d";       // 大箭头
	inline constexpr const wchar_t* Number = L"\ue618";         // 数字序号
	inline constexpr const wchar_t* NumberLetter = L"\ue607";   // 字母序号
	inline constexpr const wchar_t* NumberEmoji = L"\ue638";    // 表情序号
	inline constexpr const wchar_t* Line = L"\ue60d";           // 线段
	inline constexpr const wchar_t* Text = L"\ue622";           // 文字
	inline constexpr const wchar_t* Mosaic = L"\ue628";         // 马赛克
	inline constexpr const wchar_t* Eraser = L"\ue606";         // 橡皮擦
	inline constexpr const wchar_t* Undo = L"\ue63f";           // 撤销
	// 重做无工具栏按钮；History::redo + Ctrl+Y 仍可用。字库若日后补「重做」可再挂上。
	inline constexpr const wchar_t* Reset = L"\ue6a2";          // 重置（恢复默认图标按钮）
	inline constexpr const wchar_t* Redo = Reset;               // 重置（原 e60a 已从新字库移除）
	inline constexpr const wchar_t* Refresh = Reset;            // 刷新（无单独字形，沿用重置）
	inline constexpr const wchar_t* LongShot = L"\ue608";       // 长截图
	inline constexpr const wchar_t* Video = L"\ue630";          // 录屏
	inline constexpr const wchar_t* Ocr = L"\ue61d";            // 识别文字
	inline constexpr const wchar_t* Qrcode = L"\ue604";         // 扫码
	inline constexpr const wchar_t* Save = L"\ue635";           // 保存
	inline constexpr const wchar_t* Cancel = L"\ue624";         // 取消
	inline constexpr const wchar_t* Done = L"\ue616";           // 完成
	inline constexpr const wchar_t* Copy = L"\ue647";           // 复制
	inline constexpr const wchar_t* CopyOk = L"\ue648";         // 复制成功
	inline constexpr const wchar_t* Success = L"\ue693";        // 成功
	inline constexpr const wchar_t* SuccessTip = L"\ue694";     // 成功提醒
	inline constexpr const wchar_t* Pin = L"\ue612";            // 贴图
	inline constexpr const wchar_t* Fill = L"\ue629";           // 填充
	inline constexpr const wchar_t* Bold = L"\ue62e";           // 加粗
	inline constexpr const wchar_t* Italic = L"\ue625";         // 斜体
	inline constexpr const wchar_t* Underline = L"\ue69f";      // 下划线（新字库）
	inline constexpr const wchar_t* Stroke = L"\ue687";         // 文字描边（新字库）
	inline constexpr const wchar_t* Pierce = L"\ue634";         // 穿透模式：沿用「显示光标」的光标图标
	inline constexpr const wchar_t* Opacity = L"\ue66b";        // 透明度
	inline constexpr const wchar_t* MicOn = L"\ue63b";          // 打开麦克风
	inline constexpr const wchar_t* MicOff = L"\ue62a";         // 关闭麦克风

	// —— 字库其余（后续功能） ——
	inline constexpr const wchar_t* Drag = L"\ue610";           // 拖动（旧字形，手柄用 DragHandle）
	inline constexpr const wchar_t* Hand = L"\ue614";           // 抓手
	inline constexpr const wchar_t* Shadow = L"\ue61b";         // 阴影
	inline constexpr const wchar_t* Html = L"\ue639";           // HTML
	inline constexpr const wchar_t* Gif = L"\ue6a3";            // 录制动图：GIF
	inline constexpr const wchar_t* Png = L"\ue6a5";            // 录制动图：APNG（用 PNG 字形）
	inline constexpr const wchar_t* Webp = L"\ue6a6";           // 录制动图：WebP
	// 录制动图按钮的图标跟随「动图格式」选项：0 GIF / 1 WebP / 2 APNG（PNG）。
	inline constexpr const wchar_t* GifFormat(int format)
	{
		return format == 1 ? Webp : (format == 2 ? Png : Gif);
	}
	inline constexpr const wchar_t* Patina = L"\ue63c";         // 包浆
	inline constexpr const wchar_t* RoundCorner = L"\ue61e";    // 圆角
	inline constexpr const wchar_t* ArrowBoth = L"\ue61f";      // 双向箭头
	inline constexpr const wchar_t* Right = L"\ue620";          // 右
	inline constexpr const wchar_t* AnnotBoth = L"\ue621";      // 双向标注
	inline constexpr const wchar_t* TranslateGoogle = L"\ue623";// 谷歌翻译
	inline constexpr const wchar_t* Angle = L"\ue683";          // 角度（新字库 e683）
	inline constexpr const wchar_t* Blur = L"\ue627";           // 模糊（模糊1）
	inline constexpr const wchar_t* Blur2 = L"\ue633";          // 模糊2（与 Blur 叠加成复合图标）
	inline constexpr const wchar_t* PatinaWatermark = L"\ue62b";// 包浆水印
	inline constexpr const wchar_t* Markdown = L"\ue62c";       // MD文件
	inline constexpr const wchar_t* TranslateMs = L"\ue62d";    // 微软翻译
	inline constexpr const wchar_t* Translate = L"\ue631";      // 翻译
	inline constexpr const wchar_t* SoftPen = L"\ue64f";        // 软笔（字库码位 0xE64F）
	inline constexpr const wchar_t* Cursor = L"\ue634";         // 光标
	inline constexpr const wchar_t* Click = L"\ue6a9";          // 点击（单击确认颜色提示图标）
	inline constexpr const wchar_t* Logo = L"\ue636";           // LOGO
	inline constexpr const wchar_t* CornerMidBR = L"\ue60b";    // 中下右
	inline constexpr const wchar_t* Dash = L"\ue60c";           // 虚线
	inline constexpr const wchar_t* Watermark = L"\ue60e";      // 水印
	inline constexpr const wchar_t* CornerBR = L"\ue60f";       // 下右
	inline constexpr const wchar_t* UnlockAspect = L"\ue611";   // 长宽比锁定（选中变色）
	inline constexpr const wchar_t* GreenScreen = L"\ue613";    // 绿镜
	inline constexpr const wchar_t* DashRect = L"\ue615";       // 虚线框
	inline constexpr const wchar_t* Eyedropper = L"\ue617";     // 吸管
	inline constexpr const wchar_t* FadePen = L"\ue619";        // 渐隐画笔
	inline constexpr const wchar_t* Pen = L"\ue61a";            // 画笔
	inline constexpr const wchar_t* Highlight = L"\ue603";      // 高亮
	inline constexpr const wchar_t* Invert = L"\ue6a1";         // 反色
	inline constexpr const wchar_t* Folder = L"\ue61c";         // 文件夹
	inline constexpr const wchar_t* Open = L"\ue634";           // 打开（光标 1）
	inline constexpr const wchar_t* RoundCap = L"\ue609";       // 圆头
	inline constexpr const wchar_t* DotEnd = L"\ue69e";         // 圆点箭头（圆头箭头）
	inline constexpr const wchar_t* MarkCross = L"\ue624";      // 叉（取消字形）
	inline constexpr const wchar_t* MarkCheck = L"\ue616";      // 勾（完成字形）

	// —— 设置页 / 下拉 / 折叠（新字库 e649-e651）——
	inline constexpr const wchar_t* Plugin = L"\ue649";         // 插件集成
	inline constexpr const wchar_t* Dropdown = L"\ue64a";       // 下拉
	inline constexpr const wchar_t* Appearance = L"\ue64b";     // 外观设置
	inline constexpr const wchar_t* Function = L"\ue64c";       // 功能设置
	inline constexpr const wchar_t* Hotkey = L"\ue64d";         // 热键设置
	inline constexpr const wchar_t* Quick = L"\ue64e";          // 快捷翻译
	inline constexpr const wchar_t* Collapse = L"\ue650";       // 折叠
	inline constexpr const wchar_t* Expand = L"\ue651";         // 展开
	inline constexpr const wchar_t* SystemKeys = L"\ue66f";     // 系统快捷键（设置页「系统按键」）

	// —— 加载动画（热键设置「转圈圈」，8 帧顺时针，加载1→加载8）——
	inline constexpr const wchar_t* Loading1 = L"\ue663";       // 加载1
	inline constexpr const wchar_t* Loading2 = L"\ue662";       // 加载2
	inline constexpr const wchar_t* Loading3 = L"\ue661";       // 加载3
	inline constexpr const wchar_t* Loading4 = L"\ue660";       // 加载4
	inline constexpr const wchar_t* Loading5 = L"\ue65f";       // 加载5
	inline constexpr const wchar_t* Loading6 = L"\ue65e";       // 加载6
	inline constexpr const wchar_t* Loading7 = L"\ue65d";       // 加载7
	inline constexpr const wchar_t* Loading8 = L"\ue65c";       // 加载8

	// —— 快速翻译顶栏（新字库 e664）——
	inline constexpr const wchar_t* Swap = L"\ue664";           // 切换（源/目标语言互换）

	// —— 设置页 / 快速功能（新字库 e652-e65b）——
	inline constexpr const wchar_t* Add = L"\ue652";            // 加号
	inline constexpr const wchar_t* Frame = L"\ue653";          // 翻译2
	inline constexpr const wchar_t* Send = L"\ue654";           // 发送
	inline constexpr const wchar_t* Send2 = L"\ue655";          // 发送2
	inline constexpr const wchar_t* Fast = L"\ue656";           // 快速
	inline constexpr const wchar_t* Problem = L"\ue657";        // 问题
	inline constexpr const wchar_t* Youdao = L"\ue658";         // 有道
	inline constexpr const wchar_t* Baidu = L"\ue659";          // 百度
	inline constexpr const wchar_t* Download = L"\ue65a";       // 下载
	inline constexpr const wchar_t* Remove = L"\ue65b";         // 删除

	// —— 白板 / 背景 / 新功能（字库 5228143，e664-e677）——
	inline constexpr const wchar_t* Board = L"\ue671";              // 白板
	inline constexpr const wchar_t* Forbid = L"\ue672";             // 禁止
	inline constexpr const wchar_t* NoColor = L"\ue673";            // 无色（取消背景）
	inline constexpr const wchar_t* AdjustBackground = L"\ue674";   // 调整背景
	inline constexpr const wchar_t* ImageBackground = L"\ue675";    // 图片背景
	inline constexpr const wchar_t* FunArrow = L"\ue676";           // 趣味箭头
	inline constexpr const wchar_t* Compare = L"\ue677";            // 对比
	inline constexpr const wchar_t* Audio2 = L"\ue670";             // 音频2
	inline constexpr const wchar_t* Mirror = L"\ue66c";             // 镜像模式
	inline constexpr const wchar_t* Filter = L"\ue66d";             // 筛选
	inline constexpr const wchar_t* Crop = L"\ue66e";               // 裁剪
	inline constexpr const wchar_t* RotateNW = L"\ue667";           // 左上旋转
	inline constexpr const wchar_t* RotateNE = L"\ue668";           // 右上旋转
	inline constexpr const wchar_t* RotateSE = L"\ue669";           // 右下旋转
	inline constexpr const wchar_t* RotateSW = L"\ue66a";           // 左下旋转
	inline constexpr const wchar_t* UserActive = L"\ue665";         // 用户已激活
	inline constexpr const wchar_t* User = L"\ue666";               // 用户

	// —— 新字库 5228143 增补（e67a、e680-e685）——
	inline constexpr const wchar_t* Github = L"\ue67b";             // GitHub
	inline constexpr const wchar_t* Polygon = L"\ue680";            // 多边形
	inline constexpr const wchar_t* Star = L"\ue681";               // 星形（轮廓）
	inline constexpr const wchar_t* Favorite = L"\ue69b";           // 收藏（实心星）
	inline constexpr const wchar_t* Bubble = L"\ue682";             // 气泡
	inline constexpr const wchar_t* Bubble2 = L"\ue67a";            // 气泡（另一款）
	inline constexpr const wchar_t* WaveLine = L"\ue684";           // 波浪线
	inline constexpr const wchar_t* Marker = L"\ue685";             // 马克笔
	// —— 新字库 5228143 追加（e67c、e67d、e67e、e67f、e686）——
	inline constexpr const wchar_t* Dimension = L"\ue67c";          // 尺寸
	inline constexpr const wchar_t* ExplosionCloud = L"\ue67d";     // 爆裂（标注形态）
	inline constexpr const wchar_t* Magnifier = L"\ue6a7";          // 放大镜（标注形态）
	inline constexpr const wchar_t* ClipLink = L"\ue67e";           // 链接（剪切板类别）
	inline constexpr const wchar_t* ClipMusic = L"\ue67f";          // 音乐（剪切板类别）
	inline constexpr const wchar_t* ClipVideo = L"\ue686";          // 视频（剪切板类别）
	// —— 新字库 5228143 快照 / 序号尾巴（e698-e69a）——
	inline constexpr const wchar_t* Snapshot = L"\ue698";           // 快照
	inline constexpr const wchar_t* NoTail = L"\ue699";             // 停用尾巴
	inline constexpr const wchar_t* CreateSnapshot = L"\ue69a";     // 创建快照
	// —— 新字库 5228143 形状（e69d、e6a0）——
	inline constexpr const wchar_t* CustomShape = L"\ue69d";        // 自定义形状
	inline constexpr const wchar_t* Diamond = L"\ue6a0";            // 菱形
	// —— 新字库 5228143 布局图标（e68c-e68e）——
	inline constexpr const wchar_t* LayoutFree = L"\ue68c";         // 自由布局
	inline constexpr const wchar_t* LayoutLR = L"\ue68d";           // 左右布局
	inline constexpr const wchar_t* LayoutTB = L"\ue68e";           // 上下布局

	// —— 图片编辑（新字库 5228143 增补 e68a、e68b）——
	inline constexpr const wchar_t* Layout = L"\ue689";             // 布局
	inline constexpr const wchar_t* Dimension01 = L"\ue68a";        // 尺寸01
	inline constexpr const wchar_t* Split = L"\ue68b";              // 分割
	// —— 新字库 5228143 快捷变换（e68f-e692）——
	inline constexpr const wchar_t* RotateLeft = L"\ue68f";         // 向左旋转
	inline constexpr const wchar_t* MirrorVertical = L"\ue690";     // 垂直镜像
	inline constexpr const wchar_t* MirrorHorizontal = L"\ue691";   // 水平镜像
	inline constexpr const wchar_t* RotateRight = L"\ue692";        // 向右旋转
}
