#pragma once
#include <string_view>

// 快捷剪贴板浮窗的分页条数：首屏一页，滚到底按同一数量续页。
namespace ClipboardPaging
{
	inline constexpr int kDefaultPageSize{ 100 };
	inline constexpr int kMinPageSize{ 10 };
	inline constexpr int kMaxPageSize{ 3333 };
	inline constexpr int kUnlimitedPageSize{ -1 };

	enum class ParseResult { Invalid, Limited, Unlimited };

	// 空值、非数字、小于 10 非法；10-3333 为自定义条数；超过 3333 按不限制。
	inline ParseResult parsePageSize(std::wstring_view text, int& out)
	{
		if (text.empty()) return ParseResult::Invalid;
		unsigned long long value = 0;
		bool tooLarge = false;
		for (wchar_t ch : text) {
			if (ch < L'0' || ch > L'9') return ParseResult::Invalid;
			if (tooLarge) continue;
			value = value * 10ull + static_cast<unsigned long long>(ch - L'0');
			if (value > static_cast<unsigned long long>(kMaxPageSize)) tooLarge = true;
		}
		if (tooLarge) {
			out = kUnlimitedPageSize;
			return ParseResult::Unlimited;
		}
		if (value < static_cast<unsigned long long>(kMinPageSize)) return ParseResult::Invalid;
		out = static_cast<int>(value);
		return ParseResult::Limited;
	}
}
