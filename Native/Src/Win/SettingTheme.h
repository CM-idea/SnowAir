#pragma once
#include <cstdint>
#include <windows.h>

// ============================================================
//  设计令牌 —— neutral 主题 + 轻雪品牌主色
//  颜色存储：本工程统一 RGBA（0xRRGGBBAA，AA=FF 为不透明）
//
//  基础色阶：
//    · 浅色：background #FFFFFF / foreground #0A0A0A / primary #171717
//            secondary·muted·accent #F5F5F5 / border #E5E5E5 / ring #A1A1A1
//    · 深色：background #0A0A0A / foreground #FAFAFA / card·popover #171717
//            primary #E5E5E5 / secondary·muted·accent #262626
//            border rgba(255,255,255,.10) / input rgba(255,255,255,.15)
//    · chart-1..5 两套主题共用：#D4D4D4 / #737373 / #525252 / #404040 / #262626
//    · 原始色值按 sRGB 8bit 取整
//
//  轻雪的层级：
//    · 浅色：内容区 #FFFFFF，菜单 / 窗口底 #F5F5F5，菜单悬停·选中 #E5E5E5
//    · 深色：内容区 #171717，菜单 / 窗口底 #262626，菜单悬停·选中 #404040
//    · 描边采用低对比方案：浅色 #E7E4E4，深色 #222222（侧栏 #333333），不使用 neutral 的 --border。
//
//  品牌主色：#34C759。所有主题共用这一颜色，用于选中、开关和成功状态。
//  success 背景、warning、info 等状态色由品牌主色扩展为语义色板，中性色统一取上述 neutral 色阶。
//
//  设计原则：
//    1. 组件按语义色取用，不直接使用字面色值。
//    2. 主题切换只改 Palette：SettingTheme::apply(mode)（0 跟随系统 / 1 浅色 / 2 深色）。
//       ToolbarStore / ImageEditTheme / MenuTheme / 剪贴板等全部取同一套令牌。
//    3. 语义色是运行时变量（默认值 = 浅色），所有界面都必须在构建前先 apply 一次。
// ============================================================
namespace SettingTheme {

// ─── 0. Neutral 色阶（OKLCH → sRGB）───
inline constexpr uint32_t neutral50  { 0xFAFAFAFF };  // oklch(0.985 0 0)
inline constexpr uint32_t neutral100 { 0xF5F5F5FF };  // oklch(0.97 0 0)
inline constexpr uint32_t neutral200 { 0xE5E5E5FF };  // oklch(0.922 0 0)
inline constexpr uint32_t neutral300 { 0xD4D4D4FF };  // oklch(0.87 0 0)
inline constexpr uint32_t neutral400 { 0xA1A1A1FF };  // oklch(0.708 0 0)
inline constexpr uint32_t neutral500 { 0x737373FF };  // oklch(0.556 0 0)
inline constexpr uint32_t neutral600 { 0x525252FF };  // oklch(0.439 0 0)
inline constexpr uint32_t neutral700 { 0x404040FF };  // oklch(0.371 0 0)
inline constexpr uint32_t neutral800 { 0x262626FF };  // oklch(0.269 0 0)
inline constexpr uint32_t neutral900 { 0x171717FF };  // oklch(0.205 0 0)
inline constexpr uint32_t neutral950 { 0x0A0A0AFF };  // oklch(0.145 0 0)

// 兼容别名：原 zinc 色阶映射为相同的 neutral 值，避免旧代码继续引用偏蓝的灰阶。
inline constexpr uint32_t zinc50  { neutral50 };
inline constexpr uint32_t zinc100 { neutral100 };
inline constexpr uint32_t zinc200 { neutral200 };
inline constexpr uint32_t zinc300 { neutral300 };
inline constexpr uint32_t zinc400 { neutral400 };
inline constexpr uint32_t zinc500 { neutral500 };
inline constexpr uint32_t zinc600 { neutral600 };
inline constexpr uint32_t zinc700 { neutral700 };
inline constexpr uint32_t zinc800 { neutral800 };
inline constexpr uint32_t zinc900 { neutral900 };
inline constexpr uint32_t zinc950 { neutral950 };

// 品牌主色（两套主题及所有界面共用）
inline constexpr uint32_t brandGreen { 0x34C759FF };

// ─── 1. 完整主题色板（纯数据，无运行时状态）───────────────
// ToolbarStore 的深/浅预设、菜单、图片编辑器等直接取只读 Palette，
// 不依赖 SettingTheme 当前是否已经 apply。
struct Palette {
	bool dark;
	uint32_t background, foreground;
	uint32_t card, cardForeground;
	uint32_t popover, popoverForeground;
	uint32_t popupSelBg, popupFg;
	uint32_t primary, primaryForeground, primaryHover;
	uint32_t secondary, secondaryForeground;
	uint32_t muted, mutedForeground;
	uint32_t accent, accentForeground;
	uint32_t outlineHoverBg;
	uint32_t destructive, destructiveForeground;
	uint32_t border, input, ring;
	uint32_t sidebar, sidebarForeground;
	uint32_t sidebarPrimary, sidebarPrimaryForeground;
	uint32_t sidebarAccent, sidebarAccentForeground;
	uint32_t sidebarSelected, sidebarSelectedFg;
	uint32_t sidebarBorder, sidebarRing;
	uint32_t faintForeground, disabledForeground, placeholder;
	uint32_t success, successBg, successBorder, successFg, successHover;
	uint32_t accentGreen, accentGreenHover;
	uint32_t warningBg, warningBorder, warningFg;
	uint32_t infoBg, infoBorder, infoFg;
	uint32_t destructiveBg, destructiveBorder, destructiveFg;
	uint32_t canvas, contentBorder, contentBorderHover;
	uint32_t surfaceInset;                 // 窗口/画布上的内嵌控件底（浅 #E5E5E5 / 深 #171717）
	uint32_t toggleTrackOff, toggleTrackOn;
	uint32_t ringColor, dialogCancelHover;
	uint32_t chart1, chart2, chart3, chart4, chart5;
};

// 浅色：neutral 浅色板 + 轻雪官方绿
inline constexpr Palette makeLightPalette()
{
	Palette p{};
	p.dark = false;
	p.background = 0xFFFFFFFF;
	p.foreground = neutral950;             // --foreground #0A0A0A
	p.card = 0xFFFFFFFF;
	p.cardForeground = neutral950;
	p.popover = 0xFFFFFFFF;
	p.popoverForeground = neutral950;
	p.popupSelBg = neutral100;             // --accent  #F5F5F5（下拉悬停/当前项）
	p.popupFg = neutral900;                // --accent-foreground #171717
	p.primary = neutral900;                // --primary #171717
	p.primaryForeground = neutral50;       // --primary-foreground #FAFAFA
	p.primaryHover = neutral800;           // 主按钮悬停：#262626
	p.secondary = neutral100;              // --secondary #F5F5F5
	p.secondaryForeground = neutral900;    // --secondary-foreground #171717
	p.muted = neutral100;                  // --muted #F5F5F5
	p.mutedForeground = neutral500;        // --muted-foreground #737373
	p.accent = neutral100;                 // --accent #F5F5F5
	p.accentForeground = neutral900;       // --accent-foreground #171717
	p.outlineHoverBg = neutral100;         // 悬停 = accent
	p.destructive = 0xE7000BFF;            // --destructive
	p.destructiveForeground = neutral50;
	p.border = 0xE7E4E4FF;                 // 沿用旧描边：比 neutral 的 --border 更淡一档
	p.input = 0xE7E4E4FF;                  // 输入框边线同样保持低对比
	p.ring = neutral400;                   // --ring #A1A1A1
	p.sidebar = neutral100;                // 菜单栏比内容区略灰一档 #F5F5F5
	p.sidebarForeground = neutral950;      // --sidebar-foreground #0A0A0A
	p.sidebarPrimary = neutral900;         // --sidebar-primary #171717
	p.sidebarPrimaryForeground = neutral50;
	p.sidebarAccent = neutral200;          // 菜单行悬停底：在 #F5F5F5 菜单底上取强一档 #E5E5E5
	p.sidebarAccentForeground = neutral900;
	p.sidebarSelected = neutral200;        // 菜单行选中底（与悬停同档，看得见）
	p.sidebarSelectedFg = neutral950;
	p.sidebarBorder = 0xE7E4E4FF;          // 侧栏描边，保持低对比
	p.sidebarRing = neutral400;            // --sidebar-ring #A1A1A1
	p.faintForeground = neutral400;        // 三级文字 #A1A1A1
	p.disabledForeground = neutral400;
	p.placeholder = neutral500;            // 占位文字 #737373
	p.success = brandGreen;                // 官方绿：成功 / 选中
	p.successBg = 0xF0FDF4FF;
	p.successBorder = 0x86EFACFF;
	p.successFg = 0x14532DFF;
	p.successHover = 0xE4F9ECFF;
	p.accentGreen = brandGreen;            // 官方绿
	p.accentGreenHover = 0x248A3DFF;
	p.warningBg = 0xFFFEF0FF;
	p.warningBorder = 0xFCD34DFF;
	p.warningFg = 0x713F12FF;
	p.infoBg = 0xEFF6FFFF;
	p.infoBorder = 0x93C5FDFF;
	p.infoFg = 0x1E3A8AFF;
	p.destructiveBg = 0xFEE2E2FF;          // red-100：比纯白更明显地带红，但不刺眼
	p.destructiveBorder = 0xFCA5A5FF;      // red-300
	p.destructiveFg = 0x991B1BFF;          // red-800
	p.canvas = neutral100;                 // 预览卡外的页面底 #F5F5F5
	p.contentBorder = 0xEEEEEEFF;          // 沿用旧内容描边 / 滚动条常态
	p.contentBorderHover = 0xE5E5E5FF;     // 沿用旧悬停 / 选中一档
	p.surfaceInset = neutral200;           // 画布上的次级控件底 #E5E5E5
	p.toggleTrackOff = neutral200;         // 开关：关 = --input #E5E5E5
	p.toggleTrackOn = brandGreen;          // 开关：开 = 官方绿
	p.ringColor = neutral400;              // 焦点环 #A1A1A1
	p.dialogCancelHover = neutral300;      // 取消按钮悬停 #D4D4D4
	p.chart1 = neutral300;                 // --chart-1 #D4D4D4
	p.chart2 = neutral500;                 // --chart-2 #737373
	p.chart3 = neutral600;                 // --chart-3 #525252
	p.chart4 = neutral700;                 // --chart-4 #404040
	p.chart5 = neutral800;                 // --chart-5 #262626
	return p;
}

// 深色：neutral 深色板 + 轻雪官方绿
inline constexpr Palette makeDarkPalette()
{
	Palette p{};
	p.dark = true;
	p.background = neutral900;             // 内容区底 #171717（雪 air：内容暗、菜单略亮）
	p.foreground = neutral50;              // --foreground #FAFAFA
	p.card = neutral900;                   // --card #171717
	p.cardForeground = neutral50;          // --card-foreground #FAFAFA
	p.popover = neutral900;                // --popover #171717
	p.popoverForeground = neutral50;       // --popover-foreground #FAFAFA
	p.popupSelBg = neutral800;             // --accent #262626
	p.popupFg = neutral50;                 // --accent-foreground #FAFAFA
	p.primary = neutral200;                // --primary #E5E5E5
	p.primaryForeground = neutral900;      // --primary-foreground #171717
	p.primaryHover = neutral300;           // 主按钮悬停：#D4D4D4
	p.secondary = neutral800;              // --secondary #262626
	p.secondaryForeground = neutral50;     // --secondary-foreground #FAFAFA
	p.muted = neutral800;                  // --muted #262626
	p.mutedForeground = neutral400;        // --muted-foreground #A1A1A1
	p.accent = neutral800;                 // --accent #262626
	p.accentForeground = neutral50;        // --accent-foreground #FAFAFA
	p.outlineHoverBg = neutral800;         // 悬停 = accent
	p.destructive = 0xFF6467FF;
	p.destructiveForeground = neutral50;
	p.border = 0x222222FF;                 // 低对比描边，避免干扰内容层级
	p.input = 0x222222FF;                  // 输入框边线同样保持低对比
	p.ring = neutral500;                   // --ring #737373
	p.sidebar = neutral800;                // 菜单栏比内容区亮一档 #262626
	p.sidebarForeground = neutral50;       // --sidebar-foreground #FAFAFA
	p.sidebarPrimary = 0x1447E6FF;         // --sidebar-primary
	p.sidebarPrimaryForeground = neutral50;
	p.sidebarAccent = neutral700;          // 菜单行悬停底 #404040（在 #262626 菜单底上可见）
	p.sidebarAccentForeground = neutral50;
	p.sidebarSelected = neutral700;
	p.sidebarSelectedFg = neutral50;
	p.sidebarBorder = 0x333333FF;          // 侧栏描边，保持低对比
	p.sidebarRing = neutral500;            // --sidebar-ring #737373
	p.faintForeground = neutral500;        // 三级文字 #737373
	p.disabledForeground = neutral500;
	p.placeholder = neutral400;            // 占位文字 #A1A1A1
	p.success = brandGreen;                // 官方绿：成功 / 选中
	p.successBg = 0x14311FFF;
	p.successBorder = 0x1F6B3AFF;
	p.successFg = 0x86EFACFF;
	p.successHover = 0x1B3F28FF;
	p.accentGreen = brandGreen;            // 官方绿
	p.accentGreenHover = 0x5BE37AFF;
	p.warningBg = 0x3A2E12FF;
	p.warningBorder = 0x8A6D1FFF;
	p.warningFg = 0xFDE68AFF;
	p.infoBg = 0x16233AFF;
	p.infoBorder = 0x2E4A73FF;
	p.infoFg = 0x93C5FDFF;
	p.destructiveBg = 0x450A0AFF;          // red-950：深红底，仍有明确红色倾向
	p.destructiveBorder = 0xB91C1CFF;      // red-700
	p.destructiveFg = 0xFCA5A5FF;          // red-300
	p.canvas = neutral800;                 // 窗口 / 菜单栏底 #262626，内容区 #171717 压在其上
	p.contentBorder = 0x262626FF;          // 沿用旧内容描边 / 滚动条常态
	p.contentBorderHover = 0x424242FF;     // 沿用旧悬停 / 选中一档
	p.surfaceInset = neutral900;           // 画布上的次级控件底 #171717
	p.toggleTrackOff = 0xFFFFFF26;         // 开关：关 = --input
	p.toggleTrackOn = brandGreen;          // 开关：开 = 官方绿
	p.ringColor = neutral500;              // 焦点环 #737373
	p.dialogCancelHover = neutral700;      // 取消按钮悬停 #404040
	p.chart1 = neutral300;                 // --chart-1 #D4D4D4
	p.chart2 = neutral500;                 // --chart-2 #737373
	p.chart3 = neutral600;                 // --chart-3 #525252
	p.chart4 = neutral700;                 // --chart-4 #404040
	p.chart5 = neutral800;                 // --chart-5 #262626
	return p;
}

inline constexpr Palette kLight = makeLightPalette();
inline constexpr Palette kDark = makeDarkPalette();
inline const Palette& paletteFor(bool dark) { return dark ? kDark : kLight; }

// ─── 1b. 运行时语义色（默认 = 浅色，apply() 按主题重写）────────
inline uint32_t background       { kLight.background };
inline uint32_t foreground       { kLight.foreground };
inline uint32_t card             { kLight.card };
inline uint32_t cardForeground   { kLight.cardForeground };
inline uint32_t popover          { kLight.popover };
inline uint32_t popoverForeground{ kLight.popoverForeground };
inline uint32_t popupSelBg       { kLight.popupSelBg };       // 下拉里当前项 / 悬停项底
inline uint32_t popupFg          { kLight.popupFg };           // 下拉文字
inline uint32_t primary          { kLight.primary };          // 主按钮底
inline uint32_t primaryForeground{ kLight.primaryForeground };
inline uint32_t primaryHover     { kLight.primaryHover };      // 主按钮悬停底
inline uint32_t secondary        { kLight.secondary };
inline uint32_t secondaryForeground{ kLight.secondaryForeground };
inline uint32_t muted            { kLight.muted };
inline uint32_t mutedForeground  { kLight.mutedForeground };   // 次级文字
inline uint32_t accent           { kLight.accent };           // hover / focus 底色
inline uint32_t accentForeground { kLight.accentForeground };
// 描边按钮（取消 / 次要操作）的悬停底
inline uint32_t outlineHoverBg   { kLight.outlineHoverBg };
inline uint32_t destructive      { kLight.destructive };
inline uint32_t destructiveForeground{ kLight.destructiveForeground };
inline uint32_t border           { kLight.border };
inline uint32_t input            { kLight.input };
inline uint32_t ring             { kLight.ring };              // focus ring

// ─── 2. 侧栏（菜单）专用 ────────────────────────────────────
inline uint32_t sidebar          { kLight.sidebar };
inline uint32_t sidebarForeground{ kLight.sidebarForeground };
inline uint32_t sidebarPrimary   { kLight.sidebarPrimary };
inline uint32_t sidebarPrimaryForeground{ kLight.sidebarPrimaryForeground };
inline uint32_t sidebarAccent    { kLight.sidebarAccent };       // 菜单行 hover 底
inline uint32_t sidebarAccentForeground{ kLight.sidebarAccentForeground };
inline uint32_t sidebarSelected  { kLight.sidebarSelected };     // 菜单行选中底
inline uint32_t sidebarSelectedFg{ kLight.sidebarSelectedFg };   // 菜单行选中文字
inline uint32_t sidebarBorder    { kLight.sidebarBorder };
inline uint32_t sidebarRing      { kLight.sidebarRing };

// ─── 3. 状态与语义扩展 ──────────────────────────────────────
inline uint32_t faintForeground  { kLight.faintForeground };   // 占位/版本号/三级文字
inline uint32_t disabledForeground{ kLight.disabledForeground };
inline uint32_t placeholder      { kLight.placeholder };
inline uint32_t success          { kLight.success };          // 官方绿
inline uint32_t successBg        { kLight.successBg };
inline uint32_t successBorder    { kLight.successBorder };
inline uint32_t successFg        { kLight.successFg };
inline uint32_t successHover     { kLight.successHover };
// 关于页绿色胶囊 / 「立即更新」按钮 / 所有选中态：轻雪官方绿 #34C759
inline uint32_t accentGreen      { kLight.accentGreen };
inline uint32_t accentGreenHover { kLight.accentGreenHover };
inline uint32_t warningBg        { kLight.warningBg };
inline uint32_t warningBorder    { kLight.warningBorder };
inline uint32_t warningFg        { kLight.warningFg };
inline uint32_t infoBg           { kLight.infoBg };
inline uint32_t infoBorder       { kLight.infoBorder };
inline uint32_t infoFg           { kLight.infoFg };
inline uint32_t destructiveBg    { kLight.destructiveBg };
inline uint32_t destructiveBorder{ kLight.destructiveBorder };
inline uint32_t destructiveFg    { kLight.destructiveFg };

// ─── 3b. 内容画布与卡片 ─────────────────────────────────────
inline uint32_t canvas           { kLight.canvas };          // 窗口底（卡片悬浮其上）
inline uint32_t contentBorder    { kLight.contentBorder };   // 内容卡片描边 / 细滚动条
inline uint32_t contentBorderHover{ kLight.contentBorderHover }; // 悬停 / 选中一档
inline uint32_t surfaceInset      { kLight.surfaceInset };     // 窗口/画布上的内嵌控件底
inline constexpr float contentCardRadius   { 16.f };   // 内容卡片大圆角
inline constexpr float cardOutset          { 14.f };   // 卡片四周悬浮留白（露出画布）
inline uint32_t toggleTrackOff   { kLight.toggleTrackOff }; // 开关：关
inline uint32_t toggleTrackOn    { kLight.toggleTrackOn };  // 开关：开 = 官方绿

// ─── 4. 兼容旧代码的别名（apply() 里一并同步）──────────────
inline uint32_t windowBg         { background };
inline uint32_t sideBg           { sidebar };
inline uint32_t sideHover        { sidebarAccent };
inline uint32_t sideSelected     { sidebarSelected };
inline uint32_t sideBorder       { sidebarBorder };
inline uint32_t accentFg         { primaryForeground };
inline uint32_t brand            { success };
inline uint32_t textPrimary      { foreground };
inline uint32_t textSecondary    { mutedForeground };
inline uint32_t textMuted        { mutedForeground };
inline uint32_t textTertiary     { faintForeground };
inline uint32_t rowBg            { secondary };
inline uint32_t cardBg           { card };
inline uint32_t panel            { card };
inline uint32_t inputBg          { card };
inline uint32_t rowDivider       { border };

// ─── 5. 圆角半径：sm / md / lg / xl ────────────
inline constexpr float radiusXs  { 10.f };  // 设置窗内圆角统一 10（胶囊/圆形另走 radiusFull）
inline constexpr float radiusSm  { 10.f };  // 同上
inline constexpr float radiusMd  { 10.f };  // 同上
inline constexpr float radiusLg  { 10.f };  // 同上
inline constexpr float radiusXl  { 10.f };  // 同上
inline constexpr float radiusFull{ 999.f }; // 胶囊 / 圆形（pill、徽章、圆形按钮）
inline constexpr float radiusInner{ 6.f };  // 大框套小框：内层小框的圆角 = 外层圆角(10) − 内边距(4)
inline constexpr float radiusCtl  { 8.f };  // 选项行内控件（下拉/输入框/按钮）的圆角
inline constexpr float radiusRow  { radiusCtl + 6.f };  // 选项行外框：= 控件圆角 + 行内边距(6)，与控件同心（14）
inline constexpr float radius    { radiusMd };

// ─── 6. 间距 · 4px 阶梯（1→4 … 8→32）──────────
inline constexpr float sp1  {  4.f };
inline constexpr float sp2  {  8.f };
inline constexpr float sp3  { 12.f };
inline constexpr float sp4  { 16.f };
inline constexpr float sp5  { 20.f };
inline constexpr float sp6  { 24.f };
inline constexpr float sp7  { 28.f };
inline constexpr float sp8  { 32.f };
inline constexpr float sp10 { 40.f };
inline constexpr float sp12 { 48.f };

// ─── 7. 字号 · 排版阶梯（无粗体，靠阶梯建立层级）──
inline constexpr float fontXs   { 11.f };
inline constexpr float fontSm   { 12.f };
inline constexpr float fontBase { 13.f };
inline constexpr float fontLg   { 14.f };
inline constexpr float fontXl   { 16.f };
inline constexpr float font2Xl  { 18.f };
inline constexpr float font3Xl  { 20.f };

// ─── 8. 布局 · 设置窗内部尺寸 ──────────────────────────────
inline constexpr float sideWidth       { 200.f };  // 侧栏宽
inline constexpr float sidePadX        {  18.f };  // 侧栏左右 padding
inline constexpr float sidePadY        {  18.f };  // 侧栏上下 padding
inline constexpr float menuItemH       {  36.f };  // 侧栏菜单项高
inline constexpr float menuGap         {   4.f };  // 菜单项间距
inline constexpr float contentPadX     {  20.f };  // 内容区左右 padding
inline constexpr float contentPadY     {  20.f };  // 内容区上 padding
inline constexpr float contentPadYBottom{ 20.f };  // 内容区下 padding
inline constexpr float rowHeight       {  52.f };  // 含描述的选项行高
inline constexpr float rowHeightCompact{  44.f };  // 单行标签 + 控件
inline constexpr float hotkeyRowH      {  50.f };  // 热键设置卡片行高
inline constexpr float gridItemH       { rowHeightCompact }; // 双栏选项卡片高
inline constexpr float dropdownWidth   { 140.f };  // 下拉栏(触发按钮)与下拉浮层的统一宽度
inline constexpr float cardPadX        {  20.f };  // Card 左右内边距
inline constexpr float cardPadY        {  16.f };  // Card 上下内边距
inline constexpr float cardHeaderPadY  {  12.f };  // Card header 上下内边距

// gap：section 之间 / block 之间 / option 之间
inline constexpr float sectionGap      {  24.f };
inline constexpr float blockGap        {  16.f };
inline constexpr float optionGap       {  12.f };  // 行与行间距（紧凑）
// 组名顶部间距：描述文字到第一个组 24；其余组名之间 14
inline constexpr float groupDescGap    {  24.f };
inline constexpr float groupTopGap     {  14.f };
inline constexpr float sectionHeaderBottom { 16.f };
inline constexpr float titleDescGap    {   4.f };

// ─── 9. 控件 · 通用高度 ────────────────────────────────────
inline constexpr float ctrlH  { 32.f };   // 默认（button / input / select）
inline constexpr float ctrlSm { 28.f };   // 小（pill / 次级按钮）
inline constexpr float ctrlLg { 40.f };   // 大

// ─── 10. 阴影与深度（用于弹层、卡片 hover）──────────────────
inline constexpr uint32_t shadowSmColor  { 0x0000001A }; // 10% black
inline constexpr uint32_t shadowMdColor  { 0x00000026 }; // 15% black
inline constexpr float shadowOffsetY     { 4.f };
inline constexpr float shadowBlur        { 12.f };

// ─── 11. 焦点环（Focus ring）────────────────────────────────
inline constexpr float ringWidth         { 2.f };
inline uint32_t ringColor         { kLight.ringColor };
// neutral 的五档灰阶（图表 / 强提示层级使用；两套主题数值相同）
inline uint32_t chart1            { kLight.chart1 };
inline uint32_t chart2            { kLight.chart2 };
inline uint32_t chart3            { kLight.chart3 };
inline uint32_t chart4            { kLight.chart4 };
inline uint32_t chart5            { kLight.chart5 };

// ============================================================
//  主题切换
// ============================================================
inline bool g_dark{ false };
inline bool isDark() { return g_dark; }

// —— 弹窗按钮（剪切板标签/分类弹窗与晾衣架插件同一套配色）——
// 取消：卡片底色，悬停用 neutral 的下一档；主按钮：primary，悬停每个通道 +0.09。
inline uint32_t dialogCancelHoverColor()
{
	return isDark() ? kDark.dialogCancelHover : kLight.dialogCancelHover;
}
inline uint32_t lightenColor(uint32_t color, float amount)
{
	const int delta = static_cast<int>(amount * 255.f + (amount >= 0.f ? 0.5f : -0.5f));
	auto clampChannel = [](int value)
	{
		return value < 0 ? 0 : (value > 255 ? 255 : value);
	};
	const uint32_t r = static_cast<uint32_t>(clampChannel(static_cast<int>((color >> 24) & 0xFF) + delta));
	const uint32_t g = static_cast<uint32_t>(clampChannel(static_cast<int>((color >> 16) & 0xFF) + delta));
	const uint32_t b = static_cast<uint32_t>(clampChannel(static_cast<int>((color >> 8) & 0xFF) + delta));
	return (r << 24) | (g << 16) | (b << 8) | (color & 0xFFu);
}

// 系统是否为浅色（AppsUseLightTheme != 0）
inline bool sysIsLight()
{
	DWORD light = 1;
	HKEY hKey = nullptr;
	if (RegOpenKeyExW(HKEY_CURRENT_USER,
		L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
		0, KEY_READ, &hKey) == ERROR_SUCCESS) {
		DWORD size = sizeof(DWORD);
		RegQueryValueExW(hKey, L"AppsUseLightTheme", nullptr, nullptr,
			reinterpret_cast<LPBYTE>(&light), &size);
		RegCloseKey(hKey);
	}
	return light != 0;
}

// 把一份色板写进运行时语义色（唯一写入口）
inline void applyPalette(const Palette& p)
{
	g_dark = p.dark;
	background = p.background; foreground = p.foreground;
	card = p.card; cardForeground = p.cardForeground;
	popover = p.popover; popoverForeground = p.popoverForeground;
	popupSelBg = p.popupSelBg; popupFg = p.popupFg;
	primary = p.primary; primaryForeground = p.primaryForeground; primaryHover = p.primaryHover;
	secondary = p.secondary; secondaryForeground = p.secondaryForeground;
	muted = p.muted; mutedForeground = p.mutedForeground;
	accent = p.accent; accentForeground = p.accentForeground;
	outlineHoverBg = p.outlineHoverBg;
	destructive = p.destructive; destructiveForeground = p.destructiveForeground;
	border = p.border; input = p.input; ring = p.ring;
	sidebar = p.sidebar; sidebarForeground = p.sidebarForeground;
	sidebarPrimary = p.sidebarPrimary; sidebarPrimaryForeground = p.sidebarPrimaryForeground;
	sidebarAccent = p.sidebarAccent; sidebarAccentForeground = p.sidebarAccentForeground;
	sidebarSelected = p.sidebarSelected; sidebarSelectedFg = p.sidebarSelectedFg;
	sidebarBorder = p.sidebarBorder; sidebarRing = p.sidebarRing;
	faintForeground = p.faintForeground; disabledForeground = p.disabledForeground; placeholder = p.placeholder;
	success = p.success; successBg = p.successBg; successBorder = p.successBorder;
	successFg = p.successFg; successHover = p.successHover;
	accentGreen = p.accentGreen; accentGreenHover = p.accentGreenHover;
	warningBg = p.warningBg; warningBorder = p.warningBorder; warningFg = p.warningFg;
	infoBg = p.infoBg; infoBorder = p.infoBorder; infoFg = p.infoFg;
	destructiveBg = p.destructiveBg; destructiveBorder = p.destructiveBorder; destructiveFg = p.destructiveFg;
	canvas = p.canvas; contentBorder = p.contentBorder; contentBorderHover = p.contentBorderHover;
	surfaceInset = p.surfaceInset;
	toggleTrackOff = p.toggleTrackOff; toggleTrackOn = p.toggleTrackOn;
	ringColor = p.ringColor;
	chart1 = p.chart1; chart2 = p.chart2; chart3 = p.chart3; chart4 = p.chart4; chart5 = p.chart5;
	// 别名
	windowBg = background; sideBg = sidebar; sideHover = sidebarAccent; sideSelected = sidebarSelected;
	sideBorder = sidebarBorder; accentFg = primaryForeground; brand = success;
	textPrimary = foreground; textSecondary = mutedForeground; textMuted = mutedForeground;
	textTertiary = faintForeground; rowBg = secondary; cardBg = card; panel = card;
	inputBg = card; rowDivider = border;
}

inline void applyLight() { applyPalette(kLight); }
inline void applyDark() { applyPalette(kDark); }

// mode：0 跟随系统 / 1 浅色 / 2 深色
inline void apply(int mode)
{
	const bool dark = (mode == 2) ? true : (mode == 0 ? !sysIsLight() : false);
	applyPalette(paletteFor(dark));
}

} // namespace SettingTheme
