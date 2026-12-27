#pragma once
#include <string>
#include <vector>
#include <cwctype>
#include "TranslateTypes.h"
#include "FastTextModel.h"
#include "FastText/include/fasttext_lid.h"

// 语种归一 / 原文粗检测 / 自动换向 / 语言对解析。
// 供 TranslateService（检测与换向）与 BergamotEngine（选离线语言对）共用。
namespace TranslateLangs {

	// app 语种码 → 离线模型用的基码：zh-CN→zh、zh-TW→zh_hant，其余（en/ru/ko/ja/fr/es/de）原样小写
	inline std::wstring baseCode(const std::wstring& lang)
	{
		if (_wcsicmp(lang.c_str(), L"zh-CN") == 0 || _wcsicmp(lang.c_str(), L"zh") == 0) return L"zh";
		if (_wcsicmp(lang.c_str(), L"zh-TW") == 0 || _wcsicmp(lang.c_str(), L"zh-Hant") == 0) return L"zh_hant";
		std::wstring s = lang;
		for (auto& c : s) c = (wchar_t)towlower(c);
		return s;
	}

	// 脚本计数（只数"字母类"字符：假名 / 谚文 / 汉字 / 西里尔 / 拉丁）
	struct Scripts {
		int kana{ 0 }, hangul{ 0 }, han{ 0 }, cyr{ 0 }, lat{ 0 };
		int letters() const { return kana + hangul + han + cyr + lat; }
	};

	inline Scripts countScripts(const std::wstring& text)
	{
		Scripts s;
		for (size_t i = 0; i < text.size(); i++) {
			wchar_t c = text[i];
			if (c >= 0xD800 && c <= 0xDBFF) { ++i; continue; }   // 非 BMP（emoji 等）不参与判断
			if (c >= 0x3040 && c <= 0x30FF) ++s.kana;
			else if ((c >= 0xAC00 && c <= 0xD7AF) || (c >= 0x1100 && c <= 0x11FF)) ++s.hangul;
			else if ((c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0xF900 && c <= 0xFAFF)) ++s.han;
			else if (c >= 0x0400 && c <= 0x04FF) ++s.cyr;
			else if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z')) ++s.lat;
		}
		return s;
	}

