#include "pch.h"
#include "TranslateService.h"
#include "TranslateLangs.h"
#include "TranslateModelManager.h"
#include "FreeWebTranslate.h"
#include "BergamotEngine.h"
#include "../Setting.h"
#include <thread>
#include <algorithm>
#include <future>

namespace {
// 这台机器上离线引擎能不能翻这个方向：所需的语言对（可能是 en 枢轴的两段）都装齐了才算
bool offlineCanServe(const std::wstring& sourceLang, const std::wstring& targetLang)
{
	return TranslateModelManager::instance().canServeOffline(sourceLang, targetLang);
}

// 没有可翻译自然语言的行：纯数字/标点/空白、过短的字母串（tmg / php / OK 等）、
// 单个路径/URL/标识符样式的词、全大写缩写（HTTP / JSON 等）。
// 这类行保留原文即可，不计入翻译失败。
bool lineHasNoTranslatableText(const std::wstring& s, const std::wstring& targetLang)
{
	const auto scripts = TranslateLangs::countScripts(s);
	if (scripts.letters() == 0) return true;
	if (!isChineseLang(targetLang)) return false;
	if (scripts.letters() < 4) return true;
	bool hasSpace = false, hasLower = false, hasUpper = false;
	for (wchar_t c : s) {
		if (iswspace(c)) hasSpace = true;
		else if (c >= L'a' && c <= L'z') hasLower = true;
		else if (c >= L'A' && c <= L'Z') hasUpper = true;
	}
	if (hasSpace) return false;
	static const std::wstring kCodeChars = L"/\\._:@#?&=%<>{}[]()~`-+";
	if (s.find_first_of(kCodeChars) != std::wstring::npos) return true;
	return hasUpper && !hasLower;
}

// 目标语是中文、原文含可翻译的自然语言，但译文一个汉字都没有：判定为翻译失败，
// 交给服务链里的下一个引擎；批量里有一行这样也要退回逐行重试。
bool translationMissingChinese(const std::wstring& source, const std::wstring& translated,
	const std::wstring& targetLang)
{
	if (!isChineseLang(targetLang)) return false;
	if (lineHasNoTranslatableText(source, targetLang)) return false;
	return TranslateLangs::countScripts(translated).han == 0;
}

// 简繁字形转换：走系统 NLS（LCMapStringEx），零数据、零体积、不联网。
// 上游模型库只有 X↔en 的翻译对（models/zh-en、models/zh_hant-en），没有 zh↔zh_hant，
// 所以简繁只能用字形对照，不能交给翻译引擎。
std::wstring mapZhScript(const std::wstring& text, bool toTraditional)
{
	if (text.empty()) return text;
	const DWORD flags = toTraditional ? LCMAP_TRADITIONAL_CHINESE : LCMAP_SIMPLIFIED_CHINESE;
	const int need = LCMapStringEx(L"zh-CN", flags, text.data(), (int)text.size(),
		nullptr, 0, nullptr, nullptr, 0);
	if (need <= 0) return text;
	std::wstring out((size_t)need, L'\0');
	const int got = LCMapStringEx(L"zh-CN", flags, text.data(), (int)text.size(),
		out.data(), need, nullptr, nullptr, 0);
	if (got <= 0) return text;
	out.resize((size_t)got);
	return out;
}
}

TranslateService& TranslateService::instance()
{
	static TranslateService inst;
	return inst;
}

std::wstring TranslateService::resolveProvider(const std::wstring& preferred)
{
	std::wstring p = preferred;
	if (p.empty()) p = Setting::get()->getTranslateProvider();
	if (p.empty()) p = TranslateProvider::Youdao;
	std::wstring lower = p;
	for (auto& c : lower) c = (wchar_t)towlower(c);
	// 老配置里可能残留已移除的服务名，统一回落到默认在线引擎
	if (_wcsicmp(lower.c_str(), TranslateProvider::Youdao) == 0) return TranslateProvider::Youdao;
	if (_wcsicmp(lower.c_str(), TranslateProvider::Index) == 0) return TranslateProvider::Index;
	if (_wcsicmp(lower.c_str(), TranslateProvider::Microsoft) == 0) return TranslateProvider::Microsoft;
	if (_wcsicmp(lower.c_str(), TranslateProvider::Yandex) == 0) return TranslateProvider::Yandex;
	if (_wcsicmp(lower.c_str(), TranslateProvider::Google) == 0) return TranslateProvider::Google;
	if (_wcsicmp(lower.c_str(), TranslateProvider::Offline) == 0) return TranslateProvider::Offline;
	return TranslateProvider::Youdao;
}

