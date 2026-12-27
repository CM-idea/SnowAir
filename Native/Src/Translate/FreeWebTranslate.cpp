#include "pch.h"
#include "FreeWebTranslate.h"
#include "../Net/HttpClient.h"
#include <cstring>
#include <cstdio>
#include <cstddef>
#include <cwctype>
#include <algorithm>
#include <map>
#include <vector>
#include <thread>
#include <mutex>
#include <wincrypt.h>

namespace FreeWebTranslate {
namespace {

std::string wToUtf8(const std::wstring& s)
{
	if (s.empty()) return {};
	int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
	std::string out(n, 0);
	WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n, nullptr, nullptr);
	return out;
}
std::wstring utf8ToW(const std::string& s)
{
	if (s.empty()) return {};
	int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
	std::wstring out(n, 0);
	MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
	return out;
}
// 按 UTF-8 字节百分号编码（查询串与表单体都用它）
std::string urlEncodeUtf8(const std::wstring& s)
{
	std::string u = wToUtf8(s);
	static const char* hex = "0123456789ABCDEF";
	std::string out;
	out.reserve(u.size() * 3);
	for (unsigned char c : u) {
		if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
		else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
	}
	return out;
}
std::wstring urlEncode(const std::wstring& s)
{
	return utf8ToW(urlEncodeUtf8(s));
}

// ---- 从网页里取凭证 ------------------------------------------------------
// 原来用 4 条 std::regex，但都是"找到某个标记，跳过空白，遇到分隔符和引号，
// 读一段值"这一种形状。手写等价扫描：同一个标记在页面里可能出现多次（IG、
// IID 这类短词尤其容易），所以一次匹配失败要继续往后找，而不是直接放弃。
bool findQuotedAfter(const std::string& web, const char* marker, char sep, std::string& out)
{
	const size_t mLen = std::strlen(marker);
	for (size_t from = 0;;) {
		size_t p = web.find(marker, from);
		if (p == std::string::npos) return false;
		p += mLen;
		auto skipWs = [&web, &p]() {
			while (p < web.size() && (web[p] == ' ' || web[p] == '\t' || web[p] == '\r' || web[p] == '\n')) ++p;
		};
		skipWs();
		if (p < web.size() && web[p] == sep) {
			++p;
			skipWs();
			if (p < web.size() && web[p] == '"') {
				const size_t end = web.find('"', p + 1);
				if (end != std::string::npos && end > p + 1) {
					out.assign(web, p + 1, end - p - 1);
					return true;
				}
			}
		}
		from = p + 1;
	}
}

// params_AbusePreventionHelper = [ <毫秒时间戳> , "<token>" ]
bool readAbuseHelper(const std::string& web, std::string& key, std::string& token)
{
	static const char* kMarker = "params_AbusePreventionHelper";
	const size_t mLen = std::strlen(kMarker);
	for (size_t from = 0;;) {
		size_t p = web.find(kMarker, from);
		if (p == std::string::npos) return false;
		p += mLen;
		auto skipWs = [&web, &p]() {
			while (p < web.size() && (web[p] == ' ' || web[p] == '\t' || web[p] == '\r' || web[p] == '\n')) ++p;
		};
		skipWs();
		if (p < web.size() && web[p] == '=') { ++p; skipWs(); }
		if (p < web.size() && web[p] == '[') {
			++p;
			skipWs();
			const size_t digitStart = p;
			while (p < web.size() && web[p] >= '0' && web[p] <= '9') ++p;
			if (p > digitStart) {
				key.assign(web, digitStart, p - digitStart);
				skipWs();
				if (p < web.size() && web[p] == ',') {
					++p;
					skipWs();
					if (p < web.size() && web[p] == '"') {
						const size_t end = web.find('"', p + 1);
						if (end != std::string::npos && end > p + 1) {
							token.assign(web, p + 1, end - p - 1);
							return true;
						}
					}
				}
			}
		}
		from = p + 1;
	}
}

std::wstring normalizeLang(std::wstring lang)
{
	if (lang.empty() || _wcsicmp(lang.c_str(), L"auto") == 0) return L"auto";
	if (lang.find(L"zh") != std::wstring::npos || _wcsicmp(lang.c_str(), L"zh-CN") == 0
		|| _wcsicmp(lang.c_str(), L"zh") == 0
		|| lang.find(L"\u7b80") != std::wstring::npos) {
		// 繁体（zh-TW / zh-Hant / 繁）单独区分，其余中文一律归简中 zh-CN
		if (lang.find(L"TW") != std::wstring::npos || lang.find(L"Hant") != std::wstring::npos
			|| lang.find(L"\u7e41") != std::wstring::npos) return L"zh-TW";
		return L"zh-CN";
	}
	if (_wcsicmp(lang.c_str(), L"en") == 0 || lang.find(L"\u82f1") != std::wstring::npos) return L"en";
	if (_wcsicmp(lang.c_str(), L"ja") == 0) return L"ja";
	return lang;
}

// MD5 十六进制小写（百度签名要求）
std::string md5Hex(const std::string& s)
{
	HCRYPTPROV prov = 0;
	HCRYPTHASH hash = 0;
	std::string out;
	if (!CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT))
		return out;
	if (!CryptCreateHash(prov, CALG_MD5, 0, 0, &hash)) {
		CryptReleaseContext(prov, 0);
		return out;
	}
	CryptHashData(hash, reinterpret_cast<const BYTE*>(s.data()), (DWORD)s.size(), 0);
	BYTE digest[16]{};
	DWORD len = sizeof(digest);
	if (CryptGetHashParam(hash, HP_HASHVAL, digest, &len, 0) && len == sizeof(digest)) {
		static const char* hex = "0123456789abcdef";
		out.reserve(32);
		for (BYTE b : digest) { out += hex[b >> 4]; out += hex[b & 15]; }
	}
	CryptDestroyHash(hash);
	CryptReleaseContext(prov, 0);
	return out;
}

