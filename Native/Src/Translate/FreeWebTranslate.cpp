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
#include <chrono>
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

// MD5 十六进制小写（有道 webtranslate 签名要求）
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

// ============ 微软：免密钥文本翻译接口 ============
// POST https://edge.microsoft.com/translate/translatetext
// 查询串带 to / from（源为 auto 时不带 from）与 isEnterpriseClient=false；
// 请求体是 JSON 字符串数组，响应是一一对应的 [{translations:[{text}]}]。
std::string jsonEscape(const std::wstring& s);   // 定义见下方

std::wstring edgeMicrosoftLang(std::wstring lang)
{
	if (lang.empty() || _wcsicmp(lang.c_str(), L"auto") == 0) return {};
	lang = normalizeLang(std::move(lang));
	if (_wcsicmp(lang.c_str(), L"zh-CN") == 0) return L"zh-Hans";
	if (_wcsicmp(lang.c_str(), L"zh-TW") == 0) return L"zh-Hant";
	if (_wcsicmp(lang.c_str(), L"pt") == 0) return L"pt-PT";
	if (_wcsicmp(lang.c_str(), L"pt-BR") == 0) return L"pt";
	for (auto& c : lang) c = (wchar_t)towlower(c);
	return lang;
}

TranslateResult microsoftTranslate(const TranslateRequest& req)
{
	TranslateResult r;
	r.providerUsed = TranslateProvider::Microsoft;
	if (req.text.empty()) { r.ok = true; return r; }

	// 按行拆成数组发送，保持一行对应一条译文
	std::vector<std::wstring> parts;
	{
		size_t start = 0;
		for (size_t pos = 0; pos <= req.text.size(); ++pos) {
			if (pos != req.text.size() && req.text[pos] != L'\n') continue;
			std::wstring line = req.text.substr(start, pos - start);
			if (!line.empty() && line.back() == L'\r') line.pop_back();
			parts.push_back(std::move(line));
			start = pos + 1;
		}
	}
	if (parts.empty()) parts.push_back(std::wstring{});
	std::string body = "[";
	for (size_t i = 0; i < parts.size(); ++i) {
		if (i) body += ',';
		body += '"';
		body += jsonEscape(parts[i]);
		body += '"';
	}
	body += "]";

	const std::wstring from = edgeMicrosoftLang(req.sourceLang);
	std::wstring to = edgeMicrosoftLang(req.targetLang);
	if (to.empty()) to = L"zh-Hans";
	std::wstring url = L"https://edge.microsoft.com/translate/translatetext?to=" + urlEncode(to);
	if (!from.empty()) url += L"&from=" + urlEncode(from);
	url += L"&isEnterpriseClient=false";
	std::map<std::wstring, std::wstring> headers;
	headers[L"Accept"] = L"*/*";
	auto resp = SnowHttp::post(url, body, L"application/json", headers);
	if (!resp.ok) {
		r.error = L"微软翻译请求失败";
		if (!resp.error.empty()) r.error += L"：" + resp.error;
		return r;
	}
	try {
		auto arr = winrt::Windows::Data::Json::JsonArray::Parse(winrt::to_hstring(resp.body));
		if (arr.Size() != parts.size()) {
			r.error = L"微软翻译返回结果数量不符";
			return r;
		}
		std::wstring out;
		for (uint32_t i = 0; i < arr.Size(); ++i) {
			auto item = arr.GetObjectAt(i);
			if (i == 0 && item.HasKey(L"detectedLanguage")) {
				auto det = item.GetNamedObject(L"detectedLanguage", nullptr);
				if (det && det.HasKey(L"language"))
					r.detectedSourceLang = det.GetNamedString(L"language", L"").c_str();
			}
			auto trans = item.GetNamedArray(L"translations", nullptr);
			if (!trans || trans.Size() == 0) {
				r.error = L"微软翻译返回格式异常";
				return r;
			}
			std::wstring text = trans.GetObjectAt(0).GetNamedString(L"text", L"").c_str();
			if (i) out += L'\n';
			out += text;
		}
		r.text = std::move(out);
		r.ok = !r.text.empty();
		if (!r.ok) r.error = L"微软返回空结果";
	}
	catch (...) {
		r.error = L"微软翻译返回格式异常";
	}
	return r;
}

