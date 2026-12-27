#pragma once
// 色值识别与格式化（剪切板面板 / 历史记录 / 贴屏 共用一套，别再各写一份）
//
// 解析规则与晾衣架（SnowAir-Rack/CardType.h 的 ParseColors）对齐，是目前最完整的一套：
//   · #RGB / #RRGGBB / #RRGGBBAA
//   · rgb(r, g, b) / rgba(r, g, b, a)：分量允许小数，alpha 允许 0~1 或 0~255
//   · 不带 # 的 HEX（RGB / RRGGBB / RRGGBBAA）
//   · 一份文本里可以有多段色值，用空白分隔（"#000 666" / "000 333"）
//   · 整段必须只由「色值 + 空白」组成，否则不算色值文本（比如“一段话 #34C759”）
//   · 单独一个不带 # 的 3 位 HEX 不认（666 这种太像数字）；多段里出现才算
//
// 两个入口：
//   ParseAll(text, colors)  —— 整段解析成若干色值（面板/历史/贴屏判断“是不是色值卡”）
//   ParseToken(text, rgb)   —— 只接受“整段恰好一个色值”，返回 0xRRGGBB（忽略 alpha）
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <string>
#include <vector>
#include <algorithm>
#include <cmath>

namespace ColorText
{
	struct Rgba
	{
		uint8_t r{ 0 };
		uint8_t g{ 0 };
		uint8_t b{ 0 };
		uint8_t a{ 255 };
	};

	// 相对亮度 / 对比度：用于判断色块是否需要描边（对比度足够时不需要）。
	// rgb 的低 24 位为 0xRRGGBB；传入带 alpha 的 0xRRGGBBAA 也能用（只取 RGB）。
	inline float RelativeLuminance(uint32_t rgb)
	{
		auto linear = [](uint32_t channel) -> float {
			const float c = static_cast<float>(channel & 0xFFu) / 255.f;
			return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
		};
		return 0.2126f * linear((rgb >> 16) & 0xFFu)
			+ 0.7152f * linear((rgb >> 8) & 0xFFu)
			+ 0.0722f * linear(rgb & 0xFFu);
	}
	inline float ContrastRatio(uint32_t rgbA, uint32_t rgbB)
	{
		const float a = RelativeLuminance(rgbA);
		const float b = RelativeLuminance(rgbB);
		return (std::max(a, b) + 0.05f) / (std::min(a, b) + 0.05f);
	}
	inline bool SwatchNeedsBorder(uint32_t rgb, uint32_t background)
	{
		// 非文本对比度下限 3:1：色块本身已经能和卡片底区分开就不描边。
		return ContrastRatio(rgb, background) < 3.f;
	}

	inline bool IsSpace(wchar_t ch)
	{
		return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == L'\v' || ch == L'\f';
	}

	inline std::wstring Trim(const std::wstring& text)
	{
		size_t begin = 0, end = text.size();
		while (begin < end && IsSpace(text[begin])) ++begin;
		while (end > begin && IsSpace(text[end - 1])) --end;
		return text.substr(begin, end - begin);
	}

	inline bool IsHexDigit(wchar_t ch)
	{
		return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f') || (ch >= L'A' && ch <= L'F');
	}

	inline int HexValue(wchar_t ch)
	{
		if (ch >= L'0' && ch <= L'9') return ch - L'0';
		if (ch >= L'a' && ch <= L'f') return ch - L'a' + 10;
		if (ch >= L'A' && ch <= L'F') return ch - L'A' + 10;
		return -1;
	}

	inline bool ParseHexColor(const std::wstring& digits, Rgba& out)
	{
		if (!(digits.size() == 3 || digits.size() == 6 || digits.size() == 8)) return false;
		std::wstring full = digits;
		if (full.size() == 3) full = { full[0], full[0], full[1], full[1], full[2], full[2] };
		for (wchar_t c : full)
			if (HexValue(c) < 0) return false;
		auto byteAt = [&](size_t index) -> int {
			return HexValue(full[index * 2]) * 16 + HexValue(full[index * 2 + 1]);
		};
		out.r = static_cast<uint8_t>(byteAt(0));
		out.g = static_cast<uint8_t>(byteAt(1));
		out.b = static_cast<uint8_t>(byteAt(2));
		out.a = full.size() == 8 ? static_cast<uint8_t>(byteAt(3)) : 255;
		return true;
	}

	// 解析一组 rgb()/rgba() 参数；alpha=true 表示 rgba()
	inline bool ParseRgbFunction(const std::wstring& text, size_t open, size_t close, bool alpha, Rgba& out)
	{
		const std::wstring body = text.substr(open + 1, close - open - 1);
		std::vector<double> values;
		size_t start = 0;
		for (size_t i = 0; i <= body.size(); ++i)
		{
			if (i != body.size() && body[i] != L',') continue;
			const std::wstring part = Trim(body.substr(start, i - start));
			if (part.empty()) return false;
			wchar_t* end = nullptr;
			const double value = wcstod(part.c_str(), &end);
			if (!end || *end != L'\0') return false;
			values.push_back(value);
			start = i + 1;
		}
		if (values.size() != (alpha ? 4u : 3u)) return false;
		for (int i = 0; i < 3; ++i)
		{
			if (values[static_cast<size_t>(i)] < 0.0 || values[static_cast<size_t>(i)] > 255.0)
				return false;
		}
		out.r = static_cast<uint8_t>(values[0] + 0.5);
		out.g = static_cast<uint8_t>(values[1] + 0.5);
		out.b = static_cast<uint8_t>(values[2] + 0.5);
		out.a = 255;
		if (alpha)
		{
			double a = values[3];
			if (a < 0.0) return false;
			if (a > 1.0 && a <= 255.0) a /= 255.0;
			if (a > 1.0) return false;
			out.a = static_cast<uint8_t>(a * 255.0 + 0.5);
		}
		return true;
	}