TranslateResult googleTranslate(const TranslateRequest& req)
{
	TranslateResult r;
	r.providerUsed = TranslateProvider::Google;
	auto sl = normalizeLang(req.sourceLang);
	auto tl = normalizeLang(req.targetLang);
	if (tl == L"auto") tl = L"zh-CN";
	if (sl == L"auto") sl = L"auto";
	std::wstring url = L"https://translate.googleapis.com/translate_a/single?client=gtx&sl="
		+ sl + L"&tl=" + tl + L"&dt=t&q=" + urlEncode(req.text);
	auto resp = SnowHttp::get(url);
	if (!resp.ok) {
		r.error = resp.error.empty() ? L"Google translate failed" : resp.error;
		return r;
	}
	try {
		auto root = winrt::Windows::Data::Json::JsonValue::Parse(winrt::to_hstring(resp.body));
		auto arr = root.GetArray();
		if (arr.Size() == 0) { r.error = L"Empty result"; return r; }
		auto segs = arr.GetAt(0).GetArray();
		std::wstring text;
		for (auto const& s : segs) {
			auto a = s.GetArray();
			if (a.Size() > 0) text += a.GetAt(0).GetString().c_str();
		}
		r.text = text;
		r.ok = !text.empty();
		if (!r.ok) r.error = L"Empty translation";
	}
	catch (...) {
		r.error = L"Google result parse failed";
	}
	return r;
}

// ============ 微软：Bing 翻译网页接口（免费，无需密钥） ============
// 先取 /translator 页面里的 params_AbusePreventionHelper(key/token)、IG、data-iid，
// 再 POST /ttranslatev3?IG=..&IID=..。
// 注意：凭证与站点绑定 —— 页面被重定向到 cn.bing.com 时，POST 也必须发到 cn.bing.com，
// 否则接口会回 200 + 空体。host 由响应里的最终地址决定。

std::wstring bingLang(const std::wstring& lang)
{
	if (lang.empty() || _wcsicmp(lang.c_str(), L"auto") == 0) return L"auto-detect";
	const std::wstring k = normalizeLang(lang);
	if (_wcsicmp(k.c_str(), L"zh-CN") == 0) return L"zh-Hans";
	if (_wcsicmp(k.c_str(), L"zh-TW") == 0) return L"zh-Hant";
	return k;
}

