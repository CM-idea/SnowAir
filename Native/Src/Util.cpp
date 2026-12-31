#include "pch.h"
#include <wincodec.h>
#include <d2d1_3.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <commoncontrols.h>
#include <propkey.h>
#include <propsys.h>
#include <winver.h>
#include <fstream>
#include <cstring>
#include <cwctype>
#include <cwchar>
#include <cstdio>
#include <mutex>
#include "Util.h"
#include "RunLog.h"
#include "ThirdParty/fpng/fpng.h"
#include "Image/WebpCodec.h"
#include "Lang.h"
#include "Setting.h"
#include "Setting.h"
#include "ColorText.h"
#include "Win/WinPin.h"
#include "Win/PinShadow.h"
#include "ReadBarcode.h"
#include "ClipboardAlpha.h"

using Microsoft::WRL::ComPtr;

std::array<int, 3> Util::getAppVersion()
{
	std::array<int, 3> result{ 0, 0, 0 };
	// 从当前进程已加载的主模块里读 RT_VERSION 资源（在内存里），不按路径读磁盘上的 exe。
	HMODULE mod = GetModuleHandleW(nullptr);
	if (!mod) return result;
	// VS_VERSION_INFO 的资源 id 就是 1（winres.h 里 VS_VERSION_INFO = 1）
	HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(1), RT_VERSION);
	if (!res) return result;
	HGLOBAL glob = LoadResource(mod, res);
	if (!glob) return result;
	const void* data = LockResource(glob);
	if (!data) return result;
	VS_FIXEDFILEINFO* ffi = nullptr;
	UINT size = 0;
	if (!VerQueryValueW(data, L"\\", reinterpret_cast<void**>(&ffi), &size) || !ffi) return result;
	result[0] = static_cast<int>((ffi->dwFileVersionMS >> 16) & 0xFFFF);
	result[1] = static_cast<int>(ffi->dwFileVersionMS & 0xFFFF);
	result[2] = static_cast<int>((ffi->dwFileVersionLS >> 16) & 0xFFFF);
	return result;
}

std::wstring Util::parseGithubReleaseTag(const std::wstring& atom)
{
	// 只取第一个 <entry> 里的 releases/tag/ 链接，避免把正文里的旧版本链接当成最新版
	const std::wstring key = L"releases/tag/";
	auto entry = atom.find(L"<entry");
	auto start = entry == std::wstring::npos ? 0 : entry;
	auto p = atom.find(key, start);
	if (p == std::wstring::npos) return {};
	p += key.size();
	auto e = atom.find_first_of(L"\"'<", p);
	if (e == std::wstring::npos) e = atom.size();
	std::wstring tag = atom.substr(p, e - p);
	auto cut = tag.find_first_of(L"?#");
	if (cut != std::wstring::npos) tag.resize(cut);
	return tag;
}

bool Util::isElevated()
{
	HANDLE token = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
	TOKEN_ELEVATION elevation{};
	DWORD size = 0;
	BOOL ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size)
		&& elevation.TokenIsElevated != 0;
	CloseHandle(token);
	return ok != FALSE;
}

bool Util::isBuiltinAdminAccount()
{
	HANDLE token = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
	DWORD size = 0;
	GetTokenInformation(token, TokenUser, nullptr, 0, &size);
	std::vector<BYTE> buf(size);
	bool isAdmin = false;
	if (GetTokenInformation(token, TokenUser, buf.data(), size, &size)) {
		PSID sid = reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid;
		const BYTE subCount = *GetSidSubAuthorityCount(sid);
		// 内置 Administrator 的 RID 固定为 500（本地账户 SID 形如 S-1-5-21-...-500）；
		// 子权限个数 <4 的是 S-1-5-... 这类服务/组 SID，没有 500 这个用户，直接排除
		if (subCount >= 4) {
			isAdmin = (*GetSidSubAuthority(sid, subCount - 1) == 500);
		}
	}
	CloseHandle(token);
	return isAdmin;
}

bool Util::spawnElevated(const std::wstring& params)
{
	wchar_t exePath[MAX_PATH];
	GetModuleFileNameW(nullptr, exePath, MAX_PATH);
	SHELLEXECUTEINFOW sei{ sizeof(sei) };
	sei.lpVerb = L"runas";
	sei.lpFile = exePath;
	sei.lpParameters = params.c_str();
	sei.nShow = SW_SHOWNORMAL;
	return ShellExecuteExW(&sei) != FALSE;
}

namespace {
	// 把 BGRA top-down 像素按指定容器编码写进 stream。
	// PNG/BMP 原生支持 32bppBGRA；JPEG 等只接受 24bppBGR，交给 WIC 格式转换器转一道。
	// quality < 0 表示该编码器不设质量（无损 / 用默认）。
	bool encodeImage(IStream* stream, const int w, const int h, BYTE* data,
		REFGUID container, const float quality)
	{
		ComPtr<IWICImagingFactory> factory;
		auto hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf()));
		if (FAILED(hr)) return false;
		ComPtr<IWICBitmapEncoder> encoder;
		hr = factory->CreateEncoder(container, nullptr, encoder.GetAddressOf());
		if (FAILED(hr)) return false;
		hr = encoder->Initialize(stream, WICBitmapEncoderNoCache);
		if (FAILED(hr)) return false;
		ComPtr<IWICBitmapFrameEncode> frame;
		ComPtr<IPropertyBag2> props;
		hr = encoder->CreateNewFrame(frame.GetAddressOf(), props.GetAddressOf());
		if (FAILED(hr)) return false;
		if (props && quality >= 0.f) {
			// 有损编码器认 ImageQuality；不认的（PNG/BMP）会返回错误，忽略即可
			PROPBAG2 opt{};
			opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
			VARIANT val; VariantInit(&val);
			val.vt = VT_R4; val.fltVal = quality;
			props->Write(1, &opt, &val);
		}
		hr = frame->Initialize(props.Get());
		if (FAILED(hr)) return false;
		hr = frame->SetSize((UINT)w, (UINT)h);
		if (FAILED(hr)) return false;
		WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
		hr = frame->SetPixelFormat(&fmt);
		if (FAILED(hr)) return false;

		ComPtr<IWICBitmap> src;
		hr = factory->CreateBitmapFromMemory((UINT)w, (UINT)h, GUID_WICPixelFormat32bppBGRA,
			(UINT)w * 4, (UINT)w * 4 * (UINT)h, data, src.GetAddressOf());
		if (FAILED(hr)) return false;

		if (IsEqualGUID(fmt, GUID_WICPixelFormat32bppBGRA)) {
			hr = frame->WriteSource(src.Get(), nullptr);
		}
		else {
			// 编码器把像素格式改成了它支持的那种（JPEG→24bppBGR 等），先转再写
			ComPtr<IWICFormatConverter> conv;
			hr = factory->CreateFormatConverter(conv.GetAddressOf());
			if (SUCCEEDED(hr))
				hr = conv->Initialize(src.Get(), fmt, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
			if (SUCCEEDED(hr)) hr = frame->WriteSource(conv.Get(), nullptr);
		}
		if (FAILED(hr)) return false;
		hr = frame->Commit();
		if (FAILED(hr)) return false;
		return SUCCEEDED(encoder->Commit());
	}

	// 保存路径的扩展名 → WIC 容器 + 有损质量（认不出来按 PNG 无损）
	void containerForExt(const std::wstring& ext, GUID& container, float& quality)
	{
		std::wstring e;
		e.reserve(ext.size());
		for (auto c : ext) e.push_back((wchar_t)towlower(c));
		// 调用方传的是 path::extension()，带前导点（".jpg" / ".bmp"），先去掉再比较，
		// 否则 jpg/bmp 永远匹配不上，会静默退化成 PNG（扩展名却是 .jpg / .bmp）。
		if (!e.empty() && e.front() == L'.') e.erase(e.begin());
		if (e == L"jpg" || e == L"jpeg") { container = GUID_ContainerFormatJpeg; quality = 0.92f; }
		else if (e == L"bmp") { container = GUID_ContainerFormatBmp; quality = -1.f; }
		else { container = GUID_ContainerFormatPng; quality = -1.f; }
	}

	// 把 BGRA top-down 像素编码成 PNG 写进 stream。剪切板固定用 PNG（浏览器/Electron 认）。
	bool encodePng(IStream* stream, const int w, const int h, BYTE* data)
	{
		return encodeImage(stream, w, h, data, GUID_ContainerFormatPng, -1.f);
	}

	// 1080×1080（约 117 万像素）以内 WIC 已经够快；更大的截图才切 fpng。
	// 再小的图继续用原编码，避免为极小图付 fpng 的初始化开销。
	bool useFpngForImage(const int w, const int h)
	{
		return w > 0 && h > 0 && (long long)w * (long long)h > 1080ll * 1080ll;
	}

	// 大图 PNG 用 fpng：fpng 只认 R 在前的 RGB/RGBA，这里先把 BGRA 转成 RGBA。
	// 转换是一遍内存带宽，远低于 WIC 在大图上做逐行自适应滤波的开销。
	bool encodePngFpngToMemory(const int w, const int h, const BYTE* data, std::vector<uint8_t>& encoded)
	{
		if (w <= 0 || h <= 0 || !data) return false;
		const size_t pixels = (size_t)w * (size_t)h;
		if (pixels == 0 || pixels > SIZE_MAX / 4) return false;
		static std::once_flag once;
		std::call_once(once, []() { fpng::fpng_init(); });
		std::vector<uint8_t> rgba(pixels * 4);
		const uint32_t* src = reinterpret_cast<const uint32_t*>(data);
		uint32_t* dst = reinterpret_cast<uint32_t*>(rgba.data());
		for (size_t i = 0; i < pixels; ++i) {
			const uint32_t v = src[i];   // 内存里是 B,G,R,A
			dst[i] = (v & 0xFF00FF00u) | ((v & 0x000000FFu) << 16) | ((v >> 16) & 0x000000FFu);
		}
		// 1-pass：优先导出速度；文件比高压缩 PNG 大约 25%~35%。
		return fpng::fpng_encode_image_to_memory(rgba.data(), (uint32_t)w, (uint32_t)h, 4, encoded, 0);
	}

	bool encodePngFpngToFile(const std::wstring& path, const int w, const int h, const BYTE* data)
	{
		if (path.empty()) return false;
		std::vector<uint8_t> encoded;
		if (!encodePngFpngToMemory(w, h, data, encoded)) return false;
		std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
		if (!out) return false;
		out.write(reinterpret_cast<const char*>(encoded.data()), (std::streamsize)encoded.size());
		return out.good();
	}

	// 进程的可执行文件完整路径；取不到（受保护/权限不足/进程已退出）返回空
	std::wstring processImagePath(DWORD pid)
	{
		if (!pid) return L"";
		HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
		if (!h) return L"";
		wchar_t buf[MAX_PATH]{};
		DWORD n = MAX_PATH;
		std::wstring result;
		if (QueryFullProcessImageNameW(h, 0, buf, &n))
			result.assign(buf, static_cast<size_t>(n));
		CloseHandle(h);
		return result;
	}

	// 取进程可执行文件名（不含扩展名），用于文件名模板里的 {{FOCUS_WINDOW_APP_NAME}}
	std::wstring processBaseName(DWORD pid)
	{
		const std::wstring path = processImagePath(pid);
		if (path.empty()) return L"";
		return std::filesystem::path(path).stem().wstring();
	}

	// 读 exe 版本信息里的一个字符串字段（FileDescription / ProductName …）
	std::wstring exeVersionText(const std::wstring& exePath, const wchar_t* key)
	{
		if (exePath.empty() || !key) return L"";
		DWORD dummy = 0;
		const DWORD size = GetFileVersionInfoSizeW(exePath.c_str(), &dummy);
		if (size == 0) return L"";
		std::vector<BYTE> data(size);
		if (!GetFileVersionInfoW(exePath.c_str(), 0, size, data.data())) return L"";
		struct Translation { WORD language; WORD codePage; };
		Translation* tr = nullptr;
		UINT trBytes = 0;
		std::wstring result;
		if (VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation",
				reinterpret_cast<void**>(&tr), &trBytes) && tr && trBytes >= sizeof(Translation)) {
			auto hex4 = [](WORD v) {
				static const wchar_t digits[] = L"0123456789abcdef";
				std::wstring s(4, L'0');
				for (int i = 3; i >= 0; --i) { s[(size_t)i] = digits[v & 0xF]; v >>= 4; }
				return s;
			};
			for (UINT i = 0; i < trBytes / sizeof(Translation) && result.empty(); ++i) {
				const std::wstring sub = L"\\StringFileInfo\\" + hex4(tr[i].language)
					+ hex4(tr[i].codePage) + L"\\" + key;
				wchar_t* text = nullptr;
				UINT textBytes = 0;
				if (VerQueryValueW(data.data(), sub.c_str(), reinterpret_cast<void**>(&text), &textBytes)
					&& text && textBytes > 0)
					result = text;
			}
		}
		return result;
	}

	// 程序在「开始菜单 / 设置页应用列表」里显示的名字（兜底到进程名），带缓存：
	// 剪贴板每复制一次都要查，不能每次都重新读版本信息。
	std::wstring exeDisplayName(const std::wstring& exePath)
	{
		static std::vector<std::pair<std::wstring, std::wstring>> cache;
		for (const auto& item : cache)
			if (_wcsicmp(item.first.c_str(), exePath.c_str()) == 0) return item.second;
		std::wstring name = exeVersionText(exePath, L"FileDescription");
		if (name.empty()) name = exeVersionText(exePath, L"ProductName");
		if (name.empty()) name = std::filesystem::path(exePath).stem().wstring();
		cache.emplace_back(exePath, name);
		if (cache.size() > 64) cache.erase(cache.begin());   // 常驻程序不无限长
		return name;
	}

}

bool Util::openClipboardWithRetry(HWND owner, int attempts, DWORD delayMs)
{
	for (int attempt = 0; attempt < attempts; ++attempt)
	{
		if (OpenClipboard(owner)) return true;
		Sleep(delayMs);
	}
	return false;
}

