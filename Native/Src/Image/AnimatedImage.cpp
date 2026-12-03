#include "pch.h"
#include "AnimatedImage.h"

#include <wincodec.h>
#include <algorithm>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>

using Microsoft::WRL::ComPtr;

namespace {

constexpr int kMaxFrames = 600;
constexpr size_t kMaxBytes = 256ull * 1024ull * 1024ull;
constexpr int kMaxSide = 8192;

ComPtr<IWICImagingFactory> WicFactory()
{
	static ComPtr<IWICImagingFactory> factory;
	if (!factory) {
		if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(factory.GetAddressOf()))))
			factory.Reset();
	}
	return factory;
}

bool DecodeToPBGRA(IWICImagingFactory* factory, IWICBitmapFrameDecode* frame,
	std::vector<BYTE>& out, int& width, int& height)
{
	if (!factory || !frame) return false;
	UINT w = 0, h = 0;
	if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 ||
		w > (UINT)kMaxSide || h > (UINT)kMaxSide)
		return false;
	ComPtr<IWICFormatConverter> conv;
	if (FAILED(factory->CreateFormatConverter(conv.GetAddressOf())) || !conv) return false;
	if (FAILED(conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA,
		WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
		return false;
	const size_t stride = (size_t)w * 4;
	const size_t size = stride * h;
	out.resize(size);
	if (FAILED(conv->CopyPixels(nullptr, (UINT)stride, (UINT)size, out.data()))) {
		out.clear();
		return false;
	}
	width = (int)w;
	height = (int)h;
	return true;
}

bool MetaUInt(IWICBitmapFrameDecode* frame, const wchar_t* key, UINT& value)
{
	if (!frame) return false;
	ComPtr<IWICMetadataQueryReader> reader;
	if (FAILED(frame->GetMetadataQueryReader(reader.GetAddressOf())) || !reader)
		return false;
	PROPVARIANT v;
	PropVariantInit(&v);
	const bool ok = SUCCEEDED(reader->GetMetadataByName(key, &v));
	if (ok) value = v.uintVal;
	PropVariantClear(&v);
	return ok;
}

struct FrameMeta {
	int left{ 0 };
	int top{ 0 };
	int delayMs{ 100 };
	int disposal{ 0 };
};

FrameMeta ReadGifMeta(IWICBitmapFrameDecode* frame)
{
	FrameMeta meta;
	UINT v = 0;
	if (MetaUInt(frame, L"/imgdesc/Left", v)) meta.left = (int)v;
	if (MetaUInt(frame, L"/imgdesc/Top", v)) meta.top = (int)v;
	if (MetaUInt(frame, L"/grctlext/Delay", v)) meta.delayMs = (int)v * 10;
	if (MetaUInt(frame, L"/grctlext/Disposal", v)) meta.disposal = (int)v;
	meta.delayMs = std::clamp(meta.delayMs, 20, 1000);
	return meta;
}

void ClearRect(std::vector<BYTE>& canvas, int cw, int ch, int x, int y, int w, int h)
{
	const int x0 = (std::max)(0, x), y0 = (std::max)(0, y);
	const int x1 = (std::min)(cw, x + w), y1 = (std::min)(ch, y + h);
	if (x1 <= x0 || y1 <= y0) return;
	for (int yy = y0; yy < y1; ++yy)
		std::memset(canvas.data() + ((size_t)yy * cw + x0) * 4, 0,
			(size_t)(x1 - x0) * 4);
}

void CopyRect(std::vector<BYTE>& dst, const std::vector<BYTE>& src, int cw, int ch,
	int x, int y, int w, int h)
{
	const int x0 = (std::max)(0, x), y0 = (std::max)(0, y);
	const int x1 = (std::min)(cw, x + w), y1 = (std::min)(ch, y + h);
	if (x1 <= x0 || y1 <= y0) return;
	for (int yy = y0; yy < y1; ++yy)
		std::memcpy(dst.data() + ((size_t)yy * cw + x0) * 4,
			src.data() + ((size_t)yy * cw + x0) * 4, (size_t)(x1 - x0) * 4);
}

void BlendFrame(std::vector<BYTE>& canvas, int cw, int ch, const std::vector<BYTE>& src,
	int sw, int sh, int x, int y, bool over)
{
	const int x0 = (std::max)(0, x), y0 = (std::max)(0, y);
	const int x1 = (std::min)(cw, x + sw), y1 = (std::min)(ch, y + sh);
	if (x1 <= x0 || y1 <= y0) return;
	for (int yy = y0; yy < y1; ++yy) {
		const BYTE* s = src.data() + ((size_t)(yy - y) * sw + (x0 - x)) * 4;
		BYTE* d = canvas.data() + ((size_t)yy * cw + x0) * 4;
		for (int xx = x0; xx < x1; ++xx, s += 4, d += 4) {
			const unsigned sa = s[3];
			if (!over || sa == 255) {
				d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
			}
			else if (sa != 0) {
				const unsigned inv = 255u - sa;
				for (int c = 0; c < 3; ++c)
					d[c] = (BYTE)(s[c] + (d[c] * inv + 127u) / 255u);
				d[3] = (BYTE)(sa + (d[3] * inv + 127u) / 255u);
			}
		}
	}
}

bool LoadWicAnimation(const std::wstring& path, bool webp, AnimatedImage::Animation& out)
{
	auto factory = WicFactory();
	if (!factory) return false;
	ComPtr<IWICBitmapDecoder> decoder;
	if (FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
		WICDecodeMetadataCacheOnDemand, decoder.GetAddressOf())) || !decoder)
		return false;
	UINT count = 0;
	if (FAILED(decoder->GetFrameCount(&count)) || count < 2 || count > (UINT)kMaxFrames)
		return false;

	// 先拿第一帧决定画布；GIF/WebP 的第一帧按规范就是整张画布。
	ComPtr<IWICBitmapFrameDecode> first;
	if (FAILED(decoder->GetFrame(0, first.GetAddressOf())) || !first) return false;
	UINT cw = 0, ch = 0;
	if (FAILED(first->GetSize(&cw, &ch)) || cw == 0 || ch == 0) return false;
	if (cw > (UINT)kMaxSide || ch > (UINT)kMaxSide) return false;
	if ((size_t)cw * ch * 4 * (size_t)count > kMaxBytes) return false;

	std::vector<int> webpDelays;
	if (webp) {
		std::ifstream in(path, std::ios::binary);
		std::vector<BYTE> bytes((std::istreambuf_iterator<char>(in)),
			std::istreambuf_iterator<char>());
		if (bytes.size() > kMaxBytes) return false;
		if (bytes.size() >= 12 && std::memcmp(bytes.data(), "RIFF", 4) == 0) {
			size_t off = 12;
			while (off + 8 <= bytes.size()) {
				const BYTE* tag = bytes.data() + off;
				const uint32_t size = (uint32_t)bytes[off + 4]
					| ((uint32_t)bytes[off + 5] << 8)
					| ((uint32_t)bytes[off + 6] << 16)
					| ((uint32_t)bytes[off + 7] << 24);
				if (std::memcmp(tag, "ANMF", 4) == 0 && size >= 16) {
					const BYTE* d = bytes.data() + off + 8;
					const int ms = (int)d[12] | ((int)d[13] << 8) | ((int)d[14] << 16);
					webpDelays.push_back(std::clamp(ms, 20, 1000));
				}
				off += 8 + size + (size & 1);
			}
		}
	}

	out = AnimatedImage::Animation{};
	out.width = (int)cw;
	out.height = (int)ch;
	std::vector<BYTE> canvas((size_t)cw * ch * 4, 0);
	std::vector<BYTE> saved;
	int prevDisposal = 0;
	int prevX = 0, prevY = 0, prevW = 0, prevH = 0;

	for (UINT i = 0; i < count; ++i) {
		ComPtr<IWICBitmapFrameDecode> frame;
		if (FAILED(decoder->GetFrame(i, frame.GetAddressOf())) || !frame) return false;
		FrameMeta meta;
		if (webp) {
			meta.delayMs = i < webpDelays.size() ? webpDelays[(size_t)i] : 100;
		}
		else {
			meta = ReadGifMeta(frame.Get());
		}
		std::vector<BYTE> pixels;
		int fw = 0, fh = 0;
		if (!DecodeToPBGRA(factory.Get(), frame.Get(), pixels, fw, fh)) return false;

		if (i > 0) {
			if (prevDisposal == 2)
				ClearRect(canvas, (int)cw, (int)ch, prevX, prevY, prevW, prevH);
			else if (prevDisposal == 3 && !saved.empty())
				CopyRect(canvas, saved, (int)cw, (int)ch, prevX, prevY, prevW, prevH);
		}
		if (meta.disposal == 3)
			saved = canvas;

		BlendFrame(canvas, (int)cw, (int)ch, pixels, fw, fh, meta.left, meta.top, true);
		prevDisposal = meta.disposal;
		prevX = meta.left; prevY = meta.top; prevW = fw; prevH = fh;

		AnimatedImage::Frame outFrame;
		outFrame.delayMs = meta.delayMs;
		outFrame.bgra = canvas;
		out.frames.push_back(std::move(outFrame));
	}
	return out.frames.size() > 1;
}