// 服务链：用户选的服务优先；其后按「有道 > Index > 微软 > Yandex > 谷歌 > 离线」回退。
// 各引擎失败后依次尝试链上的下一个；离线只在当前方向的语言包可用时加入。
std::vector<std::wstring> TranslateService::providerChain(const std::wstring& preferred,
	const std::wstring& sourceLang, const std::wstring& targetLang)
{
	std::vector<std::wstring> chain;
	std::wstring first = resolveProvider(preferred);
	const bool offlineFirst = _wcsicmp(first.c_str(), TranslateProvider::Offline) == 0;
	const bool offlineUsable = offlineCanServe(sourceLang, targetLang);
	// 用户明确选了离线：方向装齐了就只走离线（隐私/断网，也不用为每行等在线超时）。
	// 这个方向的语言包没装时不把离线放在链首 —— 它必然失败，直接改走在线。
	if (offlineFirst) {
		if (offlineUsable) return { first };
		first = TranslateProvider::Youdao;
	}
	auto push = [&chain](const std::wstring& p) {
		for (auto& c : chain) if (_wcsicmp(c.c_str(), p.c_str()) == 0) return;
		chain.push_back(p);
	};
	push(first);
	push(TranslateProvider::Youdao);
	push(TranslateProvider::Index);
	push(TranslateProvider::Microsoft);
	push(TranslateProvider::Yandex);
	push(TranslateProvider::Google);
	if (offlineUsable) push(TranslateProvider::Offline);
	return chain;
}

TranslateResult TranslateService::translateOnce(const TranslateRequest& req)
{
	// 简↔繁：离线这一档用本地字形转换（上游没有 zh↔zh_hant 模型，交给引擎只会绕英语重译）。
	// 在线服务是词语级转换（后台→後臺、头发→頭髮），比本地逐字表准，所以那里照常发请求。
	// （源码语可能是 auto，这里先补上再判）
	if (resolveProvider(req.provider) == TranslateProvider::Offline) {
		std::wstring src = req.sourceLang, tgt = req.targetLang;
		TranslateLangs::resolveDirection(src, tgt, req.text, true, req.lockTarget);
		// 只有走到离线这一档才本地转（在线服务是词语级转换，比本地逐字表准）
		if (TranslateLangs::isZhScriptPair(src, tgt)) {
			TranslateResult r;
			r.ok = true;
			r.detectedSourceLang = src;
			r.providerUsed = TranslateProvider::Offline;
			r.text = mapZhScript(req.text, TranslateLangs::baseCode(tgt) == L"zh_hant");
			return r;
		}
		// 离线模型没有 auto 输入：调用方（含直接调 translateOnce 的路径）可能仍传 auto，
		// 这里按离线本地检测补成具体语种；在线请求原样保留 auto。
		TranslateRequest eff = req;
		eff.sourceLang = src;
		eff.targetLang = tgt;
		return BergamotEngine::translateSync(eff);
	}

	// 在线引擎是异步回调，这里同步等它回来（调用方本来就在工作线程上）
	std::promise<TranslateResult> prom;
	auto fut = prom.get_future();
	FreeWebTranslate::translate(req, [&prom](const TranslateResult& tr) { prom.set_value(tr); });
	return fut.get();
}

TranslateResult TranslateService::runChain(const TranslateRequest& base, std::vector<std::wstring>& chain)
{
	if (base.text.empty()) {
		TranslateResult r;
		r.ok = true;
		r.providerUsed = resolveProvider(base.provider);
		return r;
	}
	TranslateResult last;
	for (size_t i = 0; i < chain.size(); i++) {
		TranslateRequest r = base;
		r.provider = chain[i];
		auto res = translateOnce(r);
		if (res.ok && translationMissingChinese(base.text, res.text, base.targetLang)) {
			res.ok = false;
			res.error = L"翻译结果未包含目标文字";
		}
		if (res.ok) {
			// 命中的服务提到链首：多段翻译时后续分段直接用它，不再从头逐级试
			std::rotate(chain.begin(), chain.begin() + i, chain.begin() + i + 1);
			return res;
		}
		last = res;
	}
	return last;
}

void TranslateService::translate(const TranslateRequest& req, TranslateCallback cb)
{
	if (req.text.empty()) {
		TranslateResult out;
		out.ok = true;
		out.providerUsed = resolveProvider(req.provider);
		if (cb) cb(out);
		return;
	}
	translateSegments(std::vector<std::wstring>{ req.text }, req, cb);
}