bool Util::saveToClipboard(const int w, const int h, BYTE* data, bool append,
	bool premultipliedAlpha)
{
	if (w <= 0 || h <= 0 || !data) return false;
	const DWORD rowBytes = (DWORD)w * 4;
	const unsigned long long imgBytes64 = (unsigned long long)rowBytes * (unsigned long long)h;
	if (imgBytes64 >= 0xFFFFFFFFull) return false;   // DIB 头字段按 32 位算，超过 4GB 放不下
	const DWORD imgBytes = (DWORD)imgBytes64;
	// 大图快速路径：PNG 编码和 24bpp 逐像素转换是导出/复制慢的主因。
	// 8MP（4K）以上只放一份 32bpp CF_DIB：一次行拷贝即可，现代程序（浏览器 / Office / 聊天工具）
	// 都能粘；不再生成 PNG 和 24bpp 两份大副本。
	// 但这份 32bpp CF_DIB 是 BI_RGB（不是带 alpha 的 V5），很多接收端忽略第 4 字节，
	// 半透明圆角/投影会被当成黑色。画面真有非不透明像素时改走完整路径：
	// 保住 PNG 的透明度，24bpp CF_DIB 按白底铺平（#256）；透明图不再写 CF_DIBV5，
	// 避免 Windows Win+V 优先读取 32 位 DIBV5 且忽略 alpha 后圆角/阴影变黑（#318）。
	const bool hasTransparency = ClipboardAlpha::hasTransparency(data, (size_t)w * (size_t)h);
	const bool largeFast = isLargeImage(w, h) && !hasTransparency;
	// PNG 是直通 alpha：D2D 预乘结果不能原样写进去，否则查看器再次乘 alpha，
	// 圆角/投影的半透明轮廓会变暗成描边。只在确有半透明像素时复制一次。
	std::vector<BYTE> straightPng;
	const BYTE* pngData = data;
	if (!largeFast && hasTransparency && premultipliedAlpha) {
		straightPng.assign(data, data + (size_t)w * (size_t)h * 4u);
		ClipboardAlpha::unpremultiplyInPlace(straightPng.data(), (size_t)w * (size_t)h);
		pngData = straightPng.data();
	}

	HGLOBAL hPng{ nullptr };
	HGLOBAL hDibV5{ nullptr };
	HGLOBAL hDib{ nullptr };

	if (!largeFast)
	{
		// ---------- 1) PNG 编码（普通尺寸走 fpng，特别小的图仍用 WIC） ----------
		if (useFpngForImage(w, h)) {
			std::vector<uint8_t> png;
			if (!encodePngFpngToMemory(w, h, pngData, png)) return false;
			hPng = GlobalAlloc(GMEM_MOVEABLE, png.size());
			if (!hPng) return false;
			auto dstPtr = GlobalLock(hPng);
			if (!dstPtr) { GlobalFree(hPng); hPng = nullptr; return false; }
			CopyMemory(dstPtr, png.data(), png.size());
			GlobalUnlock(hPng);
		}
		else {
			ComPtr<IStream> pngStream;
			if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, pngStream.GetAddressOf()))) return false;
			if (!encodePng(pngStream.Get(), w, h, const_cast<BYTE*>(pngData))) return false;
			// 流内部的 HGLOBAL 尺寸可能大于实际字节数，拷一份精确大小的出来给剪切板
			STATSTG stat{};
			if (FAILED(pngStream->Stat(&stat, STATFLAG_NONAME))) return false;
			SIZE_T pngSize = (SIZE_T)stat.cbSize.QuadPart;
			if (pngSize == 0) return false;
			HGLOBAL hPngSrc{ nullptr };
			if (FAILED(GetHGlobalFromStream(pngStream.Get(), &hPngSrc)) || !hPngSrc) return false;
			auto srcPtr = GlobalLock(hPngSrc);
			if (!srcPtr) return false;
			hPng = GlobalAlloc(GMEM_MOVEABLE, pngSize);
			if (!hPng) { GlobalUnlock(hPngSrc); return false; }
			auto dstPtr = GlobalLock(hPng);
			if (!dstPtr) { GlobalUnlock(hPngSrc); GlobalFree(hPng); hPng = nullptr; return false; }
			CopyMemory(dstPtr, srcPtr, pngSize);
			GlobalUnlock(hPng);
			GlobalUnlock(hPngSrc);
		}

		// ---------- 2) 构造 CF_DIBV5（带 alpha） ----------
		// 有透明像素时不写 DIBV5：只保留 PNG 与白底铺平的 24bpp CF_DIB（#318）。
		if (!hasTransparency) {
			hDibV5 = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPV5HEADER) + (SIZE_T)imgBytes);
			if (!hDibV5) { GlobalFree(hPng); return false; }
			auto pv5 = static_cast<BYTE*>(GlobalLock(hDibV5));
			if (!pv5) { GlobalFree(hDibV5); GlobalFree(hPng); return false; }
			auto bv5 = reinterpret_cast<BITMAPV5HEADER*>(pv5);
			*bv5 = {};
			bv5->bV5Size = sizeof(BITMAPV5HEADER);
			bv5->bV5Width = w;
			bv5->bV5Height = -h;                  // 负 = top-down
			bv5->bV5Planes = 1;
			bv5->bV5BitCount = 32;
			bv5->bV5Compression = BI_BITFIELDS;   // 让接收端识别 alpha
			bv5->bV5SizeImage = imgBytes;
			bv5->bV5RedMask = 0x00FF0000;
			bv5->bV5GreenMask = 0x0000FF00;
			bv5->bV5BlueMask = 0x000000FF;
			bv5->bV5AlphaMask = 0xFF000000;
			bv5->bV5CSType = LCS_sRGB;
			bv5->bV5Intent = LCS_GM_GRAPHICS;
			CopyMemory(pv5 + sizeof(BITMAPV5HEADER), data, imgBytes);
			GlobalUnlock(hDibV5);
		}

		// ---------- 3) 构造 CF_DIB（24bpp、BI_RGB、自下而上） ----------
		// 部分老软件只认最传统的这一种 DIB：注册格式 PNG 它不查，
		// CF_DIBV5 它不认，32bpp + BI_BITFIELDS 和 top-down 也读不了。系统虽然能从 CF_DIBV5
		// 合成出 CF_DIB，合成出来的仍是那份带 alpha 的 32 位数据，一样不合它的要求。
		// 所以显式再放一份最保守的：按白底铺平后写成 24 位，行按 4 字节对齐，自下而上排列。
		// 不能直接丢 alpha：透明圆角/黑色半透明投影的 RGB 本来就是 0，丢 alpha 后就是实心黑（#256）。
		DWORD dibRowBytes = ((DWORD)w * 3 + 3) & ~3u;
		DWORD dibImgBytes = dibRowBytes * (DWORD)h;
		hDib = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + (SIZE_T)dibImgBytes);
		if (!hDib) { GlobalFree(hDibV5); GlobalFree(hPng); return false; }
		auto pDib = static_cast<BYTE*>(GlobalLock(hDib));
		if (!pDib) { GlobalFree(hDib); GlobalFree(hDibV5); GlobalFree(hPng); return false; }
		auto bi = reinterpret_cast<BITMAPINFOHEADER*>(pDib);
		*bi = {};
		bi->biSize = sizeof(BITMAPINFOHEADER);
		bi->biWidth = w;
		bi->biHeight = h;                     // 正 = 自下而上
		bi->biPlanes = 1;
		bi->biBitCount = 24;
		bi->biCompression = BI_RGB;
		bi->biSizeImage = dibImgBytes;
		auto dibPixels = pDib + sizeof(BITMAPINFOHEADER);
		for (int row = 0; row < h; row++) {
			auto src = data + (size_t)row * rowBytes;                 //入参是 top-down
			auto dst = dibPixels + (size_t)(h - 1 - row) * dibRowBytes;
			ClipboardAlpha::flattenOverWhite(src, w, dst, premultipliedAlpha);
			// 24bpp 每行 4 字节对齐：行尾填充也写 0，避免 GlobalAlloc 的未初始化内容进剪贴板
			const DWORD used = (DWORD)w * 3;
			if (dibRowBytes > used) memset(dst + used, 0, dibRowBytes - used);
		}
		GlobalUnlock(hDib);
	}
	else
	{
		// 大图只放 32bpp CF_DIB：每行 memcpy 到自下而上的 DIB，不做 PNG、也不做 24bpp 转换。
		hDib = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + (SIZE_T)imgBytes);
		if (!hDib) return false;
		auto pDib = static_cast<BYTE*>(GlobalLock(hDib));
		if (!pDib) { GlobalFree(hDib); return false; }
		auto bi = reinterpret_cast<BITMAPINFOHEADER*>(pDib);
		*bi = {};
		bi->biSize = sizeof(BITMAPINFOHEADER);
		bi->biWidth = w;
		bi->biHeight = h;
		bi->biPlanes = 1;
		bi->biBitCount = 32;
		bi->biCompression = BI_RGB;
		bi->biSizeImage = imgBytes;
		auto dibPixels = pDib + sizeof(BITMAPINFOHEADER);
		for (int row = 0; row < h; row++)
			CopyMemory(dibPixels + (size_t)(h - 1 - row) * rowBytes,
				data + (size_t)row * rowBytes, rowBytes);
		GlobalUnlock(hDib);
	}

	// ---------- 4) 写入剪切板 ----------
	if (!Util::openClipboardWithRetry()) {
		if (hPng) GlobalFree(hPng);
		if (hDibV5) GlobalFree(hDibV5);
		if (hDib) GlobalFree(hDib);
		return false;
	}
	// append=true：保留已有的 CF_HDROP（「保存并复制/剪切文件」档），只补图片格式。
	// SetClipboardData 会替换同格式的旧数据，不会清掉其它格式。
	if (!append) EmptyClipboard();
	// SetClipboardData 成功后 HGLOBAL 归剪切板所有，不能再 GlobalFree；失败了才要自己释放
	if (hDibV5 && !SetClipboardData(CF_DIBV5, hDibV5)) GlobalFree(hDibV5);
	if (hDib && !SetClipboardData(CF_DIB, hDib)) GlobalFree(hDib);
	if (hPng) {
		UINT cfPng = RegisterClipboardFormatW(L"PNG");
		if (cfPng == 0 || !SetClipboardData(cfPng, hPng)) GlobalFree(hPng);
	}
	CloseClipboard();
	if (auto* s = Setting::get()) {
		s->markOwnClipboardWrite();
		// 再记一份像素指纹：输入法等程序随后重写剪贴板会让序列号变化，只靠上面那句挡不住，
		// 监听端会按指纹认出「这是本软件刚放上去的图」，不再在剪贴板历史里重复记一条。
		s->markOwnClipboardImage(w, h, data);
	}
	return true;
}

namespace {
	std::string utilToUtf8(const std::wstring& s)
	{
		if (s.empty()) return {};
		const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(),
			nullptr, 0, nullptr, nullptr);
		if (n <= 0) return {};
		std::string out((size_t)n, '\0');
		WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(),
			out.data(), n, nullptr, nullptr);
		return out;
	}

	std::string utilHtmlEscape(const std::string& s)
	{
		std::string out;
		out.reserve(s.size() + 16);
		for (const char c : s) {
			switch (c) {
			case '&': out += "&amp;"; break;
			case '<': out += "&lt;"; break;
			case '>': out += "&gt;"; break;
			case '"': out += "&quot;"; break;
			case '\r': break;
			case '\n': out += "<br>"; break;
			default: out.push_back(c); break;
			}
		}
		return out;
	}

	std::string utilFileUrl(const std::wstring& path)
	{
		std::string u8 = utilToUtf8(path);
		for (char& c : u8) if (c == '\\') c = '/';
		std::string prefixed;
		if (u8.rfind("//", 0) == 0) prefixed = "file:" + u8;
		else prefixed = "file:///" + u8;
		std::string out;
		out.reserve(prefixed.size() + 16);
		const char* hex = "0123456789ABCDEF";
		for (const unsigned char c : prefixed) {
			const bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
				|| (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'
				|| c == '~' || c == '/' || c == ':';
			if (safe) out.push_back((char)c);
			else {
				out.push_back('%');
				out.push_back(hex[c >> 4]);
				out.push_back(hex[c & 0x0F]);
			}
		}
		return out;
	}

	// 图文卡整体复制：按 parts 的真实顺序生成 HTML（text / img / text 可以任意穿插）。
	bool utilBuildClipboardHtmlFromParts(const std::vector<Util::ClipboardRichPart>& parts,
		const std::wstring& plainText, std::string& out)
	{
		std::string fragment;
		fragment += "<div style=\"font-family:'Microsoft YaHei',sans-serif;\">";
		bool any = false;
		for (const auto& p : parts) {
			if (p.image) {
				if (p.imagePath.empty()) continue;
				const std::string url = utilFileUrl(p.imagePath);
				if (url.empty()) continue;
				fragment += "<img src=\"" + url + "\">";
				any = true;
			}
			else if (!p.text.empty()) {
				fragment += utilHtmlEscape(utilToUtf8(p.text));
				any = true;
			}
		}
		if (!any && !plainText.empty()) {
			fragment += utilHtmlEscape(utilToUtf8(plainText));
			any = true;
		}
		fragment += "</div>";
		if (!any) return false;

		static const std::string htmlPrefix =
			"<html><head><meta charset=\"utf-8\"></head><body><!--StartFragment-->";
		static const std::string htmlSuffix = "<!--EndFragment--></body></html>";
		static const std::string headerTemplate =
			"Version:0.9\r\nStartHTML:0000000000\r\nEndHTML:0000000000\r\n"
			"StartFragment:0000000000\r\nEndFragment:0000000000\r\n";
		const size_t startHtml = headerTemplate.size();
		const size_t startFragment = startHtml + htmlPrefix.size();
		const size_t endFragment = startFragment + fragment.size();
		const size_t endHtml = endFragment + htmlSuffix.size();
		char header[256]{};
		std::snprintf(header, sizeof(header),
			"Version:0.9\r\nStartHTML:%010llu\r\nEndHTML:%010llu\r\n"
			"StartFragment:%010llu\r\nEndFragment:%010llu\r\n",
			(unsigned long long)startHtml, (unsigned long long)endHtml,
			(unsigned long long)startFragment, (unsigned long long)endFragment);
		if (std::strlen(header) != startHtml) return false;
		out = std::string(header) + htmlPrefix + fragment + htmlSuffix;
		return true;
	}

}

bool Util::saveRichToClipboard(const std::wstring& plainText,
	const std::vector<ClipboardRichPart>& parts, const int w, const int h, BYTE* data)
{
	if (plainText.empty() && parts.empty()) return false;
	if (w > 0 && h > 0 && data) {
		if (!saveToClipboard(w, h, data)) return false;
	}
	std::string html;
	const bool hasHtml = utilBuildClipboardHtmlFromParts(parts, plainText, html);
	HGLOBAL hHtml = nullptr;
	if (hasHtml) {
		hHtml = GlobalAlloc(GMEM_MOVEABLE, html.size() + 1);
		if (hHtml) {
			void* p = GlobalLock(hHtml);
			if (p) {
				memcpy(p, html.data(), html.size());
				static_cast<char*>(p)[html.size()] = '\0';
				GlobalUnlock(hHtml);
			}
			else {
				GlobalFree(hHtml);
				hHtml = nullptr;
			}
		}
	}

	HGLOBAL hText = nullptr;
	if (!plainText.empty()) {
		const size_t bytes = (plainText.size() + 1) * sizeof(wchar_t);
		hText = GlobalAlloc(GMEM_MOVEABLE, bytes);
		if (hText) {
			if (void* p = GlobalLock(hText)) {
				memcpy(p, plainText.c_str(), bytes);
				GlobalUnlock(hText);
			}
			else {
				GlobalFree(hText);
				hText = nullptr;
			}
		}
	}
	if (!hText && !hHtml) return false;

	if (!Util::openClipboardWithRetry(nullptr)) {
		if (hText) GlobalFree(hText);
		if (hHtml) GlobalFree(hHtml);
		return false;
	}
	bool ok = true;
	if (hText && !SetClipboardData(CF_UNICODETEXT, hText)) {
		GlobalFree(hText);
		ok = false;
	}
	if (hHtml) {
		const UINT cfHtml = RegisterClipboardFormatW(L"HTML Format");
		if (!cfHtml || !SetClipboardData(cfHtml, hHtml)) {
			GlobalFree(hHtml);
			ok = false;
		}
	}
	CloseClipboard();
	if (ok) {
		if (auto* s = Setting::get()) {
			s->markOwnClipboardWrite();
			if (w > 0 && h > 0 && data) s->markOwnClipboardImage(w, h, data);
		}
	}
	return ok;
}

namespace {
	// 粘贴进图片编辑器的位图先落成临时 PNG：文件名带毫秒 + 序号，连续粘贴不会撞名。
	// 它只作为「这一次粘贴」的素材，不参与导出；交给系统临时目录回收。
	std::wstring pasteTempPngPath()
	{
		wchar_t buf[MAX_PATH]{};
		const DWORD n = GetTempPathW(MAX_PATH, buf);
		std::filesystem::path dir = (n > 0 && n < MAX_PATH)
			? std::filesystem::path(buf) : std::filesystem::temp_directory_path();
		dir /= L"SnowAir";
		std::error_code ec;
		std::filesystem::create_directories(dir, ec);

		static unsigned seq = 0;
		SYSTEMTIME st{};
		GetLocalTime(&st);
		wchar_t name[96]{};
		swprintf_s(name, L"paste-%04u%02u%02u-%02u%02u%02u-%03u-%u.png",
			st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
			st.wMilliseconds, ++seq);
		return (dir / name).wstring();
	}