uint32_t Crc32(const BYTE* data, size_t size)
{
	static uint32_t table[256]{};
	static bool init = false;
	if (!init) {
		for (uint32_t i = 0; i < 256; ++i) {
			uint32_t c = i;
			for (int k = 0; k < 8; ++k)
				c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
			table[i] = c;
		}
		init = true;
	}
	uint32_t crc = 0xFFFFFFFFu;
	for (size_t i = 0; i < size; ++i)
		crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
	return crc ^ 0xFFFFFFFFu;
}

void PushBE32(std::vector<BYTE>& out, uint32_t v)
{
	out.push_back((BYTE)(v >> 24));
	out.push_back((BYTE)(v >> 16));
	out.push_back((BYTE)(v >> 8));
	out.push_back((BYTE)v);
}

void PushChunk(std::vector<BYTE>& out, const char type[4], const BYTE* data, size_t size)
{
	PushBE32(out, (uint32_t)size);
	const size_t typePos = out.size();
	out.insert(out.end(), type, type + 4);
	if (data && size) out.insert(out.end(), data, data + size);
	const uint32_t crc = Crc32(out.data() + typePos, 4 + size);
	PushBE32(out, crc);
}

bool DecodePngMemory(const std::vector<BYTE>& png, std::vector<BYTE>& pixels, int& w, int& h)
{
	auto factory = WicFactory();
	if (!factory || png.empty()) return false;
	ComPtr<IWICStream> stream;
	if (FAILED(factory->CreateStream(stream.GetAddressOf())) || !stream) return false;
	if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(png.data()),
		(DWORD)png.size())))
		return false;
	ComPtr<IWICBitmapDecoder> decoder;
	if (FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr,
		WICDecodeMetadataCacheOnLoad, decoder.GetAddressOf())) || !decoder)
		return false;
	ComPtr<IWICBitmapFrameDecode> frame;
	if (FAILED(decoder->GetFrame(0, frame.GetAddressOf())) || !frame) return false;
	return DecodeToPBGRA(factory.Get(), frame.Get(), pixels, w, h);
}