void TranslateService::translateSegments(const std::vector<std::wstring>& segments,
	const TranslateRequest& base, TranslateCallback cb)
{
	if (segments.empty()) {
		TranslateResult r;
		r.ok = true;
		r.providerUsed = resolveProvider(base.provider);
		if (cb) cb(r);
		return;
	}

	std::thread([segments, base, cb]() {
		// 离线模型只有具体语种的方向，没有 auto 输入：用户选离线时用本地词表识别拉丁语种
		// （德/法/西/葡/意/荷/波/捷，识别不出才回退 en）；在线服务必须保留 auto，
		// 让服务端自己识别西语/法语/德语等（#261）。
		const bool preferOffline = _wcsicmp(
			resolveProvider(base.provider).c_str(), TranslateProvider::Offline) == 0;
		// 先按**整段文本**定"整块"方向（比分段各自判更准）：源是 auto 就检测补上；
		// 整块已经是目标语时自动换向（治"选中的英文配目标 en，等于没翻"的老问题）。
		std::wstring joined;
		for (auto& s : segments) {
			if (!joined.empty()) joined += L'\n';
			joined += s;
		}
		const bool srcAuto = base.sourceLang.empty()
			|| _wcsicmp(base.sourceLang.c_str(), L"auto") == 0;
		TranslateRequest req = base;
		TranslateLangs::resolveDirection(req.sourceLang, req.targetLang, joined, preferOffline,
			base.lockTarget);

		// 简繁对：在线服务的转换是词语级的（后台→後臺、头发→頭髮），比本地逐字表准，
		// 所以只有"离线"这一档才在本地转；选在线就照常发给在线服务做转换。
		const bool zhScriptPair = TranslateLangs::isZhScriptPair(req.sourceLang, req.targetLang);
		if (zhScriptPair && resolveProvider(base.provider) == TranslateProvider::Offline) {
			const bool toTrad = TranslateLangs::baseCode(req.targetLang) == L"zh_hant";
			TranslateResult r;
			r.ok = true;
			r.detectedSourceLang = req.sourceLang;
			r.providerUsed = TranslateProvider::Offline;
			for (size_t i = 0; i < segments.size(); i++) {
				std::wstring line = mapZhScript(segments[i], toTrad);
				for (auto& c : line) {
					if (c == L'\r' || c == L'\n') c = L' ';
				}
				if (i) r.text += L'\n';
				r.text += line;
			}
			if (cb) cb(r);
			return;
		}

		auto chain = providerChain(base.provider, req.sourceLang, req.targetLang);

		TranslateResult r;
		r.ok = true;
		r.providerUsed = resolveProvider(base.provider);
		size_t okCount = 0;
		std::wstring lastErr;
		enum class LineAction { Keep, Translate };
		struct LinePlan {
			LineAction action{ LineAction::Translate };
			std::wstring sourceLang;
		};
		std::vector<LinePlan> plans(segments.size());
		// 简繁对不走"已是目标语就保留"：目标繁体、原文简体时，isSameLang 会把两者
		// 当成同族直接保留原文（表现就是"简→繁出来的还是简体"）。
		for (size_t i = 0; i < segments.size(); i++) {
			// 没有可翻译的自然语言（纯数字/标点、过短字母串、路径/URL/缩写等），直接保留原文。
			// 这类行有些模型会返回空串，之前会被误判成「翻译失败」并弹部分行失败提示。
			if (lineHasNoTranslatableText(segments[i], req.targetLang)) {
				plans[i].action = LineAction::Keep;
				okCount++;
				continue;
			}
			const bool hasHan = TranslateLangs::countScripts(segments[i]).han > 0;
			// 源语种自动时本来就按行检测；用户锁定目标时，源语种即使是显式设置的，
			// 也要检测一下该行是否已经是目标语，避免把同语种行交给会"换向"的旧逻辑。
			const bool needDetect = srcAuto || base.lockTarget;
			const std::wstring detected = needDetect
				? (preferOffline ? TranslateLangs::detectOffline(segments[i])
					: TranslateLangs::detect(segments[i]))
				: std::wstring();
			// 已是目标语的行原样保留，不送翻译。
			if (!zhScriptPair && TranslateLangs::isSameLang(
				req.targetLang, segments[i], needDetect ? &detected : nullptr)) {
				plans[i].action = LineAction::Keep;
				okCount++;
				continue;
			}
			// 用户锁定了目标语言：英→英这种非 CJK 的同语种行也不得自动换向到对侧。
			// （中文目标上面的 isSameLang 已覆盖；这里补拉丁字母语种的严格目标语义。）
			if (base.lockTarget && !zhScriptPair && !detected.empty()
				&& _wcsicmp(detected.c_str(), req.targetLang.c_str()) == 0) {
				plans[i].action = LineAction::Keep;
				okCount++;
				continue;
			}
			LinePlan& plan = plans[i];
			plan.sourceLang = req.sourceLang;
			// 自动检测时按行定源语；显式指定源语时尊重用户设置。
			if (srcAuto) {
				// 即使整段被粗判成英语，逐行仍以各行自己的结果为准；认不出的拉丁语种
				// 保持 auto，不能继承整段的 en（否则一张截图里夹一行西语又会被当成英语）。
				// 离线模型不接受 auto 输入：整段已判定的语种作为可靠回退。某一行只有专名或
				// 数字而未能匹配词表时，不应将该行恢复为 auto，否则离线翻译方向会失效。
				if (!detected.empty()) plan.sourceLang = detected;
				else if (preferOffline && !req.sourceLang.empty()
					&& _wcsicmp(req.sourceLang.c_str(), L"auto") != 0)
					plan.sourceLang = req.sourceLang;
				else plan.sourceLang = L"auto";
				if (!detected.empty() && !hasHan
					&& _wcsicmp(detected.c_str(), req.targetLang.c_str()) == 0) {
					plan.action = LineAction::Keep;
					okCount++;
					continue;
				}
			}
			// 拉丁字母占多、又夹汉字的行会被判成 en；目标也是 en 时按中文处理。
			if (srcAuto && hasHan && _wcsicmp(plan.sourceLang.c_str(), req.targetLang.c_str()) == 0)
				plan.sourceLang = L"zh-CN";
		}

		std::vector<std::wstring> translated(segments.size());
		for (size_t i = 0; i < segments.size(); i++)
			if (plans[i].action == LineAction::Keep) translated[i] = segments[i];

		for (size_t i = 0; i < segments.size();) {
			if (plans[i].action == LineAction::Keep) {
				i++;
				continue;
			}
			// 连续的、同源语的行合成一批；批量失败或行数对不上时退回逐行。
			size_t end = i;
			size_t chars = 0;
			while (end < segments.size() && plans[end].action == LineAction::Translate
				&& plans[end].sourceLang == plans[i].sourceLang && end - i < 20) {
				if (end > i && chars + segments[end].size() > 4000) break;
				chars += segments[end].size();
				end++;
			}

			// 这一批里已经拿到可用译文的行。批量结果里个别行没带目标文字时，
			// 只逐行重试那几行，不再把整批有效译文一起丢掉（否则会莫名其妙退回原文）。
			std::vector<bool> done(end - i, false);
			if (end - i > 1) {
				std::wstring text;
				for (size_t k = i; k < end; k++) {
					if (!text.empty()) text += L'\n';
					text += segments[k];
				}
				TranslateRequest one = req;
				one.sourceLang = plans[i].sourceLang;
				one.text = text;
				auto tr = runChain(one, chain);
				if (tr.ok) {
					std::vector<std::wstring> lines;
					// 只认非空行：模型偶尔在开头/结尾或行间多吐空行，
					// 不能因为空行就把整批判成「行数对不上」。
					auto pushLine = [&lines](std::wstring line) {
						if (!line.empty() && line.back() == L'\r') line.pop_back();
						for (wchar_t c : line) {
							if (!iswspace(c)) { lines.push_back(std::move(line)); break; }
						}
					};
					size_t start = 0;
					for (size_t pos = 0; pos <= tr.text.size(); pos++) {
						if (pos != tr.text.size() && tr.text[pos] != L'\n') continue;
						pushLine(tr.text.substr(start, pos - start));
						start = pos + 1;
					}
					if (lines.size() == end - i) {
						for (size_t k = i; k < end; k++) {
							const std::wstring& line = lines[k - i];
							if (translationMissingChinese(segments[k], line, req.targetLang)) continue;
							translated[k] = line;
							done[k - i] = true;
							okCount++;
						}
						r.providerUsed = tr.providerUsed;
					}
				}
			}
			// 批量没覆盖到的行（整批失败 / 行数对不上 / 个别行没带目标文字）逐行重试
			for (size_t k = i; k < end; k++) {
				if (done[k - i]) continue;
				TranslateRequest one = req;
				one.sourceLang = plans[k].sourceLang;
				one.text = segments[k];
				auto tr = runChain(one, chain);
				if (tr.ok) {
					translated[k] = tr.text;
					r.providerUsed = tr.providerUsed;
					okCount++;
				}
				else {
					translated[k] = segments[k];
					if (lastErr.empty()) lastErr = tr.error.empty() ? L"未知错误" : tr.error;
				}
			}
			i = end;
		}

		for (size_t i = 0; i < segments.size(); i++) {
			std::wstring line = std::move(translated[i]);
			// 每段译文只占一行，调用方按 '\n' 与识别框一一对应。
			for (auto& c : line) {
				if (c == L'\r' || c == L'\n') c = L' ';
			}
			if (i) r.text += L'\n';
			r.text += line;
		}
		// 全失败 → 报失败（面板退回显示原文 + 红条）；部分失败 → 出结果，另给个提示
		if (okCount == 0) {
			r.ok = false;
			r.error = lastErr;
		}
		else if (!lastErr.empty()) {
			r.partial = true;
			r.error = lastErr;
		}
		if (cb) cb(r);
	}).detach();
}