	// 和图片编辑器认的扩展名保持一致（png/jpg/jpeg/webp/bmp/gif/tif/tiff）
	bool isImageFilePath(const std::wstring& path)
	{
		const auto dot = path.find_last_of(L'.');
		if (dot == std::wstring::npos) return false;
		std::wstring ext = path.substr(dot);
		for (auto& c : ext) c = (wchar_t)towlower(c);
		return ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".webp"
			|| ext == L".bmp" || ext == L".gif" || ext == L".tif" || ext == L".tiff";
	}

	bool writeFileBytes(const std::wstring& path, const BYTE* data, const size_t bytes)
	{
		HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
			CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (f == INVALID_HANDLE_VALUE) return false;
		DWORD written = 0;
		const bool ok = WriteFile(f, data, (DWORD)bytes, &written, nullptr) && written == bytes;
		CloseHandle(f);
		if (!ok) DeleteFileW(path.c_str());
		return ok;
	}

	// CF_DIB / CF_DIBV5 → BGRA、top-down、行紧凑（步长 = w*4）。
	// 只认最常见的 24 / 32 位真彩（截图与常见办公/浏览器程序都给这两种）。
	bool dibToBgra(HGLOBAL h, int& w, int& hgt, std::vector<BYTE>& out)
	{
		if (!h) return false;
		auto* base = static_cast<const BYTE*>(GlobalLock(h));
		if (!base) return false;

		bool ok = false;
		const SIZE_T size = GlobalSize(h);
		if (size >= sizeof(BITMAPINFOHEADER)) {
			const auto* bi = reinterpret_cast<const BITMAPINFOHEADER*>(base);
			const int bw = (int)bi->biWidth;
			const int bhRaw = (int)bi->biHeight;
			const int bh = bhRaw < 0 ? -bhRaw : bhRaw;   // 负 = top-down
			const WORD bpp = bi->biBitCount;
			if (bi->biSize >= sizeof(BITMAPINFOHEADER) && bw > 0 && bh > 0
				&& bw <= 32768 && bh <= 32768
				&& (bi->biCompression == BI_RGB || bi->biCompression == BI_BITFIELDS)
				&& (bpp == 32 || bpp == 24)) {
				size_t offset = bi->biSize;
				// BITMAPINFOHEADER + BI_BITFIELDS：三个掩码紧跟在头后面
				if (bi->biSize == sizeof(BITMAPINFOHEADER) && bi->biCompression == BI_BITFIELDS)
					offset += 3 * sizeof(DWORD);
				const size_t stride = ((size_t)bw * bpp + 31) / 32 * 4;
				if (size >= offset + stride * (size_t)bh) {
					out.assign((size_t)bw * 4 * bh, 0xFF);
					bool anyAlpha = false;
					for (int y = 0; y < bh; ++y) {
						const BYTE* src = base + offset
							+ (bhRaw < 0 ? (size_t)y : (size_t)(bh - 1 - y)) * stride;
						BYTE* dst = out.data() + (size_t)y * bw * 4;
						if (bpp == 32) {
							memcpy(dst, src, (size_t)bw * 4);
							for (int x = 0; x < bw && !anyAlpha; ++x) anyAlpha = dst[x * 4 + 3] != 0;
						}
						else {
							for (int x = 0; x < bw; ++x) {
								dst[x * 4 + 0] = src[x * 3 + 0];
								dst[x * 4 + 1] = src[x * 3 + 1];
								dst[x * 4 + 2] = src[x * 3 + 2];
							}
						}
					}
					// 有些程序给的 32 位 CF_DIB 没有 alpha（全 0）：当成不透明，
					// 否则贴进编辑器是一张全透明的图
					if (bpp == 32 && !anyAlpha)
						for (size_t i = 3; i < out.size(); i += 4) out[i] = 0xFF;
					w = bw;
					hgt = bh;
					ok = true;
				}
			}
		}
		GlobalUnlock(h);
		return ok;
	}
}

bool Util::clipboardImagePaths(std::vector<std::wstring>& paths)
{
	paths.clear();
	// OpenClipboard 可能被别的进程短暂占用：与写剪贴板共用 openClipboardWithRetry()。
	if (!Util::openClipboardWithRetry()) return false;

	// 1) 资源管理器里复制的图片文件：和拖放完全一样，直接把路径交出去（可以有多个）
	const bool hasFiles = IsClipboardFormatAvailable(CF_HDROP) != 0;
	if (hasFiles) {
		if (auto drop = (HDROP)GetClipboardData(CF_HDROP)) {
			const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
			for (UINT i = 0; i < count; ++i) {
				const UINT len = DragQueryFileW(drop, i, nullptr, 0);
				if (len == 0) continue;
				// 多留一个 wchar 给结尾的 '\0'：DragQueryFileW 会写 len+1 个字符，
				// 只按 len 开 string 再传 len+1 属于越界写（即使看起来能用）
				std::wstring p((size_t)len + 1, L'\0');
				if (DragQueryFileW(drop, i, p.data(), len + 1) == 0) continue;
				p.resize(len);
				if (isImageFilePath(p)) paths.push_back(std::move(p));
			}
		}
	}
	if (hasFiles) {
		// 复制的是文件就按文件处理：里面没有图片（比如复制了一个 txt）就是「没得贴」。
		// 不能接着往下取位图 —— 资源管理器给非图片文件也会附一张缩略图，
		// 那样就会把一张 txt 的缩略图贴进画布。
		CloseClipboard();
		return !paths.empty();
	}

	// 2) PNG：浏览器 / Electron / 本软件复制图片都给这个格式。原始字节直接落盘，
	//    不重新编码（无损、也快）；落完读一次文件头，确认不是带脏数据的半截流。
	const UINT cfPng = RegisterClipboardFormatW(L"PNG");
	if (cfPng != 0 && IsClipboardFormatAvailable(cfPng)) {
		if (auto h = (HGLOBAL)GetClipboardData(cfPng)) {
			if (auto* src = static_cast<const BYTE*>(GlobalLock(h))) {
				const std::wstring path = pasteTempPngPath();
				const bool written = writeFileBytes(path, src, GlobalSize(h));
				GlobalUnlock(h);
				if (written && imageSize(path).first > 0) {
					paths.push_back(path);
					CloseClipboard();
					return true;
				}
				DeleteFileW(path.c_str());
			}
		}
	}

	// 3) 位图（CF_DIBV5 / CF_DIB / CF_BITMAP）：解成 BGRA 再按 PNG 落盘
	int w = 0, h = 0;
	std::vector<BYTE> bgra;
	if (!dibToBgra((HGLOBAL)GetClipboardData(CF_DIBV5), w, h, bgra)
		&& !dibToBgra((HGLOBAL)GetClipboardData(CF_DIB), w, h, bgra)) {
		if (auto hbmp = (HBITMAP)GetClipboardData(CF_BITMAP)) {
			BITMAP bm{};
			if (GetObjectW(hbmp, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight > 0
				&& bm.bmWidth <= 32768 && bm.bmHeight <= 32768) {
				BITMAPINFOHEADER bih{};
				bih.biSize = sizeof(bih);
				bih.biWidth = bm.bmWidth;
				bih.biHeight = -bm.bmHeight;   // 负 = top-down
				bih.biPlanes = 1;
				bih.biBitCount = 32;
				bih.biCompression = BI_RGB;
				std::vector<BYTE> px((size_t)bm.bmWidth * 4 * bm.bmHeight);
				if (HDC dc = GetDC(nullptr)) {
					const int got = GetDIBits(dc, hbmp, 0, (UINT)bm.bmHeight, px.data(),
						reinterpret_cast<BITMAPINFO*>(&bih), DIB_RGB_COLORS);
					ReleaseDC(nullptr, dc);
					if (got > 0) {
						for (size_t i = 3; i < px.size(); i += 4) px[i] = 0xFF;
						w = bm.bmWidth;
						h = bm.bmHeight;
						bgra = std::move(px);
					}
				}
			}
		}
	}
	CloseClipboard();
	if (w <= 0 || h <= 0 || bgra.empty()) return false;
	const std::wstring path = pasteTempPngPath();
	if (!Util::saveToFile(path, w, h, bgra.data())) return false;
	paths.push_back(path);
	return true;
}

bool Util::isLargeImage(const int w, const int h)
{
	// 统一分界：按像素总量，不按文件大小。8MP（4K 8.3MP）起走大图剪贴板快路径，
	// 只放一份 32bpp CF_DIB；更小的图仍带 PNG 和 24bpp DIB 以兼容老软件。
	return w > 0 && h > 0 && (long long)w * (long long)h >= 8'000'000ll;
}

bool Util::saveToFile(const std::wstring& path, const int w, const int h, BYTE* data,
	int qualityPercent, bool premultipliedAlpha)
{
	if (path.empty() || w <= 0 || h <= 0 || !data) return false;
	std::wstring ext = std::filesystem::path(path).extension().wstring();
	for (auto& c : ext) c = (wchar_t)towlower(c);
	// 外部图片格式有自己的 alpha 约定，D2D 的预乘 BGRA 不能直接落进编码器：
	// PNG / WebP 保留透明但要求直通 RGB；JPEG / BMP 没有 alpha，先铺白底。
	std::vector<BYTE> normalized;
	const size_t pixelCount = (size_t)w * (size_t)h;
	if (pixelCount > 0 && pixelCount <= SIZE_MAX / 4u) {
		const bool flattensAlpha = ext == L".jpg" || ext == L".jpeg" || ext == L".bmp";
		const bool hasAlpha = ClipboardAlpha::hasTransparency(data, pixelCount);
		if (hasAlpha && (flattensAlpha || premultipliedAlpha)) {
			normalized.resize(pixelCount * 4u);
			if (flattensAlpha)
				ClipboardAlpha::flattenOverWhiteBgra(data, (int)pixelCount, normalized.data(),
					premultipliedAlpha);
			else {
				CopyMemory(normalized.data(), data, normalized.size());
				ClipboardAlpha::unpremultiplyInPlace(normalized.data(), pixelCount);
			}
			data = normalized.data();
		}
	}
	// WebP 走内置编码器（libwebp）：系统 WIC 不一定带 WebP 编码器，不能再依赖它。
	// data 是 top-down BGRA，stride = w * 4。
	if (ext == L".webp") {
		std::vector<uint8_t> encoded;
		const float webpQuality = (qualityPercent > 0) ? (float)qualityPercent : 90.f;
		if (!WebpCodec::EncodeBGRA(data, w, h, w * 4, webpQuality, false, encoded))
			return false;
		std::ofstream file(path, std::ios::binary | std::ios::trunc);
		if (!file) return false;
		file.write(reinterpret_cast<const char*>(encoded.data()), (std::streamsize)encoded.size());
		return file.good();
	}
	// 1080×1080 以上的 PNG 统一走 fpng（快），这个尺寸以内仍用 WIC。
	// qualityPercent 1~99 是 PNG 色深量化，只有图片编辑的合并导出会传；截图/剪贴板固定走默认质量。
	if (ext == L".png" && useFpngForImage(w, h)
		&& (qualityPercent <= 0 || qualityPercent >= 100)) {
		if (encodePngFpngToFile(path, w, h, data)) return true;
		// fpng 失败（内存/参数异常）时退回 WIC，不把导出直接判死
	}
	// PNG「输出质量」= 色深量化：按质量把 RGB 低位清零（有损，颜色数变少、体积更小），
	// 100 或默认时原样输出；透明通道不动，保留画板透明背景。
	std::vector<BYTE> quantized;
	if (ext == L".png" && qualityPercent > 0 && qualityPercent < 100) {
		const int bits = std::clamp((int)std::lround((double)qualityPercent * 8.0 / 100.0), 1, 8);
		const int shift = 8 - bits;
		if (shift > 0) {
			const int step = 1 << shift;
			const int half = step >> 1;
			const size_t bytes = (size_t)w * (size_t)h * 4;
			quantized.assign(data, data + bytes);
			for (size_t i = 0; i < bytes; i += 4) {
				for (size_t c = 0; c < 3; ++c) {
					const int v = ((quantized[i + c] + half) / step) * step;   // 就近取整到 2^shift 的倍数
					quantized[i + c] = (BYTE)std::min(255, v);
				}
			}
			data = quantized.data();
		}
	}
	// 按扩展名选编码容器（PNG/JPEG/BMP）。临时文件与历史缩略图固定走 .png，
	// 所以这里的格式切换只影响用户可见的落盘文件。
	GUID container{}; float quality = -1.f;
	containerForExt(ext, container, quality);
	// 调用方指定了输出质量：覆盖该格式的默认值（PNG/BMP 不吃这个参数）
	if (qualityPercent > 0 && quality >= 0.f)
		quality = std::clamp((float)qualityPercent / 100.f, 0.01f, 1.f);
	ComPtr<IWICImagingFactory> factory;
	auto hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf()));
	auto pngFallback = [&]() {
		if (ext != L".png") return false;
		std::vector<uint8_t> encoded;
		const bool memOk = encodePngFpngToMemory(w, h, data, encoded);
		bool fileOk = false;
		if (memOk) {
			std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
			if (out) {
				out.write(reinterpret_cast<const char*>(encoded.data()), (std::streamsize)encoded.size());
				fileOk = out.good();
			}
		}
		return fileOk;
	};
	if (FAILED(hr)) return pngFallback();
	ComPtr<IWICStream> stream;
	hr = factory->CreateStream(stream.GetAddressOf());
	if (FAILED(hr)) return pngFallback();
	hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
	if (FAILED(hr)) return pngFallback();
	const bool encOk = encodeImage(stream.Get(), w, h, data, container, quality);
	return encOk || pngFallback();
}

// 图标（.ico）：WIC 没有 ico 编码器，这里自己拼容器 —— Vista 起允许条目里直接放 PNG，
// 体积小、透明通道也完整。边长上限 256，超过时按比例缩到 256 以内再编码。
bool Util::saveIcoFile(const std::wstring& path, const int w, const int h, BYTE* data)
{
	if (path.empty() || w <= 0 || h <= 0 || !data) return false;
	int ow = w, oh = h;
	if (w > 256 || h > 256) {
		const float s = 256.f / (float)(std::max)(w, h);
		ow = (std::max)(1, (int)std::lround((float)w * s));
		oh = (std::max)(1, (int)std::lround((float)h * s));
	}
	std::vector<BYTE> scaled;
	const BYTE* src = data;
	if (ow != w || oh != h) {
		ComPtr<IWICImagingFactory> factory;
		if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(factory.GetAddressOf())))) return false;
		ComPtr<IWICBitmap> bmp;
		if (FAILED(factory->CreateBitmapFromMemory((UINT)w, (UINT)h, GUID_WICPixelFormat32bppBGRA,
			(UINT)w * 4, (UINT)((size_t)w * 4 * (size_t)h), data, bmp.GetAddressOf()))) return false;
		ComPtr<IWICBitmapScaler> scaler;
		if (FAILED(factory->CreateBitmapScaler(scaler.GetAddressOf()))
			|| FAILED(scaler->Initialize(bmp.Get(), (UINT)ow, (UINT)oh, WICBitmapInterpolationModeFant)))
			return false;
		ComPtr<IWICFormatConverter> conv;
		if (FAILED(factory->CreateFormatConverter(conv.GetAddressOf()))
			|| FAILED(conv->Initialize(scaler.Get(), GUID_WICPixelFormat32bppBGRA,
				WICBitmapDitherTypeNone, nullptr, 0.f, WICBitmapPaletteTypeCustom)))
			return false;
		scaled.resize((size_t)ow * (size_t)oh * 4);
		if (FAILED(conv->CopyPixels(nullptr, (UINT)ow * 4, (UINT)scaled.size(), scaled.data())))
			return false;
		src = scaled.data();
	}
	std::vector<uint8_t> png;
	if (!encodePngFpngToMemory(ow, oh, src, png)) {
		// fpng 兜底：小图走 WIC 的 PNG 编码器（内存流）
		ComPtr<IStream> mem;
		if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, mem.GetAddressOf())) || !mem) return false;
		if (!encodePng(mem.Get(), ow, oh, const_cast<BYTE*>(src))) return false;
		STATSTG st{};
		if (FAILED(mem->Stat(&st, STATFLAG_NONAME))) return false;
		png.resize((size_t)st.cbSize.QuadPart);
		LARGE_INTEGER zero{};
		if (FAILED(mem->Seek(zero, STREAM_SEEK_SET, nullptr))) return false;
		ULONG read = 0;
		if (FAILED(mem->Read(png.data(), (ULONG)png.size(), &read))) return false;
		png.resize(read);
	}
	if (png.empty()) return false;

	std::ofstream f(path, std::ios::binary | std::ios::trunc);
	if (!f) return false;
	auto put16 = [&f](unsigned short v) { f.write(reinterpret_cast<const char*>(&v), sizeof(v)); };
	auto put32 = [&f](unsigned int v) { f.write(reinterpret_cast<const char*>(&v), sizeof(v)); };
	put16(0); put16(1); put16(1);                    // 保留 / 类型 = 图标 / 数量 = 1
	f.put((char)(ow >= 256 ? 0 : ow));               // 宽（0 表示 256）
	f.put((char)(oh >= 256 ? 0 : oh));               // 高
	f.put(0); f.put(0);                              // 调色板数量 / 保留
	put16(1); put16(32);                             // 颜色平面 / 位深
	put32((unsigned int)png.size());                 // 图像数据长度
	put32(6 + 16);                                   // 图像数据偏移
	f.write(reinterpret_cast<const char*>(png.data()), (std::streamsize)png.size());
	return f.good();
}

