#pragma once
#include <string>
#include <vector>
#include <windows.h>

// Temporary desktop pins hosted by the MCP stdio process. The pins live while
// the MCP client keeps the server process connected, and share the annotation
// worker thread (Ling App / message loop) with the headless renderer.
namespace McpPin
{
	bool Create(int x, int y, int w, int h, const BYTE* pixels, const wchar_t* sourcePath, std::wstring& error);
	bool CloseAll(std::wstring& error);
	bool ToggleHidden(std::wstring& error);
	// Restore the most recent closed pin from pin history (no-op when none is left).
	bool RestoreLast(bool& hasPin, std::wstring& error);
	// Quick-pin (贴屏) cards for clipboard text and files.
	bool ShowText(const std::wstring& text, std::wstring& error);
	bool ShowFiles(const std::vector<std::wstring>& files, std::wstring& error);
	bool HasAny();
}
