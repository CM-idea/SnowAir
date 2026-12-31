#pragma once
#include <string>
#include <vector>
#include <windows.h>

// Headless long-screenshot support for the MCP stdio server. Capture drives a
// scrollable container (UI Automation first, mouse-wheel fallback) and stitches
// fixed-region screen frames with SnowAir's LongStitch kernel. Concat stacks
// already-captured images vertically.
namespace McpLong
{
	struct CaptureOptions
	{
		RECT rect{};
		int maxSteps{ 8 };
		int stepPx{ 0 };          // 0 = about two thirds of the scroll viewport
		int wheelNotches{ 3 };
		int intervalMs{ 400 };
		POINT scrollPoint{ 0, 0 };
		int maxHeight{ 20000 };
	};

	struct ImagePixels
	{
		int width{ 0 }, height{ 0 };
		std::vector<BYTE> pixels;
	};

	struct Result
	{
		int width{ 0 }, height{ 0 };
		std::vector<BYTE> pixels; // BGRA top-down
		int steps{ 0 };
		bool reachedEnd{ false };
		bool tooLong{ false };
		std::wstring note;
	};

	bool Capture(const CaptureOptions& options, Result& result, std::wstring& error);
	bool Concat(const std::vector<ImagePixels>& images, int maxHeight, Result& result, std::wstring& error);
}