namespace {
	// 系统「另存为」对话框的通用外壳：exts / names 逐项对应「保存类型」下拉里的条目，
	// typeIndex 是初始选中项（0 起）。followChosenType=true 时以最终选中的类型为准校正扩展名。
	std::wstring showSaveDialog(HWND hwnd, const std::vector<std::wstring>& exts,
		const std::vector<std::wstring>& names, int typeIndex,
		const std::wstring& defaultName, const std::wstring& defaultDir,
		bool followChosenType = false)
	{
		if (exts.empty() || exts.size() != names.size()) return {};
		typeIndex = std::clamp(typeIndex, 0, (int)exts.size() - 1);

		std::wstring result;
		ComPtr<IFileSaveDialog> saveDialog;
		auto hr = CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(saveDialog.GetAddressOf()));
		if (FAILED(hr)) return result;
		DWORD dwFlags{ 0 };
		saveDialog->GetOptions(&dwFlags);
		saveDialog->SetOptions(dwFlags | FOS_OVERWRITEPROMPT | FOS_STRICTFILETYPES);
		// 过滤器的文本由对话框自己拼成「名称 (*.扩展名)」；数组和字符串只在这里构造一次，
		// SetFileTypes 会把内容拷进对话框，函数返回后释放没问题。
		std::vector<std::wstring> patterns;
		patterns.reserve(exts.size());
		for (const auto& ext : exts) patterns.push_back(L"*." + ext);
		std::vector<COMDLG_FILTERSPEC> filterSpecs;
		filterSpecs.reserve(exts.size());
		for (size_t i = 0; i < exts.size(); ++i)
			filterSpecs.push_back(COMDLG_FILTERSPEC{ names[i].c_str(), patterns[i].c_str() });
		saveDialog->SetFileTypes((UINT)filterSpecs.size(), filterSpecs.data());
		saveDialog->SetFileTypeIndex((UINT)typeIndex + 1);   // COM 接口的类型索引从 1 开始
		saveDialog->SetDefaultExtension(exts[(size_t)typeIndex].c_str());
		auto fileName = defaultName.empty() ? Util::createFileName(exts[(size_t)typeIndex]) : defaultName;
		saveDialog->SetFileName(fileName.c_str());
		if (!defaultDir.empty()) {
			ComPtr<IShellItem> folder;
			if (SUCCEEDED(SHCreateItemFromParsingName(defaultDir.c_str(), nullptr, IID_PPV_ARGS(folder.GetAddressOf()))))
				// 必须用 SetFolder 而不是 SetDefaultFolder：后者只是"没有历史记录时才用"的兜底，
				// 用户上次在别处保存过之后，对话框会重开在上次那个目录，而不是这里指定的目录。
				// 手动保存要求"一打开就在桌面"，所以要每次强制初始目录。
				saveDialog->SetFolder(folder.Get());
		}
		// 用户取消时 Show 返回 HRESULT_FROM_WIN32(ERROR_CANCELLED)，一样走 FAILED 分支
		hr = saveDialog->Show(hwnd);
		if (FAILED(hr)) return result;
		ComPtr<IShellItem> item;
		hr = saveDialog->GetResult(item.GetAddressOf());
		if (FAILED(hr)) return result;
		PWSTR filePath{ nullptr };
		hr = item->GetDisplayName(SIGDN_FILESYSPATH, &filePath);
		if (FAILED(hr)) return result;
		result = filePath;
		CoTaskMemFree(filePath);

		// 切换「保存类型」时系统一般会同步改掉文件名里的扩展名，但用户手动敲的扩展名不会被纠正。
		// 不兜这一下就会出现「选了 JPEG，文件却还叫 xxx.png」——内容与扩展名对不上，
		// 下游 saveToFile 是按扩展名选编码器的，等于偷偷换了格式。
		// 只在图片另存为时启用：文本 / 配置 / 视频这些对话框保持原来的“用户写什么就是什么”。
		UINT chosen{ 0 };
		if (followChosenType && SUCCEEDED(saveDialog->GetFileTypeIndex(&chosen))
			&& chosen >= 1 && chosen <= exts.size()) {
			const std::wstring& want = exts[(size_t)chosen - 1];
			std::filesystem::path file(result);
			std::wstring have = file.extension().wstring();
			if (!have.empty() && have.front() == L'.') have.erase(have.begin());
			for (auto& c : have) c = (wchar_t)towlower(c);
			if (have != want) file.replace_extension(L"." + want);
			result = file.wstring();
		}
		return result;
	}
}

std::wstring Util::getSaveFilePath(HWND hwnd, const std::wstring& ext, const std::wstring& defaultName,
	const std::wstring& defaultDir)
{
	return showSaveDialog(hwnd, { ext }, { Lang::get(L"util.file") }, 0, defaultName, defaultDir);
}

std::wstring Util::getImageSaveFilePath(HWND hwnd, const std::wstring& ext, const std::wstring& defaultName,
	const std::wstring& defaultDir)
{
	// 受支持的图片格式，和设置页「文件输出 → 截图保存格式」的四个选项保持一致。
	// 名字只写格式名，系统会自己补成「PNG (*.png)」这种显示形式。
	struct Format { const wchar_t* ext; const wchar_t* name; };
	static constexpr Format kFormats[]{
		{ L"png",  L"PNG" },
		{ L"jpg",  L"JPEG" },
		{ L"webp", L"WebP" },
		{ L"bmp",  L"BMP" },
	};
	std::wstring want = ext;
	for (auto& c : want) c = (wchar_t)towlower(c);
	if (want == L"jpeg") want = L"jpg";

	std::vector<std::wstring> exts, names;
	int defaultIndex = 0;
	for (const auto& fmt : kFormats) {
		if (want == fmt.ext) defaultIndex = (int)exts.size();
		exts.push_back(fmt.ext);
		names.push_back(fmt.name);
	}
	// 调用方给的默认名可能自带扩展名。先去掉受支持的那几种，让对话框按当前类型补：
	// 否则系统会在原扩展名后面再追加一个，得到 "SnowAir.png.webp" 这种双后缀。
	std::wstring baseName = defaultName;
	if (!baseName.empty()) {
		std::filesystem::path name(baseName);
		std::wstring have = name.extension().wstring();
		if (!have.empty() && have.front() == L'.') have.erase(have.begin());
		for (auto& c : have) c = (wchar_t)towlower(c);
		const bool imageExt = have == L"jpeg"
			|| std::any_of(std::begin(kFormats), std::end(kFormats),
				[&](const Format& fmt) { return have == fmt.ext; });
		if (imageExt) baseName = (name.parent_path() / name.stem()).wstring();
	}
	// 认不出来的扩展名（空串、历史配置里的 avif/jxl 等）退化成 PNG
	return showSaveDialog(hwnd, exts, names, defaultIndex, baseName, defaultDir, true);
}

std::wstring Util::lastSaveDir(bool video)
{
	const wchar_t* value = video ? L"LastVideoDir" : L"LastShotDir";
	wchar_t buf[MAX_PATH * 2]{};
	DWORD cb = (DWORD)sizeof(buf);
	if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\SnowAir\\SaveDir", value,
		RRF_RT_REG_SZ, nullptr, buf, &cb) == ERROR_SUCCESS && buf[0]) {
		return buf;
	}
	return desktopDir().wstring();
}

void Util::rememberSaveDir(bool video, const std::wstring& filePath)
{
	const auto slash = filePath.find_last_of(L"\\/");
	if (slash == std::wstring::npos || slash == 0) return;
	const std::wstring dir = filePath.substr(0, slash);
	HKEY key{};
	if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\SnowAir\\SaveDir", 0, nullptr,
		0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return;
	const wchar_t* value = video ? L"LastVideoDir" : L"LastShotDir";
	RegSetValueExW(key, value, 0, REG_SZ, reinterpret_cast<const BYTE*>(dir.c_str()),
		(DWORD)((dir.size() + 1) * sizeof(wchar_t)));
	RegCloseKey(key);
}

std::wstring Util::createFileName(const std::wstring& ext)
{
	SYSTEMTIME st;
	GetLocalTime(&st);
	return wfmt(L"%04d%02d%02d%02d%02d%02d%03d.%s",
		st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, ext.c_str());
}

std::vector<BYTE> Util::captureScreen(const int x, const int y, const int w, const int h)
{
	std::vector<BYTE> data;
	if (w <= 0 || h <= 0) return data;
	HDC hScreen = GetDC(nullptr);
	if (!hScreen) return data;
	HDC hDC = CreateCompatibleDC(hScreen);
	if (!hDC) { ReleaseDC(nullptr, hScreen); return data; }
	HBITMAP hBitmap = CreateCompatibleBitmap(hScreen, w, h);
	if (!hBitmap) { DeleteDC(hDC); ReleaseDC(nullptr, hScreen); return data; }
	auto oldObj = SelectObject(hDC, hBitmap);
	if (!oldObj || oldObj == HGDI_ERROR) {
		DeleteObject(hBitmap);
		DeleteDC(hDC);
		ReleaseDC(nullptr, hScreen);
		return data;
	}
	// BitBlt / GetDIBits 都会失败（桌面被锁、显示驱动重置、会话切换、受保护内容…）。
	// 以前不看返回值：失败时 data 已经是 w*h*4 的全零缓冲，会被当成「一张全黑截图」
	// 一路交给截图界面（按 F1 整屏黑）。现在失败就返回空，调用方会重试 / 走别的采集路径。
	const BOOL blitted = BitBlt(hDC, 0, 0, w, h, hScreen, x, y, SRCCOPY);
	ReleaseDC(nullptr, hScreen);
	data.resize((size_t)w * 4 * h);
	BITMAPINFO bmi{};
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth = w;
	// 负高度 = top-down，第一行就是屏幕最上面那行，省掉后续所有翻转
	bmi.bmiHeader.biHeight = -h;
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;
	const int lines = blitted
		? GetDIBits(hDC, hBitmap, 0, h, data.data(), &bmi, DIB_RGB_COLORS) : 0;
	SelectObject(hDC, oldObj);
	DeleteDC(hDC);
	DeleteObject(hBitmap);
	if (!blitted || lines != h) {
		RunLog::warn(wfmt(L"capture: GDI screen grab failed (blt=%d lines=%d/%d), returning empty",
			(int)blitted, lines, h));
		data.clear();
	}
	return data;
}

std::vector<BYTE> Util::scaleBGRA(const BYTE* src, int sw, int sh, int dw, int dh)
{
	std::vector<BYTE> out;
	if (!src || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return out;
	out.resize((size_t)dw * dh * 4);
	// Catmull-Rom（a = -0.5）双三次插值：比双线性锐利。小图/小字放大后笔画更清楚 ——
	// 双线性会把笔画糊开，Windows OCR 这类对小字敏感的场景常因此把字形认成别的字（甚至乱码）。
	auto kernel = [](float d) -> float {
		d = std::fabs(d);
		constexpr float a = -0.5f;
		if (d <= 1.f) return (a + 2.f) * d * d * d - (a + 3.f) * d * d + 1.f;
		if (d < 2.f) return a * d * d * d - 5.f * a * d * d + 8.f * a * d - 4.f * a;
		return 0.f;
	};
	for (int y = 0; y < dh; ++y) {
		const float fy = (sh == 1) ? 0.f : (y + 0.5f) * sh / dh - 0.5f;
		const int iy = (int)std::floor(fy);
		const float ty = fy - iy;
		float wy[4]; float wsumY = 0.f;
		for (int j = 0; j < 4; ++j) { wy[j] = kernel((float)(j - 1) - ty); wsumY += wy[j]; }
		if (wsumY == 0.f) wsumY = 1.f;
		for (int x = 0; x < dw; ++x) {
			const float fx = (sw == 1) ? 0.f : (x + 0.5f) * sw / dw - 0.5f;
			const int ix = (int)std::floor(fx);
			const float tx = fx - ix;
			float wx[4]; float wsumX = 0.f;
			for (int i = 0; i < 4; ++i) { wx[i] = kernel((float)(i - 1) - tx); wsumX += wx[i]; }
			if (wsumX == 0.f) wsumX = 1.f;
			const float inv = 1.f / (wsumX * wsumY);
			for (int c = 0; c < 4; ++c) {
				float acc = 0.f;
				for (int j = 0; j < 4; ++j) {
					const int yy = std::clamp(iy - 1 + j, 0, sh - 1);
					for (int i = 0; i < 4; ++i) {
						const int xx = std::clamp(ix - 1 + i, 0, sw - 1);
						acc += src[((size_t)yy * sw + xx) * 4 + c] * wx[i] * wy[j];
					}
				}
				out[((size_t)y * dw + x) * 4 + c] = (BYTE)std::clamp(acc * inv + 0.5f, 0.f, 255.f);
			}
		}
	}
	return out;
}

void Util::addFileToClipboard(const std::wstring& filePath)
{
	(void)addFilesToClipboard({ filePath });
}

void Util::addFileToClipboardCut(const std::wstring& filePath)
{
	(void)addFilesToClipboard({ filePath }, true);
}

bool Util::addFilesToClipboard(const std::vector<std::wstring>& paths, bool cut)
{
	if (paths.empty()) return false;
	std::vector<std::wstring> list;
	list.reserve(paths.size());
	for (const auto& path : paths) {
		std::error_code ec;
		if (!path.empty() && std::filesystem::exists(path, ec)) list.push_back(path);
	}
	if (list.empty()) return false;
	// 与图片复制共用同一套 OpenClipboard 重试。
	if (!Util::openClipboardWithRetry()) return false;
	EmptyClipboard();
	// DROPFILES 之后紧跟「路径\0路径\0…\0」：最后再补一个 \0 结束整个列表
	size_t chars = 0;
	for (const auto& path : list) chars += path.length() + 1;
	auto totalSize = sizeof(DROPFILES) + (chars + 1) * sizeof(wchar_t);
	auto hGlobal = GlobalAlloc(GMEM_MOVEABLE, totalSize);
	if (!hGlobal) {
		CloseClipboard();
		return false;
	}
	auto pDropFiles = static_cast<DROPFILES*>(GlobalLock(hGlobal));
	if (!pDropFiles) {
		GlobalFree(hGlobal);
		CloseClipboard();
		return false;
	}
	pDropFiles->pFiles = sizeof(DROPFILES);
	pDropFiles->fWide = TRUE;
	auto dest = reinterpret_cast<wchar_t*>(pDropFiles + 1);
	for (const auto& path : list) {
		wcscpy_s(dest, path.length() + 1, path.c_str());
		dest += path.length() + 1;
	}
	*dest = L'\0';
	GlobalUnlock(hGlobal);
	// 成功后 HGLOBAL 归剪切板所有，只在失败时自己释放
	const bool wrote = SetClipboardData(CF_HDROP, hGlobal) != nullptr;
	if (!wrote) GlobalFree(hGlobal);
	// 「剪切」：资源管理器读这个私有格式决定粘贴是移动还是复制。
	// 注意必须在 CF_HDROP 之后写，且同样交给剪切板管理内存。
	if (wrote && cut) {
		const UINT effectFormat = RegisterClipboardFormatW(L"Preferred DropEffect");
		if (effectFormat != 0) {
			if (auto hEffect = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD))) {
				if (auto pEffect = static_cast<DWORD*>(GlobalLock(hEffect))) {
					*pEffect = DROPEFFECT_MOVE;
					GlobalUnlock(hEffect);
					if (!SetClipboardData(effectFormat, hEffect)) GlobalFree(hEffect);
				} else {
					GlobalFree(hEffect);
				}
			}
		}
	}
	CloseClipboard();
	if (!wrote) return false;
	// 与 saveToClipboard 一致：这是本软件自己写剪贴板，监听端不应再记录一条。
	// 录屏收尾需要先把成片放进剪贴板；此前缺少此标记时，面板会多出一张「文件名」卡
	// （历史中已有录屏卡，预览图与文件名重复成两条）。
	if (auto* s = Setting::get()) s->markOwnClipboardWrite();
	return true;
}