	// 整段解析：成功时 colors 按原文顺序排列；只要有一个字符不是色值/空白就失败
	inline bool ParseAll(const std::wstring& source, std::vector<Rgba>& colors)
	{
		colors.clear();
		const std::wstring text = Trim(source);
		if (text.empty()) return false;

		struct Token
		{
			Rgba color;
			bool prefixed{ false };
			bool threeDigits{ false };
		};
		std::vector<Token> tokens;

		size_t i = 0;
		while (i < text.size())
		{
			while (i < text.size() && IsSpace(text[i])) ++i;
			if (i >= text.size()) break;

			if (text[i] == L'#')
			{
				++i;
				const size_t start = i;
				while (i < text.size() && IsHexDigit(text[i])) ++i;
				if (i == start) return false;
				Token token;
				token.prefixed = true;
				const std::wstring digits = text.substr(start, i - start);
				token.threeDigits = digits.size() == 3;
				if (!ParseHexColor(digits, token.color)) return false;
				tokens.push_back(token);
				continue;
			}

			const bool isRgba = (i + 4 <= text.size()) && _wcsnicmp(text.c_str() + i, L"rgba", 4) == 0;
			const bool isRgb = !isRgba && (i + 3 <= text.size()) && _wcsnicmp(text.c_str() + i, L"rgb", 3) == 0;
			if ((isRgb || isRgba) && i + (isRgba ? 4u : 3u) < text.size()
				&& text[i + (isRgba ? 4u : 3u)] == L'(')
			{
				const size_t prefixLen = isRgba ? 4u : 3u;
				const size_t open = i + prefixLen;
				const size_t close = text.find(L')', open + 1);
				if (close == std::wstring::npos) return false;
				Token token;
				if (!ParseRgbFunction(text, open, close, isRgba, token.color)) return false;
				tokens.push_back(token);
				i = close + 1;
				continue;
			}

			// 裸 HEX：连续的 hex 字符合成一个 token
			const size_t start = i;
			while (i < text.size() && IsHexDigit(text[i])) ++i;
			if (i == start) return false;   // 逗号、句号、中文等都不是分隔符
			Token token;
			const std::wstring digits = text.substr(start, i - start);
			token.threeDigits = digits.size() == 3;
			if (!ParseHexColor(digits, token.color)) return false;
			tokens.push_back(token);
		}

		if (tokens.empty()) return false;
		// 单独一个不带 # 的 3 位 HEX 太像数字（666），不算颜色；多段颜色里出现才算
		if (tokens.size() == 1 && tokens.front().threeDigits && !tokens.front().prefixed) return false;

		colors.reserve(tokens.size());
		for (const Token& token : tokens) colors.push_back(token.color);
		return true;
	}

	// 整段恰好一个色值
	inline bool ParseToken(const std::wstring& text, uint32_t* outRgb = nullptr)
	{
		std::vector<Rgba> colors;
		if (!ParseAll(text, colors) || colors.size() != 1) return false;
		if (outRgb)
			*outRgb = (static_cast<uint32_t>(colors[0].r) << 16)
				| (static_cast<uint32_t>(colors[0].g) << 8)
				| static_cast<uint32_t>(colors[0].b);
		return true;
	}

	// 原文是 rgb()/rgba() 还是 hex —— 决定色块旁两行谁在上面
	inline bool IsRgbSource(const std::wstring& source)
	{
		size_t i = 0;
		while (i < source.size() && IsSpace(source[i])) ++i;
		auto letter = [&](size_t at, wchar_t lower) {
			return at < source.size() && towlower(source[at]) == static_cast<wint_t>(lower);
		};
		if (!letter(i, L'r') || !letter(i + 1, L'g') || !letter(i + 2, L'b')) return false;
		size_t j = i + 3;
		if (letter(j, L'a')) ++j;
		while (j < source.size() && IsSpace(source[j])) ++j;
		return j < source.size() && source[j] == L'(';
	}

	inline uint32_t ToRgb(const Rgba& c)
	{
		return (static_cast<uint32_t>(c.r) << 16) | (static_cast<uint32_t>(c.g) << 8)
			| static_cast<uint32_t>(c.b);
	}

	inline std::wstring FormatHex(uint32_t rgb)
	{
		wchar_t buf[16]{};
		swprintf_s(buf, L"#%02X%02X%02X",
			(int)((rgb >> 16) & 0xFF), (int)((rgb >> 8) & 0xFF), (int)(rgb & 0xFF));
		return buf;
	}

	inline std::wstring FormatRgb(uint32_t rgb)
	{
		wchar_t buf[32]{};
		swprintf_s(buf, L"rgb(%d, %d, %d)",
			(int)((rgb >> 16) & 0xFF), (int)((rgb >> 8) & 0xFF), (int)(rgb & 0xFF));
		return buf;
	}
}