// ============ Yandex Translate：免密钥文本翻译接口 ============
// POST https://translate.yandex.net/api/v1/tr.json/translate
//   ?lang=<from>-<to>&srv=android&format=text&ucid=<32 位会话 id>
// 请求体：text=<urlencoded 文本>；返回 {"code":200,"text":["译文"]}。
// 语种码：中文统一用 zh；源语为 auto 时该接口不支持，直接返回错误交给下一个引擎。
std::wstring yandexLangCode(std::wstring lang)
{
	if (lang.empty() || _wcsicmp(lang.c_str(), L"auto") == 0) return {};
	lang = normalizeLang(std::move(lang));
	if (_wcsicmp(lang.c_str(), L"zh-CN") == 0 || _wcsicmp(lang.c_str(), L"zh-TW") == 0) return L"zh";
	for (auto& c : lang) c = (wchar_t)towlower(c);
	return lang;
}

const std::wstring& yandexUcid()
{
	static const std::wstring id = [] {
		GUID g{};
		CoCreateGuid(&g);
		wchar_t buf[40]{};
		swprintf_s(buf, L"%08lx%04x%04x%02x%02x%02x%02x%02x%02x%02x%02x",
			g.Data1, g.Data2, g.Data3,
			g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
			g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
		return std::wstring(buf);
	}();
	return id;
}

TranslateResult yandexTranslate(const TranslateRequest& req)
{
	TranslateResult r;
	r.providerUsed = TranslateProvider::Yandex;
	if (req.text.empty()) { r.ok = true; return r; }

	const std::wstring from = yandexLangCode(req.sourceLang);
	std::wstring to = yandexLangCode(req.targetLang);
	if (from.empty()) {
		r.error = L"Yandex 翻译需要明确的源语言";
		return r;
	}
	if (to.empty()) to = L"en";
	const std::wstring url = L"https://translate.yandex.net/api/v1/tr.json/translate?lang="
		+ urlEncode(from) + L"-" + urlEncode(to)
		+ L"&srv=android&format=text&ucid=" + yandexUcid();
	const std::string body = "text=" + urlEncodeUtf8(req.text);
	std::map<std::wstring, std::wstring> headers;
	headers[L"Accept"] = L"application/json";
	auto resp = SnowHttp::post(url, body, L"application/x-www-form-urlencoded", headers);
	if (!resp.ok) {
		r.error = L"Yandex 翻译请求失败";
		if (!resp.error.empty()) r.error += L"：" + resp.error;
		return r;
	}
	try {
		auto obj = winrt::Windows::Data::Json::JsonObject::Parse(winrt::to_hstring(resp.body));
		const int code = (int)obj.GetNamedNumber(L"code", 0);
		if (code != 200) {
			std::wstring msg;
			try { msg = obj.GetNamedString(L"message", L"").c_str(); } catch (...) {}
			r.error = L"Yandex 翻译失败（" + std::to_wstring(code) + L"）";
			if (!msg.empty()) r.error += L"：" + msg;
			return r;
		}
		auto arr = obj.GetNamedArray(L"text", nullptr);
		if (!arr || arr.Size() == 0) { r.error = L"Yandex 返回空结果"; return r; }
		std::wstring out;
		for (uint32_t i = 0; i < arr.Size(); ++i) {
			std::wstring line = arr.GetAt(i).GetString().c_str();
			if (i) out += L'\n';
			out += line;
		}
		r.text = std::move(out);
		r.ok = !r.text.empty();
		if (!r.ok) r.error = L"Yandex 返回空结果";
	}
	catch (...) {
		r.error = L"Yandex 返回格式异常";
	}
	return r;
}

// ============ 有道：fanyi.youdao.com 网页新接口（动态密钥 + SSE） ============
// 旧 aidemo.youdao.com/trans 已返回 401 not login；新网页端改为：
//   1) POST https://dict-trans.youdao.com/translate/key?...  取动态 secretKey + token
//   2) POST https://dict-trans.youdao.com/webtranslate/sse    用 secretKey 签名，SSE 返回 transIncre 分片
// 签名规则：去掉空值参数，按 key 字典序拼 k=v&...&key=<secret>，取 MD5 小写；
// pointParam 为参与签名的 key 列表（含末尾 key），用逗号连接。

std::string youdaoNowMillis()
{
	using namespace std::chrono;
	return std::to_string(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

std::string trimAscii(std::string s)
{
	size_t b = 0, e = s.size();
	while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
	while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
	return s.substr(b, e - b);
}

bool jsUnreserved(unsigned char c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
		|| c == '-' || c == '_' || c == '.' || c == '~'
		|| c == '!' || c == '*' || c == '\'' || c == '(' || c == ')';
}

// JS encodeURIComponent：签名里的 i 参数必须先按这个规则编码
std::string jsEncodeComponent(const std::wstring& s)
{
	const std::string u = wToUtf8(s);
	static const char* hex = "0123456789ABCDEF";
	std::string out;
	out.reserve(u.size() * 3);
	for (unsigned char c : u) {
		if (jsUnreserved(c)) out += (char)c;
		else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
	}
	return out;
}

// 表单/查询串编码：空格等非保留字符一律 %XX
std::string formEncode(const std::string& s)
{
	static const char* hex = "0123456789ABCDEF";
	std::string out;
	out.reserve(s.size() * 3);
	for (unsigned char c : s) {
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
			|| c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
		else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
	}
	return out;
}

std::string youdaoQuery(const std::map<std::string, std::string>& p)
{
	std::string out;
	for (auto& [k, v] : p) {
		if (v.empty()) continue;
		if (!out.empty()) out += '&';
		out += k;
		out += '=';
		out += formEncode(v);
	}
	return out;
}

// 用 secret 签名字典序参数；写入 sign / pointParam
void youdaoSignParams(std::map<std::string, std::string>& p, const std::string& secret)
{
	std::string src, point;
	for (auto& [k, v] : p) {
		if (v.empty()) continue;
		if (!src.empty()) { src += '&'; point += ','; }
		src += k;
		src += '=';
		src += v;
		point += k;
	}
	if (!src.empty()) src += '&';
	src += "key=";
	src += secret;
	if (!point.empty()) point += ',';
	point += "key";
	p["sign"] = md5Hex(src);
	p["pointParam"] = point;
}

std::wstring youdaoLang(std::wstring lang)
{
	lang = normalizeLang(std::move(lang));
	if (_wcsicmp(lang.c_str(), L"zh-CN") == 0) return L"zh-CHS";
	if (_wcsicmp(lang.c_str(), L"zh-TW") == 0) return L"zh-CHT";
	return lang;
}

struct YoudaoCreds {
	std::wstring secretKey;
	std::wstring token;
	ULONGLONG fetchedAt{ 0 };
};

std::mutex g_ydMtx;
YoudaoCreds g_ydCreds;
constexpr ULONGLONG kYoudaoKeyTtlMs = 10u * 60u * 1000u;   // 10 分钟刷新一次动态密钥

void youdaoInvalidateCreds()
{
	std::lock_guard<std::mutex> lock(g_ydMtx);
	g_ydCreds = {};
}

bool youdaoGetCreds(std::wstring& secretKey, std::wstring& token, std::wstring& error)
{
	const ULONGLONG now = GetTickCount64();
	{
		std::lock_guard<std::mutex> lock(g_ydMtx);
		if (!g_ydCreds.secretKey.empty() && !g_ydCreds.token.empty()
			&& now - g_ydCreds.fetchedAt < kYoudaoKeyTtlMs) {
			secretKey = g_ydCreds.secretKey;
			token = g_ydCreds.token;
			return true;
		}
	}

	// 前端 app.js 里公开的常量密钥（取密钥用）
	static const char* kKeyGetterSecret = "kSy5gtKA4yRUxAVPJPrdYKZ0jBKyd3t1";
	std::map<std::string, std::string> p{
		{ "appVersion", "12.0.0" },
		{ "client", "webmain" },
		{ "product", "webfanyi" },
		{ "keyfrom", "webfanyi.webmain" },
		{ "keyid", "translate-webmain-key-getter" },
		{ "mid", "1" },
		{ "vendor", "web" },
		{ "screen", "1" },
		{ "model", "1" },
		{ "imei", "1" },
		{ "network", "wifi" },
		{ "mysticTime", youdaoNowMillis() },
		{ "yduuid", "abcdefg" },
		{ "targetKeyid", "translate-webfanyi-webmain" },
	};
	youdaoSignParams(p, kKeyGetterSecret);
	const std::wstring url = L"https://dict-trans.youdao.com/translate/key?" + utf8ToW(youdaoQuery(p));
	std::map<std::wstring, std::wstring> headers;
	headers[L"Accept"] = L"application/json, text/plain, */*";
	auto resp = SnowHttp::post(url, std::string{}, L"application/x-www-form-urlencoded; charset=UTF-8", headers);
	if (!resp.ok) {
		error = L"有道取密钥请求失败";
		if (!resp.error.empty()) error += L"：" + resp.error;
		return false;
	}
	try {
		auto obj = winrt::Windows::Data::Json::JsonObject::Parse(winrt::to_hstring(resp.body));
		const int code = (int)obj.GetNamedNumber(L"code", -1);
		if (code != 0) {
			std::wstring msg;
			try { msg = obj.GetNamedString(L"msg", L"").c_str(); } catch (...) {}
			error = L"有道取密钥失败（" + std::to_wstring(code) + L"）";
			if (!msg.empty()) error += L"：" + msg;
			return false;
		}
		auto data = obj.GetNamedObject(L"data", nullptr);
		if (!data) { error = L"有道取密钥失败：返回缺少 data"; return false; }
		std::wstring sk = data.GetNamedString(L"secretKey", L"").c_str();
		std::wstring tk = data.GetNamedString(L"token", L"").c_str();
		if (sk.empty() || tk.empty()) { error = L"有道取密钥失败：密钥为空"; return false; }
		{
			std::lock_guard<std::mutex> lock(g_ydMtx);
			g_ydCreds = { sk, tk, now };
		}
		secretKey = std::move(sk);
		token = std::move(tk);
		return true;
	}
	catch (...) {
		error = L"有道取密钥返回格式异常";
		return false;
	}
}

std::string youdaoFormBody(const std::map<std::string, std::string>& p)
{
	std::string body;
	for (auto& [k, v] : p) {
		if (v.empty()) continue;
		if (!body.empty()) body += '&';
		body += k;
		body += '=';
		body += formEncode(v);
	}
	return body;
}

// SSE：累加所有 data 事件里的 transIncre
std::wstring parseYoudaoSse(const std::string& raw)
{
	std::wstring text;
	size_t pos = 0;
	while (pos < raw.size()) {
		size_t nl = raw.find('\n', pos);
		if (nl == std::string::npos) nl = raw.size();
		std::string line = raw.substr(pos, nl - pos);
		pos = (nl == raw.size()) ? raw.size() : nl + 1;
		if (!line.empty() && line.back() == '\r') line.pop_back();
		line = trimAscii(std::move(line));
		if (line.rfind("data:", 0) != 0) continue;   // 只看 data 行（event / id / retry 忽略）
		std::string payload = trimAscii(line.substr(5));
		if (payload.empty()) continue;
		try {
			auto obj = winrt::Windows::Data::Json::JsonObject::Parse(winrt::to_hstring(payload));
			if (obj.HasKey(L"transIncre")) {
				std::wstring piece = obj.GetNamedString(L"transIncre", L"").c_str();
				text += piece;
			}
		}
		catch (...) {}
	}
	return text;
}

TranslateResult youdaoTranslateOnce(const TranslateRequest& req,
	const std::wstring& secretKey, const std::wstring& token, bool& authError)
{
	TranslateResult r;
	r.providerUsed = TranslateProvider::Youdao;
	// 新网页接口的语种码：简体 zh-CHS、繁体 zh-CHT（其余沿用通用码）
	const std::string from = wToUtf8(youdaoLang(req.sourceLang));
	const std::string to = wToUtf8(youdaoLang(req.targetLang));
	const std::string secret = wToUtf8(secretKey);
	std::map<std::string, std::string> p{
		{ "product", "webfanyi" },
		{ "appVersion", "1" },
		{ "client", "webmain" },
		{ "mid", "1" },
		{ "vendor", "web" },
		{ "screen", "1" },
		{ "model", "1" },
		{ "imei", "1" },
		{ "network", "wifi" },
		{ "keyfrom", "webfanyi.webmain" },
		{ "keyid", "translate-webfanyi-webmain" },
		{ "mysticTime", youdaoNowMillis() },
		{ "yduuid", "abcdefg" },
		{ "modelName", "llmLite" },
		{ "useTerm", "false" },
		// i 必须先做 encodeURIComponent 再参与签名；请求体里会再按表单编码一次
		{ "i", jsEncodeComponent(req.text) },
		{ "from", from },
		{ "to", to },
		{ "signSecretKey", secret },
		{ "keyId", "translate-webfanyi-webmain" },
		{ "token", wToUtf8(token) },
		{ "source", "webmain" },
	};
	youdaoSignParams(p, secret);
	std::map<std::wstring, std::wstring> headers;
	headers[L"Accept"] = L"text/event-stream";
	auto resp = SnowHttp::post(L"https://dict-trans.youdao.com/webtranslate/sse",
		youdaoFormBody(p), L"application/x-www-form-urlencoded; charset=UTF-8", headers);
	if (!resp.ok) {
		r.error = L"有道翻译请求失败";
		if (!resp.error.empty()) r.error += L"：" + resp.error;
		return r;
	}
	// 服务端可能直接回 JSON 错误（签名/令牌失效等），不是 SSE
	const std::string trimmed = trimAscii(resp.body);
	if (!trimmed.empty() && trimmed.front() == '{') {
		try {
			auto obj = winrt::Windows::Data::Json::JsonObject::Parse(winrt::to_hstring(trimmed));
			if (obj.HasKey(L"code")) {
				const int code = (int)obj.GetNamedNumber(L"code", -1);
				if (code != 0) {
					std::wstring msg;
					try { msg = obj.GetNamedString(L"msg", L"").c_str(); } catch (...) {}
					r.error = L"有道翻译失败（" + std::to_wstring(code) + L"）";
					if (!msg.empty()) r.error += L"：" + msg;
					authError = true;
					return r;
				}
			}
		}
		catch (...) {}
	}
	r.text = parseYoudaoSse(resp.body);
	r.ok = !r.text.empty();
	if (!r.ok) r.error = L"有道翻译未返回译文";
	return r;
}

TranslateResult youdaoTranslate(const TranslateRequest& req)
{
	for (int attempt = 0; attempt < 2; ++attempt) {
		std::wstring secretKey, token, err;
		if (!youdaoGetCreds(secretKey, token, err)) {
			TranslateResult r;
			r.providerUsed = TranslateProvider::Youdao;
			r.error = std::move(err);
			return r;
		}
		bool authError = false;
		TranslateResult r = youdaoTranslateOnce(req, secretKey, token, authError);
		if (r.ok) return r;
		if (!authError || attempt > 0) return r;
		youdaoInvalidateCreds();   // 令牌/签名失效：清缓存后再换一次密钥重试
	}
	TranslateResult r;
	r.providerUsed = TranslateProvider::Youdao;
	r.error = L"有道翻译失败";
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
		head += L"。逐行翻译，严格保持原来的行数与顺序，一行对一行，只输出译文，不要合并或拆分，不要输出空行或编号；"
			L"代码、命令、路径和包名保持原样，其余自然语言必须译成目标语言，不能整行保留原文。";
	else
		head += L"，直接输出翻译结果，不要进行任何解释；"
			L"代码、命令、路径和包名保持原样，其余自然语言必须译成目标语言，不能整行保留原文。";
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
		if (p.empty()) p = TranslateProvider::Youdao;
		if (_wcsicmp(p.c_str(), TranslateProvider::Google) == 0) r = googleTranslate(req);
		else if (_wcsicmp(p.c_str(), TranslateProvider::Youdao) == 0) r = youdaoTranslate(req);
		else if (_wcsicmp(p.c_str(), TranslateProvider::Index) == 0) r = indexTranslate(req);
		else if (_wcsicmp(p.c_str(), TranslateProvider::Yandex) == 0) r = yandexTranslate(req);
		else if (_wcsicmp(p.c_str(), TranslateProvider::Microsoft) == 0) r = microsoftTranslate(req);
		else r = microsoftTranslate(req);
		if (cb) cb(r);
	}).detach();
}

} // namespace FreeWebTranslate