std::vector<CodeHit> Util::readCodes(const int w, const int h, const BYTE* data, bool thorough, bool qrOnly)
{
	std::vector<CodeHit> out;
	if (w <= 0 || h <= 0 || !data) return out;

	auto utf8ToW = [](const std::string& s) {
		if (s.empty()) return std::wstring();
		int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
		if (n <= 0) return std::wstring();
		std::wstring str(n, 0);
		MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), str.data(), n);
		return str;
	};

	// 大图先缩到 ~1080p 再解：解码成本基本跟像素面积走，而屏幕上的码缩一半照样认得出来。
	// 坐标最后按比例换回原图，调用方拿到的仍是原始像素坐标。
	static constexpr double kMaxPixels = 1920.0 * 1080.0;
	int dw = w, dh = h;
	const double scale = std::sqrt(kMaxPixels / ((double)w * (double)h));
	if (scale < 1.0) {
		dw = (std::max)(1, (int)std::floor(w * scale));
		dh = (std::max)(1, (int)std::floor(h * scale));
	}
	std::vector<BYTE> scaled;
	const BYTE* src = data;
	if (dw != w || dh != h) {
		scaled = scaleBGRA(data, w, h, dw, dh);
		if (!scaled.empty()) src = scaled.data();
		else { dw = w; dh = h; }
	}
	const double invScaleX = (double)w / (double)dw;
	const double invScaleY = (double)h / (double)dh;

	// 只开这两类：二维码 + 常见零售/书本条码（EAN/UPC）与物流/单据常用的一维码。
	// 全开线性码会让扫描线数量翻几倍，而截图里几乎见不到 Codabar/Code93/DataBar。
	try {
		ZXing::ImageView image(src, dw, dh, ZXing::ImageFormat::BGRA);
		ZXing::BarcodeFormats formats =
			ZXing::BarcodeFormat::QRCode
			| ZXing::BarcodeFormat::EAN13
			| ZXing::BarcodeFormat::EAN8
			| ZXing::BarcodeFormat::UPCA
			| ZXing::BarcodeFormat::UPCE
			| ZXing::BarcodeFormat::Code128
			| ZXing::BarcodeFormat::Code39
			| ZXing::BarcodeFormat::ITF;
		if (qrOnly) formats = ZXing::BarcodeFormat::QRCode;
		ZXing::ReaderOptions opts;
		opts.setFormats(formats);
		// 自动预扫只做"一眼就能看出来"的那一遍：屏幕上正对、清晰的码一次就中。
		// 手动入口（thorough）才付 tryHarder/tryRotate 的钱。
		opts.setTryHarder(thorough);
		opts.setTryRotate(thorough);
		opts.setMaxNumberOfSymbols(16);
		auto barcodes = ZXing::ReadBarcodes(image, opts);
		for (const auto& code : barcodes) {
			if (!code.isValid()) continue;
			auto text = utf8ToW(code.text());
			if (text.empty()) continue;
			// 四角 → 包围盒（旋转过的码也能框住）
			const auto& pos = code.position();
			int minX = INT_MAX, minY = INT_MAX, maxX = INT_MIN, maxY = INT_MIN;
			for (const auto& p : pos) {
				minX = (std::min)(minX, p.x);
				maxX = (std::max)(maxX, p.x);
				minY = (std::min)(minY, p.y);
				maxY = (std::max)(maxY, p.y);
			}
			if (maxX <= minX || maxY <= minY) continue;
			CodeHit hit;
			hit.text = std::move(text);
			// 缩过图：坐标换回原始像素
			hit.rect = RECT{
				(std::max)(0, (int)std::floor(minX * invScaleX)),
				(std::max)(0, (int)std::floor(minY * invScaleY)),
				(std::min)(w - 1, (int)std::ceil(maxX * invScaleX)),
				(std::min)(h - 1, (int)std::ceil(maxY * invScaleY)) };
			out.push_back(std::move(hit));
		}
	}
	catch (...) {
	}
	return out;
}


void Util::cursorBodyOffset(float& dx, float& dy)
{
	dx = 0.f;
	dy = 0.f;

	// 形状不变时复用上次结果：本函数由录制期的光标轮询驱动，逐次重画位图不划算
	static HCURSOR s_cur = nullptr;
	static bool s_valid = false;
	static float s_dx = 0.f;
	static float s_dy = 0.f;

	CURSORINFO ci{};
	ci.cbSize = sizeof(ci);
	// 单击放大期间 WinCap 会临时 ShowCursor(FALSE)。这时 GetCursorInfo 仍可能给出句柄，
	// 也可能给回另一个（本线程的）光标；无论哪种都不能把圆心退回热点，否则镜头会在
	// 单击开始/结束时"跳"一下 —— 形状解析失败或取不到光标时沿用上一次的有效偏移。
	if (!GetCursorInfo(&ci) || !ci.hCursor) {
		if (s_valid) { dx = s_dx; dy = s_dy; }
		return;
	}
	if (ci.hCursor == s_cur && s_valid) {
		dx = s_dx;
		dy = s_dy;
		return;
	}

	ICONINFO ii{};
	if (!GetIconInfo(ci.hCursor, &ii)) return;
	// 单色光标只有 AND/XOR 掩码（总高度为图形高度的两倍），没有颜色位图
	const bool mono = (ii.hbmColor == nullptr);
	BITMAP bm{};
	if (GetObjectW(mono ? ii.hbmMask : ii.hbmColor, sizeof(bm), &bm)
		&& bm.bmWidth > 0 && bm.bmHeight > 0) {
		const int w = bm.bmWidth;
		const int h = mono ? bm.bmHeight / 2 : bm.bmHeight;
		HDC screen = (h > 0) ? GetDC(nullptr) : nullptr;
		HDC mem = screen ? CreateCompatibleDC(screen) : nullptr;
		void* bits = nullptr;
		HBITMAP dib = nullptr;
		if (mem) {
			// 32bpp、top-down：DrawIconEx 会把带 alpha 的光标原样画进来；屏幕坐标系 y 向下，与热点一致
			BITMAPINFO bi{};
			bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
			bi.bmiHeader.biWidth = w;
			bi.bmiHeader.biHeight = -h;
			bi.bmiHeader.biPlanes = 1;
			bi.bmiHeader.biBitCount = 32;
			bi.bmiHeader.biCompression = BI_RGB;
			dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
		}

		int minX = w, minY = h, maxX = -1, maxY = -1;
		if (dib && bits) {
			auto* px = static_cast<UINT32*>(bits);
			// 单色光标没有 alpha 通道：先铺一层哨兵色，未被图形覆盖的像素保持哨兵值
			constexpr UINT32 kSentinel = 0xFFFF00FFu;
			if (mono) {
				for (size_t i = 0, n = (size_t)w * h; i < n; i++) px[i] = kSentinel;
			}
			HGDIOBJ old = SelectObject(mem, dib);
			DrawIconEx(mem, 0, 0, ci.hCursor, w, h, 0, nullptr, DI_NORMAL);
			SelectObject(mem, old);
			for (int y = 0; y < h; y++) {
				for (int x = 0; x < w; x++) {
					const UINT32 v = px[(size_t)y * w + x];
					const bool opaque = mono ? (v != kSentinel) : ((v >> 24) != 0u);
					if (!opaque) continue;
					if (x < minX) minX = x;
					if (x > maxX) maxX = x;
					if (y < minY) minY = y;
					if (y > maxY) maxY = y;
				}
			}
		}

		if (dib) DeleteObject(dib);
		if (mem) DeleteDC(mem);
		if (screen) ReleaseDC(nullptr, screen);

		// 位图坐标与热点同以左上为原点、y 向下，包围盒中心减热点即得偏置
		if (maxX >= minX && maxY >= minY) {
			s_dx = (minX + maxX) * 0.5f - (float)ii.xHotspot;
			s_dy = (minY + maxY) * 0.5f - (float)ii.yHotspot;
			s_cur = ci.hCursor;
			s_valid = true;
			dx = s_dx;
			dy = s_dy;
		}
	}
	if (ii.hbmColor) DeleteObject(ii.hbmColor);
	if (ii.hbmMask) DeleteObject(ii.hbmMask);
}

// ================= History 辅助：id → 条目 filePath 查找 =================
static std::wstring findHistoryFilePath(const std::wstring& id)
{
	auto list = Setting::get()->getHistoryItems();
	for (auto& it : list) if (it.id == id) return it.filePath;
	// 目录扫描出来的条目把路径直接当 id
	std::error_code ec;
	if (std::filesystem::exists(id, ec)) return id;
	return L"";
}

// WIC 从文件解码成 BGRA、top-down、行紧凑 (步长 = w*4) 向量；失败返回 {0,0,空}
std::tuple<int, int, std::vector<BYTE>> Util::loadImagePixels(const std::wstring& path)
{
	std::tuple<int, int, std::vector<BYTE>> empty{ 0, 0, {} };
	if (path.empty() || !std::filesystem::exists(path)) return empty;
	ComPtr<IWICImagingFactory> factory;
	if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf()))))
		return empty;
	ComPtr<IWICBitmapDecoder> decoder;
	if (FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, decoder.GetAddressOf())))
		return empty;
	ComPtr<IWICBitmapFrameDecode> frame;
	if (FAILED(decoder->GetFrame(0, frame.GetAddressOf()))) return empty;
	UINT w = 0, h = 0;
	if (FAILED(frame->GetSize(&w, &h))) return empty;
	if (w == 0 || h == 0) return empty;
	// 转 32bpp BGRA
	ComPtr<IWICFormatConverter> conv;
	if (FAILED(factory->CreateFormatConverter(conv.GetAddressOf()))) return empty;
	if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
		nullptr, 0.0, WICBitmapPaletteTypeCustom))) return empty;
	std::vector<BYTE> data(size_t(w) * 4u * h);
	UINT stride = (UINT)w * 4;
	if (FAILED(conv->CopyPixels(nullptr, stride, (UINT)data.size(), data.data()))) return empty;
	return { (int)w, (int)h, std::move(data) };
}

std::pair<int, int> Util::imageSize(const std::wstring& path)
{
	if (path.empty() || !std::filesystem::exists(path)) return { 0, 0 };
	ComPtr<IWICImagingFactory> factory;
	if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf()))))
		return { 0, 0 };
	ComPtr<IWICBitmapDecoder> decoder;
	if (FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
		WICDecodeMetadataCacheOnDemand, decoder.GetAddressOf()))) return { 0, 0 };
	ComPtr<IWICBitmapFrameDecode> frame;
	if (FAILED(decoder->GetFrame(0, frame.GetAddressOf()))) return { 0, 0 };
	UINT w = 0, h = 0;
	if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) return { 0, 0 };
	return { (int)w, (int)h };
}