bool LoadApng(const std::wstring& path, AnimatedImage::Animation& out)
{
	std::ifstream in(path, std::ios::binary);
	if (!in) return false;
	std::vector<BYTE> bytes((std::istreambuf_iterator<char>(in)),
		std::istreambuf_iterator<char>());
	static const BYTE kSig[8]{ 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	if (bytes.size() < 8 || std::memcmp(bytes.data(), kSig, 8) != 0) return false;
	if (bytes.size() > kMaxBytes) return false;

	UINT canvasW = 0, canvasH = 0;
	std::vector<BYTE> ihdr, plte, trns;
	struct ApngFrame {
		int w{ 0 }, h{ 0 }, x{ 0 }, y{ 0 };
		int delayNum{ 0 }, delayDen{ 100 };
		int dispose{ 0 }, blend{ 0 };
		std::vector<BYTE> idat;
	};
	std::vector<ApngFrame> frames;
	size_t off = 8;
	while (off + 12 <= bytes.size()) {
		const uint32_t size = ((uint32_t)bytes[off] << 24)
			| ((uint32_t)bytes[off + 1] << 16)
			| ((uint32_t)bytes[off + 2] << 8) | bytes[off + 3];
		const BYTE* type = bytes.data() + off + 4;
		const BYTE* data = bytes.data() + off + 8;
		if (off + 12ull + size > bytes.size()) break;
		if (std::memcmp(type, "IHDR", 4) == 0 && size >= 13) {
			ihdr.assign(data, data + size);
			canvasW = ((UINT)data[0] << 24) | ((UINT)data[1] << 16)
				| ((UINT)data[2] << 8) | data[3];
			canvasH = ((UINT)data[4] << 24) | ((UINT)data[5] << 16)
				| ((UINT)data[6] << 8) | data[7];
		}
		else if (std::memcmp(type, "PLTE", 4) == 0) {
			plte.assign(data, data + size);
		}
		else if (std::memcmp(type, "tRNS", 4) == 0) {
			trns.assign(data, data + size);
		}
		else if (std::memcmp(type, "fcTL", 4) == 0 && size >= 26) {
			ApngFrame f;
			f.w = (int)(((UINT)data[4] << 24) | ((UINT)data[5] << 16)
				| ((UINT)data[6] << 8) | data[7]);
			f.h = (int)(((UINT)data[8] << 24) | ((UINT)data[9] << 16)
				| ((UINT)data[10] << 8) | data[11]);
			f.x = (int)(((UINT)data[12] << 24) | ((UINT)data[13] << 16)
				| ((UINT)data[14] << 8) | data[15]);
			f.y = (int)(((UINT)data[16] << 24) | ((UINT)data[17] << 16)
				| ((UINT)data[18] << 8) | data[19]);
			f.delayNum = ((int)data[20] << 8) | data[21];
			f.delayDen = ((int)data[22] << 8) | data[23];
			f.dispose = data[24];
			f.blend = data[25];
			frames.push_back(std::move(f));
		}
		else if (std::memcmp(type, "IDAT", 4) == 0) {
			if (!frames.empty()) frames.back().idat.insert(frames.back().idat.end(), data, data + size);
		}
		else if (std::memcmp(type, "fdAT", 4) == 0 && size > 4) {
			if (!frames.empty()) frames.back().idat.insert(frames.back().idat.end(),
				data + 4, data + size);
		}
		else if (std::memcmp(type, "IEND", 4) == 0) {
			break;
		}
		off += 12ull + size;
	}
	if (frames.size() < 2 || canvasW == 0 || canvasH == 0) return false;
	if (canvasW > (UINT)kMaxSide || canvasH > (UINT)kMaxSide) return false;
	if ((size_t)canvasW * canvasH * 4 * frames.size() > kMaxBytes) return false;

	out = AnimatedImage::Animation{};
	out.width = (int)canvasW;
	out.height = (int)canvasH;
	std::vector<BYTE> canvas((size_t)canvasW * canvasH * 4, 0);
	std::vector<BYTE> saved;
	int prevDisposal = 0, prevX = 0, prevY = 0, prevW = 0, prevH = 0;

	for (auto& f : frames) {
		if (f.w <= 0) f.w = (int)canvasW;
		if (f.h <= 0) f.h = (int)canvasH;
		if (f.idat.empty()) return false;

		std::vector<BYTE> png;
		png.insert(png.end(), kSig, kSig + 8);
		std::vector<BYTE> ihdrFrame = ihdr;
		if (ihdrFrame.size() >= 8) {
			ihdrFrame[0] = (BYTE)(f.w >> 24); ihdrFrame[1] = (BYTE)(f.w >> 16);
			ihdrFrame[2] = (BYTE)(f.w >> 8); ihdrFrame[3] = (BYTE)f.w;
			ihdrFrame[4] = (BYTE)(f.h >> 24); ihdrFrame[5] = (BYTE)(f.h >> 16);
			ihdrFrame[6] = (BYTE)(f.h >> 8); ihdrFrame[7] = (BYTE)f.h;
			PushChunk(png, "IHDR", ihdrFrame.data(), ihdrFrame.size());
			if (!plte.empty()) PushChunk(png, "PLTE", plte.data(), plte.size());
			if (!trns.empty()) PushChunk(png, "tRNS", trns.data(), trns.size());
			for (size_t pos = 0; pos < f.idat.size(); pos += 65536) {
				const size_t n = std::min<size_t>(65536, f.idat.size() - pos);
				PushChunk(png, "IDAT", f.idat.data() + pos, n);
			}
			PushChunk(png, "IEND", nullptr, 0);
		}
		std::vector<BYTE> pixels;
		int fw = 0, fh = 0;
		if (!DecodePngMemory(png, pixels, fw, fh)) return false;

		if (!out.frames.empty()) {
			if (prevDisposal == 1)
				ClearRect(canvas, (int)canvasW, (int)canvasH, prevX, prevY, prevW, prevH);
			else if (prevDisposal == 2 && !saved.empty())
				CopyRect(canvas, saved, (int)canvasW, (int)canvasH, prevX, prevY, prevW, prevH);
		}
		if (f.dispose == 2)
			saved = canvas;

		BlendFrame(canvas, (int)canvasW, (int)canvasH, pixels, fw, fh, f.x, f.y,
			f.blend != 0);
		prevDisposal = f.dispose;
		prevX = f.x; prevY = f.y; prevW = fw; prevH = fh;

		AnimatedImage::Frame outFrame;
		if (f.delayDen <= 0) f.delayDen = 100;
		const int ms = (int)((int64_t)f.delayNum * 1000 / f.delayDen);
		outFrame.delayMs = std::clamp(ms > 0 ? ms : 100, 20, 1000);
		outFrame.bgra = canvas;
		out.frames.push_back(std::move(outFrame));
	}
	return out.frames.size() > 1;
}

} // namespace

bool AnimatedImage::Load(const std::wstring& path, Animation& out)
{
	out = Animation{};
	if (path.empty()) return false;
	std::wstring ext = std::filesystem::path(path).extension().wstring();
	for (auto& c : ext) c = (wchar_t)towlower(c);
	if (ext == L".gif") return LoadWicAnimation(path, false, out);
	if (ext == L".webp") return LoadWicAnimation(path, true, out);
	if (ext == L".png" || ext == L".apng") return LoadApng(path, out);
	return false;
}
