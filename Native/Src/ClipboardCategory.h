#pragma once
// 剪切板内置分类的公共映射：UI 侧筛选（WinClipboard）与 SQL 侧（Setting）共用同一份。
// builtin 值来自默认分类：0 全部 / 1 截图 / 2 文字 / 3 图片 / 4 文件 /
// 5 录屏 / 6 其他 / 7 贴图 / 8 收藏 / 9 色值 / 10 链接。
namespace ClipboardCategory
{
	inline bool isAll(int builtin) { return builtin == 0; }
	inline bool isFavorites(int builtin) { return builtin == 8; }
	// 只有历史库、剪切板库对不上的分类。
	inline bool isHistoryOnly(int builtin)
	{
		return builtin == 1 || builtin == 5 || builtin == 6 || builtin == 7;
	}
	// 能在剪切板库里按 kind 过滤的分类（2/3/4/9/10）；0 = 不按 kind 过滤。
	inline int kindOf(int builtin)
	{
		switch (builtin) {
		case 2: return 2;
		case 3: return 3;
		case 4: return 4;
		case 9: return 9;
		case 10: return 10;
		default: return 0;
		}
	}
	// kind → SQL WHERE 条件；0 返回空。
	inline const wchar_t* sqlForKind(int kind)
	{
		switch (kind) {
		case 2: return L"(kind='text' OR (kind='' AND type='text'))";
		case 3: return L"(kind='image' OR (kind='' AND type='image'))";
		case 4: return L"(kind='files' OR (kind='' AND type='files'))";
		case 9: return L"(kind='text' OR (kind='' AND type='text')) AND textKind=1";
		case 10: return L"(kind='text' OR (kind='' AND type='text')) AND textKind=2";
		default: return L"";
		}
	}
}