namespace {
uint32_t be32(const unsigned char* p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
uint32_t le32(const unsigned char* p)
{
	return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}
bool pngIsAnimated(const std::wstring& path)
{
	static const unsigned char kSig[8]{ 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	std::ifstream in(path, std::ios::binary);
	unsigned char sig[8]{};
	if (!in.read(reinterpret_cast<char*>(sig), 8) || std::memcmp(sig, kSig, 8) != 0)
		return false;
	// acTL 必须出现在 IDAT 之前；静态 PNG 读到 IDAT 就可以结束。
	for (int guard = 0; guard < 64; ++guard) {
		unsigned char len[4]{}, type[4]{};
		if (!in.read(reinterpret_cast<char*>(len), 4) ||
			!in.read(reinterpret_cast<char*>(type), 4))
			return false;
		const uint32_t size = be32(len);
		if (std::memcmp(type, "acTL", 4) == 0) return true;
		if (std::memcmp(type, "IDAT", 4) == 0 || std::memcmp(type, "IEND", 4) == 0)
			return false;
		in.seekg(static_cast<std::streamoff>(size) + 4, std::ios::cur);
	}
	return false;
}
	bool webpIsAnimated(const std::wstring& path)
	{
	std::ifstream in(path, std::ios::binary);
	char hdr[12]{};
	if (!in.read(hdr, 12) || std::memcmp(hdr, "RIFF", 4) != 0 ||
		std::memcmp(hdr + 8, "WEBP", 4) != 0)
		return false;
	for (int guard = 0; guard < 32; ++guard) {
		char fourcc[4]{};
		unsigned char len[4]{};
		if (!in.read(fourcc, 4) || !in.read(reinterpret_cast<char*>(len), 4))
			return false;
		const uint32_t size = le32(len);
		if (std::memcmp(fourcc, "ANIM", 4) == 0) return true;
		if (std::memcmp(fourcc, "VP8X", 4) == 0) {
			unsigned char flags = 0;
			if (!in.read(reinterpret_cast<char*>(&flags), 1)) return false;
			return (flags & 0x02) != 0;   // VP8X animation flag
		}
		if (std::memcmp(fourcc, "VP8 ", 4) == 0 || std::memcmp(fourcc, "VP8L", 4) == 0)
			return false;
		in.seekg(static_cast<std::streamoff>(size) + (size & 1), std::ios::cur);
		}
		return false;
	}

	struct AnimCacheEntry
	{
		unsigned long long writeTime{ 0 };
		unsigned long long size{ 0 };
		bool animated{ false };
	};
	// 每次呼出剪贴板 / 刷新历史页都会对上百张截图逐张问「是不是动图」，
	// 每张都开文件读 PNG 头（本机 110 张约 11ms）是这里的大头。按
	// 「路径 + 修改时间 + 大小」缓存：文件没变就不再读盘，缓存只记布尔值。
	std::unordered_map<std::wstring, AnimCacheEntry> g_animCache;
	std::mutex g_animCacheMutex;
}

bool Util::isAnimatedImage(const std::wstring& path)
{
	if (path.empty()) return false;
	std::wstring ext = std::filesystem::path(path).extension().wstring();
	for (auto& c : ext) c = (wchar_t)towlower(c);
	if (ext == L".apng") return true;
	if (ext != L".gif" && ext != L".webp" && ext != L".png") return false;

	WIN32_FILE_ATTRIBUTE_DATA fad{};
	if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return false;
	if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
	const unsigned long long writeTime =
		(static_cast<unsigned long long>(fad.ftLastWriteTime.dwHighDateTime) << 32)
		| fad.ftLastWriteTime.dwLowDateTime;
	const unsigned long long size =
		(static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
	{
		std::lock_guard<std::mutex> lock(g_animCacheMutex);
		auto found = g_animCache.find(path);
		if (found != g_animCache.end() && found->second.size == size
			&& found->second.writeTime == writeTime)
			return found->second.animated;
	}
	bool animated = false;
	if (ext == L".gif") {
		std::ifstream in(path, std::ios::binary);
		char hdr[6]{};
		animated = in.read(hdr, 6) &&
			(std::memcmp(hdr, "GIF87a", 6) == 0 || std::memcmp(hdr, "GIF89a", 6) == 0);
	}
	else if (ext == L".webp") animated = webpIsAnimated(path);
	else if (ext == L".png") animated = pngIsAnimated(path);
	{
		std::lock_guard<std::mutex> lock(g_animCacheMutex);
		if (g_animCache.size() >= 1024) g_animCache.clear();
		g_animCache[path] = AnimCacheEntry{ writeTime, size, animated };
	}
	return animated;
}

bool Util::isImagePath(const std::wstring& path)
{
	if (path.empty()) return false;
	std::wstring ext = std::filesystem::path(path).extension().wstring();
	for (auto& c : ext) c = (wchar_t)towlower(c);
	return ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".bmp"
		|| ext == L".gif" || ext == L".webp";
}

std::wstring Util::formatFileSize(uintmax_t bytes)
{
	if (bytes < 1024) return std::to_wstring(bytes) + L" B";
	const wchar_t* units[] = { L"KB", L"MB", L"GB", L"TB" };
	double v = (double)bytes;
	int unit = -1;
	do {
		v /= 1024.0;
		++unit;
	} while (v >= 1024.0 && unit < 3);
	wchar_t buf[32]{};
	swprintf_s(buf, L"%.1f %s", v, units[unit]);
	return buf;
}

std::wstring Util::formatDuration(int seconds)
{
	wchar_t buf[24]{};
	if (seconds >= 3600)
		swprintf_s(buf, L"%d:%02d:%02d", seconds / 3600, (seconds % 3600) / 60, seconds % 60);
	else
		swprintf_s(buf, L"%02d:%02d", seconds / 60, seconds % 60);
	return buf;
}

// 视频宽高/时长走属性系统（GPS_DEFAULT）：和资源管理器「详细信息」读的是同一份数据。
// 某些容器（尤其 mkv / 无解码器）取不到值，调用方按 0 处理即可。缓存按小写路径去重。
namespace {
	struct CachedMediaInfo { int w{ 0 }, h{ 0 }, dur{ 0 }; bool valid{ false }; };
	// 只在 UI 线程调用（贴屏卡片创建时），不需要加锁；静态表随进程存活，避免重复解析
	std::unordered_map<std::wstring, CachedMediaInfo> g_mediaInfoCache;

	unsigned long long readStoreUInt(IPropertyStore* store, const PROPERTYKEY& key)
	{
		if (!store) return 0;
		// 零初始化的 PROPVARIANT 等价于 PropVariantInit 的结果（vt = VT_EMPTY）
		PROPVARIANT v{};
		unsigned long long out = 0;
		if (SUCCEEDED(store->GetValue(key, &v))) {
			if (v.vt == VT_UI4) out = v.ulVal;
			else if (v.vt == VT_UI8) out = v.uhVal.QuadPart;
			else if (v.vt == VT_I4) out = v.lVal < 0 ? 0ull : (unsigned long long)v.lVal;
		}
		PropVariantClear(&v);
		return out;
	}
}

Util::MediaInfo Util::mediaInfo(const std::wstring& path)
{
	MediaInfo out{};
	if (path.empty()) return out;
	std::wstring key = path;
	for (auto& c : key) c = (wchar_t)towlower(c);
	if (auto it = g_mediaInfoCache.find(key); it != g_mediaInfoCache.end()) {
		out.width = it->second.w;
		out.height = it->second.h;
		out.durationSec = it->second.dur;
		return out;
	}
	ComPtr<IShellItem2> item;
	if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(item.GetAddressOf()))) && item) {
		ComPtr<IPropertyStore> store;
		if (SUCCEEDED(item->GetPropertyStore(GPS_DEFAULT, IID_PPV_ARGS(store.GetAddressOf()))) && store) {
			out.width = (int)readStoreUInt(store.Get(), PKEY_Video_FrameWidth);
			out.height = (int)readStoreUInt(store.Get(), PKEY_Video_FrameHeight);
			// PKEY_Media_Duration 是 100ns 单位
			out.durationSec = (int)(readStoreUInt(store.Get(), PKEY_Media_Duration) / 10000000ull);
		}
	}
	g_mediaInfoCache[key] = CachedMediaInfo{ out.width, out.height, out.durationSec, true };
	return out;
}

int Util::folderItemCount(const std::wstring& path, int cap)
{
	if (path.empty() || cap <= 0) return 0;
	std::error_code ec;
	std::filesystem::directory_iterator it(path, ec), end;
	if (ec) return 0;
	int n = 0;
	for (; it != end; it.increment(ec)) {
		if (ec) break;
		if (++n >= cap) return cap;
	}
	return n;
}

namespace {
	// 图标缓存键：文件夹一张，其它按扩展名各一张（同类型共用，不给每个文件单独取图标）
	std::wstring typeIconKey(const std::wstring& path, bool isDir)
	{
		if (isDir) return L"v1_folder";
		std::wstring ext = std::filesystem::path(path).extension().wstring();
		if (!ext.empty() && ext.front() == L'.') ext.erase(ext.begin());
		std::wstring key = L"v1_ext";
		for (wchar_t c : ext) {
			c = (wchar_t)towlower(c);
			// 只留字母数字，其余一律 '_'：缓存文件名不能被怪字符带坏
			const bool ok = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z');
			key.push_back(ok ? c : L'_');
		}
		return key == L"v1_ext" ? L"v1_file" : key;
	}

	// HICON → BGRA（直通 alpha，正好是 PNG 编码要的格式）。老式图标颜色位图没有 alpha 通道，
	// 这时用 AND 掩码补不透明度（掩码位 0 = 不透明）。
	bool iconToBgra(HICON icon, int& outW, int& outH, std::vector<BYTE>& out)
	{
		if (!icon) return false;
		ICONINFO ii{};
		if (!GetIconInfo(icon, &ii)) return false;
		bool ok = false;
		BITMAP bm{};
		if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight > 0) {
			const int w = bm.bmWidth, h = bm.bmHeight;
			std::vector<BYTE> px((size_t)w * h * 4);
			BITMAPINFO bi{};
			bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
			bi.bmiHeader.biWidth = w;
			bi.bmiHeader.biHeight = -h;   // top-down
			bi.bmiHeader.biPlanes = 1;
			bi.bmiHeader.biBitCount = 32;
			bi.bmiHeader.biCompression = BI_RGB;
			HDC dc = GetDC(nullptr);
			const int got = dc ? GetDIBits(dc, ii.hbmColor, 0, (UINT)h, px.data(), &bi, DIB_RGB_COLORS) : 0;
			if (dc) ReleaseDC(nullptr, dc);
			if (got == h) {
				bool anyAlpha = false;
				for (size_t i = 3; i < px.size(); i += 4) {
					if (px[i]) { anyAlpha = true; break; }
				}
				if (!anyAlpha && ii.hbmMask) {
					BITMAP mb{};
					if (GetObjectW(ii.hbmMask, sizeof(mb), &mb) && mb.bmWidth == w && mb.bmHeight > 0) {
						const int stride = ((mb.bmWidth + 31) / 32) * 4;
						std::vector<BYTE> bits((size_t)stride * (size_t)mb.bmHeight);
						if (GetBitmapBits(ii.hbmMask, (LONG)bits.size(), bits.data()) == (LONG)bits.size()) {
							// 单色图标掩码可能是 2 倍高（AND + XOR）；按图标高度取靠下的那段
							const int offY = (std::max)(0, (int)mb.bmHeight - h);
							for (int y = 0; y < h; ++y) {
								const BYTE* row = bits.data() + (size_t)(offY + y) * stride;
								for (int x = 0; x < w; ++x) {
									const bool transparent = ((row[x >> 3] >> (7 - (x & 7))) & 1) != 0;
									px[((size_t)y * w + x) * 4 + 3] = transparent ? 0 : 255;
								}
							}
						}
					}
				}
				outW = w;
				outH = h;
				out.swap(px);
				ok = true;
			}
		}
		if (ii.hbmColor) DeleteObject(ii.hbmColor);
		if (ii.hbmMask) DeleteObject(ii.hbmMask);
		return ok;
	}
}

std::wstring Util::resolveFileTarget(const std::wstring& path)
{
	if (path.empty()) return path;
	const std::filesystem::path file(path);
	if (_wcsicmp(file.extension().c_str(), L".lnk") != 0) return path;

	ComPtr<IShellLinkW> link;
	if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(link.GetAddressOf()))) || !link) return path;
	ComPtr<IPersistFile> persist;
	if (FAILED(link.As(&persist)) || !persist) return path;
	if (FAILED(persist->Load(path.c_str(), STGM_READ))) return path;

	wchar_t target[32768]{};
	if (FAILED(link->GetPath(target, ARRAYSIZE(target), nullptr, 0)) || !target[0]) return path;
	return target;
}

bool Util::isShellNamespacePath(const std::wstring& path)
{
	if (path.size() >= 2 && path[0] == L':' && path[1] == L':') return true;
	return _wcsnicmp(path.c_str(), L"shell:", 6) == 0;
}

bool Util::isSupportedClipboardFile(const std::wstring& path)
{
	if (path.empty() || isShellNamespacePath(path)) return false;
	std::error_code ec;
	if (!std::filesystem::exists(path, ec) || ec) return false;
	// 快捷方式输出的是解析后的目标；目标若是 Shell 命名空间，仍无法写回普通文件列表。
	const std::wstring target = resolveFileTarget(path);
	return target.empty() || !isShellNamespacePath(target);
}

std::wstring Util::typeIconPng(const std::wstring& path, bool isDir)
{
	auto* s = Setting::get();
	if (!s) return {};
	const auto dir = s->getIconCacheDir();
	const std::wstring key = typeIconKey(path, isDir);
	const std::wstring png = (dir / (key + L".png")).wstring();
	std::error_code ec;
	if (std::filesystem::exists(png, ec) && std::filesystem::file_size(png, ec) > 0 && !ec) return png;
	std::filesystem::create_directories(dir, ec);

	// SHGFI_USEFILEATTRIBUTES：只按「扩展名 / 文件夹」解析类型，不碰磁盘、不落到具体文件的
	// 自定义图标上 —— 这样同一类文件共用一张缓存，也不会因为装了某个播放器就换一张图。
	const DWORD attrs = isDir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
	const std::wstring probe = isDir ? L"folder"
		: (L"icon" + std::filesystem::path(path).extension().wstring());
	HICON icon = nullptr;
	SHFILEINFOW sfi{};
	if (SHGetFileInfoW(probe.c_str(), attrs, &sfi, sizeof(sfi),
		SHGFI_SYSICONINDEX | SHGFI_USEFILEATTRIBUTES | SHGFI_LARGEICON) && sfi.iIcon >= 0) {
		// 系统「超大图标」清单（48px）：贴屏卡片的槽位 40px，用它最清楚
		IImageList* list = nullptr;
		if (SUCCEEDED(SHGetImageList(SHIL_EXTRALARGE, IID_IImageList, (void**)&list)) && list) {
			list->GetIcon(sfi.iIcon, ILD_TRANSPARENT, &icon);
			list->Release();
		}
	}
	if (!icon) {
		// 超大清单不可用（老系统）：退回系统大图标（32px）
		SHFILEINFOW sfi2{};
		if (SHGetFileInfoW(probe.c_str(), attrs, &sfi2, sizeof(sfi2),
			SHGFI_ICON | SHGFI_USEFILEATTRIBUTES | SHGFI_LARGEICON))
			icon = sfi2.hIcon;
	}
	if (!icon) return {};

	int w = 0, h = 0;
	std::vector<BYTE> px;
	const bool ok = iconToBgra(icon, w, h, px);
	DestroyIcon(icon);
	if (!ok || w <= 0 || h <= 0) return {};
	// 落盘失败（数据目录只读等）就当拿不到：调用方会退回图标字体
	if (!saveToFile(png, w, h, px.data())) return {};
	return png;
}

namespace {
	std::wstring svgLower(const std::wstring& s, size_t maxLen = 1u << 20)
	{
		std::wstring out = s.substr(0, (std::min)(s.size(), maxLen));
		for (auto& c : out) c = (wchar_t)towlower(c);
		return out;
	}

	float svgAttr(const std::wstring& lowerTag, const wchar_t* name, float fallback)
	{
		std::wstring key = L" ";
		key += name;
		key += L"=";
		auto pos = lowerTag.find(key);
		if (pos == std::wstring::npos) return fallback;
		pos += key.size();
		while (pos < lowerTag.size() && (lowerTag[pos] == L'"' || lowerTag[pos] == L'\'')) ++pos;
		wchar_t* end = nullptr;
		const float v = wcstof(lowerTag.c_str() + pos, &end);
		return (end && end != lowerTag.c_str() + pos && v > 0.f) ? v : fallback;
	}

	// 取 SVG 的宽高比：优先 viewBox，其次 width / height，兜底 1:1
	float svgAspect(const std::wstring& svg)
	{
		const std::wstring low = svgLower(svg, 4096);
		const auto vb = low.find(L"viewbox=");
		if (vb != std::wstring::npos) {
			const wchar_t* p = low.c_str() + vb + 8;
			while (*p == L'"' || *p == L'\'') ++p;
			float v[4]{};
			int n = 0;
			while (n < 4) {
				wchar_t* end = nullptr;
				v[n] = wcstof(p, &end);
				if (end == p) break;
				p = end;
				while (*p == L' ' || *p == L',' || *p == L'\t' || *p == L'\n' || *p == L'\r') ++p;
				++n;
			}
			if (n == 4 && v[2] > 1.f && v[3] > 1.f) return v[2] / v[3];
		}
		const auto tagEnd = low.find(L'>');
		const std::wstring head = low.substr(0, tagEnd == std::wstring::npos ? low.size() : tagEnd);
		const float w = svgAttr(head, L"width", 0.f);
		const float h = svgAttr(head, L"height", 0.f);
		if (w > 1.f && h > 1.f) return w / h;
		return 1.f;
	}
}

bool Util::isSvgText(const std::wstring& text)
{
	if (text.size() < 16 || text.size() > (16u << 20)) return false;
	const std::wstring low = svgLower(text);
	const auto open = low.find(L"<svg");
	if (open == std::wstring::npos) return false;          // 允许前面有 <?xml …?> / 注释
	if (low.find(L"</svg", open) != std::wstring::npos) return true;
	return low.find(L"/>", open) != std::wstring::npos;     // 兼容自闭合的 <svg … />
}

