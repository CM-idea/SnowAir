#pragma once
#include <cstdint>
#include "SettingTheme.h"

// 图片编辑窗口的语义色：跟随「设置 → 外观 → 软件主题」（浅色 / 深色）。
// 全部取 SettingTheme 的 neutral 令牌与品牌主色；控件中间档由 neutral 相邻两档承担，
// 保持图片编辑器的层级和可读性，避免输入框和滑条与画布同色而失去区分。
// 用法：SettingTheme::apply() 之后调用 apply() 一次，再构建窗口。
namespace ImageEditTheme {
    inline bool dark{ false };
    inline uint32_t windowBg{ 0xF5F5F5FF };       // 窗口与底部工具栏底（neutral canvas）
    inline uint32_t canvasBg{ 0xFFFFFFFF };       // 工作区底（neutral card）
    inline uint32_t trackBg{ 0xE5E5E5FF };        // 卡片 / 次级按钮底
    inline uint32_t inputBg{ 0xFAFAFAFF };        // 输入框（尺寸 / 行列 / 数值 / 格式下拉）
    inline uint32_t pillBg{ 0xE5E5E5FF };         // 属性行左侧标签药丸底 / 滑条已滑过一段
    inline uint32_t navBg{ 0xE5E5E5FF };          // 模式导航胶囊 / 浮动画布胶囊的轨道底
    inline uint32_t hoverBg{ 0xD4D4D4FF };        // 悬停
    inline uint32_t hoverSubtle{ 0xD4D4D4FF };    // 轻悬停 / 菜单当前项
    inline uint32_t layoutBg{ 0xE5E5E5FF };       // 布局卡悬停背景（深色同时用于选中常驻背景）
    inline uint32_t layoutIdle{ 0xA1A1A1FF };     // 布局卡未选中图标色（浅色更淡、深色更灰）
    inline uint32_t fg{ 0x0A0A0AFF };
    inline uint32_t fgMuted{ 0x737373FF };
    inline uint32_t fgDisabled{ 0xD4D4D4FF };
    inline uint32_t sideLabel{ 0x404040FF };
    inline uint32_t unitDim{ 0x0A0A0A55 };
    inline uint32_t divider{ 0xE7E4E4FF };
    inline uint32_t cardLine{ 0xD4D4D4FF };       // 未选中布局 / 分组描边
    inline uint32_t placeholder{ 0xA1A1A1FF };
    inline uint32_t accent{ 0x34C759FF };         // 轻雪官方绿：两套主题一致
    inline uint32_t saveHover{ 0x404040FF };
    inline uint32_t primaryText{ 0xFAFAFAFF };
    inline uint32_t sliderThumb{ 0x525252FF };
    inline uint32_t sliderThumbHover{ 0x0A0A0AFF };
    inline uint32_t cardBg{ 0xF5F5F5FF };         // 合并文档卡片底
    inline uint32_t cardText{ 0x525252FF };
    inline uint32_t cellEmpty{ 0xF5F5F5FF };      // 拼图空容器底
    inline uint32_t cellEdge{ 0xE7E4E4FF };       // 空容器描边
    inline uint32_t cellBtnBg{ 0xE5E5E5FF };      // 空容器「选择图片」按钮底
    inline uint32_t cellBtnHover{ 0xD4D4D4FF };   // 空容器「选择图片」按钮悬停底
    inline uint32_t hintText{ 0x0A0A0A99 };       // 空容器里的「+」
    inline uint32_t hintTextSoft{ 0x0A0A0A80 };   // 空容器里的提示文字
    inline uint32_t snapGuide{ 0x0A0A0A80 };      // 吸附参考线
    inline uint32_t gridLine{ 0x0A0A0A0D };       // 工作区十字网格
    inline uint32_t boardHint{ 0xD4D4D4FF };      // 无背景时画板位置的示意虚线
    inline uint32_t boardEdge{ 0xA1A1A1FF };      // 画板描边
    // 画布浮层（左上角小工具栏 / 图层栏 / 图层卡片）
    inline uint32_t floatBg{ 0xE5E5E5F2 };        // 浮层底（带透明度，压在画布上）
    inline uint32_t floatHover{ 0xD4D4D4FF };     // 浮层按钮悬停底
    inline uint32_t floatFg{ 0x0A0A0AFF };        // 浮层图标常态色
    inline uint32_t floatCard{ 0xFFFFFFFF };      // 图层单卡 / 分组外框底
    inline uint32_t floatCardInner{ 0xF5F5F5FF }; // 分组内子卡底
    inline uint32_t floatGhost{ 0xFFFFFFC0 };     // 拖动预览底

