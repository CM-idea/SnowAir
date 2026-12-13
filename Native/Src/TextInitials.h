#pragma once
// 汉字 → 拼音首字母（不内置拼音表，借 Windows 的 zh-CN 排序规则判断一个汉字落在哪个声母区间）。
// 字体搜索（wryh → 微软雅黑）、窗口黑名单补全（wx → 微信）这类「按名字找东西」的搜索框共用这一份。
//
// 用法（搜索键）：名字小写 + '\n' + 名字的首字母键，输入时做子串匹配即可。
//   · of()            只取汉字首字母（字体搜索：wryh → 微软雅黑；英文名由名字本身覆盖）
//   · abbreviation()  每个字符都取（黑名单补全：wx → 微信、qqyy → QQ影音）
// 系统缺 zh-CN 排序数据（CompareStringEx 失败）时拿不到汉字首字母：of() 返回空，
// abbreviation() 退化成原样的名字 —— 调用方按「没有首字母」处理，不会给出错键。
#include <Windows.h>
#include <string>
#include <unordered_map>
#include <cwctype>

namespace TextInitials
{
	// 单个汉字的首字母；不是汉字或系统缺 zh-CN 排序数据时返回 0。
	inline wchar_t initialOf(wchar_t ch)
	{
		// 字体名 / 应用名里重复的汉字很多，按字缓存，整表也只比较一次
		thread_local std::unordered_map<wchar_t, wchar_t> cache;
		if (auto it = cache.find(ch); it != cache.end()) return it->second;

		wchar_t result = 0;
		// Windows 的 wchar_t 是 16 位 UTF-16 码元：扩展 B 及以后以代理对出现，
		// 单个码元比较不到 0x20000，这里只覆盖 BMP 内的汉字区。
		const bool han = (ch >= 0x4E00 && ch <= 0x9FFF)     // 基本汉字
			|| (ch >= 0x3400 && ch <= 0x4DBF)              // 扩展 A
			|| (ch >= 0xF900 && ch <= 0xFAFF);             // 兼容汉字
		if (han) {
			// 每个声母取一个常用边界字：汉字 >= 该边界字就说明它的声母 >= 该声母。
			// 拼音没有 i / u / v 打头，共 23 个声母，二分即可。
			static const wchar_t* kBounds[] = {
				L"阿", L"八", L"擦", L"搭", L"蛾", L"发", L"噶", L"哈",
				L"击", L"喀", L"拉", L"妈", L"拿", L"哦", L"啪", L"期",
				L"然", L"撒", L"塌", L"挖", L"昔", L"压", L"匝" };
			static const wchar_t kLetters[] = L"abcdefghjklmnopqrstwxyz";
			constexpr int count = (int)(sizeof(kBounds) / sizeof(kBounds[0]));
			int lo = 0, hi = count - 1, ans = -1;
			while (lo <= hi) {
				const int mid = (lo + hi) / 2;
				const int cmp = CompareStringEx(L"zh-CN", 0, &ch, 1, kBounds[mid], 1,
					nullptr, nullptr, 0);
				if (cmp == 0) break;   // 系统缺 zh-CN 排序数据：这个字不给首字母
				if (cmp >= 2) { ans = mid; lo = mid + 1; }   // >= 边界字
				else hi = mid - 1;
			}
			if (ans >= 0 && ans < (int)(sizeof(kLetters) / sizeof(kLetters[0])) - 1)
				result = kLetters[ans];
		}
		cache.emplace(ch, result);
		return result;
	}

	// 只取汉字的首字母（"微软雅黑" → "wryh"）；没有汉字或系统缺排序数据时为空。
	inline std::wstring of(const std::wstring& text)
	{
		std::wstring out;
		out.reserve(text.size());
		for (wchar_t ch : text) {
			if (const wchar_t ini = initialOf(ch)) out.push_back(ini);
		}
		return out;
	}

	// 每个字符的首字母：汉字取拼音首字母，其它字符原样小写，空格 / 标点 / 控制符跳过。
	// 给「QQ影音」「WPS 文字」这类中英混排的名字建缩写键（qqyy / wpswz）。
	// 纯汉字的名字结果和 of() 一样；纯英文则是去掉分隔符的小写名字。
	inline std::wstring abbreviation(const std::wstring& text)
	{
		std::wstring out;
		out.reserve(text.size());
		for (wchar_t ch : text) {
			if (const wchar_t ini = initialOf(ch)) { out.push_back(ini); continue; }
			if (iswspace(ch) || iswpunct(ch) || iswcntrl(ch)) continue;
			out.push_back(static_cast<wchar_t>(towlower(ch)));
		}
		return out;
	}

	// 名字是否命中关键词：子串（忽略大小写）或缩写里包含（tp → 图片、gz → 工作）。
	// 搜索框统一先转小写再进来（needleLower），这里不再做大小写归一。
	// 缩写匹配要求关键词至少两个字符：单字母（如 t）在「筛选」语义下会命中太多分类，
	// 只保留按名字本身的子串匹配。
	inline bool nameHits(const std::wstring& name, const std::wstring& needleLower)
	{
		if (needleLower.empty()) return true;
		for (size_t i = 0; i + needleLower.size() <= name.size(); ++i) {
			size_t k = 0;
			while (k < needleLower.size() && towlower(name[i + k]) == needleLower[k]) ++k;
			if (k == needleLower.size()) return true;
		}
		if (needleLower.size() < 2) return false;
		const std::wstring abbr = abbreviation(name);
		return !abbr.empty() && abbr.find(needleLower) != std::wstring::npos;
	}
}