namespace
{
	// 整段恰好是一条链接：前缀是 http(s)/ftp/file，且不含空白（多行正文、句子都不算）。
	// begin/end 是去掉首尾空白后的范围，直接在原串上判断（长文本不做整段复制）。
	bool looksLikeLinkText(const std::wstring& text, size_t begin, size_t end)
	{
		if (end <= begin) return false;
		const size_t len = end - begin;
		auto hasPrefix = [&](const wchar_t* prefix)
		{
			for (size_t i = 0; prefix[i]; ++i)
			{
				if (i >= len) return false;
				if (towlower(text[begin + i]) != static_cast<wint_t>(prefix[i])) return false;
			}
			return true;
		};
		if (!hasPrefix(L"http://") && !hasPrefix(L"https://")
			&& !hasPrefix(L"ftp://") && !hasPrefix(L"file://"))
			return false;
		for (size_t i = begin; i < end; ++i)
			if (iswspace(text[i])) return false;
		return true;
	}
}

Util::TextKind Util::clipboardTextKind(const std::wstring& text)
{
	// 不整段复制：几十万字的长文本每复制一条都会走这里，只为判个类型。
	size_t begin = 0, end = text.size();
	while (begin < end && ColorText::IsSpace(text[begin])) ++begin;
	while (end > begin && ColorText::IsSpace(text[end - 1])) --end;
	const size_t len = end - begin;
	if (len == 0) return TextKind::Plain;
	// 色值都很短：长文本没必要跑一遍解析
	if (len <= 64 && ColorText::ParseToken(text.substr(begin, len)))
		return TextKind::Color;
	if (looksLikeLinkText(text, begin, end)) return TextKind::Link;
	return TextKind::Plain;
}

bool Util::renderSvgText(const std::wstring& svg, int maxDim, int& w, int& h, std::vector<BYTE>& pixels)
{
	w = 0;
	h = 0;
	pixels.clear();
	if (maxDim < 8 || !isSvgText(svg)) return false;
	auto d2d = Ling::D2D::get();
	if (!d2d || !d2d->d2dDevice) return false;
	// 自己开一个离屏 device context，不动 Ling 正在用的那个（改它的 target 会打断窗口绘制）
	ComPtr<ID2D1DeviceContext> ctxBase;
	if (FAILED(d2d->d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE,
		ctxBase.GetAddressOf())) || !ctxBase) return false;
	ComPtr<ID2D1DeviceContext5> ctx;
	if (FAILED(ctxBase.As(&ctx)) || !ctx) return false;   // 老系统没有 D2D SVG

	const int bytes = WideCharToMultiByte(CP_UTF8, 0, svg.c_str(), (int)svg.size(), nullptr, 0, nullptr, nullptr);
	if (bytes <= 0) return false;
	std::string utf8((size_t)bytes, '\0');
	WideCharToMultiByte(CP_UTF8, 0, svg.c_str(), (int)svg.size(), utf8.data(), bytes, nullptr, nullptr);
	HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, utf8.size());
	if (!mem) return false;
	if (void* p = GlobalLock(mem)) {
		memcpy(p, utf8.data(), utf8.size());
		GlobalUnlock(mem);
	}
	ComPtr<IStream> stream;
	if (FAILED(CreateStreamOnHGlobal(mem, TRUE, stream.GetAddressOf())) || !stream) {
		GlobalFree(mem);
		return false;
	}

	// 按最长边算输出尺寸：宽高比从 viewBox / width / height 取
	const float aspect = svgAspect(svg);
	int ow = maxDim, oh = maxDim;
	if (aspect >= 1.f) oh = (std::max)(1, (int)std::lround((float)maxDim / aspect));
	else ow = (std::max)(1, (int)std::lround((float)maxDim * aspect));

	ComPtr<ID2D1SvgDocument> doc;
	if (FAILED(ctx->CreateSvgDocument(stream.Get(), D2D1::SizeF((float)ow, (float)oh),
		doc.GetAddressOf())) || !doc) return false;

	const D2D1_BITMAP_PROPERTIES1 targetProps = D2D1::BitmapProperties1(
		D2D1_BITMAP_OPTIONS_TARGET,
		D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
	ComPtr<ID2D1Bitmap1> target;
	if (FAILED(ctx->CreateBitmap(D2D1::SizeU((UINT32)ow, (UINT32)oh), nullptr, 0,
		&targetProps, target.GetAddressOf()))) return false;
	ctx->SetTarget(target.Get());
	// D2D 是批量提交的：必须 BeginDraw/EndDraw 包起来，否则 CopyFromBitmap 读到的是空位图
	ctx->BeginDraw();
	ctx->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
	ctx->DrawSvgDocument(doc.Get());
	const HRESULT endHr = ctx->EndDraw();
	ctx->SetTarget(nullptr);
	if (FAILED(endHr)) return false;

	const D2D1_BITMAP_PROPERTIES1 readProps = D2D1::BitmapProperties1(
		D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
		D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
	ComPtr<ID2D1Bitmap1> readback;
	if (FAILED(ctx->CreateBitmap(D2D1::SizeU((UINT32)ow, (UINT32)oh), nullptr, 0,
		&readProps, readback.GetAddressOf()))) return false;
	if (FAILED(readback->CopyFromBitmap(nullptr, target.Get(), nullptr))) return false;
	D2D1_MAPPED_RECT map{};
	if (FAILED(readback->Map(D2D1_MAP_OPTIONS_READ, &map))) return false;
	pixels.resize((size_t)ow * oh * 4);
	bool anyInk = false;
	// 同时算实际墨迹的包围盒：SVG 的 viewBox / root width-height 与实际图形常不重合，
	// 直接整张画布给卡片时，图标会落在缩略图的左上/任意位置；按墨迹裁紧后由图框居中
	int inkL = ow, inkT = oh, inkR = -1, inkB = -1;
	for (int y = 0; y < oh; ++y) {
		BYTE* dst = pixels.data() + (size_t)y * ow * 4;
		memcpy(dst, map.bits + (size_t)y * map.pitch, (size_t)ow * 4);
		// D2D 出来是预乘 alpha，PNG / 贴图要直通 alpha
		for (int x = 0; x < ow; ++x) {
			const int a = dst[x * 4 + 3];
			if (a > 0) {
				anyInk = true;
				if (x < inkL) inkL = x;
				if (x > inkR) inkR = x;
				if (y < inkT) inkT = y;
				if (y > inkB) inkB = y;
				if (a < 255) {
					for (int c = 0; c < 3; ++c)
						dst[x * 4 + c] = (BYTE)(std::min)(255, (int)dst[x * 4 + c] * 255 / a);
				}
			}
		}
	}
	readback->Unmap();
	// 什么都没画出来（不支持的语法 / 空文档）当失败处理，让调用方回退成文字
	if (!anyInk) return false;
	// 裁掉四周透明留白：卡片里 ImageBox 会把位图居中，裁紧后图标就真正居中了
	const int cw = inkR - inkL + 1;
	const int ch = inkB - inkT + 1;
	if (cw != ow || ch != oh) {
		std::vector<BYTE> cropped((size_t)cw * ch * 4);
		for (int y = 0; y < ch; ++y) {
			memcpy(cropped.data() + (size_t)y * cw * 4,
				pixels.data() + (size_t)(inkT + y) * ow * 4 + (size_t)inkL * 4,
				(size_t)cw * 4);
		}
		pixels.swap(cropped);
	}
	w = cw;
	h = ch;
	return true;
}

std::wstring Util::svgPreviewPath(const std::wstring& id, const std::wstring& text)
{
	if (id.empty() || !isSvgText(text)) return {};
	auto* setting = Setting::get();
	if (!setting) return {};
	auto dir = setting->getClipboardDir();
	std::error_code ec;
	std::filesystem::create_directories(dir, ec);
	// 版本号跟着渲染逻辑走：裁掉透明留白后旧缓存不再适用，bump 一版让老记录重渲
	const auto path = dir / (id + L".svg3.png");
	if (std::filesystem::exists(path, ec)) {
		const auto [pw, ph] = imageSize(path.wstring());
		if (pw > 0 && ph > 0) return path.wstring();
		std::filesystem::remove(path, ec);
	}
	int w = 0;
	int h = 0;
	std::vector<BYTE> px;
	if (!renderSvgText(text, 512, w, h, px)) return {};
	if (!saveToFile(path.wstring(), w, h, px.data())) return {};
	return path.wstring();
}

bool Util::copyHistoryFileToClipboard(const std::wstring& historyId)
{
	auto path = findHistoryFilePath(historyId);
	if (path.empty()) return false;
	addFileToClipboard(path);
	return true;
}

bool Util::pinHistoryFile(const std::wstring& historyId)
{
	auto path = findHistoryFilePath(historyId);
	if (path.empty()) return false;
	auto [w, h, data] = Util::loadImagePixels(path);
	if (w <= 0 || h <= 0 || data.empty()) return false;
	// 历史贴图同样是「无投影底图 + 透明投影留白」。旧缓存若已经烘进阴影，也先还原成
	// 干净底图；窗口位置随之补偿，内容在屏幕上的位置不变。
	ImageTransform::PixelRect meta = ImageTransform::opaqueContentRect(data.data(), w, h);
	const int oldContentOffsetX = meta.left;
	const int oldContentOffsetY = meta.top;
	int shiftX = 0, shiftY = 0;
	bool prepared = false;
	if (meta.width() > 0 && meta.height() > 0) {
		const int shadowWidth = meta.left > 0
			? (std::max)(PinShadow::kHoverShadowWidth, meta.left / 2) : PinShadow::kHoverShadowWidth;
		ImageTransform::PixelRect withShadow = meta;
		withShadow.shadowWidth = shadowWidth;
		withShadow.shadowColor = PinShadow::kHoverShadowColor;
		auto rest = PinShadow::rebuild(data, w, h, withShadow, meta.cornerRadius, false);
		if (!rest.pixels.empty()) {
			shiftX = meta.left - rest.pad;
			shiftY = meta.top - rest.pad;
			data = std::move(rest.pixels);
			w = rest.width;
			h = rest.height;
			meta = { rest.pad, rest.pad, rest.pad + (meta.right - meta.left),
				rest.pad + (meta.bottom - meta.top), meta.cornerRadius,
				shadowWidth, PinShadow::kHoverShadowColor };
			prepared = true;
		}
	}
	// 优先恢复上次贴出时的位置；旧记录没有位置，或原位置已不在任何现有显示器
	// 工作区内（拔掉副屏 / 被拖出屏幕）时，再回退到主屏工作区中央。
	RECT rc{};
	SystemParametersInfo(SPI_GETWORKAREA, 0, &rc, 0);
	int areaW = rc.right - rc.left;
	int areaH = rc.bottom - rc.top;
	int x = rc.left + (std::max)(0, (areaW - w) / 2);
	int y = rc.top + (std::max)(0, (areaH - h) / 2);
	if (auto* s = Setting::get()) {
		int savedX = 0, savedY = 0;
		if (s->getPinHistoryPosition(historyId, savedX, savedY)) {
			// 记录的是窗口左上角（含投影透明留白），用图像真实内容左上角判断是否
			// 仍在现有显示器工作区内，避免贴屏幕左/上边缘时被误判为越界。
			const POINT pt{ savedX + oldContentOffsetX, savedY + oldContentOffsetY };
			HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONULL);
			MONITORINFO mi{};
			mi.cbSize = sizeof(mi);
			if (mon && GetMonitorInfoW(mon, &mi) && PtInRect(&mi.rcWork, pt)) {
				x = savedX + shiftX;
				y = savedY + shiftY;
			}
		}
	}
	WinPin* pin = WinPin::initFromData(x, y, w, h, data, path);
	if (pin && prepared) {
		pin->setPinShadowSource(data, w, h, meta);
		pin->applyPinShadowAppearance();
	}
	return pin != nullptr;
}

// ============ 截图输出路径 ============

std::filesystem::path Util::defaultOutputDir()
{
	PWSTR pictures{ nullptr };
	if (FAILED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &pictures)) || !pictures) {
		if (pictures) CoTaskMemFree(pictures);
		return {};
	}
	std::filesystem::path dir{ pictures };
	CoTaskMemFree(pictures);
	dir.append(L"SnowAir");
	return dir;
}

// 手动保存（工具栏「保存」）对话框的起始目录：桌面。用户仍可在对话框里改到别处
std::filesystem::path Util::desktopDir()
{
	PWSTR desktop{ nullptr };
	if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop)) || !desktop) {
		if (desktop) CoTaskMemFree(desktop);
		return {};
	}
	std::filesystem::path dir{ desktop };
	CoTaskMemFree(desktop);
	return dir;
}

std::filesystem::path Util::outputDir()
{
	// 「文件输出」里自定义了截图目录就用它；否则用系统「图片」下的 SnowAir。
	// 这里**只算路径、不建目录**：历史扫描 / 过期清理 / 打开菜单都会调用它，
	// 顺手建目录会让用户删掉的默认空文件夹（图片\SnowAir）每次启动又被重新生成。
	// 真正落盘时由 buildSavePath / commitRecordedFile 负责建目录。
	auto* setting = Setting::get();
	auto custom = setting ? setting->getScreenshotDir() : std::wstring{};
	return custom.empty() ? defaultOutputDir() : std::filesystem::path{ custom };
}

namespace {
	// 路径分段里不能出现的字符，统一换成 '_'；末尾的点和空格也去掉（Windows 会自己吃掉，
	// 留着会让「文件名」和实际落盘名不一致）
	std::wstring sanitizeSegment(std::wstring s)
	{
		for (auto& c : s) {
			if (c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' ||
				c == L'"' || c == L'<' || c == L'>' || c == L'|') {
				c = L'_';
			}
		}
		while (!s.empty() && (s.back() == L'.' || s.back() == L' ')) s.pop_back();
		return s.empty() ? std::wstring{ L"Unknown" } : s;
	}

	// {{...}} 里的时间标记展开；认不出（含非法字符）就原样保留 {{...}}
	std::wstring expandFileNameTemplate(const std::wstring& format, const std::wstring& focusAppName)
	{
		if (format.empty()) return {};
		SYSTEMTIME st{};
		GetLocalTime(&st);
		const std::wstring app = focusAppName.empty() ? L"Unknown" : focusAppName;
		auto num = [](int v) { return wfmt(L"%02d", v); };
		std::wstring out;
		out.reserve(format.size());
		size_t i = 0;
		while (i < format.size()) {
			if (format[i] == L'{' && i + 1 < format.size() && format[i + 1] == L'{') {
				auto end = format.find(L"}}", i + 2);
				if (end == std::wstring::npos) {
					out += format.substr(i);
					break;
				}
				const std::wstring token = format.substr(i + 2, end - (i + 2));
				if (token == L"FOCUS_WINDOW_APP_NAME") {
					out += sanitizeSegment(app);
				}
				else {
					bool dateLike = !token.empty();
					for (auto c : token) {
						const bool ok = (c >= L'0' && c <= L'9') || c == L'Y' || c == L'M' || c == L'D'
							|| c == L'H' || c == L'm' || c == L's' || c == L'-' || c == L'_'
							|| c == L':' || c == L'/' || c == L' ' || c == L'.';
						if (!ok) { dateLike = false; break; }
					}
					if (!dateLike) {
						out += L"{{" + token + L"}}";
					}
					else {
						std::wstring pat = token;
						auto replaceAll = [&pat](const std::wstring& from, const std::wstring& to) {
							for (size_t pos = pat.find(from); pos != std::wstring::npos; pos = pat.find(from, pos + to.size()))
								pat.replace(pos, from.size(), to);
						};
						replaceAll(L"YYYY", std::to_wstring(st.wYear));
						replaceAll(L"MM", num(st.wMonth));
						replaceAll(L"DD", num(st.wDay));
						replaceAll(L"HH", num(st.wHour));
						replaceAll(L"mm", num(st.wMinute));
						replaceAll(L"ss", num(st.wSecond));
						out += pat;
					}
				}
				i = end + 2;
			}
			else {
				out += format[i++];
			}
		}
		return out;
	}
}