struct BingCreds {
	std::wstring host;    // 如 https://cn.bing.com
	std::wstring key;     // params_AbusePreventionHelper 的毫秒时间戳
	std::wstring token;
	std::wstring ig;
	std::wstring iid;
};

std::mutex g_bingMtx;
BingCreds g_bing;
bool g_bingValid{ false };

std::wstring originOf(const std::wstring& url, const std::wstring& fallback)
{
	auto p = url.find(L"://");
	if (p == std::wstring::npos) return fallback;
	auto slash = url.find(L'/', p + 3);
	return slash == std::wstring::npos ? url : url.substr(0, slash);
}

bool fetchBingCreds(const std::wstring& base, BingCreds& out, std::wstring& err)
{
	std::map<std::wstring, std::wstring> headers;
	headers[L"Accept"] = L"application/json,text/plain,*/*;q=0.8";
	headers[L"Accept-Language"] = L"zh-CN,zh;q=0.9,en-US;q=0.8,en;q=0.7";
	const std::wstring pageUrl = base + L"/translator";
	auto resp = SnowHttp::get(pageUrl, headers);
	if (!resp.ok) {
		err = resp.error.empty() ? L"Bing 页面请求失败" : resp.error;
		return false;
	}
	const std::string& web = resp.body;
	BingCreds c;
	std::string key, token;
	if (!readAbuseHelper(web, key, token)) {
		err = L"无法解析 Bing 页面凭证（页面结构可能已变更）";
		return false;
	}
	c.key = utf8ToW(key);
	c.token = utf8ToW(token);
	std::string ig;
	if (!findQuotedAfter(web, "IG", ':', ig)) {
		err = L"无法解析 Bing 页面 IG";
		return false;
	}
	c.ig = utf8ToW(ig);
	std::string iid;
	if (!findQuotedAfter(web, "data-iid", '=', iid) && !findQuotedAfter(web, "IID", ':', iid)) {
		err = L"无法解析 Bing 页面 IID";
		return false;
	}
	c.iid = utf8ToW(iid);
	c.host = originOf(resp.finalUrl, base);   // 跟随重定向：凭证属于真正的站点
	out = c;
	return true;
}

void invalidateBingCreds()
{
	std::lock_guard<std::mutex> lock(g_bingMtx);
	g_bingValid = false;
}

// 用一份凭证发一次 /ttranslatev3。返回 ok=false 时调用方会作废凭证并换站点重试。
TranslateResult bingTranslateOnce(const TranslateRequest& req, const BingCreds& c)
{
	TranslateResult r;
	r.providerUsed = TranslateProvider::Microsoft;

	std::map<std::wstring, std::wstring> headers;
	headers[L"Accept"] = L"application/json,text/plain,*/*;q=0.8";
	headers[L"Referer"] = c.host + L"/translator";
	headers[L"Origin"] = c.host;

	std::string body = "text=" + urlEncodeUtf8(req.text)
		+ "&fromLang=" + wToUtf8(bingLang(req.sourceLang))
		+ "&to=" + wToUtf8(bingLang(req.targetLang))
		+ "&token=" + wToUtf8(c.token)
		+ "&key=" + wToUtf8(c.key);
	// 语气（仅微软）：standard 不传，informal / formal 作为 tone 参数
	if (!req.tone.empty() && req.tone != L"standard")
		body += "&tone=" + wToUtf8(req.tone);
	const std::wstring url = c.host + L"/ttranslatev3?IG=" + c.ig + L"&IID=" + c.iid;
	auto resp = SnowHttp::post(url, body, L"application/x-www-form-urlencoded", headers);
	if (!resp.ok) {
		r.error = resp.error.empty() ? L"Bing 翻译请求失败" : resp.error;
		return r;
	}
	if (resp.body.empty()) {
		// 站点与凭证不匹配（或凭证过期）时 Bing 会回 200 + 空体
		r.error = L"Bing 返回空响应";
		return r;
	}
	try {
		auto arr = winrt::Windows::Data::Json::JsonArray::Parse(winrt::to_hstring(resp.body));
		if (arr.Size() == 0) {
			r.error = L"Bing 返回空结果";
			return r;
		}
		auto obj = arr.GetObjectAt(0);
		if (obj.HasKey(L"statusCode")) {
			const int code = (int)obj.GetNamedNumber(L"statusCode", 0);
			r.error = obj.GetNamedString(L"errorMessage", L"").c_str();
			if (r.error.empty())
				r.error = L"Bing 翻译失败（" + std::to_wstring(code) + L"）";
			return r;
		}
		if (obj.HasKey(L"detectedLanguage")) {
			auto det = obj.GetNamedObject(L"detectedLanguage");
			if (det.HasKey(L"language"))
				r.detectedSourceLang = det.GetNamedString(L"language").c_str();
		}
		auto translations = obj.GetNamedArray(L"translations");
		if (translations.Size() > 0)
			r.text = translations.GetObjectAt(0).GetNamedString(L"text").c_str();
		r.ok = !r.text.empty();
		if (!r.ok) r.error = L"Bing 返回空结果";
	}
	catch (...) {
		r.error = L"Bing 返回格式异常";
	}
	return r;
}

