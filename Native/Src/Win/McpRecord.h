#pragma once
#include <string>

// Headless recording used by the MCP stdio server. Recording runs on its own thread,
// independent of the tray app / WinCap UI; the MCP loop can pause, resume and stop it.
namespace McpRecord
{
	struct StartOptions
	{
		RECT rect{};          // desktop coordinates; when hasRect is false the primary monitor is used
		bool hasRect{ false };
		std::wstring out;     // absolute output path
		std::wstring format;  // mp4 | gif | webp | apng
		bool audio{ false };  // MP4 only: system sound (loopback)
		bool mic{ false };    // MP4 only: microphone
		int fps{ 0 };         // 0 = SnowAir settings
	};

	bool Start(const StartOptions& options, std::wstring& error);
	bool Pause(bool paused, std::wstring& error);
	// Stops the active recording and waits for the file to be finalized.
	bool Stop(std::wstring& outPath, std::wstring& error);
	std::wstring StatusJson();
	void Shutdown();
}
