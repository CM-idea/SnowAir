#pragma once

#include <cstdint>
#include <string>
#include <vector>

// 贴图动画解码：GIF / 动画 WebP 走系统 WIC；APNG 自己拼帧后用 WIC 解 PNG。
// 输出统一成「整张画布、预乘 alpha、BGRA」的帧，贴图侧只管按帧换位图。
namespace AnimatedImage {

struct Frame {
	int delayMs{ 100 };
	std::vector<uint8_t> bgra;   // width * height * 4，预乘 alpha
};

struct Animation {
	int width{ 0 };
	int height{ 0 };
	std::vector<Frame> frames;

	bool valid() const { return width > 0 && height > 0 && frames.size() > 1; }
};

// 读取动图；失败 / 只有一帧 / 超出内存上限时返回 false，调用方继续用静态首帧。
bool Load(const std::wstring& path, Animation& out);

} // namespace AnimatedImage