	// 拉丁字母语种的「明显是英语」粗判（保守，只用于自动方向的加分判断）：
	// 拉丁字母天生无法像假名/谚文那样一眼区分语种。以前这里一律返回 en，结果西语、法语、
	// 德语、葡语全被当成英语送去翻译（#261）。现在只在看到足够多的英语功能词时才敢猜 en；
	// 猜不出就返回空，让在线引擎用 auto 自己识别。离线模型没有 auto 档，另走 detectOffline。
	// 注意：这里刻意不使用英语里也常见的单字母（a / i）或 no 等单独定案，并要求英语功能词
	// 多于其它拉丁语种功能词，避免把「Hola, como estas」误判成英语。
	inline bool looksLikeEnglishLatin(const std::wstring& text)
	{
		for (wchar_t c : text) {
			// 绝大多数西欧语言的重音/变音字母，以及西语的倒问号/倒叹号：英语原文里基本不会出现
			if ((((c >= 0x00C0 && c <= 0x024F) || (c >= 0x1E00 && c <= 0x1EFF)) && iswalpha(c))
				|| c == 0x00BF || c == 0x00A1)
				return false;
		}
		static const wchar_t* const kEnglish[] = {
			L"the", L"an", L"and", L"are", L"is", L"was", L"were", L"be", L"been", L"being", L"have",
			L"has", L"had", L"do", L"does", L"did", L"you", L"your", L"yours", L"we", L"our",
			L"ours", L"they", L"their", L"theirs", L"he", L"him", L"his", L"she", L"her", L"hers",
			L"it", L"its", L"this", L"that", L"these", L"those", L"there", L"here", L"what",
			L"which", L"who", L"whom", L"whose", L"where", L"when", L"why", L"how", L"to",
			L"of", L"in", L"on", L"at", L"by", L"for", L"with", L"from", L"about", L"as",
			L"into", L"like", L"through", L"after", L"over", L"between", L"out", L"against",
			L"during", L"without", L"before", L"under", L"around", L"among", L"not", L"or",
			L"but", L"if", L"then", L"than", L"so", L"because", L"while", L"just", L"can",
			L"could", L"will", L"would", L"should", L"may", L"might", L"must", L"shall",
			L"all", L"any", L"each", L"every", L"some", L"such", L"only", L"also", L"very",
			L"too", L"more", L"most", L"much", L"many", L"please", L"thanks", L"thank",
			L"hello", L"goodbye", L"welcome", L"sorry", L"yes", L"ok", L"okay", L"my",
			L"good", L"morning", L"afternoon", L"evening", L"night", L"day", L"today",
			L"tomorrow", L"yesterday", L"friend", L"friends", L"love", L"need", L"want",
			L"know", L"think", L"make", L"take", L"get", L"see", L"say", L"tell", L"ask",
			L"help", L"work", L"home", L"time", L"world", L"life", L"people", L"man",
			L"woman", L"child",
		};
		// 常见拉丁语种的强特征功能词。只做「压低英语分」用，不拿它反向认定具体语种。
		// 已去掉重复词、带重音词（当前仅按 ASCII 分词）以及已列入 kEnglish 的词。
		static const wchar_t* const kOtherLatin[] = {
			L"hola", L"que", L"como", L"estas", L"estoy", L"eres", L"el", L"la", L"los", L"las",
			L"de", L"del", L"y", L"en", L"un", L"una", L"por", L"para", L"con", L"se",
			L"su", L"sus", L"lo", L"al", L"fue", L"son", L"pero", L"mas", L"muy", L"este",
			L"esta", L"esto", L"ese", L"esa", L"porque", L"cuando", L"donde", L"quien", L"tambien", L"bien",
			L"gracias", L"buenos", L"dias", L"buenas", L"tardes", L"noches", L"amigo", L"amiga", L"tengo", L"tienes",
			L"tiene", L"vamos", L"le", L"les", L"des", L"du", L"et", L"est", L"sont", L"pour",
			L"dans", L"qui", L"sur", L"pas", L"au", L"aux", L"ce", L"cette", L"ces", L"avec",
			L"vous", L"nous", L"je", L"tu", L"il", L"elle", L"mais", L"ou", L"comment", L"allez",
			L"bonjour", L"merci", L"tres", L"mon", L"ton", L"mes", L"tes", L"ses", L"leur", L"leurs",
			L"etre", L"avoir", L"fait", L"faire", L"plus", L"moins", L"aussi", L"comme", L"tout", L"tous",
			L"toutes", L"suis", L"sommes", L"c'est", L"der", L"die", L"das", L"und", L"ist", L"ich",
			L"nicht", L"ein", L"eine", L"einen", L"einem", L"mit", L"fur", L"auf", L"von", L"zu",
			L"den", L"dem", L"sich", L"es", L"als", L"auch", L"wie", L"wir", L"ihr", L"sie",
			L"er", L"im", L"bei", L"nach", L"aus", L"um", L"unter", L"vor", L"durch", L"gegen",
			L"werden", L"wird", L"wurde", L"sind", L"sein", L"haben", L"hat", L"habe", L"hast", L"kann",
			L"sehr", L"gut", L"danke", L"bitte", L"guten", L"morgen", L"tag", L"abend", L"nacht", L"hallo",
			L"nur", L"noch", L"schon", L"mal", L"hier", L"dort", L"dieser", L"diese", L"dieses", L"mein",
			L"meine", L"dein", L"deine", L"kein", L"keine", L"oder", L"aber", L"denn", L"weil", L"wenn",
			L"geht", L"ihnen", L"uma", L"uns", L"umas", L"os", L"nao", L"com", L"em", L"no",
			L"na", L"nos", L"nas", L"da", L"dos", L"foi", L"ser", L"estar", L"sao", L"coisa",
			L"coisas", L"boas", L"muito", L"muita", L"obrigado", L"obrigada", L"ola", L"bom", L"boa", L"tarde",
			L"noite", L"tudo", L"nada", L"tambem", L"ja", L"quando", L"onde", L"qual", L"quais", L"isso",
			L"aquilo", L"entao", L"estou", L"ik", L"jij", L"het", L"een", L"niet", L"van", L"dat",
			L"zijn", L"op", L"te", L"voor", L"met", L"maar", L"ook", L"aan", L"dan", L"geen",
			L"kan", L"moet", L"wil", L"hebben", L"heeft", L"worden", L"wordt", L"ben", L"bent", L"waren",
			L"gaat", L"gaan", L"kom", L"komen", L"goedemorgen", L"dank", L"bedankt", L"hoe", L"wat", L"waar",
			L"wanneer", L"waarom", L"ciao", L"sono", L"come", L"stai", L"bene", L"grazie", L"buongiorno", L"buonasera",
		};
		auto inList = [](const wchar_t* const* list, size_t n, const std::wstring& word) {
			for (size_t i = 0; i < n; ++i)
				if (_wcsicmp(word.c_str(), list[i]) == 0) return true;
			return false;
		};
		int en = 0, other = 0;
		std::wstring word;
		auto flush = [&]() {
			if (word.size() >= 2) {
				const bool isEnglish = inList(kEnglish, sizeof(kEnglish) / sizeof(kEnglish[0]), word);
				if (isEnglish) ++en;
				// "an" 同时也是德语介词；已在英语表里的词不再计给其它拉丁语种，
				// 否则 "Please select an option:" 会被判成 en=1 / other=1 而退回 auto。
				if (!isEnglish && inList(kOtherLatin, sizeof(kOtherLatin) / sizeof(kOtherLatin[0]), word))
					++other;
			}
			word.clear();
		};
		for (wchar_t c : text) {
			if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
			if (c >= L'a' && c <= L'z') word.push_back(c);
			else flush();
		}
		flush();
		return en >= 1 && en > other;
	}