TranslateResult microsoftTranslate(const TranslateRequest& req)
{
	// 凭证与站点绑定：页面在哪，POST 就得发到哪。这里按 cn → www 依次试；
	// 空响应/异常直接作废凭证，换下一个站点重新取页面。
	const wchar_t* bases[] = { L"https://cn.bing.com", L"https://www.bing.com" };
	TranslateResult last;
	last.providerUsed = TranslateProvider::Microsoft;
	for (const wchar_t* base : bases) {
		BingCreds c;
		{
			std::lock_guard<std::mutex> lock(g_bingMtx);
			if (g_bingValid) c = g_bing;
		}
		if (c.host.empty()) {
			std::wstring err;
			if (!fetchBingCreds(base, c, err)) {
				last.error = err.empty() ? L"Bing 翻译凭证获取失败" : err;
				continue;
			}
			std::lock_guard<std::mutex> lock(g_bingMtx);
			g_bing = c;
			g_bingValid = true;
		}
		auto tr = bingTranslateOnce(req, c);
		last = tr;              // 失败时把最后一次的错误留给调用方
		if (tr.ok) return tr;
		invalidateBingCreds();   // 失败：凭证/站点作废，接下来重新取
	}
	return last;
}

TranslateResult youdaoTranslate(const TranslateRequest& req)
{
	TranslateResult r;
	r.providerUsed = TranslateProvider::Youdao;
	// 以前这里写死 to=Auto，用户明确选了目标语也会被服务端按源语自动猜（选英文可能仍回中文）。
	// Youdao 的语种码和 app 的不同：简体中文是 zh-CHS，繁体是 zh-CHT。
	std::wstring youdaoTo = normalizeLang(req.targetLang);
	if (youdaoTo == L"auto") youdaoTo = L"Auto";
	else if (_wcsicmp(youdaoTo.c_str(), L"zh-CN") == 0) youdaoTo = L"zh-CHS";
	else if (_wcsicmp(youdaoTo.c_str(), L"zh-TW") == 0) youdaoTo = L"zh-CHT";
	auto resp = SnowHttp::post(L"https://aidemo.youdao.com/trans",
		"q=" + wToUtf8(req.text) + "&from=Auto&to=" + wToUtf8(youdaoTo),
		L"application/x-www-form-urlencoded");
	if (!resp.ok) {
		r.error = resp.error;
		return r;
	}
	try {
		auto obj = winrt::Windows::Data::Json::JsonObject::Parse(winrt::to_hstring(resp.body));
		if (obj.HasKey(L"translation")) {
			auto arr = obj.GetNamedArray(L"translation");
			if (arr.Size() > 0) {
				r.text = arr.GetAt(0).GetString().c_str();
				r.ok = !r.text.empty();
			}
		}
		if (!r.ok) r.error = L"Youdao empty result";
	}
	catch (...) {
		r.error = L"Youdao parse failed";
	}
	return r;
}