std::wstring Util::buildSavePath(const std::wstring& format, const std::wstring& fallbackFormat,
	const std::wstring& ext, const std::wstring& focusAppName)
{
	std::wstring stem = expandFileNameTemplate(format, focusAppName);
	if (stem.empty()) stem = expandFileNameTemplate(fallbackFormat, focusAppName);
	if (stem.empty()) return {};
	for (auto& c : stem) if (c == L'\\') c = L'/';
	while (!stem.empty() && stem.front() == L'/') stem.erase(stem.begin());

	auto root = outputDir();
	if (root.empty()) return {};

	// 逐段切分（模板里的 / 代表子目录）
	std::vector<std::wstring> parts;
	size_t pos = 0;
	while (pos <= stem.size()) {
		auto slash = stem.find(L'/', pos);
		std::wstring seg = stem.substr(pos, slash == std::wstring::npos ? std::wstring::npos : slash - pos);
		if (!seg.empty()) parts.push_back(seg);
		if (slash == std::wstring::npos) break;
		pos = slash + 1;
	}
	if (parts.empty()) parts.push_back(L"SnowAir");

	std::wstring fileName = sanitizeSegment(parts.back());
	parts.pop_back();
	if (fileName.find(L'.') == std::wstring::npos && !ext.empty()) fileName += L"." + ext;

	std::filesystem::path dir = root;
	std::error_code ec;
	// outputDir 只解析路径不建目录：真正要落盘时才把根目录补出来
	if (!std::filesystem::exists(dir, ec)) std::filesystem::create_directories(dir, ec);
	for (auto& p : parts) {
		dir.append(sanitizeSegment(p));
		if (!std::filesystem::exists(dir, ec)) std::filesystem::create_directories(dir, ec);
	}
	std::filesystem::path out = dir / fileName;
	// 同名已存在就加 -2 / -3 后缀：文件名模板只精确到秒，连拍时不能互相覆盖
	// （覆盖会让历史少一条、晾衣架把第二张判成"重复"）
	if (std::filesystem::exists(out, ec)) {
		const std::wstring stem = out.stem().wstring();
		const std::wstring extension = out.extension().wstring();
		for (int i = 2; i < 1000; ++i) {
			std::filesystem::path candidate = dir / (stem + L"-" + std::to_wstring(i) + extension);
			if (!std::filesystem::exists(candidate, ec)) { out = candidate; break; }
		}
	}
	return out.wstring();
}

std::wstring Util::commitRecordedFile(const std::wstring& tempPath)
{
	if (tempPath.empty()) return {};
	std::error_code ec;
	if (!std::filesystem::exists(tempPath, ec)) return {};

	auto* st = Setting::get();
	std::filesystem::path src{ tempPath };
	std::wstring ext = src.extension().wstring();
	if (!ext.empty() && ext[0] == L'.') ext.erase(0, 1);

	// 目标目录：「录屏文件路径」；没设置过就用图片\SnowAir（与设置页显示的默认值一致）
	std::filesystem::path dir;
	if (st) {
		const auto rec = st->getRecordDir();
		if (!rec.empty()) dir = rec;
	}
	if (dir.empty()) dir = defaultOutputDir();
	if (dir.empty()) return {};
	std::filesystem::create_directories(dir, ec);

	// 文件名用「视频录制文件名格式」的末段（模板里的 / 只当层级，保存框也这么取默认名）
	std::wstring stem = previewFileName(st ? st->getVideoRecordFormat() : L"",
		Setting::defaultVideoRecordFormat(), L"");
	if (auto slash = stem.find_last_of(L'/'); slash != std::wstring::npos) stem = stem.substr(slash + 1);
	stem = sanitizeSegment(stem);
	// 模板里可能自己写了扩展名，实际扩展名以录制文件为准
	if (auto dot = stem.find_last_of(L'.'); dot != std::wstring::npos) stem.erase(dot);
	if (stem.empty()) stem = L"SnowAir";

	auto makeName = [&](int n) {
		std::wstring name = stem;
		if (n > 1) name += L" (" + std::to_wstring(n) + L")";
		if (!ext.empty()) name += L"." + ext;
		return name;
	};
	std::filesystem::path tar = dir / makeName(1);
	for (int n = 2; std::filesystem::exists(tar, ec) && n < 1000; ++n) tar = dir / makeName(n);

	// 同一卷直接改名，跨卷由系统复制+删除；都失败时退回 CopyFile 再删源
	if (MoveFileExW(src.c_str(), tar.c_str(), MOVEFILE_COPY_ALLOWED)) return tar.wstring();
	if (CopyFileW(src.c_str(), tar.c_str(), TRUE)) {
		DeleteFileW(src.c_str());
		return tar.wstring();
	}
	return {};
}

std::wstring Util::previewFileName(const std::wstring& format, const std::wstring& fallbackFormat,
	const std::wstring& focusAppName)
{
	std::wstring stem = expandFileNameTemplate(format, focusAppName);
	if (stem.empty()) stem = expandFileNameTemplate(fallbackFormat, focusAppName);
	for (auto& c : stem) if (c == L'\\') c = L'/';
	while (!stem.empty() && stem.front() == L'/') stem.erase(stem.begin());
	return stem;
}

std::wstring Util::extensionFromSaveFormat(const std::wstring& fmt)
{
	std::wstring lower = fmt;
	for (auto& c : lower) c = (wchar_t)towlower(c);
	if (lower.find(L"jpg") != std::wstring::npos || lower.find(L"jpeg") != std::wstring::npos) return L"jpg";
	if (lower.find(L"webp") != std::wstring::npos) return L"webp";
	if (lower.find(L"bmp") != std::wstring::npos) return L"bmp";
	if (lower.find(L"avif") != std::wstring::npos) return L"avif";
	if (lower.find(L"jxl") != std::wstring::npos) return L"jxl";
	return L"png";
}

// 当前前台窗口所属进程名（不含扩展名）；本进程自己（截图覆盖窗等）返回空。
// 需在覆盖窗出现前调用，否则前台已是本程序。
std::wstring Util::foregroundAppName()
{
	HWND fg = GetForegroundWindow();
	if (!fg) return L"";
	DWORD pid = 0;
	GetWindowThreadProcessId(fg, &pid);
	if (!pid || pid == GetCurrentProcessId()) return L"";
	return processBaseName(pid);
}

std::wstring Util::windowTitle(HWND hwnd, UINT timeoutMs)
{
	if (!hwnd || !IsWindow(hwnd)) return {};
	constexpr size_t kMaxTitle = 4096;   // 黑名单匹配不需要超长标题；同时避免目标返回异常长度
	DWORD_PTR lengthResult = 0;
	// WM_GETTEXTLENGTH 本身也可能阻塞；同样走带超时的发送。
	if (!SendMessageTimeoutW(hwnd, WM_GETTEXTLENGTH, 0, 0,
		SMTO_ABORTIFHUNG | SMTO_BLOCK, timeoutMs, &lengthResult)) {
		return {};
	}
	const size_t len = (std::min)(static_cast<size_t>(lengthResult), kMaxTitle);
	if (len == 0) return {};
	std::wstring text(len + 1, L'\0');
	DWORD_PTR copied = 0;
	if (!SendMessageTimeoutW(hwnd, WM_GETTEXT, static_cast<WPARAM>(len + 1),
		reinterpret_cast<LPARAM>(text.data()),
		SMTO_ABORTIFHUNG | SMTO_BLOCK, timeoutMs, &copied)) {
		return {};
	}
	text.resize((std::min)(static_cast<size_t>(copied), len));
	return text;
}

// 指定窗口的「身份」：标题 + 任务管理器里的进程名 + 程序文件说明。
// 窗口标题会被软件实时改写（AI 对话、编辑器常见），黑名单不能只靠它。
Util::WindowIdentity Util::windowIdentity(HWND hwnd)
{
	WindowIdentity info;
	if (!hwnd) return info;
	if (HWND root = GetAncestor(hwnd, GA_ROOT)) hwnd = root;

	info.title = windowTitle(hwnd);

	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	// 本进程自己（截图覆盖窗、设置页）不参与黑名单的进程名匹配
	if (!pid || pid == GetCurrentProcessId()) return info;
	const std::wstring path = processImagePath(pid);
	if (path.empty()) return info;
	info.imagePath = path;
	info.process = std::filesystem::path(path).stem().wstring();
	info.description = exeDisplayName(path);
	return info;
}

// 只要进程名时走轻量版：不读版本信息（文件说明只给黑名单匹配用）
std::wstring Util::windowProcessName(HWND hwnd)
{
	if (!hwnd) return L"";
	if (HWND root = GetAncestor(hwnd, GA_ROOT)) hwnd = root;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (!pid || pid == GetCurrentProcessId()) return L"";
	return processBaseName(pid);
}

// 删除文件到系统回收站：SHFileOperation 的 FOF_ALLOWUNDO；失败再退回永久删除
bool Util::moveToRecycleBin(const std::wstring& path)
{
	if (path.empty()) return false;
	std::wstring from = path;
	from.push_back(L'\0');   // SHFileOperation 要求双空结尾
	SHFILEOPSTRUCTW op{};
	op.wFunc = FO_DELETE;
	op.pFrom = from.c_str();
	op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
	const bool ok = SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
	if (ok) return true;
	std::error_code ec;
	return std::filesystem::remove(path, ec);
}

namespace {
std::wstring saveCaptureWithFormat(const std::vector<BYTE>& bgra, const int w, const int h,
	const std::wstring& format, const std::wstring& fallbackFormat,
	const std::wstring& focusAppName = L"", bool premultipliedAlpha = false)
{
	if (w <= 0 || h <= 0 || bgra.empty()) return {};
	auto* s = Setting::get();
	if (!s) return {};
	const std::wstring ext = Util::extensionFromSaveFormat(s->getSaveFormat());
	const std::wstring path = Util::buildSavePath(format, fallbackFormat, ext, focusAppName);
	if (path.empty()) return {};
	if (!Util::saveToFile(path, w, h, const_cast<BYTE*>(bgra.data()), 0, premultipliedAlpha)) return {};
	return path;
}
}

// 自动落盘（取消退出共用）：用「自动保存文件名格式」+「保存格式」写到截图目录。
// 返回落盘路径（空 = 失败）。
std::wstring Util::saveAutoCapture(const std::vector<BYTE>& bgra, const int w, const int h,
	const std::wstring& focusAppName, bool premultipliedAlpha)
{
	auto* s = Setting::get();
	if (!s) return {};
	return saveCaptureWithFormat(bgra, w, h, s->getAutoSaveFormat(),
		Setting::defaultAutoSaveFormat(), focusAppName, premultipliedAlpha);
}

// 正常完成截图落盘：用「手动保存文件名格式」（和“自动保存”文件名区分开，
// 历史页就能按文件名把两种来源分开）。
std::wstring Util::saveCompletedCapture(const std::vector<BYTE>& bgra, const int w, const int h,
	const std::wstring& focusAppName, bool premultipliedAlpha)
{
	auto* s = Setting::get();
	if (!s) return {};
	return saveCaptureWithFormat(bgra, w, h, s->getManualSaveFormat(),
		Setting::defaultManualSaveFormat(), focusAppName, premultipliedAlpha);
}

// 「截取焦点窗口」（全局热键）落盘：文件名固定「焦点窗口_<时间>」，
// 不读「手动/自动保存文件名格式」；格式本身没有设置入口，是否使用由「保存窗口名」开关决定。
std::wstring Util::saveFocusedWindowCapture(const std::vector<BYTE>& bgra, const int w, const int h,
	bool premultipliedAlpha)
{
	const std::wstring format = Setting::focusedWindowSaveFormat();
	return saveCaptureWithFormat(bgra, w, h, format, format, L"", premultipliedAlpha);
}

// 用户主动退出截图（Esc / 关闭）时按「截图自动保存」静默落盘（不弹对话框、不进剪贴板）。
std::wstring Util::quietSaveCapture(const std::vector<BYTE>& bgra, const int w, const int h,
	const std::wstring& focusAppName, bool premultipliedAlpha)
{
	auto* s = Setting::get();
	if (!s || !s->getAutoSaveAfterCapture()) return {};
	return saveAutoCapture(bgra, w, h, focusAppName, premultipliedAlpha);
}



// ================ 文字 / 底色可读性 ================
// OCR 按原文颜色重绘时必须回答两件事：底色是什么、字色在它上面看不看得清。
// 以前字色只按「文字自身的亮度」二值化（亮度 < 210 就当深色字），深色主题里的中灰字
// 因此被画成近黑、落在深色底块上完全看不见。方向必须由**底色**决定。
namespace {
	float srgbChannelToLinear(int c)
	{
		const float s = (float)c / 255.f;
		return (s <= 0.03928f) ? (s / 12.92f) : std::pow((s + 0.055f) / 1.055f, 2.4f);
	}

	void unpackRgba(uint32_t c, int& r, int& g, int& b)
	{
		r = (int)((c >> 24) & 0xFF);
		g = (int)((c >> 16) & 0xFF);
		b = (int)((c >> 8) & 0xFF);
	}

	uint32_t packRgba(int r, int g, int b)
	{
		return ((uint32_t)std::clamp(r, 0, 255) << 24)
			| ((uint32_t)std::clamp(g, 0, 255) << 16)
			| ((uint32_t)std::clamp(b, 0, 255) << 8) | 0xFFu;
	}
}

float Util::relativeLuminance(uint32_t rgba)
{
	int r = 0, g = 0, b = 0;
	unpackRgba(rgba, r, g, b);
	return 0.2126f * srgbChannelToLinear(r)
		+ 0.7152f * srgbChannelToLinear(g)
		+ 0.0722f * srgbChannelToLinear(b);
}

float Util::contrastRatio(uint32_t a, uint32_t b)
{
	const float la = relativeLuminance(a);
	const float lb = relativeLuminance(b);
	return ((std::max)(la, lb) + 0.05f) / ((std::min)(la, lb) + 0.05f);
}

uint32_t Util::readableTextColor(uint32_t bg, uint32_t fg, float minRatio)
{
	const uint32_t bgOpaque = (bg & 0xFFFFFF00u) | 0xFFu;
	const uint32_t fgOpaque = (fg & 0xFFFFFF00u) | 0xFFu;

	// 黑白方向按「哪一头和底色反差更大」定，而不是按固定的亮度阈值：
	// 中灰底（相对亮度 0.2~0.45）上按阈值会选白字，实际白字的对比度反而不如黑字。
	const bool useWhite = contrastRatio(0xFFFFFFFFu, bgOpaque)
		>= contrastRatio(0x000000FFu, bgOpaque);
	const uint32_t snap = useWhite ? 0xF2F5F7FFu : 0x14181CFFu;

	int r = 0, g = 0, b = 0;
	unpackRgba(fgOpaque, r, g, b);
	const int mx = (std::max)({ r, g, b });
	const int mn = (std::min)({ r, g, b });
	const bool chromatic = mx > 0 && (float)(mx - mn) / (float)mx > 0.35f;

	if (!chromatic) {
		// 中性文字：本来就够清楚就保留原色（别把正文的灰阶层次全抹成纯黑/纯白）；
		// 不够清楚才吸附到与底色反差更大的那一头（深底近白、浅底近黑）。
		if (contrastRatio(fgOpaque, bgOpaque) >= 4.5f) return fgOpaque;
		return snap;
	}

	if (contrastRatio(fgOpaque, bgOpaque) >= minRatio) return fgOpaque;

	// 彩色文字（标题/链接）：对比不足时沿同一色相朝反差更大的一头走，保住"这是蓝的/红的"，
	// 而不是直接退成黑白。
	const int target = useWhite ? 255 : 0;
	for (int k = 1; k <= 12; ++k) {
		const float t = (float)k / 12.f;
		const uint32_t cand = packRgba(
			(int)std::lround(r + (target - r) * t),
			(int)std::lround(g + (target - g) * t),
			(int)std::lround(b + (target - b) * t));
		if (contrastRatio(cand, bgOpaque) >= minRatio) return cand;
	}
	return snap;
}