	// —— 离线模式的拉丁语种识别 ——
	// 在线服务有服务端 auto 检测，不需要本地猜；离线模型只接受具体语种，必须给出一个源语。
	// 使用随离线语言包下载的 fastText lid.176.ftz 模型（compact-fasttext 纯 C 推理实现），
	// 对拉丁字母语种做字符 n-gram 分类，避免把德语、西语等一律当成英语。
	inline std::string utf8FromWide(const std::wstring& text)
	{
		std::string out;
		out.reserve(text.size() * 3);
		for (size_t i = 0; i < text.size(); ++i) {
			unsigned cp = (unsigned)text[i];
			if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < text.size()) {
				const unsigned lo = (unsigned)text[i + 1];
				if (lo >= 0xDC00 && lo <= 0xDFFF) {
					cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
					++i;
				}
				else cp = 0xFFFD;
			}
			else if (cp >= 0xDC00 && cp <= 0xDFFF) cp = 0xFFFD;
			if (cp < 0x80) out.push_back((char)cp);
			else if (cp < 0x800) {
				out.push_back((char)(0xC0 | (cp >> 6)));
				out.push_back((char)(0x80 | (cp & 0x3F)));
			}
			else if (cp < 0x10000) {
				out.push_back((char)(0xE0 | (cp >> 12)));
				out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
				out.push_back((char)(0x80 | (cp & 0x3F)));
			}
			else {
				out.push_back((char)(0xF0 | (cp >> 18)));
				out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
				out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
				out.push_back((char)(0x80 | (cp & 0x3F)));
			}
		}
		return out;
	}

	// 离线模式：脚本可辨的直接用脚本结果；拉丁语种用 fastText 模型识别。
	inline std::wstring detectImpl(const std::wstring& text, bool latinAsEnglish);

	inline std::wstring detectOffline(const std::wstring& text)
	{
		const std::wstring d = detectImpl(text, false);
		if (!d.empty()) return d;
		if (countScripts(text).lat <= 0) return L"";
		if (!FastTextModel::ensureLoaded())
			return looksLikeEnglishLatin(text) ? L"en" : L"";
		const std::string utf8 = utf8FromWide(text);
		FTLIDResult r{};
		if (ftlid_detect(utf8.c_str(), (int32_t)utf8.size(), &r) != 0 || r.num_languages <= 0)
			return looksLikeEnglishLatin(text) ? L"en" : L"";
		std::wstring lang;
		for (const char* p = r.languages[0].lang_code; p && *p; ++p)
			lang.push_back((wchar_t)(unsigned char)*p);
		if (lang == L"zh") return L"zh-CN";
		if (lang == L"nb" || lang == L"nn") return L"no";
		return lang;
	}

	// 粗粒度原文检测（保守版）：
	//   假名→ja；谚文→ko；西里尔多于拉丁→ru；**汉字过半**→zh-CN；
	//   拉丁字母只在「明显是英语」时→en，其余返回空（交给在线服务的 auto，不再硬认成 en）。
	// 注意"按比例"判：早先是"见一个汉字就算中文"，中英混排里夹一个汉字就会把整段判成中文。
	inline std::wstring detectImpl(const std::wstring& text, bool latinAsEnglish)
	{
		const auto s = countScripts(text);
		if (s.letters() <= 0) return L"";
		if (s.kana > 0) return L"ja";                    // 假名是日文强特征（中文文本不会出现）
		if (s.hangul > 0) return L"ko";                  // 谚文同理
		if (s.cyr > 0 && s.cyr > s.lat) return L"ru";
		if (s.han * 2 >= s.letters()) return L"zh-CN";   // 汉字过半才算中文
		if (s.lat > 0)
			return (latinAsEnglish || looksLikeEnglishLatin(text)) ? L"en" : L"";
		return L"zh-CN";
	}

	inline std::wstring detect(const std::wstring& text)
	{
		return detectImpl(text, false);
	}

	// 该语种脚本占全文"字母"的比例（0~1）：用来判"整段基本就是某种语言"（换向门限 85%）。
	// 拉丁语系（en/fr/de/es）脚本相同、分不出来，只能按"拉丁占比"算。
	inline float langShare(const std::wstring& lang, const std::wstring& text)
	{
		const auto s = countScripts(text);
		if (s.letters() <= 0) return 0.f;
		const float n = (float)s.letters();
		if (isChineseLang(lang)) return (float)s.han / n;
		if (_wcsicmp(lang.c_str(), L"ja") == 0) return (float)(s.kana + s.han) / n;
		if (_wcsicmp(lang.c_str(), L"ko") == 0) return (float)s.hangul / n;
		if (_wcsicmp(lang.c_str(), L"ru") == 0) return (float)s.cyr / n;
		return (float)s.lat / n;
	}

	// 这段文字是否"已经是目标语"。只在脚本能可靠区分时才敢答"是"：
	// 目标为中日韩（看汉字/假名/谚文）时，混排里这些脚本一眼可辨；
	// 目标若是拉丁语系（en/fr/de 脚本相同，无法区分），一律返回 false —— 照常送翻。
	inline bool isSameLang(const std::wstring& lang, const std::wstring& text,
		const std::wstring* detected = nullptr)
	{
		if (lang.empty()) return false;
		const bool cjk = isChineseLang(lang) || _wcsicmp(lang.c_str(), L"ja") == 0
			|| _wcsicmp(lang.c_str(), L"ko") == 0;
		if (!cjk) return false;
		const std::wstring d = detected ? *detected : detect(text);
		if (d.empty()) return false;
		if (isChineseLang(lang) && isChineseLang(d)) return true;   // 简繁同族都算
		return _wcsicmp(d.c_str(), lang.c_str()) == 0;
	}

	// 简体↔繁体：同为中文，但一简一繁（基码 zh / zh_hant 不同）。
	// 这属于**字形转换**，不是翻译：离线模型只有 X↔en 的翻译对（见 TranslateModelManager
	// 的 models 清单，上游没有 zh↔zh_hant），交给引擎只会绕英语枢轴把句子重译一遍。
	inline bool isZhScriptPair(const std::wstring& src, const std::wstring& tgt)
	{
		const auto s = baseCode(src), t = baseCode(tgt);
		const bool sz = (s == L"zh" || s == L"zh_hant");
		const bool tz = (t == L"zh" || t == L"zh_hant");
		return sz && tz && s != t;
	}

	// 自动换向：源为空/auto 时用检测结果补上；之后若源与目标同语种，把目标换到对侧（中↔英）。
	// 拉丁字母语种无法从脚本可靠区分：在线服务除「明显是英语」外源保持 auto，交给服务端识别。
	// 离线模型没有 auto 档，另用 detectOffline 的 fastText 模型检测得到具体语种。
	// 默认配置是 auto→en，选中英文文本时正好会命中"en→en"，这里换成 en→zh-CN。
	// offlineDetect：仅离线模型用，启用离线拉丁语种检测。在线服务必须保持 false。
	// keepTarget：用户明确选了目标语言时置 true —— 自动补源语可以，但绝不改目标，
	// 即使检测出源语和目标相同（中翻中 / 英译英）也保持目标不变。
	inline void resolveDirection(std::wstring& src, std::wstring& tgt, const std::wstring& text,
		bool offlineDetect = false, bool keepTarget = false)
	{
		if (src.empty() || _wcsicmp(src.c_str(), L"auto") == 0) {
			auto d = offlineDetect ? detectOffline(text) : detect(text);
			if (!d.empty()) src = d;
		}
		// 用户显式指定的源语与原文明显对不上时，按检测结果纠正源语。
		// 语向是「快捷翻译」和截图翻译共用的：设成"中文→英文"之后拿一张英文截图来翻，
		// 请求就是 zh→en，引擎把英文原样还回来 —— 表现成"点了翻译还是英文"。
		// 判据用脚本占比（不是"见一个字母就算"）：该语言的脚本几乎不出现（<15%）才算对不上，
		// 中英混排、专有名词、代码片段都不会被误纠正。
		else if (countScripts(text).letters() >= 8 && langShare(src, text) < 0.15f) {
			const std::wstring d = offlineDetect ? detectOffline(text) : detect(text);
			if (!d.empty()) src = d;
		}
		// 目标语言选「自动检测」：中文 → 英文；英文 → 中文；其余默认英文。
		// 源仍是 auto（拉丁字母语种没认出来）时：以前靠误判的 en 落到 zh-CN，现在显式保留
		// 这个「非中文→中文」的默认自动方向，不再经过一次错误的 en→zh。
		if (tgt.empty() || _wcsicmp(tgt.c_str(), L"auto") == 0) {
			if (isChineseLang(src)) tgt = L"en";
			else if (_wcsicmp(src.c_str(), L"en") == 0) tgt = L"zh-CN";
			else if (_wcsicmp(src.c_str(), L"auto") == 0) tgt = L"zh-CN";
			else tgt = L"en";
		}
		// 仍为 auto（未能识别语种）：不切换目标，交由在线引擎自动识别
		if (src.empty() || _wcsicmp(src.c_str(), L"auto") == 0) return;
		// 源与目标撞车（默认 auto→en 遇到英文即 en→en）：只有当整段"确实基本就是目标语"时才换向，
		// 否则保持用户设的目标不动 —— 中英混排里夹几个英文字母不该把 zh→en 翻成 en→zh。
		if (!keepTarget
			&& _wcsicmp(src.c_str(), tgt.c_str()) == 0 && langShare(tgt, text) >= 0.85f)
			tgt = isChineseLang(tgt) ? L"en" : L"zh-CN";
	}

	// 需要的语言对（pairId）：1 个 = 直译；2 个 = 以英语为枢轴的接力翻译
	inline std::vector<std::wstring> pairIds(const std::wstring& src, const std::wstring& tgt)
	{
		auto s = baseCode(src), t = baseCode(tgt);
		if (s.empty() || t.empty() || s == t) return {};
		if (t == L"en") return { s + L"-en" };
		if (s == L"en") return { L"en-" + t };
		return { s + L"-en", L"en-" + t };
	}

} // namespace TranslateLangs
