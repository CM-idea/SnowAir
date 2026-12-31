#pragma once
#include <string>
#include <vector>
#include <functional>

// 在线翻译引擎（微软 / 谷歌 / Yandex / 有道 / B站 Index-Translate 的 LLM 接口）
// + 离线 Bergamot。
namespace TranslateProvider {
	inline constexpr const wchar_t* Offline = L"offline";
	inline constexpr const wchar_t* Microsoft = L"microsoft";
	inline constexpr const wchar_t* Google = L"google";
	inline constexpr const wchar_t* Yandex = L"yandex";
	inline constexpr const wchar_t* Youdao = L"youdao";
	// Index-Translate（B站官方）免费公网 API（OpenAI 兼容、匿名可用）
	inline constexpr const wchar_t* Index = L"index";
}

// 翻译设置页 / 快捷翻译共用的服务显示顺序，避免两处各维护一份（新增或移除引擎时只改这里）
struct TranslateProviderItem {
	const wchar_t* id;
	const wchar_t* labKey;
};
inline constexpr TranslateProviderItem kTranslateProviders[] = {
	{ TranslateProvider::Youdao,    L"setting.fnTransYoudao"  },
	{ TranslateProvider::Index,     L"setting.fnTransIndex"   },
	{ TranslateProvider::Microsoft, L"setting.fnTransMs"      },
	{ TranslateProvider::Yandex,    L"setting.fnTransYandex"  },
	{ TranslateProvider::Google,    L"setting.fnTransGoogle"  },
	{ TranslateProvider::Offline,   L"setting.fnTransOffline" },
};
inline constexpr int kTranslateProviderCount = (int)(sizeof(kTranslateProviders) / sizeof(kTranslateProviders[0]));

// 快捷翻译 / 功能设置共用的一组主流语种（按默认展示顺序排列）。
// 代码沿用通用语种码：zh-CN / zh-TW 与既有设置值兼容。
// ★ 这里列的是「在线服务普遍支持」的全量主流语种：在线服务链（有道 > Index > 微软 >
//   Yandex > 谷歌）里只要有一家认这个码就能翻；离线 Bergamot 只覆盖其中一部分
//   （见 TranslateModelManager::allPacks），选到没装语言包的方向会自动回退到在线。
struct TranslateLangItem {
	const wchar_t* code;
	const wchar_t* labelKey;   // Lang 键
};

inline constexpr TranslateLangItem kPopularLangs[] = {
	{ L"zh-CN", L"setting.fnLangZh"     },
	{ L"zh-TW", L"setting.fnLangZhHant" },
	{ L"en",    L"setting.fnLangEn"     },
	{ L"ja",    L"setting.fnLangJa"     },
	{ L"ko",    L"setting.fnLangKo"     },
	{ L"ru",    L"setting.fnLangRu"     },
	{ L"fr",    L"setting.fnLangFr"     },
	{ L"de",    L"setting.fnLangDe"     },
	{ L"es",    L"setting.fnLangEs"     },
	{ L"pt",    L"setting.fnLangPt"     },
	{ L"it",    L"setting.fnLangIt"     },
	{ L"ar",    L"setting.fnLangAr"     },
	{ L"th",    L"setting.fnLangTh"     },
	{ L"vi",    L"setting.fnLangVi"     },
	{ L"id",    L"setting.fnLangId"     },
	{ L"ms",    L"setting.fnLangMs"     },
	{ L"tr",    L"setting.fnLangTr"     },
	{ L"nl",    L"setting.fnLangNl"     },
	{ L"pl",    L"setting.fnLangPl"     },
	{ L"uk",    L"setting.fnLangUk"     },
	{ L"fa",    L"setting.fnLangFa"     },
	{ L"hi",    L"setting.fnLangHi"     },
};

inline constexpr int kPopularLangCount = (int)(sizeof(kPopularLangs) / sizeof(kPopularLangs[0]));

// 是否为中文代码（简/繁）
inline bool isChineseLang(const std::wstring& code)
{
	return code.size() >= 2
		&& (code[0] == L'z' || code[0] == L'Z')
		&& (code[1] == L'h' || code[1] == L'H');
}

struct TranslateRequest {
	std::wstring text;
	std::wstring sourceLang{ L"auto" };
	std::wstring targetLang{ L"zh-CN" };
	std::wstring provider;
	std::wstring tone;         // 微软翻译语气：standard / informal / formal（空 = 默认）
	// 用户明确选了目标语言时锁死它：resolveDirection 不再按检测结果自动换向
	// （中→中 / 英→英 也保留用户选的目标，不擅自翻到对侧）。auto 目标下仍自动判定。
	bool lockTarget{ false };
};

struct TranslateResult {
	bool ok{ false };
	bool partial{ false };   // ok=true 但部分行翻译失败（失败行保留原文）
	std::wstring text;
	std::wstring detectedSourceLang;
	std::wstring providerUsed;
	std::wstring error;
};

using TranslateCallback = std::function<void(const TranslateResult&)>;