    inline void apply()
    {
        dark = SettingTheme::isDark();
        auto withAlpha = [](uint32_t rgba, uint32_t alpha) {
            return (rgba & 0xFFFFFF00u) | (alpha & 0xFFu);
        };
        // 外层（菜单 / 工具栏）= neutral canvas；工作区 = card。保持「内容暗、外框亮」。
        windowBg = SettingTheme::canvas;
        canvasBg = SettingTheme::card;

        // 控件底：深色取比窗口略深的 neutral 边界档（≈旧 #232323），浅色取 neutral50 /
        // 比菜单底强一档的 #E5E5E5；不再落到和画布同色的 card 上。
        trackBg = dark ? SettingTheme::border : SettingTheme::contentBorderHover;
        inputBg = dark ? SettingTheme::border : SettingTheme::neutral50;
        pillBg = SettingTheme::contentBorderHover;
        navBg = dark ? SettingTheme::border : SettingTheme::contentBorderHover;

        // 悬停 / 选中态：从 neutral 灰阶的 300/700 档取，比控件底亮一档但仍低于正文。
        hoverBg = dark ? SettingTheme::chart4 : SettingTheme::chart1;
        hoverSubtle = dark ? SettingTheme::chart4 : SettingTheme::chart1;
        // 布局卡片的悬停 / 常驻底：浅色 #E5E5E5（neutral200），深色仍用 chart4 #404040。
        layoutBg = dark ? SettingTheme::chart4 : SettingTheme::neutral200;

        fg = SettingTheme::foreground;
        fgMuted = SettingTheme::mutedForeground;
        fgDisabled = dark ? SettingTheme::chart4 : SettingTheme::chart1;
        sideLabel = dark ? SettingTheme::chart1 : SettingTheme::chart4;
        unitDim = withAlpha(SettingTheme::foreground, dark ? 0x33u : 0x55u);
        divider = SettingTheme::border;
        cardLine = dark ? SettingTheme::chart4 : SettingTheme::chart1;
        placeholder = SettingTheme::faintForeground;
        accent = SettingTheme::accentGreen;
        // 未选中布局图标：浅色再淡一档到 neutral300 #D4D4D4，深色保持 #737373。
        layoutIdle = dark ? SettingTheme::faintForeground : SettingTheme::neutral300;
        saveHover = dark ? SettingTheme::primaryHover : SettingTheme::chart4;
        primaryText = SettingTheme::primaryForeground;
        sliderThumb = dark ? SettingTheme::chart1 : SettingTheme::chart3;
        sliderThumbHover = SettingTheme::foreground;

        cardBg = dark ? SettingTheme::chart4 : SettingTheme::secondary;
        cardText = dark ? SettingTheme::mutedForeground : SettingTheme::chart3;
        cellEmpty = dark ? SettingTheme::border : SettingTheme::secondary;
        cellEdge = SettingTheme::border;
        cellBtnBg = SettingTheme::contentBorderHover;
        cellBtnHover = dark ? SettingTheme::chart3 : SettingTheme::chart1;

        hintText = withAlpha(SettingTheme::foreground, 0x99u);
        hintTextSoft = withAlpha(SettingTheme::foreground, 0x80u);
        snapGuide = withAlpha(SettingTheme::foreground, 0x80u);
        gridLine = withAlpha(SettingTheme::foreground, 0x0Du);
        boardHint = dark ? SettingTheme::chart4 : SettingTheme::chart1;
        boardEdge = SettingTheme::ring;

        floatBg = withAlpha(dark ? SettingTheme::neutral800 : SettingTheme::neutral200, 0xF2u);
        floatHover = dark ? SettingTheme::chart4 : SettingTheme::chart1;
        floatFg = SettingTheme::foreground;
        floatCard = SettingTheme::card;
        floatCardInner = dark ? SettingTheme::border : SettingTheme::secondary;
        floatGhost = withAlpha(SettingTheme::card, 0xC0u);
    }
}
