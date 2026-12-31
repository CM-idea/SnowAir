#pragma once
#include <string>
#include <utility>
#include <vector>
#include <windows.h>

// Headless annotation renderer for the MCP stdio server. It reuses SnowAir's
// AnnotHost / History / Shape implementation on a dedicated STA worker thread,
// renders onto the supplied source pixels and returns the composed BGRA image.
namespace McpAnnotate
{
	struct ShapeSpec
	{
		std::wstring tool;
		// Geometry in source-image pixels (top-left origin).
		float x1{ 0.f }, y1{ 0.f }, x2{ 0.f }, y2{ 0.f };
		bool hasFrom{ false }, hasTo{ false };
		std::vector<std::pair<float, float>> points; // freehand pen
		std::wstring text;
		UINT32 color{ 0 };       // 0xRRGGBBAA
		bool hasColor{ false };
		float width{ 0.f };      // physical pixels
		bool hasWidth{ false };
		float fontSize{ 0.f };
		bool hasFontSize{ false };
		int opacity{ -1 };       // 10..100
		bool fill{ false }, hasFill{ false };
		bool dash{ false }, hasDash{ false };
		bool curve{ false }, hasCurve{ false };
		bool round{ false }, hasRound{ false };
		int arrowHead{ -1 };     // 0 default / 1 big / 2 both / 3 annot / 4 fun
		int arrowEnd{ -1 };      // 0 none / 1 bar / 2 dot
		int sides{ 0 };          // polygon sides / star points
		bool hasSides{ false };
		float cornerRadius{ -1.f };
		bool hasCornerRadius{ false };
		bool bold{ false }, hasBold{ false };
		bool italic{ false }, hasItalic{ false };
		bool underline{ false }, hasUnderline{ false };
		int numberStyle{ -1 };   // 0 digit / 1 letter / 2 emoji
		bool noTail{ false }, hasNoTail{ false };
		bool highlightEllipse{ false }, hasHighlightEllipse{ false };
		bool highlightBorder{ false }, hasHighlightBorder{ false };
		float angle{ 45.f };
		bool hasAngle{ false };
	};

	struct Request
	{
		int width{ 0 }, height{ 0 };
		const BYTE* pixels{ nullptr }; // BGRA top-down, straight alpha, stride width*4
		std::vector<ShapeSpec> shapes;
	};

	// Renders on the internal worker thread. Output is BGRA top-down, straight alpha.
	bool Render(const Request& request, std::vector<BYTE>& outPixels, int& outW, int& outH, std::wstring& error);
	// Stops the worker and releases Ling/D2D resources. Call once before process exit.
	void Shutdown();
}
