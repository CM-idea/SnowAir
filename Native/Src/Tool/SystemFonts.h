#pragma once
#include <string>
#include <vector>

// 系统字体清单（文字工具的「选择字体」下拉 / 属性栏字体框共用）。
//
// 只枚举 DWrite 的系统字体集合，不碰 addFonts 加进来的自定义字库：
// 那些是图标字形，拿来写正文只会是一串方块。
namespace SystemFonts
{
	struct Entry
	{
		std::wstring family;    // 传给 IDWriteTextLayout::SetFontFamilyName 的族名（英文名优先）
		std::wstring display;   // 当前界面语言下的显示名（找不到本地化名时同 family）
		// 中文名的拼音首字母（微软雅黑 -> wryh）；纯英文显示名为空。
		// 字体搜索框用它支持「wryh」这种输入。
		std::wstring initials;
	};

	// 首次调用时枚举一次，之后返回缓存。调用方不要持有引用跨设备重建。
	const std::vector<Entry>& list();

	// family -> 显示名；清单还没枚举过时直接返回 family（避免为属性栏上一个
	// 小字框把上千个字体族提前枚举一遍）。找不到也返回 family。
	std::wstring displayOf(const std::wstring& family);

	// 文字工具的默认字体。系统没有雅黑时退回清单第一项。
	std::wstring defaultFamily();
}
