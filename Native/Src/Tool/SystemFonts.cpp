#include "pch.h"
#include "SystemFonts.h"
#include "../Setting.h"
#include "../TextInitials.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <unordered_set>

using namespace Microsoft::WRL;

namespace
{
	std::vector<SystemFonts::Entry> gFonts;
	bool gLoaded{ false };

	std::wstring readName(IDWriteLocalizedStrings* names, UINT32 index)
	{
		if (!names) return {};
		UINT32 len{ 0 };
		if (FAILED(names->GetStringLength(index, &len)) || len == 0) return {};
		std::wstring s(len + 1, L'\0');
		if (FAILED(names->GetString(index, s.data(), len + 1))) return {};
		s.resize(len);
		return s;
	}

	std::wstring readLocale(IDWriteLocalizedStrings* names, UINT32 index)
	{
		if (!names) return {};
		UINT32 len{ 0 };
		if (FAILED(names->GetLocaleNameLength(index, &len)) || len == 0) return {};
		std::wstring s(len + 1, L'\0');
		if (FAILED(names->GetLocaleName(index, s.data(), len + 1))) return {};
		s.resize(len);
		return s;
	}

	bool sameLocale(const std::wstring& a, const std::wstring& b)
	{
		return _wcsicmp(a.c_str(), b.c_str()) == 0;
	}

	// 按 prefer 里的语言顺序找本地化名；都没有就用第 0 个。
	std::wstring pickName(IDWriteLocalizedStrings* names,
		const std::vector<std::wstring>& prefer, bool* found = nullptr)
	{
		if (found) *found = false;
		if (!names) return {};
		const UINT32 count = names->GetCount();
		if (count == 0) return {};
		for (const auto& lang : prefer) {
			if (lang.empty()) continue;
			UINT32 index{ 0 };
			BOOL exists{ FALSE };
			if (SUCCEEDED(names->FindLocaleName(lang.c_str(), &index, &exists)) && exists) {
				auto s = readName(names, index);
				if (!s.empty()) {
					if (found) *found = true;
					return s;
				}
			}
		}
		// 有些老字体的 locale 字段不标准（空串 / 只有主语言），逐项比一次
		for (const auto& lang : prefer) {
			if (lang.empty()) continue;
			for (UINT32 i = 0; i < count; i++) {
				auto loc = readLocale(names, i);
				if (loc.empty()) continue;
				if (sameLocale(loc, lang)
					|| loc.size() >= 2 && lang.size() >= 2
					&& _wcsnicmp(loc.c_str(), lang.c_str(), 2) == 0) {
					auto s = readName(names, i);
					if (!s.empty()) {
						if (found) *found = true;
						return s;
					}
				}
			}
		}
		auto s = readName(names, 0);
		if (found) *found = !s.empty();
		return s;
	}

	std::vector<SystemFonts::Entry> buildList()
	{
		std::vector<SystemFonts::Entry> out;
		auto* d2d = Ling::D2D::getNoDevice();
		if (!d2d || !d2d->dwriteFactory) return out;

		ComPtr<IDWriteFontCollection> sys;
		if (FAILED(d2d->dwriteFactory->GetSystemFontCollection(sys.GetAddressOf(), FALSE)) || !sys)
			return out;

		std::wstring uiLang{ L"zh-CN" };
		if (auto* setting = Setting::get()) {
			auto lang = setting->getLang();
			if (!lang.empty()) uiLang = lang;
		}
		const std::vector<std::wstring> displayPref{ uiLang, L"zh-CN", L"en-US" };
		const std::vector<std::wstring> familyPref{ L"en-US", L"zh-CN", uiLang };

		const UINT32 count = sys->GetFontFamilyCount();
		out.reserve(count);
		std::unordered_set<std::wstring> seen;
		seen.reserve(count);

		for (UINT32 i = 0; i < count; i++) {
			ComPtr<IDWriteFontFamily> family;
			if (FAILED(sys->GetFontFamily(i, family.GetAddressOf())) || !family) continue;
			ComPtr<IDWriteLocalizedStrings> names;
			if (FAILED(family->GetFamilyNames(names.GetAddressOf())) || !names) continue;

			auto familyName = pickName(names.Get(), familyPref);
			if (familyName.empty() || familyName.front() == L'@') continue;
			auto display = pickName(names.Get(), displayPref);
			if (display.empty() || display.front() == L'@') display = familyName;

			std::wstring key{ familyName };
			for (auto& ch : key) ch = static_cast<wchar_t>(std::towlower(ch));
			if (!seen.insert(key).second) continue;
			auto initials = TextInitials::of(display);
			out.push_back({ std::move(familyName), std::move(display), std::move(initials) });
		}

		std::sort(out.begin(), out.end(), [](const SystemFonts::Entry& a, const SystemFonts::Entry& b) {
			int cmp = CompareStringOrdinal(a.display.c_str(), -1, b.display.c_str(), -1, TRUE);
			if (cmp == 0)
				cmp = CompareStringOrdinal(a.family.c_str(), -1, b.family.c_str(), -1, TRUE);
			return cmp == CSTR_LESS_THAN;
		});
		return out;
	}

	const SystemFonts::Entry* findCached(const std::wstring& family)
	{
		for (const auto& e : gFonts) {
			if (_wcsicmp(e.family.c_str(), family.c_str()) == 0) return &e;
		}
		return nullptr;
	}
}

const std::vector<SystemFonts::Entry>& SystemFonts::list()
{
	if (!gLoaded) {
		gLoaded = true;
		gFonts = buildList();
	}
	return gFonts;
}

std::wstring SystemFonts::displayOf(const std::wstring& family)
{
	// 属性栏上的字体框只显示当前族名，不应该为它把系统字体全枚举一遍
	if (gLoaded) {
		if (const auto* e = findCached(family)) return e->display;
	}
	return family;
}

std::wstring SystemFonts::defaultFamily()
{
	for (const wchar_t* candidate : { L"Microsoft YaHei", L"Microsoft YaHei UI", L"\u5FAE\u8F6F\u96C5\u9ED1",
			L"Segoe UI", L"Arial", L"Tahoma" }) {
		for (const auto& e : gFonts) {
			if (_wcsicmp(e.family.c_str(), candidate) == 0) return e.family;
			if (_wcsicmp(e.display.c_str(), candidate) == 0) return e.family;
		}
	}
	if (!gFonts.empty()) return gFonts.front().family;
	return L"Microsoft YaHei";
}