// ============ 百度：官方通用翻译 API（AppId + MD5 Sign） ============
std::wstring baiduLang(const std::wstring& lang)
{
	if (lang.empty() || _wcsicmp(lang.c_str(), L"auto") == 0) return L"auto";
	const std::wstring k = normalizeLang(lang);
	if (_wcsicmp(k.c_str(), L"zh-CN") == 0) return L"zh";
	if (_wcsicmp(k.c_str(), L"zh-TW") == 0) return L"cht";
	if (_wcsicmp(k.c_str(), L"ja") == 0) return L"jp";
	if (_wcsicmp(k.c_str(), L"ko") == 0) return L"kor";
	if (_wcsicmp(k.c_str(), L"fr") == 0) return L"fra";
	if (_wcsicmp(k.c_str(), L"es") == 0) return L"spa";
	return k;
}

std::wstring newSalt()
{
	GUID g{};
	CoCreateGuid(&g);
	wchar_t buf[40]{};
	swprintf_s(buf, L"%08lX%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X",
		g.Data1, g.Data2, g.Data3,
		g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
		g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
	return buf;
}

TranslateResult baiduTranslate(const TranslateRequest& req)
{
	TranslateResult r;
	r.providerUsed = TranslateProvider::Baidu;

	// 百度通用翻译 API 的 AppId / 密钥（旧的内置凭证已失效，会返回 54001 Invalid Sign）
	static const std::wstring appId = L"20240601002067575";
	static const std::wstring secret = L"FR7xu9EngQpmqAcvcC27";

	if (req.text.size() > 5000) {
		r.error = L"百度翻译单次文本超过 5000 字符";
		return r;
	}
	const std::wstring& q = req.text;
	const std::wstring salt = newSalt();
	const std::string sign = md5Hex(wToUtf8(appId + q + salt + secret));
	if (sign.empty()) {
		r.error = L"百度签名计算失败";
		return r;
	}

	const std::string body = "q=" + urlEncodeUtf8(q)
		+ "&from=" + wToUtf8(baiduLang(req.sourceLang))
		+ "&to=" + wToUtf8(baiduLang(req.targetLang))
		+ "&appid=" + wToUtf8(appId)
		+ "&salt=" + wToUtf8(salt)
		+ "&sign=" + sign;
	auto resp = SnowHttp::post(L"https://fanyi-api.baidu.com/api/trans/vip/translate",
		body, L"application/x-www-form-urlencoded");
	if (!resp.ok) {
		r.error = resp.error.empty() ? L"百度翻译请求失败" : resp.error;
		return r;
	}
	try {
		auto obj = winrt::Windows::Data::Json::JsonObject::Parse(winrt::to_hstring(resp.body));
		if (obj.HasKey(L"error_code")) {
			r.error = obj.GetNamedString(L"error_msg", L"百度翻译失败").c_str();
			return r;
		}
		auto arr = obj.GetNamedArray(L"trans_result");
		std::wstring text;
		for (uint32_t i = 0; i < arr.Size(); i++) {
			auto item = arr.GetObjectAt(i);
			if (i) text += L'\n';
			text += item.GetNamedString(L"dst", L"").c_str();
		}
		r.text = text;
		if (obj.HasKey(L"from")) r.detectedSourceLang = obj.GetNamedString(L"from").c_str();
		r.ok = !r.text.empty();
		if (!r.ok) r.error = L"百度返回空结果";
	}
	catch (...) {
		r.error = L"百度返回格式异常";
	}
	return r;
}

// ============ Index-Translate（B站官方）：免费公网 API（OpenAI 兼容，无需 Key） ============
// https://github.com/bilibili/Index-Translate —— 公网接口 https://index-translate.bilibili.com/v1
// 匿名即可调用（README 说 API Key 随意填），文本走 /chat/completions；同一接口还支持
// image_url 多模态，这里只做文本（截图翻译本身已经先 OCR 出文本了）。
//
// 模型选 2B：官方免费样例是 35B-A3B，但 2B 也在这个公网接口上（/v1/models 可查），
// 实测 12 行界面文本 2B 约 1.8s、35B 要 8~10s。截图翻译一次要翻十几行，等 10 秒
// 不能接受，所以默认用 2B；要更高文风质量可在 kIndexModel 换成 9B / 35B（代价是慢）。
//
// 网关（openresty）对**非流式**请求 30 秒断开：正文一到一千多字就可能回 504。
// 因此单次请求正文压在 kIndexChunkChars 以内，超长文本在这里切块依次翻译、再拼回去。
constexpr const wchar_t* kIndexUrl = L"https://index-translate.bilibili.com/v1/chat/completions";
constexpr const wchar_t* kIndexModel = L"Index-Translate-2B";
constexpr size_t kIndexChunkChars = 500;
constexpr size_t kIndexMinChunkChars = 60;

// JSON 字符串转义（提示词里可能有引号、反斜杠、换行）
std::string jsonEscape(const std::wstring& s)
{
	const std::string u = wToUtf8(s);
	std::string out;
	out.reserve(u.size() + 32);
	for (unsigned char c : u) {
		switch (c) {
		case '"':  out += "\\\""; break;
		case '\\': out += "\\\\"; break;
		case '\n': out += "\\n";  break;
		case '\r': out += "\\r";  break;
		case '\t': out += "\\t";  break;
		case '\b': out += "\\b";  break;
		case '\f': out += "\\f";  break;
		default:
			if (c < 0x20) {
				char buf[8]{};
				snprintf(buf, sizeof(buf), "\\u%04x", c);
				out += buf;
			}
			else out += (char)c;
		}
	}
	return out;
}

std::wstring trimWs(std::wstring s)
{
	size_t b = 0, e = s.size();
	while (b < e && iswspace(s[b])) ++b;
	while (e > b && iswspace(s[e - 1])) --e;
	return s.substr(b, e - b);
}

// app 语种码 → 提示词里的中文语种名（Index-Translate 的提示词按语言名理解目标语）
std::wstring indexLangName(const std::wstring& lang)
{
	if (lang.empty() || _wcsicmp(lang.c_str(), L"auto") == 0) return {};
	const std::wstring k = normalizeLang(lang);
	if (_wcsicmp(k.c_str(), L"zh-CN") == 0) return L"简体中文";
	if (_wcsicmp(k.c_str(), L"zh-TW") == 0) return L"繁体中文";
	static const struct { const wchar_t* code; const wchar_t* name; } kNames[] = {
		{ L"en", L"英语" }, { L"ja", L"日语" }, { L"ko", L"韩语" }, { L"ru", L"俄语" },
		{ L"fr", L"法语" }, { L"de", L"德语" }, { L"es", L"西班牙语" }, { L"pt", L"葡萄牙语" },
		{ L"it", L"意大利语" }, { L"ar", L"阿拉伯语" }, { L"th", L"泰语" }, { L"vi", L"越南语" },
		{ L"id", L"印尼语" }, { L"ms", L"马来语" }, { L"tr", L"土耳其语" }, { L"nl", L"荷兰语" },
		{ L"pl", L"波兰语" }, { L"uk", L"乌克兰语" }, { L"fa", L"波斯语" }, { L"hi", L"印地语" },
	};
	for (auto& n : kNames)
		if (_wcsicmp(k.c_str(), n.code) == 0) return n.name;
	return k;   // 不认识的代码原样写进提示词，模型多半也能认
}

std::wstring indexPrompt(const TranslateRequest& req, const std::wstring& text)
{
	const std::wstring tgt = indexLangName(req.targetLang);
	const std::wstring src = indexLangName(req.sourceLang);
	const std::wstring alt = (tgt == L"简体中文" || tgt == L"繁体中文") ? L"英语" : L"简体中文";
	std::wstring head;
	if (src.empty()) {
		// 源语种未知时直接给目标语种，不要让 2B 模型自己判断换向。
		// 之前写成「翻译为简体中文；如果原文已经是简体中文，就翻译成英语」，模型对短英文行
		// 常原样返回英文或只改写措辞（#250：终端菜单 4 行只翻了 2 行 / 偶发英译英）。
		// 是否已经是目标语由上层 TranslateLangs::isSameLang 判断并保留原文，这里无需再问模型。
		head = tgt.empty() ? L"请将以下文本翻译为简体中文" : L"请将以下文本翻译为" + tgt;
	}
	else if (_wcsicmp(src.c_str(), tgt.c_str()) == 0) {
		if (req.lockTarget) {
			// 截图里用户明确选了目标语言：即使检测/指定的源语与目标同名，也不能自行换到对侧。
			head = L"请将以下" + src + L"文本保持" + tgt + L"输出，只输出结果，不要翻译成其他语言";
		}
		else {
			// 自动方向下，显式同语种（en→en）仍按对侧翻，和 OCR 那条路的换向规则一致
			head = L"请将以下" + src + L"文本翻译成" + alt;
		}
	}
	else {
		head = L"请将以下" + src + L"文本翻译为" + tgt;
	}
	// 多行（截图翻译按行批量送）必须锁行数，否则回来行数对不上，调用方只能逐行重翻
	if (text.find(L'\n') != std::wstring::npos)
		head += L"。逐行翻译，严格保持原来的行数与顺序，一行对一行，只输出译文，不要合并或拆分。";
	else
		head += L"，直接输出翻译结果，不要进行任何解释。";
	return head + L"\n\n" + text;
}

struct IndexChunk {
	std::wstring text;
	std::wstring sep;   // 这一段翻完接在后面的分隔符（换行切开就补回换行）
};

// 长文本切块：优先在换行处切（保住行结构），其次在句末标点后切，都不行才硬切。
std::vector<IndexChunk> splitIndexText(const std::wstring& text, size_t maxChars)
{
	std::vector<IndexChunk> out;
	size_t start = 0;
	while (start < text.size()) {
		if (text.size() - start <= maxChars) {
			out.push_back({ text.substr(start), {} });
			break;
		}
		const size_t limit = start + maxChars;
		const size_t nl = text.rfind(L'\n', limit - 1);
		if (nl != std::wstring::npos && nl >= start + maxChars / 4) {
			out.push_back({ text.substr(start, nl - start), L"\n" });
			start = nl + 1;
			continue;
		}
		size_t cut = std::wstring::npos;
		for (size_t i = limit; i > start + maxChars / 4; --i) {
			const wchar_t c = text[i - 1];
			if (c == L'。' || c == L'！' || c == L'？' || c == L'；'
				|| c == L'.' || c == L'!' || c == L'?' || c == L';') {
				cut = i;
				break;
			}
		}
		if (cut == std::wstring::npos) cut = limit;
		out.push_back({ text.substr(start, cut - start), {} });
		start = cut;
	}
	return out;
}

bool parseIndexReply(const std::string& body, std::wstring& out, std::wstring& err, bool& truncated)
{
	truncated = false;
	try {
		auto obj = winrt::Windows::Data::Json::JsonObject::Parse(winrt::to_hstring(body));
		if (obj.HasKey(L"error")) {
			auto e = obj.GetNamedObject(L"error", nullptr);
			std::wstring m = e ? e.GetNamedString(L"message", L"").c_str() : L"";
			err = m.empty() ? L"哔哩哔哩翻译服务返回错误" : m;
			return false;
		}
		if (!obj.HasKey(L"choices")) { err = L"哔哩哔哩翻译返回格式异常"; return false; }
		auto choices = obj.GetNamedArray(L"choices", nullptr);
		if (!choices || choices.Size() == 0) { err = L"哔哩哔哩翻译返回空结果"; return false; }
		auto choice = choices.GetObjectAt(0);
		const std::wstring finish = choice.GetNamedString(L"finish_reason", L"").c_str();
		// finish_reason=length 表示输出撞到 max_tokens 被截断，不能把半截（甚至复读中的）
		// 内容当译文；调用方会缩小片段重新请求。
		truncated = _wcsicmp(finish.c_str(), L"length") == 0;
		auto msg = choice.GetNamedObject(L"message", nullptr);
		if (!msg) { err = L"哔哩哔哩翻译返回格式异常"; return false; }
		std::wstring text = msg.GetNamedString(L"content", L"").c_str();
		// 服务端没关思考时，content 前面可能带一段 <think>…</think>
		const size_t p = text.find(L"</think>");
		if (p != std::wstring::npos) text = text.substr(p + 8);
		text = trimWs(std::move(text));
		if (text.empty()) { err = L"哔哩哔哩翻译返回空结果"; return false; }
		out = std::move(text);
		return true;
	}
	catch (...) {
		err = L"哔哩哔哩翻译返回格式异常";
		return false;
	}
}

std::wstring indexHttpError(const SnowHttp::Response& resp)
{
	std::wstring msg;
	if (resp.status == 429) msg = L"哔哩哔哩翻译请求过于频繁，请稍后再试";
	else if (resp.status == 504) msg = L"哔哩哔哩翻译超时（文本过长或服务繁忙）";
	else if (resp.status) msg = L"哔哩哔哩翻译服务暂时不可用（HTTP " + std::to_wstring(resp.status) + L"）";
	else msg = resp.error.empty() ? L"哔哩哔哩翻译请求失败" : resp.error;
	// 错误响应通常是 JSON：{"error":{"message":"…"}}，有可读消息就用它
	if (!resp.body.empty() && resp.body.front() == '{') {
		try {
			auto obj = winrt::Windows::Data::Json::JsonObject::Parse(winrt::to_hstring(resp.body));
			if (obj.HasKey(L"error")) {
				auto e = obj.GetNamedObject(L"error", nullptr);
				std::wstring m = e ? e.GetNamedString(L"message", L"").c_str() : L"";
				if (!m.empty()) msg = m;
			}
		}
		catch (...) {}
	}
	return msg;
}

TranslateResult indexTranslate(const TranslateRequest& req)
{
	TranslateResult r;
	r.providerUsed = TranslateProvider::Index;

	const std::wstring text = trimWs(req.text);
	if (text.empty()) { r.ok = true; return r; }

	std::wstring error;
	std::function<bool(const IndexChunk&, std::wstring&)> translateChunk =
		[&](const IndexChunk& chunk, std::wstring& out) -> bool {
		const std::wstring prompt = indexPrompt(req, chunk.text);
		const int maxTokens = (int)std::min<size_t>(4096, chunk.text.size() * 3 + 128);
		const std::string body = std::string("{\"model\":\"") + wToUtf8(kIndexModel)
			+ "\",\"messages\":[{\"role\":\"user\",\"content\":\"" + jsonEscape(prompt) + "\"}]"
			+ ",\"temperature\":0,\"max_tokens\":" + std::to_string(maxTokens)
			+ ",\"stream\":false,\"chat_template_kwargs\":{\"enable_thinking\":false}}";
		std::map<std::wstring, std::wstring> headers;
		headers[L"Accept"] = L"application/json";
		auto resp = SnowHttp::post(kIndexUrl, body, L"application/json", headers);
		if (!resp.ok) {
			error = indexHttpError(resp);
			return false;
		}
		std::wstring piece, err;
		bool truncated = false;
		if (!parseIndexReply(resp.body, piece, err, truncated)) {
			error = std::move(err);
			return false;
		}
		if (truncated) {
			if (chunk.text.size() <= kIndexMinChunkChars) {
				error = L"哔哩哔哩翻译输出被截断";
				return false;
			}
			// 缩小片段后重新翻译，直到服务能完整返回结果；不要使用被截断的残片。
			std::wstring merged;
			for (const auto& sub : splitIndexText(chunk.text, chunk.text.size() / 2)) {
				std::wstring part;
				if (!translateChunk(sub, part)) return false;
				merged += part;
				merged += sub.sep;
			}
			out = std::move(merged);
			return true;
		}
		out = std::move(piece);
		return true;
	};

	std::wstring out;
	for (auto& chunk : splitIndexText(text, kIndexChunkChars)) {
		std::wstring piece;
		if (!translateChunk(chunk, piece)) {
			r.error = std::move(error);
			return r;
		}
		out += piece;
		out += chunk.sep;
	}
	r.text = std::move(out);
	r.ok = !r.text.empty();
	if (!r.ok) r.error = L"哔哩哔哩翻译返回空结果";
	return r;
}

} // namespace


void translate(const TranslateRequest& req, TranslateCallback cb)
{
	std::thread([req, cb]() {
		TranslateResult r;
		std::wstring p = req.provider;
		if (p.empty()) p = TranslateProvider::Microsoft;
		if (p == TranslateProvider::Google) r = googleTranslate(req);
		else if (p == TranslateProvider::Youdao) r = youdaoTranslate(req);
		else if (p == TranslateProvider::Baidu) r = baiduTranslate(req);
		else if (p == TranslateProvider::Index) r = indexTranslate(req);
		else r = microsoftTranslate(req);
		if (cb) cb(r);
	}).detach();
}

} // namespace FreeWebTranslate
