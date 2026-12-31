#include "pch.h"
#include "McpServer.h"
#include "McpRecord.h"
#include "McpAnnotate.h"
#include "McpPin.h"
#include "McpLong.h"
#include "../Export/PdfWriter.h"
#include "../Export/PptxWriter.h"
#include "../Export/ImageExport.h"
#include "../Setting.h"
#include "../SingleInstance.h"
#include "../Util.h"
#include "../RunLog.h"
#include "../Ocr/OcrService.h"
#include "../Ocr/LwPpOcrEngine.h"
#include "../Translate/TranslateService.h"
#include "ScreenCapture.h"
#include "ImageTransform.h"
#include <shlobj.h>
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")
#include <winrt/base.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <future>
#include <initializer_list>
#include <mutex>
#include <sstream>
#include <string_view>
#include <thread>

using namespace winrt::Windows::Data::Json;

namespace
{
	// MCP 操作日志：统一写入主程序的按天运行日志 %LocalAppData%\SnowAir\Logs\SnowAir-YYYY-MM-DD.log。
	// 与主程序共用同一份按天运行日志，只记录工具名、动作、耗时、成功/错误标记与协议错误文案；
	// 不记录参数值、文本、图片或路径。
	void LogMcpLine(const wchar_t* level, const std::wstring& text)
	{
		const std::wstring message = std::wstring(L"[mcp] pid=") + std::to_wstring(GetCurrentProcessId()) + L" " + text;
		if (level[0] == L'E') RunLog::error(message);
		else if (level[0] == L'W') RunLog::warn(message);
		else RunLog::info(message);
	}

	struct McpCallTrace
	{
		bool active{ false };
		bool responded{ false };
		std::wstring tool;
		std::wstring action;
		ULONGLONG start{ 0 };
	};
	thread_local McpCallTrace g_mcpCall;

	std::wstring SafeMcpAction(const JsonObject& args)
	{
		if (!args) return {};
		try {
			const auto v = args.GetNamedValue(L"action", nullptr);
			if (!v || v.ValueType() != JsonValueType::String) return {};
			std::wstring a = v.GetString().c_str();
			if (a.size() > 32) a.resize(32);
			for (auto& c : a) if (!(iswalnum(c) || c == L'_' || c == L'-')) c = L'?';
			return a;
		}
		catch (...) { return {}; }
	}

	void LogMcpCallResult(const wchar_t* level, const std::wstring& suffix)
	{
		if (!g_mcpCall.active || g_mcpCall.responded) return;
		g_mcpCall.responded = true;
		std::wstring msg = L"tool=" + g_mcpCall.tool;
		if (!g_mcpCall.action.empty()) msg += L" action=" + g_mcpCall.action;
		msg += L" ";
		msg += suffix;
		msg += L" dur=" + std::to_wstring(GetTickCount64() - g_mcpCall.start) + L"ms";
		LogMcpLine(level, msg);
	}

	constexpr const char* kToolsJson = R"JSON([
  {
    "name": "snowair_status",
    "description": "Query SnowAir status: whether the tray app is running, the app version, and whether MCP calls are enabled.",
    "inputSchema": {
      "type": "object",
      "properties": {},
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_capture",
    "description": "Capture the whole virtual desktop, a desktop rectangle, the foreground window, or a window matched by title, and return a PNG. With out, save the image to a new file instead of returning inline data. With clip, also copy the image to the clipboard. delayMs can wait before capturing, and repeatLast re-captures the previous region/window from this session.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "rect": { "type": "string", "description": "Desktop pixels: x,y,width,height. Omit for the whole virtual desktop." },
        "window": { "type": "string", "description": "Capture a window instead of the desktop: \"foreground\" (or \"focused\"/\"active\") for the foreground window, or a substring of a visible window title." },
        "delayMs": { "type": "integer", "description": "Wait this many milliseconds (0-30000) before resolving and capturing the region." },
        "repeatLast": { "type": "boolean", "description": "Re-capture the region of the previous rect/window capture made by this MCP session." },
        "out": { "type": "string", "description": "Absolute path of a new image file (.png, .jpg, .jpeg, .bmp, or .webp). Existing files are never replaced." },
        "clip": { "type": "boolean", "description": "Also copy the captured image to the clipboard." }
      },
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_ocr",
    "description": "Recognize text with SnowAir's OCR settings (PP-OCR when installed, otherwise Windows OCR). Use one source: image, rect, or full:true; with no source the whole virtual desktop is recognized.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "image": { "type": "string", "description": "Absolute path of an image file." },
        "rect": { "type": "string", "description": "Desktop pixels: x,y,width,height." },
        "full": { "type": "boolean", "description": "Recognize the whole virtual desktop." },
        "copy": { "type": "boolean", "description": "Also copy the recognized text to the clipboard." }
      },
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_scan",
    "description": "Scan QR codes and common 1D barcodes (EAN-13/8, UPC-A/E, Code128, Code39, ITF) from an image, a desktop rectangle, or the whole desktop using SnowAir's barcode reader. Use one source: image, rect, or full:true. Returns each code's text and bounding box.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "image": { "type": "string", "description": "Absolute path of an image file." },
        "rect": { "type": "string", "description": "Desktop pixels: x,y,width,height." },
        "full": { "type": "boolean", "description": "Scan the whole virtual desktop." },
        "qrOnly": { "type": "boolean", "description": "Only scan QR codes (faster). Default false." },
        "thorough": { "type": "boolean", "description": "Use tryHarder/tryRotate for harder codes. Default true." },
        "copy": { "type": "boolean", "description": "Also copy the first code's text to the clipboard." }
      },
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_clipboard",
    "description": "Read or write Windows clipboard content. get reads one format (plain text by default); get_all returns every available format (text, HTML, RTF, files, images); set writes any combination of text, HTML, RTF, files and an image in one call; clear empties the clipboard.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "action": { "type": "string", "enum": ["get", "set", "get_all", "clear"], "description": "get reads one format; get_all reads all formats; set writes the provided fields; clear empties the clipboard." },
        "format": { "type": "string", "enum": ["text", "html", "rtf", "files", "image"], "description": "For get: which format to read. Defaults to text." },
        "text": { "type": "string", "description": "Plain text to write (CF_UNICODETEXT)." },
        "html": { "type": "string", "description": "HTML to write. A plain HTML fragment is wrapped as CF_HTML; a full CF_HTML document (starting with Version:) is used as-is." },
        "rtf": { "type": "string", "description": "RTF markup to write (Rich Text Format)." },
        "image_base64": { "type": "string", "description": "Base64-encoded PNG/JPEG/BMP/GIF image (a data: URI prefix is allowed) to write as an image." },
        "image_path": { "type": "string", "description": "Absolute path of an existing image file to write as an image." },
        "files": { "type": "array", "items": { "type": "string" }, "description": "Absolute paths of existing files to write as a file list (CF_HDROP)." },
        "cut": { "type": "boolean", "description": "With files: mark the file list as cut (move) instead of copy." }
      },
      "required": ["action"],
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_translate",
    "description": "Translate text with SnowAir's translation services and settings. Returns the translated text plus the detected source language and the service used.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "text": { "type": "string", "description": "Text to translate." },
        "source": { "type": "string", "description": "Source language code such as auto, zh-CN, en, ja. Defaults to SnowAir's configured source language." },
        "target": { "type": "string", "description": "Target language code such as zh-CN, en, ja. Defaults to SnowAir's configured target language. An explicit target is locked and not auto-reversed." },
        "provider": { "type": "string", "enum": ["offline", "microsoft", "google", "yandex", "youdao", "index"], "description": "Preferred service; other services are tried if it fails. Omit to use SnowAir's configured provider." },
        "tone": { "type": "string", "enum": ["standard", "informal", "formal"], "description": "Microsoft Translator tone. Omit to use SnowAir's configured tone." }
      },
      "required": ["text"],
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_record",
    "description": "Record the screen (MP4 with optional audio, or animated GIF/WebP/APNG). start begins a recording in this MCP server process; pause and resume control it; stop finalizes the file and returns its path; status reports progress. Only one recording can be active per MCP server process. Headless MCP recording captures the screen only; mouse effects, click ripples and key-press overlays are not included (use the tray UI recording for those).",
    "inputSchema": {
      "type": "object",
      "properties": {
        "action": { "type": "string", "enum": ["start", "pause", "resume", "stop", "status"], "description": "Recording operation." },
        "rect": { "type": "string", "description": "start: desktop pixels x,y,width,height. Clipped to the monitor containing its center. Omit to record the primary monitor." },
        "out": { "type": "string", "description": "start: absolute path of a new output file. .mp4, .gif, .webp, or .png (APNG). Existing files are never replaced." },
        "format": { "type": "string", "enum": ["mp4", "gif", "webp", "apng"], "description": "start: output format; inferred from the out extension when omitted." },
        "audio": { "type": "boolean", "description": "start: MP4 only, also record system sound." },
        "mic": { "type": "boolean", "description": "start: MP4 only, also record the microphone when microphone recording is enabled in SnowAir settings." },
        "fps": { "type": "integer", "description": "start: frame rate override (1-60 for MP4, 1-50 for animations). Omit to use SnowAir's configured frame rate." }
      },
      "required": ["action"],
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_image",
    "description": "Inspect or transform an image file or a desktop capture: crop, rotate by quarter turns, flip, resize, apply color/blur filters, round the corners and add a border, then export the result as PNG/JPEG/BMP/WebP and/or copy it to the clipboard. Transform order is crop, rotate, flip, resize, brightness/contrast, filter, blur, then rounded corners/border.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "action": { "type": "string", "enum": ["info", "export"], "description": "info reports the source dimensions; export applies the transforms and writes out/copy." },
        "image": { "type": "string", "description": "Absolute path of an existing image file. Omit to capture the desktop (or use rect/full)." },
        "rect": { "type": "string", "description": "Desktop capture pixels x,y,width,height." },
        "full": { "type": "boolean", "description": "Capture the whole virtual desktop." },
        "crop": { "type": "string", "description": "In source image pixels: x,y,width,height. Must lie inside the source." },
        "rotate": { "type": "integer", "enum": [0, 90, 180, 270], "description": "Clockwise rotation in degrees. Default 0." },
        "flip": { "type": "string", "enum": ["none", "horizontal", "vertical", "both"], "description": "Mirroring to apply. Default none." },
        "width": { "type": "integer", "description": "Output width in pixels. Omit both width and height to keep the size; give only one to preserve aspect ratio." },
        "height": { "type": "integer", "description": "Output height in pixels." },
        "brightness": { "type": "number", "description": "Brightness offset -100 to 100. Default 0." },
        "contrast": { "type": "number", "description": "Contrast percentage 0 to 200, where 100 keeps the original contrast. Default 100." },
        "filter": { "type": "string", "enum": ["none", "grayscale", "invert"], "description": "Color filter applied after brightness/contrast. Default none." },
        "blur": { "type": "integer", "description": "Box blur radius 0-50 pixels. Default 0." },
        "radius": { "type": "number", "description": "Corner radius in pixels (0 = square). Rounded corners are transparent in PNG/WebP." },
        "borderWidth": { "type": "integer", "description": "Optional border width in pixels drawn inside the rounded rectangle (0-100). Default 0." },
        "borderColor": { "type": "string", "description": "Border color as #RRGGBB/#RRGGBBAA or a common color name. Default black." },
        "out": { "type": "string", "description": "Absolute path of a new image file (.png, .jpg, .jpeg, .bmp, or .webp). Existing files are never replaced." },
        "copy": { "type": "boolean", "description": "Also copy the result to the clipboard as an image." }
      },
      "required": ["action"],
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_annotate",
    "description": "Annotate an image file or desktop capture with SnowAir's annotation tools and return the composed PNG. Tools: rect, ellipse, polygon, star, diamond, arrow, line, wave, dimension, bubble, burst, cross, check, pen (freehand), text, number, mosaic, blur, invert, highlight, watermark, patina. Coordinates are source-image pixels. With out, save to a new file; with copy, also copy to the clipboard; with neither, return the PNG inline.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "image": { "type": "string", "description": "Absolute path of an existing image file. Omit to capture the desktop (or use rect/full)." },
        "rect": { "type": "string", "description": "Desktop capture pixels x,y,width,height." },
        "full": { "type": "boolean", "description": "Capture the whole virtual desktop." },
        "shapes": {
          "type": "array",
          "description": "Ordered annotations, drawn from first to last. Coordinates are source-image pixels.",
          "items": {
            "type": "object",
            "properties": {
              "tool": { "type": "string", "enum": ["rect", "ellipse", "polygon", "star", "diamond", "arrow", "line", "wave", "dimension", "angle", "magnifier", "custom", "bubble", "burst", "cross", "check", "pen", "text", "number", "mosaic", "blur", "invert", "highlight", "watermark", "patina"] },
              "from": { "type": "string", "description": "Start or click point: x,y." },
              "to": { "type": "string", "description": "End point: x,y." },
              "box": { "type": "string", "description": "Box: x,y,width,height. Overrides from/to." },
              "points": { "type": "array", "items": { "type": "string" }, "description": "Points array of x,y strings: pen (at least two), custom shape (at least three), or angle (exactly vertex, baseline end, third point)." },
              "text": { "type": "string", "description": "Text for text, bubble, burst, or watermark." },
              "color": { "type": "string", "description": "Color as #RRGGBB or #RRGGBBAA, or a common color name." },
              "width": { "type": "number", "description": "Stroke width in pixels for shapes, or font size for text/number." },
              "fontSize": { "type": "number", "description": "Text or number size in pixels." },
              "opacity": { "type": "integer", "description": "Opacity 10-100. For watermark this is the watermark opacity." },
              "fill": { "type": "boolean" },
              "dash": { "type": "boolean" },
              "curve": { "type": "boolean", "description": "Curved arrow shaft." },
              "round": { "type": "boolean" },
              "arrowHead": { "type": "string", "enum": ["default", "big", "both", "annot", "fun"] },
              "arrowEnd": { "type": "string", "enum": ["none", "bar", "dot"] },
              "sides": { "type": "integer", "description": "Polygon sides or star points (3-20)." },
              "cornerRadius": { "type": "number", "description": "Corner radius percentage 0-100 for rect." },
              "bold": { "type": "boolean" },
              "italic": { "type": "boolean" },
              "underline": { "type": "boolean" },
              "numberStyle": { "type": "string", "enum": ["digit", "letter", "emoji"] },
              "noTail": { "type": "boolean" },
              "ellipse": { "type": "boolean", "description": "Highlight ellipse instead of rectangle." },
              "border": { "type": "boolean", "description": "Highlight border style." },
              "angle": { "type": "number", "description": "Watermark angle in degrees." }
            },
            "required": ["tool"],
            "additionalProperties": false
          }
        },
        "out": { "type": "string", "description": "Absolute path of a new image file (.png, .jpg, .jpeg, .bmp, or .webp). Existing files are never replaced." },
        "copy": { "type": "boolean", "description": "Also copy the annotated image to the clipboard." }
      },
      "required": ["shapes"],
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_pick",
    "description": "Pick a pixel color from the desktop or an image file. Returns the RGB hex value and channels; with radius, averages a square area around the point.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "x": { "type": "integer", "description": "X coordinate: desktop pixels, or image-relative pixels when image is set." },
        "y": { "type": "integer", "description": "Y coordinate: desktop pixels, or image-relative pixels when image is set." },
        "image": { "type": "string", "description": "Absolute path of an existing image file. Omit to pick from the desktop." },
        "radius": { "type": "integer", "description": "Optional averaging radius 0-50 pixels. Default 0 (single pixel)." }
      },
      "required": ["x", "y"],
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_wait",
    "description": "Wait for a number of milliseconds before returning, for use between an action and a follow-up capture or check.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "ms": { "type": "integer", "description": "Milliseconds to wait: 0-55000." }
      },
      "required": ["ms"],
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_pin",
    "description": "Create desktop pins (贴图) from an image file, desktop capture, text, or file list inside this MCP server process, or control existing pins. Pins and quick-pin cards stay visible while the MCP client keeps the server connected; they can be moved and resized normally.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "action": { "type": "string", "enum": ["create", "text", "files", "close", "toggle", "status", "restore"], "description": "create makes an image pin; text pins clipboard-style text card; files pins a file list card; close closes all pins/cards; toggle hides/shows all; status reports whether any exists; restore re-creates the most recent closed image pin from pin history." },
        "image": { "type": "string", "description": "create: absolute path of an existing image file." },
        "rect": { "type": "string", "description": "create: desktop capture pixels x,y,width,height." },
        "full": { "type": "boolean", "description": "create: capture the whole virtual desktop." },
        "x": { "type": "integer", "description": "create: screen X of the pin's top-left. Omit to center on the primary work area." },
        "y": { "type": "integer", "description": "create: screen Y of the pin's top-left. Omit to center on the primary work area." },
        "maxWidth": { "type": "integer", "description": "create: optional maximum pin width in pixels; larger images are scaled down proportionally. Default 90% of the primary screen width." },
        "maxHeight": { "type": "integer", "description": "create: optional maximum pin height in pixels. Default 90% of the primary screen height." },
        "text": { "type": "string", "description": "text: the text shown in a quick-pin card." },
        "files": { "type": "array", "items": { "type": "string" }, "description": "files: absolute paths of existing files to pin as a file-list card." }
      },
      "required": ["action"],
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_board",
    "description": "Render a presentation or whiteboard slide image: a solid-color or background-image canvas with annotations drawn by SnowAir's annotation renderer. Shapes use the same fields as snowair_annotate.shapes. With out, save the slide; with copy, also copy it to the clipboard; with neither, return the PNG inline.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "width": { "type": "integer", "description": "Canvas width in pixels. Default 1280, or the background image width." },
        "height": { "type": "integer", "description": "Canvas height in pixels. Default 720, or the background image height." },
        "background": { "type": "string", "description": "Background color as #RRGGBB / #RRGGBBAA or a common color name. Default white." },
        "backgroundImage": { "type": "string", "description": "Absolute path of an existing image used as the background. With width/height it is stretched to that size." },
        "shapes": { "type": "array", "items": { "type": "object" }, "description": "Annotation shape objects with the same fields as snowair_annotate.shapes." },
        "out": { "type": "string", "description": "Absolute path of a new image file (.png, .jpg, .jpeg, .bmp, or .webp). Existing files are never replaced." },
        "copy": { "type": "boolean", "description": "Also copy the slide image to the clipboard." }
      },
      "required": ["shapes"],
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_long",
    "description": "Create a long screenshot. capture automatically scrolls a desktop region while stitching fixed viewport frames into a taller image; stitch vertically concatenates two or more images. With out, save the result; with copy, also copy it to the clipboard; with neither, return the PNG inline.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "action": { "type": "string", "enum": ["capture", "stitch"], "description": "capture: auto-scroll and stitch a desktop region; stitch: concatenate existing images vertically." },
        "rect": { "type": "string", "description": "capture: desktop pixels x,y,width,height of the fixed viewport. Choose an unobstructed scrollable area." },
        "images": { "type": "array", "items": { "type": "string" }, "description": "stitch: absolute paths of at least two images, top to bottom. All must have the same width." },
        "out": { "type": "string", "description": "Absolute path of a new image file (.png, .jpg, .jpeg, .bmp, or .webp). Existing files are never replaced." },
        "copy": { "type": "boolean", "description": "Also copy the result to the clipboard." },
        "maxSteps": { "type": "integer", "description": "capture: maximum scroll steps, 1-50. Default 8." },
        "stepPx": { "type": "integer", "description": "capture: pixels to scroll per step when UI Automation is available. Omit for 65% of the scroll viewport." },
        "wheel": { "type": "integer", "description": "capture: mouse-wheel notches per step for the fallback driver, 1-20. Default 3." },
        "intervalMs": { "type": "integer", "description": "capture: wait after each scroll step, 50-3000 ms. Default 400." },
        "scrollAt": { "type": "string", "description": "capture: screen point x,y inside the scrollable area. Default: rect center." },
        "maxHeight": { "type": "integer", "description": "Maximum output height in pixels. Default 20000 for capture and 50000 for stitch." }
      },
      "required": ["action"],
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_demo_canvas",
    "description": "Control SnowAir's fullscreen live demo canvas (the interactive presentation drawing overlay launched from the tray as \"Fullscreen canvas\", hotkey F3). open launches the real interactive canvas in its own process; close closes the canvas started by this MCP session; status reports whether it is running.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "action": { "type": "string", "enum": ["open", "close", "status"], "description": "open: launch the fullscreen interactive demo canvas; close: close it; status: report whether it is running." }
      },
      "required": ["action"],
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_history",
    "description": "Browse and manage SnowAir's history: screenshot/long-screenshot/recording/pin file history and clipboard history. Actions: list, get, delete, clear, set (favorite/pinned/tags), copy (put an item back on the clipboard).",
    "inputSchema": {
      "type": "object",
      "properties": {
        "action": { "type": "string", "enum": ["list", "get", "delete", "clear", "set", "copy"], "description": "list filters items; get returns one item; delete removes an item; clear empties a category; set changes favorite/pinned/tags; copy puts the item back on the clipboard." },
        "source": { "type": "string", "description": "list filter: all, files, clipboard, screenshots, recordings, pins, other, or an exact source name (fullscreen, focused, capture, long, autosave, record, pin). clear: all/files, screenshots, recordings, other, pins, clipboard, or everything." },
        "id": { "type": "string", "description": "get/delete/set/copy: history item id from list." },
        "kind": { "type": "string", "enum": ["file", "clipboard"], "description": "get/delete/set/copy: optional item kind to disambiguate when two items share an id." },
        "limit": { "type": "integer", "description": "list: maximum items to return, 1-200. Default 50." },
        "offset": { "type": "integer", "description": "list: number of items to skip. Default 0." },
        "query": { "type": "string", "description": "list: case-insensitive search across paths, text, tags and OCR text." },
        "maxText": { "type": "integer", "description": "get: maximum text characters to return. Default 20000." },
        "deleteFile": { "type": "boolean", "description": "delete: for file items, also delete the file. Default true (the history UI removes files to the Recycle Bin)." },
        "favorite": { "type": "boolean", "description": "set: mark or unmark the item as a favorite." },
        "pinned": { "type": "boolean", "description": "set: pin or unpin the item at the top of the clipboard panel." },
        "tags": { "type": "array", "items": { "type": "string" }, "description": "set: replace the item's custom tags." }
      },
      "required": ["action"],
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_collage",
    "description": "Compose multiple images into one static collage, equivalent to SnowAir's image-editor collage output: a horizontal strip, vertical strip, or grid with cover/contain/stretch fitting, background color, gap, margin, rounded corners and per-cell borders. With out, save the image; with copy, also copy it to the clipboard; with neither, return PNG inline.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "images": { "type": "array", "items": { "type": "string" }, "description": "Absolute paths of 1-64 images, in collage order." },
        "layout": { "type": "string", "enum": ["grid", "horizontal", "vertical"], "description": "grid: uniform cells in rows/columns; horizontal: images side by side with a common height; vertical: stacked with a common width. Default grid." },
        "columns": { "type": "integer", "description": "grid: number of columns. Default ceil(sqrt(image count))." },
        "width": { "type": "integer", "description": "Canvas width in pixels. Omitted: derived from the images (grid defaults to 1200)." },
        "height": { "type": "integer", "description": "Canvas height in pixels. Omitted: derived from the images." },
        "gap": { "type": "integer", "description": "Spacing between cells in pixels. Default 0." },
        "margin": { "type": "integer", "description": "Outer margin in pixels. Default 0." },
        "background": { "type": "string", "description": "Background color as #RRGGBB/#RRGGBBAA or a common color name. Default white." },
        "fit": { "type": "string", "enum": ["cover", "contain", "stretch"], "description": "cover (default) fills the cell and center-crops; contain letterboxes transparently; stretch distorts to fill." },
        "radius": { "type": "number", "description": "Cell corner radius in pixels. Default 0." },
        "borderWidth": { "type": "integer", "description": "Per-cell border width in pixels drawn inside the rounded cell (0-200). Default 0." },
        "borderColor": { "type": "string", "description": "Per-cell border color as #RRGGBB/#RRGGBBAA or a common color name. Default black; requires borderWidth." },
        "out": { "type": "string", "description": "Absolute path of a new image file (.png, .jpg, .jpeg, .bmp, or .webp). Existing files are never replaced." },
        "copy": { "type": "boolean", "description": "Also copy the collage image to the clipboard." }
      },
      "required": ["images"],
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_open",
    "description": "Open or toggle SnowAir's interactive windows in the running tray instance: the screenshot/clipboard history page, the clipboard-history overlay, the quick-translate overlay, the image editor (collage/merge), the fullscreen demo canvas, or the screenshot folder in Explorer. For direct image operations use snowair_image/snowair_annotate/snowair_collage instead.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "target": { "type": "string", "enum": ["history", "clipboard", "translate", "image_editor", "canvas", "screenshot_dir"], "description": "Which UI to open or toggle: history, clipboard, translate, image_editor, canvas, or screenshot_dir." }
      },
      "required": ["target"],
      "additionalProperties": false
    }
  },
  {
    "name": "snowair_document",
    "description": "Merge images into a multi-page PDF or PPTX document (one page per image), like the image editor's document-merge export. Each page can use the image's own size or a fixed page size, with an optional border and background color.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "images": { "type": "array", "items": { "type": "string" }, "description": "Absolute paths of 1-200 images, one output page each, in order." },
        "out": { "type": "string", "description": "Absolute path of a new .pdf or .pptx file. Existing files are never replaced." },
        "pageWidth": { "type": "integer", "description": "Fixed page width in pixels. Omit together with pageHeight to use each image's own size." },
        "pageHeight": { "type": "integer", "description": "Fixed page height in pixels. Required when pageWidth is set." },
        "border": { "type": "integer", "description": "Page border in pixels around the image. Default 0." },
        "background": { "type": "string", "description": "Page background color as #RRGGBB/#RRGGBBAA or a common color name. Default white." },
        "quality": { "type": "integer", "description": "JPEG quality 1-100. Default 90." }
      },
      "required": ["images", "out"],
      "additionalProperties": false
    }
  }
])JSON";
	constexpr size_t kMaxLineBytes{ 8u * 1024u * 1024u };

	HANDLE g_out{ INVALID_HANDLE_VALUE };
	HWND g_marker{ nullptr };
	bool g_initialized{ false };
	bool g_ready{ false };
	std::atomic<unsigned> g_tmpSeq{ 0 };

	bool WriteAll(HANDLE h, const void* data, size_t n)
	{
		const char* p = static_cast<const char*>(data);
		while (n > 0) {
			const DWORD chunk = (DWORD)std::min<size_t>(n, 1u << 20);
			DWORD written = 0;
			if (!WriteFile(h, p, chunk, &written, nullptr) || written == 0) return false;
			p += written;
			n -= written;
		}
		return true;
	}

	bool WriteStr(const std::string& s)
	{
		return g_out != INVALID_HANDLE_VALUE && g_out != nullptr && WriteAll(g_out, s.data(), s.size());
	}

	std::wstring ModulePath()
	{
		wchar_t buf[MAX_PATH]{};
		const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
		return std::wstring(buf, n);
	}

	std::string Utf8(const std::wstring& w)
	{
		if (w.empty()) return {};
		const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
		if (n <= 0) return {};
		std::string s((size_t)n, '\0');
		WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
		return s;
	}

	std::wstring Wide(const std::string& s)
	{
		if (s.empty()) return {};
		const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
		if (n <= 0) return {};
		std::wstring w((size_t)n, L'\0');
		MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
		return w;
	}

	std::string Quote(std::string_view utf8)
	{
		static const char* hex = "0123456789abcdef";
		std::string o;
		o.reserve(utf8.size() + 2);
		o.push_back('"');
		for (unsigned char c : utf8) {
			switch (c) {
			case '"': o += "\\\""; break;
			case '\\': o += "\\\\"; break;
			case '\b': o += "\\b"; break;
			case '\f': o += "\\f"; break;
			case '\n': o += "\\n"; break;
			case '\r': o += "\\r"; break;
			case '\t': o += "\\t"; break;
			default:
				if (c < 0x20) {
					o += "\\u00";
					o.push_back(hex[(c >> 4) & 0xF]);
					o.push_back(hex[c & 0xF]);
				}
				else {
					o.push_back((char)c);
				}
			}
		}
		o.push_back('"');
		return o;
	}

	// 去掉 JSON 字符串外的所有空白，保证 tools/list 响应是单行（stdio 按行分帧）
	std::string CompactJson(const char* text)
	{
		std::string out;
		bool inString = false;
		bool escaped = false;
		for (const char* p = text; p && *p; ++p) {
			const char c = *p;
			if (inString) {
				out.push_back(c);
				if (escaped) escaped = false;
				else if (c == '\\') escaped = true;
				else if (c == '"') inString = false;
			}
			else if (c == '"') {
				inString = true;
				out.push_back(c);
			}
			else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
				out.push_back(c);
			}
		}
		return out;
	}

	bool WriteBase64(const std::vector<BYTE>& bytes)
	{
		static const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		std::string buf;
		buf.reserve(32768);
		const size_t n = bytes.size();
		for (size_t i = 0; i < n; i += 3) {
			const uint32_t v = ((uint32_t)bytes[i] << 16)
				| (i + 1 < n ? (uint32_t)bytes[i + 1] << 8 : 0u)
				| (i + 2 < n ? (uint32_t)bytes[i + 2] : 0u);
			buf.push_back(table[(v >> 18) & 63]);
			buf.push_back(table[(v >> 12) & 63]);
			buf.push_back(i + 1 < n ? table[(v >> 6) & 63] : '=');
			buf.push_back(i + 2 < n ? table[v & 63] : '=');
			if (buf.size() >= 32768) {
				if (!WriteStr(buf)) return false;
				buf.clear();
			}
		}
		return buf.empty() || WriteStr(buf);
	}

	std::string Base64String(const std::vector<BYTE>& bytes)
	{
		static const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		std::string out;
		out.reserve((bytes.size() + 2) / 3 * 4);
		const size_t n = bytes.size();
		for (size_t i = 0; i < n; i += 3) {
			const uint32_t v = ((uint32_t)bytes[i] << 16)
				| (i + 1 < n ? (uint32_t)bytes[i + 1] << 8 : 0u)
				| (i + 2 < n ? (uint32_t)bytes[i + 2] : 0u);
			out.push_back(table[(v >> 18) & 63]);
			out.push_back(table[(v >> 12) & 63]);
			out.push_back(i + 1 < n ? table[(v >> 6) & 63] : '=');
			out.push_back(i + 2 < n ? table[v & 63] : '=');
		}
		return out;
	}

	bool DecodeBase64(std::string s, std::vector<BYTE>& out)
	{
		out.clear();
		if (s.compare(0, 5, "data:") == 0) {
			const size_t comma = s.find(',');
			if (comma == std::string::npos) return false;
			s.erase(0, comma + 1);
		}
		auto value = [](unsigned char c) -> int {
			if (c >= 'A' && c <= 'Z') return c - 'A';
			if (c >= 'a' && c <= 'z') return c - 'a' + 26;
			if (c >= '0' && c <= '9') return c - '0' + 52;
			if (c == '+') return 62;
			if (c == '/') return 63;
			return -1;
		};
		uint32_t acc = 0;
		int bits = 0;
		for (unsigned char c : s) {
			if (c == ' ' || c == '\r' || c == '\n' || c == '\t') continue;
			if (c == '=') break;
			const int v = value(c);
			if (v < 0) return false;
			acc = (acc << 6) | (uint32_t)v;
			bits += 6;
			if (bits >= 8) {
				bits -= 8;
				out.push_back((BYTE)((acc >> bits) & 0xFF));
				acc &= (bits == 0) ? 0u : ((1u << bits) - 1u);
			}
		}
		return !out.empty();
	}

	void SendError(const std::string& idJson, int code, const char* message)
	{
		WriteStr("{\"jsonrpc\":\"2.0\",\"id\":" + idJson + ",\"error\":{\"code\":"
			+ std::to_string(code) + ",\"message\":" + Quote(message) + "}}\n");
		const std::wstring text = Wide(std::string(message));
		if (g_mcpCall.active)
			LogMcpCallResult(L"E", L"rpcError=" + std::to_wstring(code) + L" msg=" + text);
		else
			LogMcpLine(L"E", L"rpcError code=" + std::to_wstring(code) + L" msg=" + text);
	}

	void SendResultRaw(const std::string& idJson, const std::string& resultJson)
	{
		WriteStr("{\"jsonrpc\":\"2.0\",\"id\":" + idJson + ",\"result\":" + resultJson + "}\n");
	}

	void SendToolResult(const std::string& idJson, const std::string& textUtf8, bool isError,
		const std::vector<BYTE>* png = nullptr)
	{
		WriteStr("{\"jsonrpc\":\"2.0\",\"id\":" + idJson
			+ ",\"result\":{\"content\":[{\"type\":\"text\",\"text\":" + Quote(textUtf8) + "}");
		if (png && !png->empty()) {
			WriteStr(",{\"type\":\"image\",\"mimeType\":\"image/png\",\"data\":\"");
			WriteBase64(*png);
			WriteStr("\"}");
		}
		WriteStr(isError ? "],\"isError\":true}}\n" : "],\"isError\":false}}\n");
		LogMcpCallResult(isError ? L"E" : L"I", isError ? L"isError=1" : L"isError=0");
	}

	std::wstring VersionString()
	{
		const auto v = Util::getAppVersion();
		return std::to_wstring(v[0]) + L"." + std::to_wstring(v[1]) + L"." + std::to_wstring(v[2]);
	}

	std::filesystem::path ConfigPath()
	{
		const auto exe = std::filesystem::path(ModulePath());
		auto portable = exe.parent_path() / L"config.json";
		std::error_code ec;
		if (std::filesystem::exists(portable, ec)) return portable;
		PWSTR appdata = nullptr;
		if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata)) && appdata) {
			std::filesystem::path p{ std::wstring(appdata) };
			CoTaskMemFree(appdata);
			p /= L"SnowAir";
			p /= L"config.json";
			return p;
		}
		if (appdata) CoTaskMemFree(appdata);
		return {};
	}

	// 每次都读盘：主程序里切换 MCP 开关后，已连着的 stdio 子进程下一次调用立刻生效
	bool McpEnabled()
	{
		const auto path = ConfigPath();
		if (path.empty()) return true;
		// 配置不存在：沿用默认（开启）；配置存在但读不到/解析失败：按关闭处理，避免坏档时 fail-open
		std::error_code ec;
		if (!std::filesystem::exists(path, ec)) return !ec;
		std::ifstream f(path, std::ios::binary);
		if (!f) return false;
		std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
		if (content.size() >= 3 && (unsigned char)content[0] == 0xEF
			&& (unsigned char)content[1] == 0xBB && (unsigned char)content[2] == 0xBF)
			content.erase(0, 3);
		try {
			JsonObject root{ nullptr };
			if (!JsonObject::TryParse(winrt::hstring(Wide(content)), root) || !root) return false;
			auto features = root.GetNamedObject(L"features", nullptr);
			if (!features) return true;
			auto value = features.GetNamedValue(L"mcpEnabled", nullptr);
			if (!value || value.ValueType() != JsonValueType::Boolean) return true;
			return value.GetBoolean();
		}
		catch (...) {
			return false;
		}
	}

	// 进程标记窗口：SingleInstance 枚举同名进程时会据此跳过 stdio 服务子进程，
	// 否则常驻的 AI 客户端子进程会被误认成「已有一个 SnowAir 在跑」
	void CreateMarkerWindow()
	{
		if (g_marker) return;
		WNDCLASSEXW wc{ sizeof(wc) };
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"SnowAirMcpServer";
		RegisterClassExW(&wc);
		g_marker = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0,
			nullptr, nullptr, wc.hInstance, nullptr);
	}

	bool CheckKeys(const JsonObject& args, std::initializer_list<const wchar_t*> allowed)
	{
		if (!args) return true;
		try {
			for (const auto& kv : args) {
				const std::wstring key = kv.Key().c_str();
				bool known = false;
				for (const wchar_t* a : allowed) {
					if (key == a) { known = true; break; }
				}
				if (!known) return false;
			}
		}
		catch (...) {
			return false;
		}
		return true;
	}

	bool OptString(const JsonObject& args, const wchar_t* key, bool& present, std::wstring& out)
	{
		present = false;
		if (!args || !args.HasKey(key)) return true;
		const auto v = args.GetNamedValue(key, nullptr);
		if (!v || v.ValueType() != JsonValueType::String) return false;
		out = v.GetString().c_str();
		present = true;
		return true;
	}

	bool OptBool(const JsonObject& args, const wchar_t* key, bool def, bool& out)
	{
		out = def;
		if (!args || !args.HasKey(key)) return true;
		const auto v = args.GetNamedValue(key, nullptr);
		if (!v || v.ValueType() != JsonValueType::Boolean) return false;
		out = v.GetBoolean();
		return true;
	}

	bool OptInt(const JsonObject& args, const wchar_t* key, bool& present, long long& out)
	{
		present = false;
		if (!args || !args.HasKey(key)) return true;
		const auto v = args.GetNamedValue(key, nullptr);
		if (!v || v.ValueType() != JsonValueType::Number) return false;
		const double d = v.GetNumber();
		if (!std::isfinite(d) || d != std::floor(d)) return false;
		present = true;
		out = (long long)d;
		return true;
	}

	bool OptNumber(const JsonObject& args, const wchar_t* key, bool& present, double& out)
	{
		present = false;
		if (!args || !args.HasKey(key)) return true;
		const auto v = args.GetNamedValue(key, nullptr);
		if (!v || v.ValueType() != JsonValueType::Number) return false;
		const double d = v.GetNumber();
		if (!std::isfinite(d)) return false;
		present = true;
		out = d;
		return true;
	}

	bool OptStringArray(const JsonObject& args, const wchar_t* key, bool& present, std::vector<std::wstring>& out)
	{
		present = false;
		if (!args || !args.HasKey(key)) return true;
		const auto v = args.GetNamedValue(key, nullptr);
		if (!v || v.ValueType() != JsonValueType::Array) return false;
		try {
			for (const auto& item : v.GetArray()) {
				if (!item || item.ValueType() != JsonValueType::String) return false;
				out.push_back(item.GetString().c_str());
			}
		}
		catch (...) {
			return false;
		}
		present = true;
		return true;
	}

	RECT VirtualDesktop()
	{
		const int x = GetSystemMetrics(SM_XVIRTUALSCREEN);
		const int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
		const int w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
		const int h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
		return RECT{ x, y, x + w, y + h };
	}

	bool ParseRect(const std::wstring& s, RECT& out)
	{
		std::wstring t = s;
		for (auto& ch : t) if (ch == L',') ch = L' ';
		std::wistringstream iss(t);
		long long x = 0, y = 0, w = 0, h = 0;
		if (!(iss >> x >> y >> w >> h)) return false;
		wchar_t extra = 0;
		if (iss >> extra) return false;
		if (w <= 0 || h <= 0 || x < -1000000 || y < -1000000 || x > 1000000 || y > 1000000
			|| w > 1000000 || h > 1000000)
			return false;
		out = RECT{ (LONG)x, (LONG)y, (LONG)(x + w), (LONG)(y + h) };
		return true;
	}

	bool IsSupportedOutExt(const std::wstring& ext)
	{
		return ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".bmp" || ext == L".webp";
	}

	bool ParseColorString(const std::wstring& raw, UINT32& out);

	// 与桌面求交：选区超出屏幕时只截桌面内的部分
	bool ClipToDesktop(RECT& r)
	{
		const RECT desk = VirtualDesktop();
		RECT out{};
		if (!IntersectRect(&out, &r, &desk) || out.right <= out.left || out.bottom <= out.top) return false;
		r = out;
		return true;
	}

	bool CaptureRect(const RECT& r, int& w, int& h, std::vector<BYTE>& pixels)
	{
		w = (int)(r.right - r.left);
		h = (int)(r.bottom - r.top);
		if (w <= 0 || h <= 0) return false;
		pixels = ScreenCapture::captureOrGdi(r.left, r.top, w, h);
		return pixels.size() == (size_t)w * (size_t)h * 4u;
	}

	bool EncodePngMemory(int w, int h, BYTE* data, std::vector<BYTE>& out)
	{
		wchar_t dir[MAX_PATH]{};
		if (!GetTempPathW(MAX_PATH, dir)) return false;
		wchar_t name[96]{};
		swprintf_s(name, L"snowair-mcp-%lu-%u.png",
			(unsigned long)GetCurrentProcessId(), g_tmpSeq.fetch_add(1, std::memory_order_relaxed));
		const std::wstring path = std::wstring(dir) + name;
		if (!Util::saveToFile(path, w, h, data, 0)) {
			DeleteFileW(path.c_str());
			return false;
		}
		std::ifstream f(std::filesystem::path(path), std::ios::binary);
		out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
		f.close();
		DeleteFileW(path.c_str());
		return !out.empty();
	}

	// —— 图片变换（BGRA，top-down，紧排行）——
	bool RotateImage(const std::vector<BYTE>& src, int sw, int sh, int deg,
		std::vector<BYTE>& dst, int& dw, int& dh)
	{
		if (src.size() < (size_t)sw * (size_t)sh * 4u) return false;
		if (deg == 0) { dst = src; dw = sw; dh = sh; return true; }
		if (deg == 180) {
			dw = sw; dh = sh;
			dst.resize(src.size());
			for (int y = 0; y < sh; ++y) {
				const BYTE* row = src.data() + (size_t)y * (size_t)sw * 4u;
				BYTE* out = dst.data() + (size_t)(sh - 1 - y) * (size_t)sw * 4u;
				for (int x = 0; x < sw; ++x)
					memcpy(out + (size_t)(sw - 1 - x) * 4u, row + (size_t)x * 4u, 4);
			}
			return true;
		}
		if (deg != 90 && deg != 270) return false;
		dw = sh; dh = sw;
		dst.resize((size_t)dw * (size_t)dh * 4u);
		for (int y = 0; y < sh; ++y) {
			const BYTE* row = src.data() + (size_t)y * (size_t)sw * 4u;
			for (int x = 0; x < sw; ++x) {
				int nx, ny;
				if (deg == 90) { nx = sh - 1 - y; ny = x; }
				else { nx = y; ny = sw - 1 - x; }
				memcpy(dst.data() + ((size_t)ny * (size_t)dw + (size_t)nx) * 4u,
					row + (size_t)x * 4u, 4);
			}
		}
		return true;
	}

	bool FlipImage(const std::vector<BYTE>& src, int w, int h, bool horizontal, bool vertical,
		std::vector<BYTE>& dst)
	{
		if (src.size() < (size_t)w * (size_t)h * 4u) return false;
		if (!horizontal && !vertical) { dst = src; return true; }
		dst = src;
		if (horizontal) ImageTransform::flipHorizontal(dst, w, h);
		if (vertical) ImageTransform::flipVertical(dst, w, h);
		return true;
	}

	bool ResizeImage(const std::vector<BYTE>& src, int sw, int sh, int dw, int dh,
		std::vector<BYTE>& dst)
	{
		if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return false;
		if (src.size() < (size_t)sw * (size_t)sh * 4u) return false;
		if (dw == sw && dh == sh) { dst = src; return true; }
		dst.resize((size_t)dw * (size_t)dh * 4u);
		const double sxScale = (double)sw / (double)dw;
		const double syScale = (double)sh / (double)dh;
		auto clampByte = [](double v) -> BYTE {
			if (v <= 0.0) return 0;
			if (v >= 255.0) return 255;
			return (BYTE)std::lround(v);
		};
		for (int y = 0; y < dh; ++y) {
			const double fy = std::clamp((y + 0.5) * syScale - 0.5, 0.0, (double)(sh - 1));
			const int y0 = (int)std::floor(fy);
			const int y1 = (std::min)(y0 + 1, sh - 1);
			const double wy = fy - (double)y0;
			const BYTE* r0 = src.data() + (size_t)y0 * (size_t)sw * 4u;
			const BYTE* r1 = src.data() + (size_t)y1 * (size_t)sw * 4u;
			BYTE* out = dst.data() + (size_t)y * (size_t)dw * 4u;
			for (int x = 0; x < dw; ++x) {
				const double fx = std::clamp((x + 0.5) * sxScale - 0.5, 0.0, (double)(sw - 1));
				const int x0 = (int)std::floor(fx);
				const int x1 = (std::min)(x0 + 1, sw - 1);
				const double wx = fx - (double)x0;
				for (int c = 0; c < 4; ++c) {
					const double v00 = r0[(size_t)x0 * 4u + c];
					const double v10 = r0[(size_t)x1 * 4u + c];
					const double v01 = r1[(size_t)x0 * 4u + c];
					const double v11 = r1[(size_t)x1 * 4u + c];
					const double top = v00 + (v10 - v00) * wx;
					const double bottom = v01 + (v11 - v01) * wx;
					out[(size_t)x * 4u + c] = clampByte(top + (bottom - top) * wy);
				}
			}
		}
		return true;
	}

	void AdjustImageTone(std::vector<BYTE>& px, double brightness, double contrast)
	{
		if (brightness == 0.0 && contrast == 100.0) return;
		const double c = contrast / 100.0;
		for (size_t i = 0; i + 3 < px.size(); i += 4) {
			for (int k = 0; k < 3; ++k) {
				const double v = (px[i + k] - 128.0) * c + 128.0 + brightness;
				px[i + k] = (BYTE)std::clamp(v, 0.0, 255.0);
			}
		}
	}

	void ApplyImageColorFilter(std::vector<BYTE>& px, int mode)
	{
		if (mode == 1) {
			for (size_t i = 0; i + 3 < px.size(); i += 4) {
				const BYTE g = (BYTE)std::lround(0.299 * px[i + 2] + 0.587 * px[i + 1] + 0.114 * px[i + 0]);
				px[i] = px[i + 1] = px[i + 2] = g;
			}
		}
		else if (mode == 2) {
			for (size_t i = 0; i + 3 < px.size(); i += 4) {
				px[i] = (BYTE)(255 - px[i]);
				px[i + 1] = (BYTE)(255 - px[i + 1]);
				px[i + 2] = (BYTE)(255 - px[i + 2]);
			}
		}
	}

	bool BoxBlurImage(std::vector<BYTE>& px, int w, int h, int r)
	{
		if (r <= 0 || w <= 0 || h <= 0) return true;
		if (px.size() < (size_t)w * (size_t)h * 4u) return false;
		std::vector<BYTE> tmp(px.size());
		const int maxDim = (std::max)(w, h);
		std::vector<unsigned> pref((size_t)(maxDim + 1) * 3u, 0);
		for (int y = 0; y < h; ++y) {
			for (int c = 0; c < 3; ++c) pref[c] = 0;
			for (int x = 0; x < w; ++x) {
				for (int c = 0; c < 3; ++c) {
					pref[(size_t)(x + 1) * 3u + c] = pref[(size_t)x * 3u + c]
						+ px[((size_t)y * (size_t)w + (size_t)x) * 4u + (size_t)c];
				}
			}
			for (int x = 0; x < w; ++x) {
				const int lo = (std::max)(0, x - r);
				const int hi = (std::min)(w - 1, x + r);
				const unsigned n = (unsigned)(hi - lo + 1);
				const size_t dst = ((size_t)y * (size_t)w + (size_t)x) * 4u;
				for (int c = 0; c < 3; ++c) {
					tmp[dst + (size_t)c] = (BYTE)((pref[(size_t)(hi + 1) * 3u + c]
						- pref[(size_t)lo * 3u + c]) / n);
				}
				tmp[dst + 3] = px[dst + 3];
			}
		}
		for (int x = 0; x < w; ++x) {
			for (int c = 0; c < 3; ++c) pref[c] = 0;
			for (int y = 0; y < h; ++y) {
				for (int c = 0; c < 3; ++c) {
					pref[(size_t)(y + 1) * 3u + c] = pref[(size_t)y * 3u + c]
						+ tmp[((size_t)y * (size_t)w + (size_t)x) * 4u + (size_t)c];
				}
			}
			for (int y = 0; y < h; ++y) {
				const int lo = (std::max)(0, y - r);
				const int hi = (std::min)(h - 1, y + r);
				const unsigned n = (unsigned)(hi - lo + 1);
				const size_t dst = ((size_t)y * (size_t)w + (size_t)x) * 4u;
				for (int c = 0; c < 3; ++c) {
					px[dst + (size_t)c] = (BYTE)((pref[(size_t)(hi + 1) * 3u + c]
						- pref[(size_t)lo * 3u + c]) / n);
				}
				px[dst + 3] = tmp[dst + 3];
			}
		}
		return true;
	}

	// Rounded corners (transparent outside) and an optional inside border.
	bool ApplyRoundedBorder(std::vector<BYTE>& px, int w, int h, float radius, int borderWidth, UINT32 borderRgba)
	{
		if ((radius <= 0.f && borderWidth <= 0) || w <= 0 || h <= 0) return true;
		if (px.size() < (size_t)w * (size_t)h * 4u) return false;
		const float maxR = (float)(std::min)(w, h) * 0.5f;
		const float r = std::clamp(radius, 0.f, maxR);
		const int bw = std::clamp(borderWidth, 0, (int)maxR);
		const BYTE br = (BYTE)((borderRgba >> 24) & 0xFF);
		const BYTE bg = (BYTE)((borderRgba >> 16) & 0xFF);
		const BYTE bb = (BYTE)((borderRgba >> 8) & 0xFF);
		const BYTE ba = (BYTE)(borderRgba & 0xFF);
		const float cx = (float)w * 0.5f;
		const float cy = (float)h * 0.5f;
		for (int y = 0; y < h; ++y) {
			for (int x = 0; x < w; ++x) {
				const float qx = std::fabs((float)x + 0.5f - cx) - (cx - r);
				const float qy = std::fabs((float)y + 0.5f - cy) - (cy - r);
				const float ox = (std::max)(qx, 0.f);
				const float oy = (std::max)(qy, 0.f);
				const float d = std::sqrt(ox * ox + oy * oy) + (std::min)((std::max)(qx, qy), 0.f) - r;
				const float cov = std::clamp(0.5f - d, 0.f, 1.f);
				const size_t i = ((size_t)y * (size_t)w + (size_t)x) * 4u;
				if (r > 0.f) {
					px[i + 3] = (BYTE)std::lround((double)px[i + 3] * (double)cov);
				}
				if (bw > 0 && d > -(float)bw && cov > 0.f) {
					px[i + 0] = bb;
					px[i + 1] = bg;
					px[i + 2] = br;
					px[i + 3] = (BYTE)std::lround((double)ba * (double)cov);
				}
			}
		}
		return true;
	}

	// —— 剪贴板：所有格式的读取与写入 ——
	struct ClipboardSnapshot
	{
		bool hasText{ false }, hasHtml{ false }, hasRtf{ false }, hasFiles{ false }, hasImage{ false };
		std::wstring text, html, rtf;
		std::vector<std::wstring> files;
		std::vector<BYTE> png;
		int imageW{ 0 }, imageH{ 0 };
		std::vector<std::wstring> formats;
	};

	struct ClipboardWriteSpec
	{
		bool hasText{ false }, hasHtml{ false }, hasRtf{ false }, hasFiles{ false }, hasImage{ false };
		std::wstring text, html, rtf;
		std::vector<std::wstring> files;
		bool cut{ false };
		int imageW{ 0 }, imageH{ 0 };
		std::vector<BYTE> pixels;
	};

	bool BytesToWideText(const BYTE* data, size_t n, std::wstring& out)
	{
		out.clear();
		if (!data || n == 0) return false;
		if (n >= 2 && data[0] == 0xFF && data[1] == 0xFE) {
			size_t chars = (n - 2) / 2;
			out.assign(reinterpret_cast<const wchar_t*>(data + 2), chars);
			while (!out.empty() && out.back() == L'\0') out.pop_back();
			return true;
		}
		const char* s = reinterpret_cast<const char*>(data);
		if (n >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) {
			s += 3;
			n -= 3;
		}
		UINT cp = CP_UTF8;
		int wlen = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, s, (int)n, nullptr, 0);
		if (wlen <= 0) {
			cp = CP_ACP;
			wlen = MultiByteToWideChar(cp, 0, s, (int)n, nullptr, 0);
		}
		if (wlen <= 0) return false;
		out.resize((size_t)wlen);
		MultiByteToWideChar(cp, 0, s, (int)n, out.data(), wlen);
		while (!out.empty() && out.back() == L'\0') out.pop_back();
		return true;
	}

	bool HGlobalBytes(HANDLE h, std::vector<BYTE>& out)
	{
		if (!h) return false;
		const SIZE_T n = GlobalSize(h);
		if (n == 0) return false;
		const BYTE* p = static_cast<const BYTE*>(GlobalLock(h));
		if (!p) return false;
		out.assign(p, p + n);
		GlobalUnlock(h);
		return true;
	}

	std::wstring HGlobalText(HANDLE h)
	{
		std::wstring out;
		if (!h) return out;
		const SIZE_T bytes = GlobalSize(h);
		const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h));
		if (!p) return out;
		const size_t maxChars = bytes / sizeof(wchar_t);
		const size_t len = wcsnlen(p, maxChars);
		out.assign(p, len);
		GlobalUnlock(h);
		return out;
	}

	void PngSize(const std::vector<BYTE>& png, int& w, int& h)
	{
		w = h = 0;
		if (png.size() < 24) return;
		if (!(png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G')) return;
		auto be32 = [](const BYTE* p) -> unsigned int {
			return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16)
				| ((unsigned int)p[2] << 8) | (unsigned int)p[3];
		};
		w = (int)be32(png.data() + 16);
		h = (int)be32(png.data() + 20);
	}

	// CF_DIB / CF_DIBV5 → top-down BGRA。支持未压缩 24/32 位与 32 位 BI_BITFIELDS。
	bool DibToBgra(const BYTE* data, size_t n, int& outW, int& outH, std::vector<BYTE>& out)
	{
		if (!data || n < sizeof(BITMAPINFOHEADER)) return false;
		BITMAPINFOHEADER bi{};
		memcpy(&bi, data, sizeof(bi));
		if (bi.biSize < sizeof(BITMAPINFOHEADER) || (size_t)bi.biSize > n) return false;
		if (bi.biWidth <= 0 || bi.biHeight == 0 || bi.biPlanes != 1) return false;
		const int w = bi.biWidth;
		const int h = std::abs((int)bi.biHeight);
		if (w <= 0 || h <= 0 || (long long)w * (long long)h > 200000000ll) return false;
		const bool topDown = bi.biHeight < 0;
		const int bpp = (int)bi.biBitCount;
		size_t bitsOffset = bi.biSize;
		DWORD rmask = 0, gmask = 0, bmask = 0, amask = 0;
		if (bi.biCompression == BI_BITFIELDS) {
			if (bpp != 32) return false;
			if (bi.biSize >= sizeof(BITMAPV4HEADER)) {
				BITMAPV4HEADER v4{};
				memcpy(&v4, data, sizeof(v4));
				rmask = v4.bV4RedMask;
				gmask = v4.bV4GreenMask;
				bmask = v4.bV4BlueMask;
				amask = v4.bV4AlphaMask;
			}
			else {
				if (n < bitsOffset + 12) return false;
				memcpy(&rmask, data + bitsOffset, 4);
				memcpy(&gmask, data + bitsOffset + 4, 4);
				memcpy(&bmask, data + bitsOffset + 8, 4);
				bitsOffset += 12;
			}
		}
		else if (bi.biCompression != BI_RGB) {
			return false;
		}
		if (bpp != 24 && bpp != 32) return false;
		if (bi.biCompression == BI_RGB && bpp != 24 && bpp != 32) return false;
		const size_t stride = (((size_t)w * (size_t)bpp + 31) / 32) * 4;
		if (bitsOffset + stride * (size_t)h > n) return false;
		out.assign((size_t)w * 4u * (size_t)h, 0xFF);
		auto bitField = [](DWORD v, DWORD mask, BYTE def) -> BYTE {
			if (!mask) return def;
			int shift = 0;
			while (shift < 32 && !(mask & (1u << shift))) ++shift;
			if (shift >= 32) return def;
			const DWORD m = mask >> shift;
			if (!m) return def;
			const DWORD x = (v & mask) >> shift;
			return (BYTE)((x * 255u + m / 2) / m);
		};
		bool anyAlpha = false;
		for (int y = 0; y < h; ++y) {
			const BYTE* src = data + bitsOffset + (size_t)(topDown ? y : h - 1 - y) * stride;
			BYTE* dst = out.data() + (size_t)y * (size_t)w * 4;
			for (int x = 0; x < w; ++x) {
				BYTE b = 0, g = 0, r = 0, a = 255;
				if (bi.biCompression == BI_RGB) {
					if (bpp == 32) {
						b = src[x * 4 + 0]; g = src[x * 4 + 1]; r = src[x * 4 + 2]; a = src[x * 4 + 3];
					}
					else {
						b = src[x * 3 + 0]; g = src[x * 3 + 1]; r = src[x * 3 + 2]; a = 255;
					}
				}
				else {
					DWORD v = 0;
					memcpy(&v, src + (size_t)x * 4, 4);
					b = bitField(v, bmask, 0);
					g = bitField(v, gmask, 0);
					r = bitField(v, rmask, 0);
					a = bitField(v, amask, 255);
				}
				dst[x * 4 + 0] = b; dst[x * 4 + 1] = g; dst[x * 4 + 2] = r; dst[x * 4 + 3] = a;
				if (a != 0) anyAlpha = true;
			}
		}
		// 很多程序把 32 位 DIB 的 alpha 字节留成 0，实际是不透明图
		if (!anyAlpha) {
			for (size_t i = 3; i < out.size(); i += 4) out[i] = 0xFF;
		}
		outW = w;
		outH = h;
		return true;
	}

	bool HBitmapToBgra(HBITMAP hbm, int& outW, int& outH, std::vector<BYTE>& out)
	{
		if (!hbm) return false;
		BITMAP bm{};
		if (!GetObjectW(hbm, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0) return false;
		const int w = (int)bm.bmWidth, h = (int)bm.bmHeight;
		if ((long long)w * (long long)h > 200000000ll) return false;
		BITMAPINFO bmi{};
		bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		bmi.bmiHeader.biWidth = w;
		bmi.bmiHeader.biHeight = h;
		bmi.bmiHeader.biPlanes = 1;
		bmi.bmiHeader.biBitCount = 32;
		bmi.bmiHeader.biCompression = BI_RGB;
		std::vector<BYTE> tmp((size_t)w * 4u * (size_t)h);
		HDC hdc = GetDC(nullptr);
		if (!hdc) return false;
		const int got = GetDIBits(hdc, hbm, 0, (UINT)h, tmp.data(), &bmi, DIB_RGB_COLORS);
		ReleaseDC(nullptr, hdc);
		if (got <= 0) return false;
		out.assign((size_t)w * 4u * (size_t)h, 0xFF);
		for (int y = 0; y < h; ++y) {
			const BYTE* src = tmp.data() + (size_t)(h - 1 - y) * (size_t)w * 4;
			BYTE* dst = out.data() + (size_t)y * (size_t)w * 4;
			memcpy(dst, src, (size_t)w * 4u);
			for (int x = 0; x < w; ++x) dst[x * 4 + 3] = 0xFF;
		}
		outW = w;
		outH = h;
		return true;
	}

	bool ReadClipboardSnapshot(ClipboardSnapshot& out)
	{
		if (!Util::openClipboardWithRetry(nullptr)) return false;
		for (UINT fmt = EnumClipboardFormats(0); fmt != 0; fmt = EnumClipboardFormats(fmt)) {
			wchar_t name[256]{};
			std::wstring label;
			if (GetClipboardFormatNameW(fmt, name, 256) > 0) {
				label = name;
			}
			else {
				switch (fmt) {
				case CF_UNICODETEXT: label = L"CF_UNICODETEXT"; break;
				case CF_TEXT: label = L"CF_TEXT"; break;
				case CF_OEMTEXT: label = L"CF_OEMTEXT"; break;
				case CF_BITMAP: label = L"CF_BITMAP"; break;
				case CF_DIB: label = L"CF_DIB"; break;
				case CF_DIBV5: label = L"CF_DIBV5"; break;
				case CF_HDROP: label = L"CF_HDROP"; break;
				default: label = L"#" + std::to_wstring(fmt); break;
				}
			}
			out.formats.push_back(label);
		}

		HANDLE h = GetClipboardData(CF_UNICODETEXT);
		if (h) {
			out.text = HGlobalText(h);
			out.hasText = true;
		}
		else if (IsClipboardFormatAvailable(CF_TEXT)) {
			std::vector<BYTE> bytes;
			if (HGlobalBytes(GetClipboardData(CF_TEXT), bytes)) {
				std::wstring w;
				if (BytesToWideText(bytes.data(), bytes.size(), w)) {
					out.text = std::move(w);
					out.hasText = true;
				}
			}
		}

		static const UINT cfHtml = RegisterClipboardFormatW(L"HTML Format");
		h = cfHtml ? GetClipboardData(cfHtml) : nullptr;
		if (h) {
			std::vector<BYTE> bytes;
			if (HGlobalBytes(h, bytes) && !bytes.empty()) {
				const std::string raw(reinterpret_cast<const char*>(bytes.data()), bytes.size());
				size_t fragStart = 0, fragEnd = raw.size();
				auto parseOffset = [&raw](const char* key, size_t& val) -> bool {
					const size_t pos = raw.find(key);
					if (pos == std::string::npos) return false;
					size_t i = pos + strlen(key);
					while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t')) ++i;
					size_t v = 0;
					bool any = false;
					while (i < raw.size() && raw[i] >= '0' && raw[i] <= '9') {
						if (v > 0x7FFFFFFu / 10u) return false;
						v = v * 10u + (size_t)(raw[i] - '0');
						++i;
						any = true;
					}
					if (!any) return false;
					val = v;
					return true;
				};
				size_t s = 0, e = 0;
				if (parseOffset("StartFragment:", s) && parseOffset("EndFragment:", e)
					&& s <= e && e <= raw.size()) {
					fragStart = s;
					fragEnd = e;
				}
				while (fragEnd > fragStart && raw[fragEnd - 1] == '\0') --fragEnd;
				std::wstring w;
				if (BytesToWideText(reinterpret_cast<const BYTE*>(raw.data()) + fragStart,
					fragEnd - fragStart, w)) {
					out.html = std::move(w);
					out.hasHtml = true;
				}
			}
		}

		static const UINT cfRtf = RegisterClipboardFormatW(L"Rich Text Format");
		h = cfRtf ? GetClipboardData(cfRtf) : nullptr;
		if (h) {
			std::vector<BYTE> bytes;
			if (HGlobalBytes(h, bytes) && !bytes.empty()) {
				std::wstring w;
				if (BytesToWideText(bytes.data(), bytes.size(), w)) {
					out.rtf = std::move(w);
					out.hasRtf = true;
				}
			}
		}

		if (HANDLE hf = GetClipboardData(CF_HDROP)) {
			HDROP drop = static_cast<HDROP>(hf);
			const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
			for (UINT i = 0; i < count; ++i) {
				const UINT len = DragQueryFileW(drop, i, nullptr, 0);
				if (len == 0) continue;
				std::wstring path(len, L'\0');
				if (DragQueryFileW(drop, i, path.data(), len + 1) == 0) continue;
				out.files.push_back(std::move(path));
			}
			if (!out.files.empty()) out.hasFiles = true;
		}

		// 图片优先级与 SnowAir 剪贴板监听一致：PNG → DIBV5/DIB → CF_BITMAP
		static const UINT cfPng = RegisterClipboardFormatW(L"PNG");
		h = cfPng ? GetClipboardData(cfPng) : nullptr;
		if (h) {
			std::vector<BYTE> png;
			if (HGlobalBytes(h, png) && png.size() >= 8) {
				out.png = std::move(png);
				PngSize(out.png, out.imageW, out.imageH);
				out.hasImage = true;
			}
		}
		if (!out.hasImage) {
			HANDLE hb = GetClipboardData(CF_DIBV5);
			if (!hb) hb = GetClipboardData(CF_DIB);
			if (hb) {
				std::vector<BYTE> dib;
				int w = 0, hh = 0;
				std::vector<BYTE> pixels;
				if (HGlobalBytes(hb, dib) && DibToBgra(dib.data(), dib.size(), w, hh, pixels)) {
					std::vector<BYTE> png;
					if (EncodePngMemory(w, hh, pixels.data(), png)) {
						out.png = std::move(png);
						out.imageW = w;
						out.imageH = hh;
						out.hasImage = true;
					}
				}
			}
		}
		if (!out.hasImage) {
			if (HBITMAP hbm = (HBITMAP)GetClipboardData(CF_BITMAP)) {
				int w = 0, hh = 0;
				std::vector<BYTE> pixels;
				if (HBitmapToBgra(hbm, w, hh, pixels)) {
					std::vector<BYTE> png;
					if (EncodePngMemory(w, hh, pixels.data(), png)) {
						out.png = std::move(png);
						out.imageW = w;
						out.imageH = hh;
						out.hasImage = true;
					}
				}
			}
		}
		CloseClipboard();
		return true;
	}

	std::string BuildCfHtml(const std::wstring& html)
	{
		std::string frag = Utf8(html);
		if (frag.size() >= 8 && (frag.compare(0, 8, "Version:") == 0 || frag.compare(0, 8, "version:") == 0))
			return frag;
		const std::string prefix = "<html><body>\r\n<!--StartFragment-->";
		const std::string suffix = "<!--EndFragment-->\r\n</body></html>";
		auto makeHeader = [](size_t startHtml, size_t endHtml, size_t startFrag, size_t endFrag) {
			char buf[256]{};
			snprintf(buf, sizeof(buf),
				"Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\nStartFragment:%010zu\r\nEndFragment:%010zu\r\n",
				startHtml, endHtml, startFrag, endFrag);
			return std::string(buf);
		};
		const size_t headerLen = makeHeader(0, 0, 0, 0).size();
		const size_t startHtml = headerLen;
		const size_t startFrag = startHtml + prefix.size();
		const size_t endFrag = startFrag + frag.size();
		const size_t endHtml = endFrag + suffix.size();
		std::string out = makeHeader(startHtml, endHtml, startFrag, endFrag);
		out += prefix;
		out += frag;
		out += suffix;
		return out;
	}

	HGLOBAL MakeGlobal(const void* data, size_t n)
	{
		if (!data || n == 0) return nullptr;
		HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, n);
		if (!h) return nullptr;
		void* p = GlobalLock(h);
		if (!p) {
			GlobalFree(h);
			return nullptr;
		}
		memcpy(p, data, n);
		GlobalUnlock(h);
		return h;
	}

	bool SetClipFormat(UINT fmt, const void* data, size_t n)
	{
		HGLOBAL h = MakeGlobal(data, n);
		if (!h) return false;
		if (!SetClipboardData(fmt, h)) {
			GlobalFree(h);
			return false;
		}
		return true;
	}

	// 调用时剪贴板已经打开（且通常已翻篇 / EmptyClipboard）
	bool WriteFileListToClipboard(const std::vector<std::wstring>& files, bool cut)
	{
		if (files.empty()) return false;
		size_t chars = 0;
		for (const auto& path : files) chars += path.length() + 1;
		const size_t total = sizeof(DROPFILES) + (chars + 1) * sizeof(wchar_t);
		HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, total);
		if (!h) return false;
		auto* drop = static_cast<DROPFILES*>(GlobalLock(h));
		if (!drop) {
			GlobalFree(h);
			return false;
		}
		drop->pFiles = sizeof(DROPFILES);
		drop->fWide = TRUE;
		wchar_t* dest = reinterpret_cast<wchar_t*>(drop + 1);
		for (const auto& path : files) {
			wcscpy_s(dest, path.length() + 1, path.c_str());
			dest += path.length() + 1;
		}
		*dest = L'\0';
		GlobalUnlock(h);
		if (!SetClipboardData(CF_HDROP, h)) {
			GlobalFree(h);
			return false;
		}
		if (cut) {
			const UINT effectFormat = RegisterClipboardFormatW(L"Preferred DropEffect");
			if (effectFormat != 0) {
				HGLOBAL he = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
				if (he) {
					if (auto* pe = static_cast<DWORD*>(GlobalLock(he))) {
						*pe = DROPEFFECT_MOVE;
						GlobalUnlock(he);
						if (!SetClipboardData(effectFormat, he)) GlobalFree(he);
					}
					else {
						GlobalFree(he);
					}
				}
			}
		}
		return true;
	}

	bool WriteClipboardSpec(const ClipboardWriteSpec& spec, std::wstring& error)
	{
		if (spec.hasImage) {
			// 图片统一走 Util::saveToClipboard（PNG + 24bpp CF_DIB，不透明图另含 CF_DIBV5）。它会清空并打开剪贴板。
			if (!Util::saveToClipboard(spec.imageW, spec.imageH, const_cast<BYTE*>(spec.pixels.data()), false, false)) {
				error = L"Could not write the image to the clipboard.";
				return false;
			}
		}
		if (!Util::openClipboardWithRetry(nullptr)) {
			error = L"Could not open the clipboard.";
			return false;
		}
		if (!spec.hasImage) EmptyClipboard();
		bool ok = true;
		if (spec.hasText) {
			const size_t bytes = (spec.text.size() + 1) * sizeof(wchar_t);
			ok = SetClipFormat(CF_UNICODETEXT, spec.text.c_str(), bytes) && ok;
		}
		if (ok && spec.hasHtml) {
			const std::string cf = BuildCfHtml(spec.html);
			ok = !cf.empty() && SetClipFormat(RegisterClipboardFormatW(L"HTML Format"), cf.data(), cf.size()) && ok;
		}
		if (ok && spec.hasRtf) {
			const int n = WideCharToMultiByte(CP_ACP, 0, spec.rtf.c_str(), (int)spec.rtf.size(), nullptr, 0, nullptr, nullptr);
			if (n <= 0) {
				ok = false;
			}
			else {
				std::string ansi((size_t)n, '\0');
				WideCharToMultiByte(CP_ACP, 0, spec.rtf.c_str(), (int)spec.rtf.size(), ansi.data(), n, nullptr, nullptr);
				ok = SetClipFormat(RegisterClipboardFormatW(L"Rich Text Format"), ansi.data(), ansi.size()) && ok;
			}
		}
		if (ok && spec.hasFiles) ok = WriteFileListToClipboard(spec.files, spec.cut) && ok;
		CloseClipboard();
		if (!ok) {
			error = L"Writing clipboard formats failed.";
			return false;
		}
		return true;
	}

	bool LoadImageBytes(const std::vector<BYTE>& bytes, int& w, int& h, std::vector<BYTE>& pixels)
	{
		if (bytes.empty()) return false;
		const wchar_t* ext = L".img";
		if (bytes.size() >= 8 && bytes[0] == 0x89 && bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G') ext = L".png";
		else if (bytes.size() >= 3 && bytes[0] == 0xFF && bytes[1] == 0xD8 && bytes[2] == 0xFF) ext = L".jpg";
		else if (bytes.size() >= 4 && bytes[0] == 'G' && bytes[1] == 'I' && bytes[2] == 'F') ext = L".gif";
		else if (bytes.size() >= 2 && bytes[0] == 'B' && bytes[1] == 'M') ext = L".bmp";
		wchar_t dir[MAX_PATH]{};
		if (!GetTempPathW(MAX_PATH, dir)) return false;
		wchar_t name[96]{};
		swprintf_s(name, L"snowair-mcp-img-%lu-%u%s",
			(unsigned long)GetCurrentProcessId(), g_tmpSeq.fetch_add(1), ext);
		const std::wstring path = std::wstring(dir) + name;
		{
			std::ofstream f(std::filesystem::path(path), std::ios::binary);
			if (!f) return false;
			f.write(reinterpret_cast<const char*>(bytes.data()), (std::streamsize)bytes.size());
			if (!f) {
				DeleteFileW(path.c_str());
				return false;
			}
		}
		auto loaded = Util::loadImagePixels(path);
		DeleteFileW(path.c_str());
		w = std::get<0>(loaded);
		h = std::get<1>(loaded);
		pixels = std::move(std::get<2>(loaded));
		return w > 0 && h > 0 && pixels.size() == (size_t)w * 4u * (size_t)h;
	}

	// —— 各个工具 ——
	bool ToolStatus(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, {})) return false;
		const bool running = FindWindowW(L"SnowAirInstance", L"SnowAir") != nullptr
			|| FindWindowW(L"SnowAirInstance", L"SnowAir.Lite") != nullptr;
		std::string text = "{\"running\":";
		text += running ? "true" : "false";
		text += ",\"version\":" + Quote(Utf8(VersionString()));
		text += ",\"mcpEnabled\":";
		text += McpEnabled() ? "true" : "false";
		text += "}";
		SendToolResult(id, text, false);
		return true;
	}

	struct CaptureSessionState
	{
		RECT rect{};
		bool valid{ false };
	};

	CaptureSessionState& CaptureSession()
	{
		static CaptureSessionState state;
		return state;
	}

	std::wstring RectString(const RECT& r)
	{
		return std::to_wstring(r.left) + L"," + std::to_wstring(r.top) + L","
			+ std::to_wstring(r.right - r.left) + L"," + std::to_wstring(r.bottom - r.top);
	}

	HWND FindWindowByTitle(const std::wstring& needle)
	{
		struct Search
		{
			std::wstring needle;
			HWND found{ nullptr };
		} search;
		search.needle = needle;
		for (auto& c : search.needle) c = (wchar_t)towlower(c);
		EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
			auto* s = reinterpret_cast<Search*>(lp);
			if (!IsWindowVisible(hwnd)) return TRUE;
			wchar_t title[512]{};
			if (GetWindowTextW(hwnd, title, 512) <= 0) return TRUE;
			std::wstring lower = title;
			for (auto& c : lower) c = (wchar_t)towlower(c);
			if (lower.find(s->needle) != std::wstring::npos) {
				s->found = hwnd;
				return FALSE;
			}
			return TRUE;
		}, reinterpret_cast<LPARAM>(&search));
		return search.found;
	}

	bool ToolCapture(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"rect", L"window", L"delayMs", L"repeatLast", L"out", L"clip" })) return false;
		std::wstring rectStr, window;
		bool hasRect = false, hasWindow = false, hasDelay = false, repeatLast = false;
		std::wstring outPath;
		bool hasOut = false;
		bool clip = false;
		long long delayMs = 0;
		if (!OptString(args, L"rect", hasRect, rectStr)) return false;
		if (!OptString(args, L"window", hasWindow, window)) return false;
		if (!OptInt(args, L"delayMs", hasDelay, delayMs)) return false;
		if (!OptBool(args, L"repeatLast", false, repeatLast)) return false;
		if (!OptString(args, L"out", hasOut, outPath)) return false;
		if (!OptBool(args, L"clip", false, clip)) return false;
		if (hasDelay && (delayMs < 0 || delayMs > 30000)) {
			SendToolResult(id, "Invalid delayMs: expected 0-30000.", true);
			return true;
		}
		if ((hasRect ? 1 : 0) + (hasWindow ? 1 : 0) + (repeatLast ? 1 : 0) > 1) {
			SendToolResult(id, "Use only one source: rect, window, or repeatLast.", true);
			return true;
		}
		if (hasDelay && delayMs > 0)
			std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
		if (repeatLast) {
			if (!CaptureSession().valid) {
				SendToolResult(id, "repeatLast has no previous rect/window capture in this MCP session.", true);
				return true;
			}
		}
		if (hasWindow && window.empty()) {
			SendToolResult(id, "window must be \"foreground\" or a substring of a visible window title.", true);
			return true;
		}

		RECT r = VirtualDesktop();
		std::wstring source = L"desktop";
		if (hasRect) {
			source = L"rect";
			if (!ParseRect(rectStr, r)) {
				SendToolResult(id, "Invalid rect: expected x,y,width,height with positive width and height.", true);
				return true;
			}
		}
		else if (repeatLast) {
			source = L"repeatLast";
			r = CaptureSession().rect;
		}
		else if (hasWindow) {
			std::wstring w = window;
			for (auto& c : w) c = (wchar_t)towlower(c);
			HWND hwnd = nullptr;
			if (w == L"foreground" || w == L"focused" || w == L"active") hwnd = GetForegroundWindow();
			else hwnd = FindWindowByTitle(window);
			if (!hwnd || !IsWindow(hwnd)) {
				SendToolResult(id, "No matching visible window was found.", true);
				return true;
			}
			RECT wr{};
			if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &wr, sizeof(wr)))
				&& !GetWindowRect(hwnd, &wr)) {
				SendToolResult(id, "Could not determine the window bounds.", true);
				return true;
			}
			if (wr.right - wr.left <= 0 || wr.bottom - wr.top <= 0) {
				SendToolResult(id, "The window has an empty capture area.", true);
				return true;
			}
			r = wr;
			source = L"window";
		}
		if (!ClipToDesktop(r)) {
			SendToolResult(id, "The capture area does not intersect the desktop.", true);
			return true;
		}
		int w = 0, h = 0;
		std::vector<BYTE> pixels;
		if (!CaptureRect(r, w, h, pixels)) {
			SendToolResult(id, "Screen capture failed or returned no pixels.", true);
			return true;
		}
		if (hasRect || hasWindow || repeatLast) {
			CaptureSession().rect = r;
			CaptureSession().valid = true;
		}
		if (clip && !Util::saveToClipboard(w, h, pixels.data(), false, false)) {
			SendToolResult(id, "Captured, but copying the image to the clipboard failed.", true);
			return true;
		}
		if (hasOut) {
			const std::filesystem::path p(outPath);
			std::wstring ext = p.extension().wstring();
			for (auto& ch : ext) ch = (wchar_t)towlower(ch);
			if (!p.is_absolute() || !IsSupportedOutExt(ext)) {
				SendToolResult(id, "Invalid out path: it must be an absolute .png, .jpg, .jpeg, .bmp, or .webp path.", true);
				return true;
			}
			std::error_code ec;
			if (std::filesystem::exists(p, ec)) {
				SendToolResult(id, "The out file already exists; existing files are not replaced.", true);
				return true;
			}
			if (p.has_parent_path()) {
				std::filesystem::create_directories(p.parent_path(), ec);
				if (ec) {
					SendToolResult(id, "Could not create the out directory.", true);
					return true;
				}
			}
			if (!Util::saveToFile(outPath, w, h, pixels.data(), 0)) {
				SendToolResult(id, "Saving the PNG failed.", true);
				return true;
			}
			std::string text = "{\"ok\":true,\"path\":" + Quote(Utf8(outPath))
				+ ",\"width\":" + std::to_string(w) + ",\"height\":" + std::to_string(h)
				+ ",\"rect\":" + Quote(Utf8(RectString(r)))
				+ ",\"source\":" + Quote(Utf8(source)) + "}";
			SendToolResult(id, text, false);
			return true;
		}
		std::vector<BYTE> png;
		if (!EncodePngMemory(w, h, pixels.data(), png)) {
			SendToolResult(id, "PNG encoding failed.", true);
			return true;
		}
		const std::string text = "{\"ok\":true,\"width\":" + std::to_string(w)
			+ ",\"height\":" + std::to_string(h)
			+ ",\"rect\":" + Quote(Utf8(RectString(r)))
			+ ",\"source\":" + Quote(Utf8(source)) + "}";
		SendToolResult(id, text, false, &png);
		return true;
	}

	// ——— 拼图（make_collage）：多张图片按横排 / 竖排 / 网格拼成一张图 ———
	struct CollageImage
	{
		int w{ 0 }, h{ 0 };
		std::vector<BYTE> pixels;
	};

	bool FitImageToCell(const CollageImage& img, int cw, int ch, int fitMode, std::vector<BYTE>& cell)
	{
		if (img.w <= 0 || img.h <= 0 || cw <= 0 || ch <= 0) return false;
		if (img.pixels.size() < (size_t)img.w * (size_t)img.h * 4u) return false;
		cell.assign((size_t)cw * (size_t)ch * 4u, 0);
		if (fitMode == 2) return ResizeImage(img.pixels, img.w, img.h, cw, ch, cell);
		if (fitMode == 1) {
			const double s = (std::min)((double)cw / (double)img.w, (double)ch / (double)img.h);
			const int dw = std::clamp((int)std::lround(img.w * s), 1, cw);
			const int dh = std::clamp((int)std::lround(img.h * s), 1, ch);
			std::vector<BYTE> scaled;
			if (!ResizeImage(img.pixels, img.w, img.h, dw, dh, scaled)) return false;
			const int ox = (cw - dw) / 2, oy = (ch - dh) / 2;
			for (int y = 0; y < dh; ++y)
				memcpy(cell.data() + ((size_t)(oy + y) * (size_t)cw + (size_t)ox) * 4u,
					scaled.data() + (size_t)y * (size_t)dw * 4u, (size_t)dw * 4u);
			return true;
		}
		// cover: scale until both dimensions cover the cell, then center-crop.
		const double s = (std::max)((double)cw / (double)img.w, (double)ch / (double)img.h);
		const int dw = (std::max)(cw, (int)std::lround(img.w * s) + 1);
		const int dh = (std::max)(ch, (int)std::lround(img.h * s) + 1);
		std::vector<BYTE> scaled;
		if (!ResizeImage(img.pixels, img.w, img.h, dw, dh, scaled)) return false;
		const int ox = (dw - cw) / 2, oy = (dh - ch) / 2;
		for (int y = 0; y < ch; ++y)
			memcpy(cell.data() + (size_t)y * (size_t)cw * 4u,
				scaled.data() + ((size_t)(oy + y) * (size_t)dw + (size_t)ox) * 4u, (size_t)cw * 4u);
		return true;
	}

	void CompositeOver(std::vector<BYTE>& dst, int dw, int dh, const std::vector<BYTE>& src, int sw, int sh, int x, int y)
	{
		for (int sy = 0; sy < sh; ++sy) {
			const int dy = y + sy;
			if (dy < 0 || dy >= dh) continue;
			for (int sx = 0; sx < sw; ++sx) {
				const int dx = x + sx;
				if (dx < 0 || dx >= dw) continue;
				const BYTE* s = src.data() + ((size_t)sy * (size_t)sw + (size_t)sx) * 4u;
				BYTE* d = dst.data() + ((size_t)dy * (size_t)dw + (size_t)dx) * 4u;
				const int sa = s[3];
				if (sa == 0) continue;
				if (sa == 255) {
					d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255;
					continue;
				}
				const double a = sa / 255.0;
				const double da = d[3] / 255.0;
				const double oa = a + da * (1.0 - a);
				for (int c = 0; c < 3; ++c) {
					const double v = oa <= 0.0 ? 0.0 : (s[c] * a + d[c] * da * (1.0 - a)) / oa;
					d[c] = (BYTE)std::clamp((int)std::lround(v), 0, 255);
				}
				d[3] = (BYTE)std::clamp((int)std::lround(oa * 255.0), 0, 255);
			}
		}
	}

	bool ToolCollage(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"images", L"layout", L"columns", L"width", L"height", L"gap", L"margin",
			L"background", L"fit", L"radius", L"borderWidth", L"borderColor", L"out", L"copy" })) return false;
		std::vector<std::wstring> paths;
		std::wstring layout, background, fit, borderColor, out;
		bool hasImages = false, hasLayout = false, hasCols = false, hasW = false, hasH = false;
		bool hasGap = false, hasMargin = false, hasBg = false, hasFit = false, hasRadius = false;
		bool hasBorderWidth = false, hasBorderColor = false, hasOut = false, copy = false;
		long long cols = 0, width = 0, height = 0, gap = 0, margin = 0, borderWidth = 0;
		double radius = 0;
		if (!OptStringArray(args, L"images", hasImages, paths)) return false;
		if (!OptString(args, L"layout", hasLayout, layout)) return false;
		if (!OptInt(args, L"columns", hasCols, cols)) return false;
		if (!OptInt(args, L"width", hasW, width)) return false;
		if (!OptInt(args, L"height", hasH, height)) return false;
		if (!OptInt(args, L"gap", hasGap, gap)) return false;
		if (!OptInt(args, L"margin", hasMargin, margin)) return false;
		if (!OptString(args, L"background", hasBg, background)) return false;
		if (!OptString(args, L"fit", hasFit, fit)) return false;
		if (!OptNumber(args, L"radius", hasRadius, radius)) return false;
		if (!OptInt(args, L"borderWidth", hasBorderWidth, borderWidth)) return false;
		if (!OptString(args, L"borderColor", hasBorderColor, borderColor)) return false;
		if (!OptString(args, L"out", hasOut, out)) return false;
		if (!OptBool(args, L"copy", false, copy)) return false;
		if (!hasImages || paths.size() < 1 || paths.size() > 64) {
			SendToolResult(id, "images is required: 1-64 absolute image paths.", true);
			return true;
		}
		if (hasCols && (cols < 1 || cols > 64)) {
			SendToolResult(id, "Invalid columns: expected 1-64.", true);
			return true;
		}
		if ((hasW && (width < 1 || width > 10000)) || (hasH && (height < 1 || height > 10000))) {
			SendToolResult(id, "Invalid width/height: expected 1-10000.", true);
			return true;
		}
		if ((hasGap && (gap < 0 || gap > 500)) || (hasMargin && (margin < 0 || margin > 500))) {
			SendToolResult(id, "Invalid gap/margin: expected 0-500.", true);
			return true;
		}
		if (hasRadius && (radius < 0 || radius > 2000)) {
			SendToolResult(id, "Invalid radius: expected 0-2000.", true);
			return true;
		}
		if (hasBorderWidth && (borderWidth < 0 || borderWidth > 200)) {
			SendToolResult(id, "Invalid borderWidth: expected 0-200.", true);
			return true;
		}
		if (hasBorderColor && !hasBorderWidth) {
			SendToolResult(id, "borderColor requires borderWidth.", true);
			return true;
		}
		UINT32 bgRgba = 0xFFFFFFFFu;
		if (hasBg && !ParseColorString(background, bgRgba)) {
			SendToolResult(id, "Invalid background color.", true);
			return true;
		}
		UINT32 borderRgba = 0x000000FFu;
		if (hasBorderColor && !ParseColorString(borderColor, borderRgba)) {
			SendToolResult(id, "Invalid borderColor.", true);
			return true;
		}
		int fitMode = 0;
		if (hasFit) {
			if (fit == L"cover") fitMode = 0;
			else if (fit == L"contain") fitMode = 1;
			else if (fit == L"stretch") fitMode = 2;
			else {
				SendToolResult(id, "Invalid fit: expected cover, contain, or stretch.", true);
				return true;
			}
		}
		std::wstring layoutName = L"grid";
		if (hasLayout) {
			if (layout == L"grid" || layout == L"mosaic") layoutName = L"grid";
			else if (layout == L"horizontal" || layout == L"row" || layout == L"rows") layoutName = L"horizontal";
			else if (layout == L"vertical" || layout == L"column" || layout == L"columns") layoutName = L"vertical";
			else {
				SendToolResult(id, "Invalid layout: expected grid, horizontal, or vertical.", true);
				return true;
			}
		}

		std::vector<CollageImage> images;
		images.reserve(paths.size());
		for (const auto& path : paths) {
			const std::filesystem::path p(path);
			std::error_code ec;
			if (!p.is_absolute() || !std::filesystem::exists(p, ec)) {
				SendToolResult(id, "Invalid image path: it must be an existing absolute path.", true);
				return true;
			}
			auto loaded = Util::loadImagePixels(path);
			CollageImage img;
			img.w = std::get<0>(loaded);
			img.h = std::get<1>(loaded);
			img.pixels = std::move(std::get<2>(loaded));
			if (img.w <= 0 || img.h <= 0 || img.pixels.size() < (size_t)img.w * (size_t)img.h * 4u) {
				SendToolResult(id, "Could not decode an image file: " + Utf8(path), true);
				return true;
			}
			images.push_back(std::move(img));
		}
		const int n = (int)images.size();
		const int g = (int)gap, m = (int)margin;
		int canvasW = 0, canvasH = 0;
		std::vector<RECT> cells;
		cells.reserve(n);
		if (layoutName == L"grid") {
			const int defaultCols = (int)std::ceil(std::sqrt((double)n));
			const int useCols = std::clamp(hasCols ? (int)cols : defaultCols, 1, n);
			const int rows = (n + useCols - 1) / useCols;
			double targetAspect = 0.0; // h/w
			for (const auto& img : images) targetAspect = (std::max)(targetAspect, (double)img.h / (double)img.w);
			bool useW = hasW, useH = hasH;
			if (!useW && !useH) { useW = true; width = 1200; }
			int cw = 0, ch = 0;
			if (useW) {
				const int bodyW = (int)width - 2 * m - (useCols - 1) * g;
				cw = bodyW / useCols;
			}
			if (useH) {
				const int bodyH = (int)height - 2 * m - (rows - 1) * g;
				ch = bodyH / rows;
			}
			if (!useW) {
				// only height given: derive cells from the row height
				const int bodyH = (int)height - 2 * m - (rows - 1) * g;
				ch = bodyH / rows;
				cw = (int)std::lround((double)ch / targetAspect);
			}
			if (!useH) {
				if (cw <= 0) cw = (int)std::lround((double)ch / targetAspect);
				ch = (int)std::lround((double)cw * targetAspect);
			}
			if (cw < 1 || ch < 1) {
				SendToolResult(id, "The grid produced empty cells; reduce gap/margin or columns.", true);
				return true;
			}
			canvasW = useW ? (int)width : 2 * m + useCols * cw + (useCols - 1) * g;
			canvasH = useH ? (int)height : 2 * m + rows * ch + (rows - 1) * g;
			for (int i = 0; i < n; ++i) {
				const int cx = m + (i % useCols) * (cw + g);
				const int cy = m + (i / useCols) * (ch + g);
				cells.push_back(RECT{ cx, cy, cx + cw, cy + ch });
			}
		}
		else if (layoutName == L"horizontal") {
			double sumAspect = 0.0;
			int maxH = 0;
			for (const auto& img : images) {
				sumAspect += (double)img.w / (double)img.h;
				maxH = (std::max)(maxH, img.h);
			}
			int bodyH = 0;
			if (hasH) bodyH = (int)height - 2 * m;
			else if (hasW) {
				const double avail = (double)width - 2.0 * m - (double)(n - 1) * g;
				bodyH = (int)std::floor(avail / sumAspect);
			}
			else bodyH = std::clamp(maxH, 200, 1080);
			if (bodyH < 1) {
				SendToolResult(id, "The horizontal strip produced an empty height; reduce margin/gap.", true);
				return true;
			}
			auto computeTotal = [&](int hh) {
				int total = 2 * m + (n - 1) * g;
				for (const auto& img : images) total += (std::max)(1, (int)std::lround((double)img.w / (double)img.h * hh));
				return total;
			};
			canvasW = hasW ? (int)width : computeTotal(bodyH);
			canvasH = hasH ? (int)height : bodyH + 2 * m;
			// Both axes fixed and the strip does not fit horizontally: shrink the common height.
			if (hasW && hasH && computeTotal(bodyH) > canvasW) {
				const double avail = (double)canvasW - 2.0 * m - (double)(n - 1) * g;
				bodyH = (int)std::floor(avail / sumAspect);
				if (bodyH < 1) {
					SendToolResult(id, "The horizontal strip does not fit the requested canvas.", true);
					return true;
				}
			}
			int x = m;
			const int totalW = computeTotal(bodyH);
			if (hasW && hasH && canvasW > totalW) x = m + (canvasW - totalW) / 2;
			for (const auto& img : images) {
				const int cw = (std::max)(1, (int)std::lround((double)img.w / (double)img.h * bodyH));
				cells.push_back(RECT{ x, m, x + cw, m + bodyH });
				x += cw + g;
			}
		}
		else {
			// vertical strip
			double sumInvAspect = 0.0;
			int maxW = 0;
			for (const auto& img : images) {
				sumInvAspect += (double)img.h / (double)img.w;
				maxW = (std::max)(maxW, img.w);
			}
			int bodyW = 0;
			if (hasW) bodyW = (int)width - 2 * m;
			else if (hasH) {
				const double avail = (double)height - 2.0 * m - (double)(n - 1) * g;
				bodyW = (int)std::floor(avail / sumInvAspect);
			}
			else bodyW = std::clamp(maxW, 300, 1200);
			if (bodyW < 1) {
				SendToolResult(id, "The vertical strip produced an empty width; reduce margin/gap.", true);
				return true;
			}
			auto computeTotal = [&](int ww) {
				int total = 2 * m + (n - 1) * g;
				for (const auto& img : images) total += (std::max)(1, (int)std::lround((double)img.h / (double)img.w * ww));
				return total;
			};
			canvasH = hasH ? (int)height : computeTotal(bodyW);
			canvasW = hasW ? (int)width : bodyW + 2 * m;
			if (hasW && hasH && computeTotal(bodyW) > canvasH) {
				const double avail = (double)canvasH - 2.0 * m - (double)(n - 1) * g;
				bodyW = (int)std::floor(avail / sumInvAspect);
				if (bodyW < 1) {
					SendToolResult(id, "The vertical strip does not fit the requested canvas.", true);
					return true;
				}
			}
			int y = m;
			const int totalH = computeTotal(bodyW);
			if (hasW && hasH && canvasH > totalH) y = m + (canvasH - totalH) / 2;
			for (const auto& img : images) {
				const int ch = (std::max)(1, (int)std::lround((double)img.h / (double)img.w * bodyW));
				cells.push_back(RECT{ m, y, m + bodyW, y + ch });
				y += ch + g;
			}
		}
		if (canvasW < 1 || canvasH < 1 || canvasW > 10000 || canvasH > 10000
			|| (long long)canvasW * (long long)canvasH > 64LL * 1024 * 1024) {
			SendToolResult(id, "The collage canvas is too large (max 10000 px per side and 64 megapixels).", true);
			return true;
		}
		std::vector<BYTE> canvasPx((size_t)canvasW * (size_t)canvasH * 4u);
		{
			const BYTE b = (BYTE)((bgRgba >> 8) & 0xFF);
			const BYTE g2 = (BYTE)((bgRgba >> 16) & 0xFF);
			const BYTE r = (BYTE)((bgRgba >> 24) & 0xFF);
			const BYTE a = (BYTE)(bgRgba & 0xFF);
			for (size_t i = 0; i + 3 < canvasPx.size(); i += 4) {
				canvasPx[i] = b; canvasPx[i + 1] = g2; canvasPx[i + 2] = r; canvasPx[i + 3] = a;
			}
		}
		for (int i = 0; i < n; ++i) {
			const RECT& r = cells[i];
			const int cw = (int)(r.right - r.left), ch = (int)(r.bottom - r.top);
			std::vector<BYTE> cell;
			if (!FitImageToCell(images[i], cw, ch, fitMode, cell)) {
				SendToolResult(id, "Could not fit an image into its collage cell.", true);
				return true;
			}
			if (hasRadius || hasBorderWidth) {
				if (!ApplyRoundedBorder(cell, cw, ch, hasRadius ? (float)radius : 0.f,
					hasBorderWidth ? (int)borderWidth : 0, borderRgba)) {
					SendToolResult(id, "Rounded corners/border failed.", true);
					return true;
				}
			}
			CompositeOver(canvasPx, canvasW, canvasH, cell, cw, ch, (int)r.left, (int)r.top);
		}
		std::string outJson;
		if (hasOut) {
			const std::filesystem::path p(out);
			std::wstring ext = p.extension().wstring();
			for (auto& ch : ext) ch = (wchar_t)towlower(ch);
			if (!p.is_absolute() || !IsSupportedOutExt(ext)) {
				SendToolResult(id, "Invalid out path: it must be an absolute .png, .jpg, .jpeg, .bmp, or .webp path.", true);
				return true;
			}
			std::error_code ec;
			if (std::filesystem::exists(p, ec)) {
				SendToolResult(id, "The out file already exists; existing files are not replaced.", true);
				return true;
			}
			if (p.has_parent_path()) {
				std::filesystem::create_directories(p.parent_path(), ec);
				if (ec) {
					SendToolResult(id, "Could not create the out directory.", true);
					return true;
				}
			}
			if (!Util::saveToFile(out, canvasW, canvasH, canvasPx.data(), 0)) {
				SendToolResult(id, "Saving the collage image failed.", true);
				return true;
			}
			outJson = ",\"out\":" + Quote(Utf8(out));
		}
		bool copied = false;
		if (copy) {
			if (!Util::saveToClipboard(canvasW, canvasH, canvasPx.data(), false, false)) {
				SendToolResult(id, "The collage was composed, but copying it to the clipboard failed.", true);
				return true;
			}
			copied = true;
		}
		const std::string summary = "{\"ok\":true,\"width\":" + std::to_string(canvasW)
			+ ",\"height\":" + std::to_string(canvasH)
			+ ",\"images\":" + std::to_string(n)
			+ ",\"layout\":" + Quote(Utf8(layoutName))
			+ ",\"copied\":" + (copied ? "true" : "false") + outJson + "}";
		if (!hasOut && !copy) {
			std::vector<BYTE> png;
			if (!EncodePngMemory(canvasW, canvasH, canvasPx.data(), png)) {
				SendToolResult(id, "PNG encoding failed.", true);
				return true;
			}
			SendToolResult(id, summary, false, &png);
		}
		else {
			SendToolResult(id, summary, false);
		}
		return true;
	}

	bool ToolScan(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"image", L"rect", L"full", L"qrOnly", L"thorough", L"copy" })) return false;
		std::wstring image, rectStr;
		bool hasImage = false, hasRect = false, full = false, qrOnly = false, thorough = true, copy = false;
		if (!OptString(args, L"image", hasImage, image)) return false;
		if (!OptString(args, L"rect", hasRect, rectStr)) return false;
		if (!OptBool(args, L"full", false, full)) return false;
		if (!OptBool(args, L"qrOnly", false, qrOnly)) return false;
		if (!OptBool(args, L"thorough", true, thorough)) return false;
		if (!OptBool(args, L"copy", false, copy)) return false;
		if ((hasImage && (hasRect || full)) || (hasRect && full)) {
			SendToolResult(id, "Use only one source: image, rect, or full.", true);
			return true;
		}
		int w = 0, h = 0;
		std::vector<BYTE> pixels;
		if (hasImage) {
			const std::filesystem::path p(image);
			std::error_code ec;
			if (!p.is_absolute() || !std::filesystem::exists(p, ec)) {
				SendToolResult(id, "Invalid image path: it must be an existing absolute path.", true);
				return true;
			}
			auto loaded = Util::loadImagePixels(image);
			w = std::get<0>(loaded);
			h = std::get<1>(loaded);
			pixels = std::move(std::get<2>(loaded));
			if (w <= 0 || h <= 0 || pixels.empty()) {
				SendToolResult(id, "Could not decode the image file.", true);
				return true;
			}
		}
		else {
			RECT r = VirtualDesktop();
			if (hasRect) {
				if (!ParseRect(rectStr, r)) {
					SendToolResult(id, "Invalid rect: expected x,y,width,height with positive width and height.", true);
					return true;
				}
				if (!ClipToDesktop(r)) {
					SendToolResult(id, "The rect does not intersect the desktop.", true);
					return true;
				}
			}
			if (!CaptureRect(r, w, h, pixels)) {
				SendToolResult(id, "Screen capture failed or returned no pixels.", true);
				return true;
			}
		}
		const auto hits = Util::readCodes(w, h, pixels.data(), thorough, qrOnly);
		std::string j = "{\"ok\":true,\"count\":" + std::to_string(hits.size()) + ",\"codes\":[";
		for (size_t i = 0; i < hits.size(); ++i) {
			if (i) j += ",";
			j += "{\"text\":" + Quote(Utf8(hits[i].text))
				+ ",\"rect\":" + Quote(Utf8(RectString(hits[i].rect))) + "}";
		}
		j += "]}";
		if (copy && !hits.empty()) McpServer::CopyTextToClipboard(hits[0].text);
		SendToolResult(id, j, false);
		return true;
	}

	bool ToolOcr(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"image", L"rect", L"full", L"copy" })) return false;
		std::wstring image, rectStr;
		bool hasImage = false, hasRect = false, full = false, copy = false;
		if (!OptString(args, L"image", hasImage, image)) return false;
		if (!OptString(args, L"rect", hasRect, rectStr)) return false;
		if (!OptBool(args, L"full", false, full)) return false;
		if (!OptBool(args, L"copy", false, copy)) return false;
		if ((hasImage && (hasRect || full)) || (hasRect && full)) {
			SendToolResult(id, "Use only one source: image, rect, or full.", true);
			return true;
		}

		int w = 0, h = 0;
		std::vector<BYTE> pixels;
		if (hasImage) {
			const std::filesystem::path p(image);
			std::error_code ec;
			if (!p.is_absolute() || !std::filesystem::exists(p, ec)) {
				SendToolResult(id, "Invalid image path: it must be an existing absolute path.", true);
				return true;
			}
			auto loaded = Util::loadImagePixels(image);
			w = std::get<0>(loaded);
			h = std::get<1>(loaded);
			pixels = std::move(std::get<2>(loaded));
			if (w <= 0 || h <= 0 || pixels.empty()) {
				SendToolResult(id, "Could not decode the image file.", true);
				return true;
			}
		}
		else {
			RECT r = VirtualDesktop();
			if (hasRect) {
				if (!ParseRect(rectStr, r)) {
					SendToolResult(id, "Invalid rect: expected x,y,width,height with positive width and height.", true);
					return true;
				}
				if (!ClipToDesktop(r)) {
					SendToolResult(id, "The rect does not intersect the desktop.", true);
					return true;
				}
			}
			if (!CaptureRect(r, w, h, pixels)) {
				SendToolResult(id, "Screen capture failed or returned no pixels.", true);
				return true;
			}
		}

		// OCR 引擎按设置选择，需要 Setting 里的引擎偏好和插件目录；只做轻量初始化，
		// 不跑主程序的迁移/清理、不挂剪贴板监听
		if (!Setting::get()) Setting::initMinimal();
		if (!Setting::get()) {
			SendToolResult(id, "Settings could not be loaded for OCR.", true);
			return true;
		}
		OcrResult res = OcrService::instance().recognize(w, h, pixels.data());
		// 识别引擎（PP-OCR 约百 MB）不在 stdio 子进程里常驻，调用完立即释放
		LwPpOcrEngine::release();
		if (!res.ok) {
			SendToolResult(id, Utf8(res.error.empty() ? L"Text recognition failed." : res.error), true);
			return true;
		}
		if (copy && !res.text.empty()) McpServer::CopyTextToClipboard(res.text);
		SendToolResult(id, res.text.empty() ? Utf8(L"(no text recognized)") : Utf8(res.text), false);
		return true;
	}

	bool ToolClipboard(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"action", L"format", L"text", L"html", L"rtf", L"image_base64",
			L"image_path", L"files", L"cut" })) return false;
		std::wstring action, format, text, html, rtf, imageBase64, imagePath;
		std::vector<std::wstring> files;
		bool hasAction = false, hasFormat = false, hasText = false, hasHtml = false, hasRtf = false;
		bool hasImageBase64 = false, hasImagePath = false, hasFiles = false, cut = false;
		if (!OptString(args, L"action", hasAction, action)) return false;
		if (!OptString(args, L"format", hasFormat, format)) return false;
		if (!OptString(args, L"text", hasText, text)) return false;
		if (!OptString(args, L"html", hasHtml, html)) return false;
		if (!OptString(args, L"rtf", hasRtf, rtf)) return false;
		if (!OptString(args, L"image_base64", hasImageBase64, imageBase64)) return false;
		if (!OptString(args, L"image_path", hasImagePath, imagePath)) return false;
		if (!OptStringArray(args, L"files", hasFiles, files)) return false;
		if (!OptBool(args, L"cut", false, cut)) return false;
		if (!hasAction || action.empty()) return false;

		const bool isGet = action == L"get";
		const bool isGetAll = action == L"get_all";
		const bool isSet = action == L"set";
		const bool isClear = action == L"clear";
		if (!isGet && !isGetAll && !isSet && !isClear) return false;
		const bool hasWriteArg = hasText || hasHtml || hasRtf || hasImageBase64 || hasImagePath || hasFiles;
		if (!isSet && (hasWriteArg || cut)) return false;
		if (!isGet && hasFormat) return false;

		if (isClear) {
			if (!Util::openClipboardWithRetry(nullptr)) {
				SendToolResult(id, "Could not open the clipboard.", true);
				return true;
			}
			EmptyClipboard();
			CloseClipboard();
			SendToolResult(id, "OK", false);
			return true;
		}
		if (isGetAll) {
			ClipboardSnapshot snap;
			if (!ReadClipboardSnapshot(snap)) {
				SendToolResult(id, "Could not read the clipboard.", true);
				return true;
			}
			std::string j = "{";
			j += "\"text\":" + (snap.hasText ? Quote(Utf8(snap.text)) : std::string("null"));
			j += ",\"html\":" + (snap.hasHtml ? Quote(Utf8(snap.html)) : std::string("null"));
			j += ",\"rtf\":" + (snap.hasRtf ? Quote(Utf8(snap.rtf)) : std::string("null"));
			j += ",\"files\":[";
			for (size_t i = 0; i < snap.files.size(); ++i) {
				if (i) j.push_back(',');
				j += Quote(Utf8(snap.files[i]));
			}
			j += "],\"images\":[";
			if (snap.hasImage) {
				j += "{\"mimeType\":\"image/png\",\"width\":" + std::to_string(snap.imageW)
					+ ",\"height\":" + std::to_string(snap.imageH)
					+ ",\"base64\":" + Quote(Base64String(snap.png)) + "}";
			}
			j += "],\"formats\":[";
			for (size_t i = 0; i < snap.formats.size(); ++i) {
				if (i) j.push_back(',');
				j += Quote(Utf8(snap.formats[i]));
			}
			j += "]}";
			SendToolResult(id, j, false);
			return true;
		}
		if (isGet) {
			const std::wstring f = (hasFormat && !format.empty()) ? format : L"text";
			ClipboardSnapshot snap;
			if (!ReadClipboardSnapshot(snap)) {
				SendToolResult(id, "Could not read the clipboard.", true);
				return true;
			}
			if (f == L"text") {
				SendToolResult(id, Utf8(snap.hasText ? snap.text : std::wstring()), false);
				return true;
			}
			if (f == L"html") {
				if (!snap.hasHtml) {
					SendToolResult(id, "The clipboard does not contain HTML.", true);
					return true;
				}
				SendToolResult(id, Utf8(snap.html), false);
				return true;
			}
			if (f == L"rtf") {
				if (!snap.hasRtf) {
					SendToolResult(id, "The clipboard does not contain RTF.", true);
					return true;
				}
				SendToolResult(id, Utf8(snap.rtf), false);
				return true;
			}
			if (f == L"files") {
				if (!snap.hasFiles) {
					SendToolResult(id, "The clipboard does not contain files.", true);
					return true;
				}
				std::string j = "[";
				for (size_t i = 0; i < snap.files.size(); ++i) {
					if (i) j.push_back(',');
					j += Quote(Utf8(snap.files[i]));
				}
				j += "]";
				SendToolResult(id, j, false);
				return true;
			}
			if (f == L"image") {
				if (!snap.hasImage) {
					SendToolResult(id, "The clipboard does not contain an image.", true);
					return true;
				}
				const std::string j = "{\"ok\":true,\"mimeType\":\"image/png\",\"width\":"
					+ std::to_string(snap.imageW) + ",\"height\":" + std::to_string(snap.imageH) + "}";
				SendToolResult(id, j, false, &snap.png);
				return true;
			}
			return false;
		}

		// set
		if (hasImagePath && hasImageBase64) {
			SendToolResult(id, "Use only one of image_path and image_base64.", true);
			return true;
		}
		if (cut && !hasFiles) {
			SendToolResult(id, "cut is only valid together with files.", true);
			return true;
		}
		if (!hasWriteArg) return false;
		ClipboardWriteSpec spec;
		if (hasText) {
			spec.hasText = true;
			spec.text = text;
		}
		if (hasHtml) {
			if (html.empty()) {
				SendToolResult(id, "html must not be empty.", true);
				return true;
			}
			spec.hasHtml = true;
			spec.html = html;
		}
		if (hasRtf) {
			if (rtf.empty()) {
				SendToolResult(id, "rtf must not be empty.", true);
				return true;
			}
			spec.hasRtf = true;
			spec.rtf = rtf;
		}
		if (hasFiles) {
			if (files.empty()) {
				SendToolResult(id, "files must contain at least one path.", true);
				return true;
			}
			for (const auto& path : files) {
				const std::filesystem::path p(path);
				std::error_code ec;
				if (path.empty() || !p.is_absolute() || !std::filesystem::exists(p, ec)) {
					SendToolResult(id, "Invalid files entry: every path must be an existing absolute path.", true);
					return true;
				}
				spec.files.push_back(path);
			}
			spec.hasFiles = true;
			spec.cut = cut;
		}
		if (hasImagePath) {
			const std::filesystem::path p(imagePath);
			std::error_code ec;
			if (imagePath.empty() || !p.is_absolute() || !std::filesystem::exists(p, ec)) {
				SendToolResult(id, "Invalid image_path: it must be an existing absolute path.", true);
				return true;
			}
			auto loaded = Util::loadImagePixels(imagePath);
			spec.imageW = std::get<0>(loaded);
			spec.imageH = std::get<1>(loaded);
			spec.pixels = std::move(std::get<2>(loaded));
			if (spec.imageW <= 0 || spec.imageH <= 0 || spec.pixels.empty()) {
				SendToolResult(id, "Could not decode the image file.", true);
				return true;
			}
			spec.hasImage = true;
		}
		if (hasImageBase64) {
			std::vector<BYTE> bytes;
			if (!DecodeBase64(Utf8(imageBase64), bytes)) {
				SendToolResult(id, "Invalid image_base64: expected base64-encoded image bytes.", true);
				return true;
			}
			if (!LoadImageBytes(bytes, spec.imageW, spec.imageH, spec.pixels)) {
				SendToolResult(id, "Could not decode the base64 image.", true);
				return true;
			}
			spec.hasImage = true;
		}
		std::wstring err;
		if (!WriteClipboardSpec(spec, err)) {
			SendToolResult(id, Utf8(err), true);
			return true;
		}
		SendToolResult(id, "OK", false);
		return true;
	}

	bool ToolTranslate(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"text", L"source", L"target", L"provider", L"tone" })) return false;
		std::wstring text, source, target, provider, tone;
		bool hasText = false, hasSource = false, hasTarget = false, hasProvider = false, hasTone = false;
		if (!OptString(args, L"text", hasText, text)) return false;
		if (!OptString(args, L"source", hasSource, source)) return false;
		if (!OptString(args, L"target", hasTarget, target)) return false;
		if (!OptString(args, L"provider", hasProvider, provider)) return false;
		if (!OptString(args, L"tone", hasTone, tone)) return false;
		if (!hasText) return false;
		if (hasProvider) {
			std::wstring lower = provider;
			for (auto& c : lower) c = (wchar_t)towlower(c);
			bool known = false;
			for (const wchar_t* p : { TranslateProvider::Offline, TranslateProvider::Microsoft,
				TranslateProvider::Google, TranslateProvider::Yandex, TranslateProvider::Youdao,
				TranslateProvider::Index }) {
				if (lower == p) { known = true; break; }
			}
			if (!known) {
				SendToolResult(id, "Invalid provider: expected offline, microsoft, google, yandex, youdao, or index.", true);
				return true;
			}
			provider = lower;
		}
		if (hasTone) {
			std::wstring lower = tone;
			for (auto& c : lower) c = (wchar_t)towlower(c);
			if (lower != L"standard" && lower != L"informal" && lower != L"formal") {
				SendToolResult(id, "Invalid tone: expected standard, informal, or formal.", true);
				return true;
			}
			tone = lower;
		}

		// 翻译服务通过 Setting 读取默认引擎、离线路径与语言包目录；只需要轻量初始化
		if (!Setting::get()) Setting::initMinimal();
		if (!Setting::get()) {
			SendToolResult(id, "Settings could not be loaded for translation.", true);
			return true;
		}
		TranslateRequest req;
		req.text = text;
		req.sourceLang = hasSource ? source : Setting::get()->getTranslateSourceLang();
		req.targetLang = hasTarget ? target : Setting::get()->getTranslateTargetLang();
		if (req.sourceLang.empty()) req.sourceLang = L"auto";
		if (req.targetLang.empty()) req.targetLang = L"zh-CN";
		req.provider = hasProvider ? provider : L"";
		req.tone = hasTone ? tone : Setting::get()->getTranslateMsTone();
		// 调用方明确指定的目标语言必须被尊重，不能按检测结果自动换向
		req.lockTarget = hasTarget;

		std::promise<TranslateResult> prom;
		auto fut = prom.get_future();
		TranslateService::instance().translate(req, [&prom](const TranslateResult& r) {
			try { prom.set_value(r); } catch (...) {}
		});
		const TranslateResult res = fut.get();
		if (!res.ok) {
			SendToolResult(id, Utf8(res.error.empty() ? L"Translation failed." : res.error), true);
			return true;
		}
		const std::string out = "{\"ok\":true,\"translation\":" + Quote(Utf8(res.text))
			+ ",\"detectedSourceLang\":" + Quote(Utf8(res.detectedSourceLang))
			+ ",\"provider\":" + Quote(Utf8(res.providerUsed))
			+ ",\"partial\":" + (res.partial ? "true" : "false") + "}";
		SendToolResult(id, out, false);
		return true;
	}

	bool ToolRecord(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"action", L"rect", L"out", L"format", L"audio", L"mic", L"fps" })) return false;
		std::wstring action, rectStr, out, format;
		bool hasAction = false, hasRect = false, hasOut = false, hasFormat = false;
		bool audio = false, mic = false, hasFps = false;
		long long fps = 0;
		if (!OptString(args, L"action", hasAction, action)) return false;
		if (!OptString(args, L"rect", hasRect, rectStr)) return false;
		if (!OptString(args, L"out", hasOut, out)) return false;
		if (!OptString(args, L"format", hasFormat, format)) return false;
		if (!OptBool(args, L"audio", false, audio)) return false;
		if (!OptBool(args, L"mic", false, mic)) return false;
		if (!OptInt(args, L"fps", hasFps, fps)) return false;
		if (!hasAction || action.empty()) return false;
		if (action == L"start") {
			if (!hasOut) {
				SendToolResult(id, "out is required for start.", true);
				return true;
			}
			if (hasFps && (fps < 1 || fps > 60)) {
				SendToolResult(id, "Invalid fps: expected an integer from 1 to 60.", true);
				return true;
			}
			McpRecord::StartOptions opt;
			opt.out = out;
			opt.format = hasFormat ? format : L"";
			opt.audio = audio;
			opt.mic = mic;
			opt.fps = hasFps ? (int)fps : 0;
			if (hasRect) {
				if (!ParseRect(rectStr, opt.rect)) {
					SendToolResult(id, "Invalid rect: expected x,y,width,height with positive width and height.", true);
					return true;
				}
				opt.hasRect = true;
			}
			if (!Setting::get()) Setting::initMinimal();
			if (!Setting::get()) {
				SendToolResult(id, "Settings could not be loaded for recording.", true);
				return true;
			}
			std::wstring err;
			if (!McpRecord::Start(opt, err)) {
				SendToolResult(id, Utf8(err), true);
				return true;
			}
			SendToolResult(id, Utf8(McpRecord::StatusJson()), false);
			return true;
		}
		if (hasRect || hasOut || hasFormat || audio || mic || hasFps) return false;
		if (action == L"pause" || action == L"resume") {
			std::wstring err;
			if (!McpRecord::Pause(action == L"pause", err)) {
				SendToolResult(id, Utf8(err), true);
				return true;
			}
			SendToolResult(id, Utf8(McpRecord::StatusJson()), false);
			return true;
		}
		if (action == L"status") {
			SendToolResult(id, Utf8(McpRecord::StatusJson()), false);
			return true;
		}
		if (action == L"stop") {
			std::wstring saved, err;
			if (!McpRecord::Stop(saved, err)) {
				SendToolResult(id, Utf8(err), true);
				return true;
			}
			SendToolResult(id, "{\"ok\":true,\"out\":" + Quote(Utf8(saved)) + "}", false);
			return true;
		}
		return false;
	}

	bool ToolImage(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"action", L"image", L"rect", L"full", L"crop", L"rotate", L"flip",
			L"width", L"height", L"out", L"copy", L"brightness", L"contrast", L"filter", L"blur",
			L"radius", L"borderWidth", L"borderColor" })) return false;
		std::wstring action, image, rectStr, cropStr, flip, out, filter, borderColor;
		bool hasAction = false, hasImage = false, hasRect = false, full = false, hasCrop = false;
		bool hasRotate = false, hasFlip = false, hasWidth = false, hasHeight = false, hasOut = false, copy = false;
		bool hasBrightness = false, hasContrast = false, hasFilter = false, hasBlur = false;
		bool hasRadius = false, hasBorderWidth = false, hasBorderColor = false;
		long long rotate = 0, width = 0, height = 0, blur = 0, borderWidth = 0;
		double brightness = 0, contrast = 100, radius = 0;
		if (!OptString(args, L"action", hasAction, action)) return false;
		if (!OptString(args, L"image", hasImage, image)) return false;
		if (!OptString(args, L"rect", hasRect, rectStr)) return false;
		if (!OptBool(args, L"full", false, full)) return false;
		if (!OptString(args, L"crop", hasCrop, cropStr)) return false;
		if (!OptInt(args, L"rotate", hasRotate, rotate)) return false;
		if (!OptString(args, L"flip", hasFlip, flip)) return false;
		if (!OptInt(args, L"width", hasWidth, width)) return false;
		if (!OptInt(args, L"height", hasHeight, height)) return false;
		if (!OptString(args, L"out", hasOut, out)) return false;
		if (!OptBool(args, L"copy", false, copy)) return false;
		if (!OptNumber(args, L"brightness", hasBrightness, brightness)) return false;
		if (!OptNumber(args, L"contrast", hasContrast, contrast)) return false;
		if (!OptString(args, L"filter", hasFilter, filter)) return false;
		if (!OptInt(args, L"blur", hasBlur, blur)) return false;
		if (!OptNumber(args, L"radius", hasRadius, radius)) return false;
		if (!OptInt(args, L"borderWidth", hasBorderWidth, borderWidth)) return false;
		if (!OptString(args, L"borderColor", hasBorderColor, borderColor)) return false;
		if (!hasAction || (action != L"info" && action != L"export")) return false;
		if (hasImage && (hasRect || full)) {
			SendToolResult(id, "Use only one source: image, rect, or full.", true);
			return true;
		}
		if (hasRect && full) {
			SendToolResult(id, "Use only one source: image, rect, or full.", true);
			return true;
		}
		if (hasRotate && rotate != 0 && rotate != 90 && rotate != 180 && rotate != 270) {
			SendToolResult(id, "Invalid rotate: expected 0, 90, 180, or 270.", true);
			return true;
		}
		int flipMode = 0;
		if (hasFlip) {
			if (flip == L"horizontal") flipMode = 1;
			else if (flip == L"vertical") flipMode = 2;
			else if (flip == L"both") flipMode = 3;
			else if (flip == L"none") flipMode = 0;
			else {
				SendToolResult(id, "Invalid flip: expected none, horizontal, vertical, or both.", true);
				return true;
			}
		}
		if (hasWidth && (width <= 0 || width > 16384)) {
			SendToolResult(id, "Invalid width: expected a positive integer up to 16384.", true);
			return true;
		}
		if (hasHeight && (height <= 0 || height > 16384)) {
			SendToolResult(id, "Invalid height: expected a positive integer up to 16384.", true);
			return true;
		}
		if (hasBrightness && (brightness < -100 || brightness > 100)) {
			SendToolResult(id, "Invalid brightness: expected -100 to 100.", true);
			return true;
		}
		if (hasContrast && (contrast < 0 || contrast > 200)) {
			SendToolResult(id, "Invalid contrast: expected 0 to 200.", true);
			return true;
		}
		if (hasFilter && filter != L"none" && filter != L"grayscale" && filter != L"invert") {
			SendToolResult(id, "Invalid filter: expected none, grayscale, or invert.", true);
			return true;
		}
		if (hasBlur && (blur < 0 || blur > 50)) {
			SendToolResult(id, "Invalid blur: expected 0-50.", true);
			return true;
		}
		if (hasRadius && (radius < 0 || radius > 8192)) {
			SendToolResult(id, "Invalid radius: expected 0-8192.", true);
			return true;
		}
		if (hasBorderWidth && (borderWidth < 0 || borderWidth > 100)) {
			SendToolResult(id, "Invalid borderWidth: expected 0-100.", true);
			return true;
		}
		if (action == L"info" && (hasCrop || hasRotate || hasFlip || hasWidth || hasHeight || hasOut || copy
			|| hasBrightness || hasContrast || hasFilter || hasBlur
			|| hasRadius || hasBorderWidth || hasBorderColor)) {
			return false;
		}

		// load source
		int sw = 0, sh = 0;
		std::vector<BYTE> pixels;
		if (hasImage) {
			const std::filesystem::path p(image);
			std::error_code ec;
			if (!p.is_absolute() || !std::filesystem::exists(p, ec)) {
				SendToolResult(id, "Invalid image path: it must be an existing absolute path.", true);
				return true;
			}
			auto loaded = Util::loadImagePixels(image);
			sw = std::get<0>(loaded);
			sh = std::get<1>(loaded);
			pixels = std::move(std::get<2>(loaded));
			if (sw <= 0 || sh <= 0 || pixels.empty()) {
				SendToolResult(id, "Could not decode the image file.", true);
				return true;
			}
		}
		else {
			RECT r = VirtualDesktop();
			if (hasRect) {
				if (!ParseRect(rectStr, r)) {
					SendToolResult(id, "Invalid rect: expected x,y,width,height with positive width and height.", true);
					return true;
				}
				if (!ClipToDesktop(r)) {
					SendToolResult(id, "The rect does not intersect the desktop.", true);
					return true;
				}
			}
			if (!CaptureRect(r, sw, sh, pixels)) {
				SendToolResult(id, "Screen capture failed or returned no pixels.", true);
				return true;
			}
		}
		if (action == L"info") {
			SendToolResult(id, "{\"ok\":true,\"width\":" + std::to_string(sw)
				+ ",\"height\":" + std::to_string(sh) + "}", false);
			return true;
		}
		if (!hasOut && !copy) {
			SendToolResult(id, "export requires out and/or copy.", true);
			return true;
		}

		int w = sw, h = sh;
		// 1) crop
		if (hasCrop) {
			RECT crop{};
			if (!ParseRect(cropStr, crop)) {
				SendToolResult(id, "Invalid crop: expected x,y,width,height with positive width and height.", true);
				return true;
			}
			if (crop.left < 0 || crop.top < 0 || crop.right > sw || crop.bottom > sh) {
				SendToolResult(id, "Invalid crop: the rectangle must lie inside the source image.", true);
				return true;
			}
			const int cw = crop.right - crop.left;
			const int ch = crop.bottom - crop.top;
			std::vector<BYTE> cropped((size_t)cw * (size_t)ch * 4u);
			for (int y = 0; y < ch; ++y) {
				memcpy(cropped.data() + (size_t)y * (size_t)cw * 4u,
					pixels.data() + ((size_t)(crop.top + y) * (size_t)sw + (size_t)crop.left) * 4u,
					(size_t)cw * 4u);
			}
			pixels.swap(cropped);
			w = cw;
			h = ch;
		}
		// 2) rotate
		if (hasRotate && rotate != 0) {
			std::vector<BYTE> next;
			int nw = 0, nh = 0;
			if (!RotateImage(pixels, w, h, (int)rotate, next, nw, nh)) {
				SendToolResult(id, "Image rotation failed.", true);
				return true;
			}
			pixels.swap(next);
			w = nw;
			h = nh;
		}
		// 3) flip
		if (flipMode != 0) {
			std::vector<BYTE> next;
			if (!FlipImage(pixels, w, h, (flipMode & 1) != 0, (flipMode & 2) != 0, next)) {
				SendToolResult(id, "Image flip failed.", true);
				return true;
			}
			pixels.swap(next);
		}
		// 4) resize
		if (hasWidth || hasHeight) {
			int dw = hasWidth ? (int)width : 0;
			int dh = hasHeight ? (int)height : 0;
			if (dw == 0) dw = (std::max)(1, (int)std::lround((double)w * (double)dh / (double)h));
			if (dh == 0) dh = (std::max)(1, (int)std::lround((double)h * (double)dw / (double)w));
			if (dw <= 0 || dh <= 0 || dw > 16384 || dh > 16384 || (long long)dw * (long long)dh > 100000000ll) {
				SendToolResult(id, "Invalid target size: the result is too large.", true);
				return true;
			}
			std::vector<BYTE> next;
			if (!ResizeImage(pixels, w, h, dw, dh, next)) {
				SendToolResult(id, "Image resize failed.", true);
				return true;
			}
			pixels.swap(next);
			w = dw;
			h = dh;
		}
		// 5) brightness / contrast
		if (hasBrightness || hasContrast) {
			AdjustImageTone(pixels, hasBrightness ? brightness : 0.0, hasContrast ? contrast : 100.0);
		}
		// 6) color filter
		if (hasFilter && filter != L"none") {
			ApplyImageColorFilter(pixels, filter == L"grayscale" ? 1 : 2);
		}
		// 7) blur
		if (hasBlur && blur > 0) {
			if (!BoxBlurImage(pixels, w, h, (int)blur)) {
				SendToolResult(id, "Image blur failed.", true);
				return true;
			}
		}
		// 8) rounded corners / border
		if (hasBorderColor && !hasBorderWidth) {
			SendToolResult(id, "borderColor requires borderWidth.", true);
			return true;
		}
		if (hasRadius || hasBorderWidth) {
			UINT32 borderRgba = 0x000000FFu;
			if (hasBorderColor && !ParseColorString(borderColor, borderRgba)) {
				SendToolResult(id, "Invalid borderColor.", true);
				return true;
			}
			if (!ApplyRoundedBorder(pixels, w, h, hasRadius ? (float)radius : 0.f,
				hasBorderWidth ? (int)borderWidth : 0, borderRgba)) {
				SendToolResult(id, "Rounded corners/border failed.", true);
				return true;
			}
		}

		std::string outJson;
		if (hasOut) {
			const std::filesystem::path p(out);
			std::wstring ext = p.extension().wstring();
			for (auto& ch : ext) ch = (wchar_t)towlower(ch);
			if (!p.is_absolute() || !IsSupportedOutExt(ext)) {
				SendToolResult(id, "Invalid out path: it must be an absolute .png, .jpg, .jpeg, .bmp, or .webp path.", true);
				return true;
			}
			std::error_code ec;
			if (std::filesystem::exists(p, ec)) {
				SendToolResult(id, "The out file already exists; existing files are not replaced.", true);
				return true;
			}
			if (p.has_parent_path()) {
				std::filesystem::create_directories(p.parent_path(), ec);
				if (ec) {
					SendToolResult(id, "Could not create the out directory.", true);
					return true;
				}
			}
			if (!Util::saveToFile(out, w, h, pixels.data(), 0)) {
				SendToolResult(id, "Saving the PNG failed.", true);
				return true;
			}
			outJson = ",\"out\":" + Quote(Utf8(out));
		}
		bool copied = false;
		if (copy) {
			if (!Util::saveToClipboard(w, h, pixels.data(), false, false)) {
				SendToolResult(id, "The image was exported, but copying it to the clipboard failed.", true);
				return true;
			}
			copied = true;
		}
		SendToolResult(id, "{\"ok\":true,\"width\":" + std::to_string(w)
			+ ",\"height\":" + std::to_string(h)
			+ ",\"copied\":" + (copied ? "true" : "false") + outJson + "}", false);
		return true;
	}

	bool ParsePoint(const std::wstring& text, float& x, float& y)
	{
		std::wstring t = text;
		for (auto& c : t) if (c == L',') c = L' ';
		std::wistringstream iss(t);
		double a = 0, b = 0;
		if (!(iss >> a >> b)) return false;
		wchar_t extra = 0;
		if (iss >> extra) return false;
		if (!std::isfinite(a) || !std::isfinite(b)) return false;
		x = (float)a;
		y = (float)b;
		return true;
	}

	bool ParseFloatBox(const std::wstring& text, float& x, float& y, float& w, float& h)
	{
		std::wstring t = text;
		for (auto& c : t) if (c == L',') c = L' ';
		std::wistringstream iss(t);
		double a = 0, b = 0, c = 0, d = 0;
		if (!(iss >> a >> b >> c >> d)) return false;
		wchar_t extra = 0;
		if (iss >> extra) return false;
		if (!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(c) || !std::isfinite(d)
			|| c <= 0 || d <= 0)
			return false;
		x = (float)a;
		y = (float)b;
		w = (float)c;
		h = (float)d;
		return true;
	}

	bool ParseColorString(const std::wstring& raw, UINT32& out)
	{
		std::wstring s = raw;
		while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
		while (!s.empty() && iswspace(s.back())) s.pop_back();
		std::wstring lower = s;
		for (auto& c : lower) c = (wchar_t)towlower(c);
		struct Named { const wchar_t* name; UINT32 rgba; };
		static const Named named[] = {
			{ L"red", 0xFF272CFFu }, { L"green", 0x00FF40FFu }, { L"blue", 0x1677FFFFu },
			{ L"yellow", 0xFFCC00FFu }, { L"white", 0xFFFFFFFFu }, { L"black", 0x000000FFu },
			{ L"orange", 0xFF8000FFu }, { L"purple", 0x8000FFFFu },
			{ L"gray", 0x808080FFu }, { L"grey", 0x808080FFu },
		};
		for (const auto& n : named) {
			if (lower == n.name) {
				out = n.rgba;
				return true;
			}
		}
		if (!s.empty() && s[0] == L'#') s.erase(s.begin());
		if (s.size() != 6 && s.size() != 8) return false;
		auto hex = [](wchar_t c) -> int {
			if (c >= L'0' && c <= L'9') return c - L'0';
			if (c >= L'a' && c <= L'f') return c - L'a' + 10;
			if (c >= L'A' && c <= L'F') return c - L'A' + 10;
			return -1;
		};
		unsigned v = 0;
		for (wchar_t c : s) {
			const int h = hex(c);
			if (h < 0) return false;
			v = (v << 4) | (unsigned)h;
		}
		out = s.size() == 6 ? (v << 8) | 0xFFu : v;
		return true;
	}

	bool ParseShape(const JsonObject& item, McpAnnotate::ShapeSpec& sp, int index, std::wstring& error)
	{
		if (!CheckKeys(item, { L"tool", L"from", L"to", L"box", L"points", L"text", L"color",
			L"width", L"fontSize", L"opacity", L"fill", L"dash", L"curve", L"round",
			L"arrowHead", L"arrowEnd", L"sides", L"cornerRadius", L"bold", L"italic",
			L"underline", L"numberStyle", L"noTail", L"ellipse", L"border", L"angle" })) {
			error = L"shape " + std::to_wstring(index) + L": unknown property.";
			return false;
		}
		auto fail = [&](const wchar_t* why) {
			error = L"shape " + std::to_wstring(index) + L": " + why;
			return false;
		};
		std::wstring tool, from, to, box, text, color;
		std::wstring arrowHead, arrowEnd, numberStyle;
		bool hasTool = false, hasFromKey = false, hasToKey = false, hasBoxKey = false;
		bool hasText = false, hasColor = false, hasArrowHead = false, hasArrowEnd = false;
		bool hasNumberStyle = false, hasPoints = false;
		if (!OptString(item, L"tool", hasTool, tool) || !hasTool || tool.empty()) return fail(L"tool is required.");
		if (!OptString(item, L"from", hasFromKey, from)) return fail(L"from must be a string.");
		if (!OptString(item, L"to", hasToKey, to)) return fail(L"to must be a string.");
		if (!OptString(item, L"box", hasBoxKey, box)) return fail(L"box must be a string.");
		if (!OptString(item, L"text", hasText, text)) return fail(L"text must be a string.");
		if (!OptString(item, L"color", hasColor, color)) return fail(L"color must be a string.");
		if (!OptString(item, L"arrowHead", hasArrowHead, arrowHead)) return fail(L"arrowHead must be a string.");
		if (!OptString(item, L"arrowEnd", hasArrowEnd, arrowEnd)) return fail(L"arrowEnd must be a string.");
		if (!OptString(item, L"numberStyle", hasNumberStyle, numberStyle)) return fail(L"numberStyle must be a string.");
		std::vector<std::wstring> pointStrings;
		if (!OptStringArray(item, L"points", hasPoints, pointStrings)) return fail(L"points must be an array of strings.");

		sp.tool = tool;
		if (hasText) sp.text = text;
		if (hasColor) {
			if (!ParseColorString(color, sp.color)) return fail(L"invalid color.");
			sp.hasColor = true;
		}
		if (hasBoxKey) {
			float x = 0, y = 0, w = 0, h = 0;
			if (!ParseFloatBox(box, x, y, w, h)) return fail(L"invalid box.");
			sp.x1 = x;
			sp.y1 = y;
			sp.x2 = x + w;
			sp.y2 = y + h;
			sp.hasFrom = true;
			sp.hasTo = true;
		}
		else {
			if (hasFromKey) {
				if (!ParsePoint(from, sp.x1, sp.y1)) return fail(L"invalid from point.");
				sp.hasFrom = true;
			}
			if (hasToKey) {
				if (!ParsePoint(to, sp.x2, sp.y2)) return fail(L"invalid to point.");
				sp.hasTo = true;
			}
		}
		if (hasPoints) {
			for (const auto& ps : pointStrings) {
				float x = 0, y = 0;
				if (!ParsePoint(ps, x, y)) return fail(L"invalid point in points.");
				sp.points.emplace_back(x, y);
			}
		}

		bool hasWidth = false, hasFontSize = false, hasCornerRadius = false, hasAngle = false;
		bool hasOpacity = false, hasSides = false, hasFill = false, hasDash = false;
		bool hasCurve = false, hasRound = false, hasBold = false, hasItalic = false;
		bool hasUnderline = false, hasNoTail = false, hasEllipse = false, hasBorder = false;
		double width = 0, fontSize = 0, cornerRadius = 0, angle = 0, opacityNum = 0, sidesNum = 0;
		bool fill = false, dash = false, curve = false, round = false, bold = false, italic = false;
		bool underline = false, noTail = false, ellipse = false, border = false;
		if (!OptNumber(item, L"width", hasWidth, width)) return fail(L"width must be a number.");
		if (!OptNumber(item, L"fontSize", hasFontSize, fontSize)) return fail(L"fontSize must be a number.");
		if (!OptNumber(item, L"cornerRadius", hasCornerRadius, cornerRadius)) return fail(L"cornerRadius must be a number.");
		if (!OptNumber(item, L"angle", hasAngle, angle)) return fail(L"angle must be a number.");
		if (!OptNumber(item, L"opacity", hasOpacity, opacityNum)) return fail(L"opacity must be a number.");
		if (!OptNumber(item, L"sides", hasSides, sidesNum)) return fail(L"sides must be a number.");
		if (!OptBool(item, L"fill", false, fill)) return fail(L"fill must be a boolean.");
		if (!OptBool(item, L"dash", false, dash)) return fail(L"dash must be a boolean.");
		if (!OptBool(item, L"curve", false, curve)) return fail(L"curve must be a boolean.");
		if (!OptBool(item, L"round", false, round)) return fail(L"round must be a boolean.");
		if (!OptBool(item, L"bold", false, bold)) return fail(L"bold must be a boolean.");
		if (!OptBool(item, L"italic", false, italic)) return fail(L"italic must be a boolean.");
		if (!OptBool(item, L"underline", false, underline)) return fail(L"underline must be a boolean.");
		if (!OptBool(item, L"noTail", false, noTail)) return fail(L"noTail must be a boolean.");
		if (!OptBool(item, L"ellipse", false, ellipse)) return fail(L"ellipse must be a boolean.");
		if (!OptBool(item, L"border", false, border)) return fail(L"border must be a boolean.");
		if (hasWidth) {
			if (width <= 0) return fail(L"width must be positive.");
			sp.width = (float)width;
			sp.hasWidth = true;
		}
		if (hasFontSize) {
			if (fontSize <= 0) return fail(L"fontSize must be positive.");
			sp.fontSize = (float)fontSize;
			sp.hasFontSize = true;
		}
		if (hasCornerRadius) {
			sp.cornerRadius = (float)std::clamp(cornerRadius, 0.0, 100.0);
			sp.hasCornerRadius = true;
		}
		if (hasAngle) {
			sp.angle = (float)angle;
			sp.hasAngle = true;
		}
		if (hasOpacity) {
			sp.opacity = std::clamp((int)std::lround(opacityNum), 10, 100);
		}
		if (hasSides) {
			if (sidesNum < 3 || sidesNum > 20) return fail(L"sides must be between 3 and 20.");
			sp.sides = (int)std::lround(sidesNum);
			sp.hasSides = true;
		}
		if (hasFill) { sp.fill = fill; sp.hasFill = true; }
		if (hasDash) { sp.dash = dash; sp.hasDash = true; }
		if (hasCurve) { sp.curve = curve; sp.hasCurve = true; }
		if (hasRound) { sp.round = round; sp.hasRound = true; }
		if (hasBold) { sp.bold = bold; sp.hasBold = true; }
		if (hasItalic) { sp.italic = italic; sp.hasItalic = true; }
		if (hasUnderline) { sp.underline = underline; sp.hasUnderline = true; }
		if (hasNoTail) { sp.noTail = noTail; sp.hasNoTail = true; }
		if (hasEllipse) { sp.highlightEllipse = ellipse; sp.hasHighlightEllipse = true; }
		if (hasBorder) { sp.highlightBorder = border; sp.hasHighlightBorder = true; }
		if (hasArrowHead) {
			if (arrowHead == L"default") sp.arrowHead = 0;
			else if (arrowHead == L"big") sp.arrowHead = 1;
			else if (arrowHead == L"both") sp.arrowHead = 2;
			else if (arrowHead == L"annot") sp.arrowHead = 3;
			else if (arrowHead == L"fun") sp.arrowHead = 4;
			else return fail(L"invalid arrowHead.");
		}
		if (hasArrowEnd) {
			if (arrowEnd == L"none") sp.arrowEnd = 0;
			else if (arrowEnd == L"bar") sp.arrowEnd = 1;
			else if (arrowEnd == L"dot") sp.arrowEnd = 2;
			else return fail(L"invalid arrowEnd.");
		}
		if (hasNumberStyle) {
			if (numberStyle == L"digit") sp.numberStyle = 0;
			else if (numberStyle == L"letter") sp.numberStyle = 1;
			else if (numberStyle == L"emoji") sp.numberStyle = 2;
			else return fail(L"invalid numberStyle.");
		}
		return true;
	}

	bool ToolAnnotate(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"image", L"rect", L"full", L"shapes", L"out", L"copy" })) return false;
		std::wstring image, rectStr, out;
		bool hasImage = false, hasRect = false, full = false, copy = false, hasOut = false;
		if (!OptString(args, L"image", hasImage, image)) return false;
		if (!OptString(args, L"rect", hasRect, rectStr)) return false;
		if (!OptBool(args, L"full", false, full)) return false;
		if (!OptString(args, L"out", hasOut, out)) return false;
		if (!OptBool(args, L"copy", false, copy)) return false;
		if (hasImage && (hasRect || full)) {
			SendToolResult(id, "Use only one source: image, rect, or full.", true);
			return true;
		}
		if (hasRect && full) {
			SendToolResult(id, "Use only one source: image, rect, or full.", true);
			return true;
		}
		const auto shapesVal = args.GetNamedValue(L"shapes", nullptr);
		if (!shapesVal || shapesVal.ValueType() != JsonValueType::Array) {
			SendToolResult(id, "shapes is required and must be an array.", true);
			return true;
		}
		std::vector<McpAnnotate::ShapeSpec> shapes;
		int shapeIndex = 0;
		for (const auto& item : shapesVal.GetArray()) {
			++shapeIndex;
			if (!item || item.ValueType() != JsonValueType::Object) {
				SendToolResult(id, "shape " + std::to_string(shapeIndex) + ": expected an object.", true);
				return true;
			}
			McpAnnotate::ShapeSpec spec;
			std::wstring parseError;
			if (!ParseShape(item.GetObject(), spec, shapeIndex, parseError)) {
				SendToolResult(id, Utf8(parseError), true);
				return true;
			}
			shapes.push_back(std::move(spec));
		}

		int sw = 0, sh = 0;
		std::vector<BYTE> pixels;
		if (hasImage) {
			const std::filesystem::path p(image);
			std::error_code ec;
			if (!p.is_absolute() || !std::filesystem::exists(p, ec)) {
				SendToolResult(id, "Invalid image path: it must be an existing absolute path.", true);
				return true;
			}
			auto loaded = Util::loadImagePixels(image);
			sw = std::get<0>(loaded);
			sh = std::get<1>(loaded);
			pixels = std::move(std::get<2>(loaded));
			if (sw <= 0 || sh <= 0 || pixels.empty()) {
				SendToolResult(id, "Could not decode the image file.", true);
				return true;
			}
		}
		else {
			RECT r = VirtualDesktop();
			if (hasRect) {
				if (!ParseRect(rectStr, r)) {
					SendToolResult(id, "Invalid rect: expected x,y,width,height with positive width and height.", true);
					return true;
				}
				if (!ClipToDesktop(r)) {
					SendToolResult(id, "The rect does not intersect the desktop.", true);
					return true;
				}
			}
			if (!CaptureRect(r, sw, sh, pixels)) {
				SendToolResult(id, "Screen capture failed or returned no pixels.", true);
				return true;
			}
		}
		if (!Setting::get()) Setting::initMinimal();
		if (!Setting::get()) {
			SendToolResult(id, "Settings could not be loaded for annotation.", true);
			return true;
		}
		const size_t shapeCount = shapes.size();
		McpAnnotate::Request req;
		req.width = sw;
		req.height = sh;
		req.pixels = pixels.data();
		req.shapes = std::move(shapes);
		std::vector<BYTE> rendered;
		int ow = 0, oh = 0;
		std::wstring renderError;
		if (!McpAnnotate::Render(req, rendered, ow, oh, renderError)) {
			SendToolResult(id, Utf8(renderError), true);
			return true;
		}

		std::string outJson;
		if (hasOut) {
			const std::filesystem::path p(out);
			std::wstring ext = p.extension().wstring();
			for (auto& ch : ext) ch = (wchar_t)towlower(ch);
			if (!p.is_absolute() || !IsSupportedOutExt(ext)) {
				SendToolResult(id, "Invalid out path: it must be an absolute .png, .jpg, .jpeg, .bmp, or .webp path.", true);
				return true;
			}
			std::error_code ec;
			if (std::filesystem::exists(p, ec)) {
				SendToolResult(id, "The out file already exists; existing files are not replaced.", true);
				return true;
			}
			if (p.has_parent_path()) {
				std::filesystem::create_directories(p.parent_path(), ec);
				if (ec) {
					SendToolResult(id, "Could not create the out directory.", true);
					return true;
				}
			}
			if (!Util::saveToFile(out, ow, oh, rendered.data(), 0)) {
				SendToolResult(id, "Saving the annotated PNG failed.", true);
				return true;
			}
			outJson = ",\"out\":" + Quote(Utf8(out));
		}
		bool copied = false;
		if (copy) {
			if (!Util::saveToClipboard(ow, oh, rendered.data(), false, false)) {
				SendToolResult(id, "The image was annotated, but copying it to the clipboard failed.", true);
				return true;
			}
			copied = true;
		}
		const std::string summary = "{\"ok\":true,\"width\":" + std::to_string(ow)
			+ ",\"height\":" + std::to_string(oh)
			+ ",\"shapes\":" + std::to_string(shapeCount)
			+ ",\"copied\":" + (copied ? "true" : "false") + outJson + "}";
		if (!hasOut && !copy) {
			std::vector<BYTE> png;
			if (!EncodePngMemory(ow, oh, rendered.data(), png)) {
				SendToolResult(id, "PNG encoding failed.", true);
				return true;
			}
			SendToolResult(id, summary, false, &png);
		}
		else {
			SendToolResult(id, summary, false);
		}
		return true;
	}

	// ——— 演示画布：真正的全屏实时画布在独立进程里跑 ———
	struct DemoCanvasState
	{
		HANDLE process{ nullptr };
		DWORD pid{ 0 };
	};

	DemoCanvasState& DemoCanvas()
	{
		static DemoCanvasState state;
		return state;
	}

	bool DemoProcessAlive(const DemoCanvasState& s)
	{
		return s.process && WaitForSingleObject(s.process, 0) == WAIT_TIMEOUT;
	}

	HWND DemoCanvasWindow(DWORD pid)
	{
		struct Search
		{
			DWORD pid;
			HWND found;
		} search{ pid, nullptr };
		EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
			auto* s = reinterpret_cast<Search*>(lp);
			DWORD wpid = 0;
			GetWindowThreadProcessId(hwnd, &wpid);
			if (wpid != s->pid || !IsWindowVisible(hwnd)) return TRUE;
			wchar_t cls[64]{};
			if (GetClassNameW(hwnd, cls, 64) == 0 || wcscmp(cls, L"Ling") != 0) return TRUE;
			wchar_t title[256]{};
			if (GetWindowTextW(hwnd, title, 256) == 0 || !title[0]) return TRUE;
			s->found = hwnd;
			return FALSE;
		}, reinterpret_cast<LPARAM>(&search));
		return search.found;
	}

	bool ToolDemoCanvas(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"action" })) return false;
		std::wstring action;
		bool hasAction = false;
		if (!OptString(args, L"action", hasAction, action)) return false;
		if (!hasAction || (action != L"open" && action != L"close" && action != L"status")) {
			SendToolResult(id, "Invalid action: expected open, close, or status.", true);
			return true;
		}
		DemoCanvasState& s = DemoCanvas();
		const auto summarize = [&](bool running, bool started, bool closed, bool forced) {
			std::wostringstream out;
			out << L"{\"ok\":true,\"running\":" << (running ? L"true" : L"false")
				<< L",\"started\":" << (started ? L"true" : L"false")
				<< L",\"closed\":" << (closed ? L"true" : L"false")
				<< L",\"forced\":" << (forced ? L"true" : L"false");
			if (s.pid) out << L",\"pid\":" << s.pid;
			out << L"}";
			SendToolResult(id, Utf8(out.str()), false);
		};
		if (action == L"status") {
			const bool running = DemoProcessAlive(s) && DemoCanvasWindow(s.pid) != nullptr;
			summarize(running, false, false, false);
			return true;
		}
		if (action == L"open") {
			if (DemoProcessAlive(s) && DemoCanvasWindow(s.pid)) {
				summarize(true, false, false, false);
				return true;
			}
			if (s.process) {
				CloseHandle(s.process);
				s.process = nullptr;
				s.pid = 0;
			}
			wchar_t exe[MAX_PATH]{};
			GetModuleFileNameW(nullptr, exe, MAX_PATH);
			std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --auto-quit=true --enter=demo";
			std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
			cmdBuf.push_back(L'\0');
			STARTUPINFOW si{ sizeof(STARTUPINFOW) };
			PROCESS_INFORMATION pi{};
			if (!CreateProcessW(exe, cmdBuf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
				SendToolResult(id, "Failed to start the fullscreen demo canvas process.", true);
				return true;
			}
			CloseHandle(pi.hThread);
			s.process = pi.hProcess;
			s.pid = pi.dwProcessId;
			for (int i = 0; i < 50; ++i) {
				if (DemoCanvasWindow(s.pid)) break;
				if (WaitForSingleObject(s.process, 100) != WAIT_TIMEOUT) break;
			}
			const bool running = DemoProcessAlive(s) && DemoCanvasWindow(s.pid) != nullptr;
			summarize(running, true, false, false);
			return true;
		}
		// close
		bool closed = false;
		bool forced = false;
		if (DemoProcessAlive(s)) {
			if (HWND hwnd = DemoCanvasWindow(s.pid)) {
				PostMessageW(hwnd, WM_CLOSE, 0, 0);
				closed = WaitForSingleObject(s.process, 4000) == WAIT_OBJECT_0;
			}
			if (!closed && WaitForSingleObject(s.process, 0) == WAIT_TIMEOUT) {
				TerminateProcess(s.process, 0);
				WaitForSingleObject(s.process, 2000);
				closed = true;
				forced = true;
			}
		}
		if (s.process) {
			CloseHandle(s.process);
			s.process = nullptr;
			s.pid = 0;
		}
		summarize(false, false, closed, forced);
		return true;
	}

	// ——— 历史记录（文件历史 + 剪贴板历史） ———
	struct HistoryEntry
	{
		bool isClipboard{ false };
		Setting::HistoryItem item;
		Setting::ClipboardItem clip;
	};

	std::wstring HistoryLower(std::wstring s)
	{
		for (auto& c : s) c = (wchar_t)towlower(c);
		return s;
	}

	bool HistorySourceMatches(Setting* s, const HistoryEntry& e, const std::wstring& source)
	{
		if (source.empty() || source == L"all") return true;
		if (source == L"file" || source == L"files") return !e.isClipboard;
		if (source == L"clipboard") return e.isClipboard;
		if (e.isClipboard) return false;
		const std::wstring& src = e.item.source;
		const bool userFile = e.item.id == e.item.filePath && !s->isOwnHistoryFile(e.item.filePath);
		if (source == L"screenshots") return src != L"record" && src != L"pin" && !userFile;
		if (source == L"recordings" || source == L"videos") return src == L"record";
		if (source == L"pins") return src == L"pin";
		if (source == L"other") return userFile;
		return src == source;
	}

	bool ToolHistory(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"action", L"source", L"id", L"kind", L"limit", L"offset", L"query",
			L"maxText", L"deleteFile", L"favorite", L"pinned", L"tags" })) return false;
		std::wstring action, source, itemId, kind, query;
		bool hasAction = false, hasSource = false, hasItemId = false, hasKind = false, hasQuery = false;
		if (!OptString(args, L"action", hasAction, action)) return false;
		if (!OptString(args, L"source", hasSource, source)) return false;
		if (!OptString(args, L"id", hasItemId, itemId)) return false;
		if (!OptString(args, L"kind", hasKind, kind)) return false;
		if (!OptString(args, L"query", hasQuery, query)) return false;
		if (!hasAction) {
			SendToolResult(id, "action is required.", true);
			return true;
		}
		if (!Setting::get()) Setting::initMinimal();
		Setting* s = Setting::get();
		if (!s) {
			SendToolResult(id, "Setting storage is unavailable.", true);
			return true;
		}
		const auto collect = [&](bool files, bool clips) {
			std::vector<HistoryEntry> out;
			if (files) {
				for (auto& it : s->getHistoryItemsForUi(true)) {
					HistoryEntry e;
					e.item = std::move(it);
					out.push_back(std::move(e));
				}
			}
			if (clips) {
				const auto snap = s->clipboardSnapshot();
				if (snap) {
					for (const auto& c : *snap) {
						HistoryEntry e;
						e.isClipboard = true;
						e.clip = c;
						e.item.id = c.id;
						e.item.source = L"clipboard";
						e.item.filePath = (c.type == L"image") ? c.filePath : L"";
						e.item.width = c.width;
						e.item.height = c.height;
						e.item.createdAt = c.createdAt;
						e.item.files = c.files;
						e.item.text = c.text;
						out.push_back(std::move(e));
					}
				}
			}
			std::sort(out.begin(), out.end(), [](const HistoryEntry& a, const HistoryEntry& b) {
				return a.item.createdAt > b.item.createdAt;
			});
			return out;
		};
		const auto tagsOf = [&](const HistoryEntry& e) {
			if (e.isClipboard) return e.clip.tags;
			return s->getHistoryTags(e.item.filePath);
		};
		const auto favoriteOf = [&](const HistoryEntry& e) { return s->isFavoriteItem(e.item); };
		const auto pinnedOf = [&](const HistoryEntry& e) {
			return e.isClipboard ? e.clip.pinned : s->isHistoryItemPinned(e.item);
		};
		const auto matchesQuery = [&](const HistoryEntry& e) {
			if (query.empty()) return true;
			const std::wstring q = HistoryLower(query);
			const auto has = [&](const std::wstring& v) {
				return HistoryLower(v).find(q) != std::wstring::npos;
			};
			if (has(e.item.id) || has(e.item.source) || has(e.item.filePath) || has(e.item.text) || has(e.item.ocrText))
				return true;
			for (const auto& t : e.item.searchTags) if (has(t)) return true;
			for (const auto& t : tagsOf(e)) if (has(t)) return true;
			for (const auto& f : e.item.files) if (has(f)) return true;
			if (e.isClipboard) {
				for (const auto& t : e.clip.searchTags) if (has(t)) return true;
				if (has(e.clip.ocrText) || has(e.clip.sourceApp) || has(e.clip.type)) return true;
				for (const auto& p : e.clip.parts) if (has(p.text) || has(p.imagePath)) return true;
			}
			return false;
		};
		const auto itemJson = [&](const HistoryEntry& e, bool full, size_t maxText) {
			int iw = e.item.width, ih = e.item.height;
			if (iw <= 0 && !e.item.filePath.empty()) {
				const auto wh = Util::imageSize(e.item.filePath);
				iw = wh.first;
				ih = wh.second;
			}
			std::string j = "{";
			j += "\"kind\":" + Quote(e.isClipboard ? "clipboard" : "file");
			j += ",\"id\":" + Quote(Utf8(e.item.id));
			j += ",\"source\":" + Quote(Utf8(e.isClipboard ? L"clipboard" : e.item.source));
			j += ",\"createdAt\":" + std::to_string(e.item.createdAt);
			j += ",\"width\":" + std::to_string(iw);
			j += ",\"height\":" + std::to_string(ih);
			j += ",\"durationSec\":" + std::to_string(e.item.durationSec);
			j += ",\"filePath\":" + (e.item.filePath.empty() ? std::string("null") : Quote(Utf8(e.item.filePath)));
			j += std::string(",\"favorite\":") + (favoriteOf(e) ? "true" : "false");
			j += std::string(",\"pinned\":") + (pinnedOf(e) ? "true" : "false");
			j += ",\"tags\":[";
			const auto tags = tagsOf(e);
			for (size_t i = 0; i < tags.size(); ++i) {
				if (i) j += ",";
				j += Quote(Utf8(tags[i]));
			}
			j += "]";
			if (e.isClipboard) {
				j += ",\"type\":" + Quote(Utf8(e.clip.type));
				std::wstring text = e.clip.text;
				const bool truncated = text.size() > maxText;
				if (truncated) text.resize(maxText);
				j += ",\"text\":" + Quote(Utf8(text));
				j += ",\"textLength\":" + std::to_string(e.clip.text.size());
				j += std::string(",\"textTruncated\":") + (truncated ? "true" : "false");
				const std::wstring imagePath = !e.clip.imagePath.empty() ? e.clip.imagePath : e.clip.filePath;
				j += ",\"imagePath\":" + (imagePath.empty() ? std::string("null") : Quote(Utf8(imagePath)));
				j += ",\"files\":[";
				for (size_t i = 0; i < e.clip.files.size(); ++i) {
					if (i) j += ",";
					j += Quote(Utf8(e.clip.files[i]));
				}
				j += "]";
				if (full) j += ",\"sourceApp\":" + Quote(Utf8(e.clip.sourceApp));
			}
			else {
				std::error_code ec;
				j += std::string(",\"exists\":") + (std::filesystem::exists(e.item.filePath, ec) ? "true" : "false");
				if (full) {
					std::wstring ocr = e.item.ocrText;
					const bool truncated = ocr.size() > maxText;
					if (truncated) ocr.resize(maxText);
					j += ",\"ocrText\":" + Quote(Utf8(ocr));
					j += std::string(",\"ocrTextTruncated\":") + (truncated ? "true" : "false");
					j += ",\"searchTags\":[";
					for (size_t i = 0; i < e.item.searchTags.size(); ++i) {
						if (i) j += ",";
						j += Quote(Utf8(e.item.searchTags[i]));
					}
					j += "]";
				}
			}
			j += "}";
			return j;
		};
		if (action == L"list") {
			long long limit = 50, offset = 0;
			bool dummy = false;
			if (!OptInt(args, L"limit", dummy, limit)) return false;
			if (!OptInt(args, L"offset", dummy, offset)) return false;
			limit = std::clamp(limit, 1LL, 200LL);
			offset = (std::max)(0LL, offset);
			const bool wantClipsOnly = source == L"clipboard";
			const auto all = collect(!wantClipsOnly, source.empty() || source == L"all" || wantClipsOnly);
			std::vector<const HistoryEntry*> matched;
			for (const auto& e : all) {
				if (!HistorySourceMatches(s, e, source)) continue;
				if (!matchesQuery(e)) continue;
				matched.push_back(&e);
			}
			const long long total = (long long)matched.size();
			std::string j = "{\"ok\":true,\"total\":" + std::to_string(total)
				+ ",\"offset\":" + std::to_string(offset) + ",\"limit\":" + std::to_string(limit)
				+ ",\"items\":[";
			bool first = true;
			for (long long i = offset; i < total && i < offset + limit; ++i) {
				if (!first) j += ",";
				first = false;
				j += itemJson(*matched[(size_t)i], false, 200);
			}
			j += "]}";
			SendToolResult(id, j, false);
			return true;
		}
		if (action == L"clear") {
			const std::wstring src = source.empty() ? L"all" : source;
			if (src == L"all" || src == L"files") s->clearAllHistory(0);
			else if (src == L"screenshots") s->clearAllHistory(1);
			else if (src == L"recordings" || src == L"videos") s->clearAllHistory(2);
			else if (src == L"other") s->clearOtherFiles();
			else if (src == L"pins") s->clearPinHistory();
			else if (src == L"clipboard") s->clearClipboardHistory();
			else if (src == L"everything") {
				s->clearAllHistory(0);
				s->clearPinHistory();
				s->clearClipboardHistory();
			}
			else {
				SendToolResult(id, "Invalid clear source: expected all/files, screenshots, recordings, other, pins, clipboard, or everything.", true);
				return true;
			}
			SendToolResult(id, "{\"ok\":true,\"cleared\":" + Quote(Utf8(src)) + "}", false);
			return true;
		}
		if (!hasItemId || itemId.empty()) {
			SendToolResult(id, "id is required for this action.", true);
			return true;
		}
		auto all = collect(true, true);
		HistoryEntry* found = nullptr;
		for (auto& e : all) {
			if (e.item.id != itemId) continue;
			if (kind == L"file" && e.isClipboard) continue;
			if (kind == L"clipboard" && !e.isClipboard) continue;
			found = &e;
			break;
		}
		if (!found) {
			SendToolResult(id, "History item not found.", true);
			return true;
		}
		if (action == L"get") {
			long long maxText = 20000;
			bool dummy = false;
			if (!OptInt(args, L"maxText", dummy, maxText)) return false;
			maxText = std::clamp(maxText, 0LL, 1000000LL);
			SendToolResult(id, "{\"ok\":true,\"item\":" + itemJson(*found, true, (size_t)maxText) + "}", false);
			return true;
		}
		if (action == L"delete") {
			bool deleteFile = true;
			if (!OptBool(args, L"deleteFile", true, deleteFile)) return false;
			const bool clip = found->isClipboard;
			if (clip) s->removeClipboardItem(found->item.id);
			else s->removeHistoryItem(found->item.id, deleteFile);
			SendToolResult(id, std::string("{\"ok\":true,\"deleted\":true,\"kind\":\"") + (clip ? "clipboard" : "file") + "\"}", false);
			return true;
		}
		if (action == L"set") {
			const bool hasFav = args.HasKey(L"favorite");
			bool fav = false;
			if (hasFav && !OptBool(args, L"favorite", false, fav)) return false;
			const bool hasPin = args.HasKey(L"pinned");
			bool pin = false;
			if (hasPin && !OptBool(args, L"pinned", false, pin)) return false;
			bool hasTags = false;
			std::vector<std::wstring> tags;
			if (!OptStringArray(args, L"tags", hasTags, tags)) return false;
			if (!hasFav && !hasPin && !hasTags) {
				SendToolResult(id, "set requires at least one of favorite, pinned, or tags.", true);
				return true;
			}
			if (hasFav) s->setItemFavorite(found->item, fav);
			if (hasPin) {
				if (found->isClipboard) s->setClipboardPinned(found->item.id, pin);
				else s->setHistoryItemPinned(found->item, pin);
			}
			if (hasTags) {
				if (found->isClipboard) s->setClipboardTags(found->item.id, tags);
				else s->setHistoryTags(found->item.filePath, tags);
			}
			// Re-read the store so the response reflects what was actually saved.
			auto updated = collect(true, true);
			HistoryEntry* fresh = nullptr;
			for (auto& e : updated) {
				if (e.item.id != itemId) continue;
				if (kind == L"file" && e.isClipboard) continue;
				if (kind == L"clipboard" && !e.isClipboard) continue;
				fresh = &e;
				break;
			}
			SendToolResult(id, "{\"ok\":true,\"item\":" + itemJson(fresh ? *fresh : *found, true, 20000) + "}", false);
			return true;
		}
		if (action == L"copy") {
			bool copied = false;
			if (found->isClipboard) {
				const auto& c = found->clip;
				if (c.type == L"text") copied = McpServer::CopyTextToClipboard(c.text);
				else if (c.type == L"image") {
					const std::wstring path = !c.filePath.empty() ? c.filePath : c.imagePath;
					auto [w, h, px] = Util::loadImagePixels(path);
					if (w > 0 && h > 0 && !px.empty()) copied = Util::saveToClipboard(w, h, px.data());
				}
				else if (c.type == L"files") copied = Util::addFilesToClipboard(c.files);
				else if (!c.text.empty()) copied = McpServer::CopyTextToClipboard(c.text);
				s->markOwnClipboardWrite();
			}
			else {
				copied = Util::copyHistoryFileToClipboard(found->item.id);
			}
			SendToolResult(id, std::string("{\"ok\":true,\"copied\":") + (copied ? "true" : "false") + "}", !copied);
			return true;
		}
		SendToolResult(id, "Invalid action: expected list, get, delete, clear, set, or copy.", true);
		return true;
	}

	// ——— 交互式界面入口：由托盘实例的 UI 线程打开/切换 ———
	bool ToolOpen(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"target" })) return false;
		std::wstring target;
		bool hasTarget = false;
		if (!OptString(args, L"target", hasTarget, target)) return false;
		if (!hasTarget || target.empty()) {
			SendToolResult(id, "target is required: history, clipboard, translate, image_editor, canvas, or screenshot_dir.", true);
			return true;
		}
		if (target == L"screenshot_dir") {
			if (!Setting::get()) Setting::initMinimal();
			Setting* s = Setting::get();
			if (!s) {
				SendToolResult(id, "Setting storage is unavailable.", true);
				return true;
			}
			std::wstring dir = s->getScreenshotDir();
			if (dir.empty()) {
				// 未自定义保存目录时，与截图保存的默认目录一致：图片\SnowAir
				PWSTR pictures = nullptr;
				if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &pictures)) && pictures) {
					dir = std::wstring(pictures) + L"\\SnowAir";
					CoTaskMemFree(pictures);
				}
			}
			if (dir.empty()) {
				SendToolResult(id, "The screenshot directory is not set.", true);
				return true;
			}
			std::error_code dirEc;
			std::filesystem::create_directories(dir, dirEc);
			const std::wstring params = L"\"" + dir + L"\"";
			ShellExecuteW(nullptr, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
			SendToolResult(id, "{\"ok\":true,\"target\":\"screenshot_dir\",\"path\":" + Quote(Utf8(dir)) + "}", false);
			return true;
		}
		WPARAM cmd = 0;
		if (target == L"history") cmd = (WPARAM)UiCommand::History;
		else if (target == L"clipboard") cmd = (WPARAM)UiCommand::ClipboardPanel;
		else if (target == L"translate") cmd = (WPARAM)UiCommand::QuickTranslate;
		else if (target == L"image_editor" || target == L"image") cmd = (WPARAM)UiCommand::ImageEditor;
		else if (target == L"canvas" || target == L"demo_canvas") cmd = (WPARAM)UiCommand::DemoCanvas;
		else {
			SendToolResult(id, "Invalid target: expected history, clipboard, translate, image_editor, canvas, or screenshot_dir.", true);
			return true;
		}
		auto findInstance = []() -> HWND {
			HWND w = FindWindowW(L"SnowAirInstance", L"SnowAir");
			if (!w) w = FindWindowW(L"SnowAirInstance", L"SnowAir.Lite");
			return w;
		};
		HWND wnd = findInstance();
		bool started = false;
		if (!wnd) {
			wchar_t exe[MAX_PATH]{};
			GetModuleFileNameW(nullptr, exe, MAX_PATH);
			ShellExecuteW(nullptr, L"open", exe, nullptr, nullptr, SW_SHOWNORMAL);
			started = true;
			for (int i = 0; i < 100 && !wnd; ++i) {
				Sleep(100);
				wnd = findInstance();
			}
		}
		if (!wnd) {
			SendToolResult(id, "SnowAir's tray instance is not running and could not be started. Start SnowAir first, then retry.", true);
			return true;
		}
		if (!PostMessageW(wnd, kRunUiCommandMsg, cmd, 0)) {
			SendToolResult(id, "Could not deliver the UI command to the SnowAir tray instance.", true);
			return true;
		}
		SendToolResult(id, "{\"ok\":true,\"target\":" + Quote(Utf8(target))
			+ ",\"trayStarted\":" + (started ? "true" : "false") + "}", false);
		return true;
	}

	// ——— 文档合并（图片编辑器的「合并」模式）：每张图一页，导出 PDF / PPTX ———
	bool ToolDocument(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"images", L"out", L"pageWidth", L"pageHeight", L"border",
			L"background", L"quality" })) return false;
		std::vector<std::wstring> paths;
		std::wstring out, background;
		bool hasImages = false, hasOut = false, hasW = false, hasH = false, hasBorder = false;
		bool hasBg = false, hasQuality = false;
		long long pageW = 0, pageH = 0, border = 0, quality = 90;
		if (!OptStringArray(args, L"images", hasImages, paths)) return false;
		if (!OptString(args, L"out", hasOut, out)) return false;
		if (!OptInt(args, L"pageWidth", hasW, pageW)) return false;
		if (!OptInt(args, L"pageHeight", hasH, pageH)) return false;
		if (!OptInt(args, L"border", hasBorder, border)) return false;
		if (!OptString(args, L"background", hasBg, background)) return false;
		if (!OptInt(args, L"quality", hasQuality, quality)) return false;
		if (!hasImages || paths.size() < 1 || paths.size() > 200) {
			SendToolResult(id, "images is required: 1-200 absolute image paths.", true);
			return true;
		}
		if (!hasOut || out.empty()) {
			SendToolResult(id, "out is required: an absolute .pdf or .pptx path.", true);
			return true;
		}
		const std::filesystem::path op(out);
		std::wstring ext = op.extension().wstring();
		for (auto& c : ext) c = (wchar_t)towlower(c);
		if (!op.is_absolute() || (ext != L".pdf" && ext != L".pptx")) {
			SendToolResult(id, "Invalid out path: it must be an absolute .pdf or .pptx path.", true);
			return true;
		}
		std::error_code ec;
		if (std::filesystem::exists(op, ec)) {
			SendToolResult(id, "The out file already exists; existing files are not replaced.", true);
			return true;
		}
		if ((hasW != hasH)) {
			SendToolResult(id, "pageWidth and pageHeight must be provided together, or both omitted for per-image pages.", true);
			return true;
		}
		if (hasW && (pageW < 1 || pageW > 10000 || pageH < 1 || pageH > 10000)) {
			SendToolResult(id, "Invalid pageWidth/pageHeight: expected 1-10000.", true);
			return true;
		}
		if (hasBorder && (border < 0 || border > 500)) {
			SendToolResult(id, "Invalid border: expected 0-500.", true);
			return true;
		}
		if (hasQuality && (quality < 1 || quality > 100)) {
			SendToolResult(id, "Invalid quality: expected 1-100.", true);
			return true;
		}
		UINT32 bgRgba = 0xFFFFFFFFu;
		if (hasBg && !ParseColorString(background, bgRgba)) {
			SendToolResult(id, "Invalid background color.", true);
			return true;
		}
		if (op.has_parent_path()) {
			std::filesystem::create_directories(op.parent_path(), ec);
			if (ec) {
				SendToolResult(id, "Could not create the out directory.", true);
				return true;
			}
		}
		const bool pptx = ext == L".pptx";
		PdfWriter pdf;
		PptxWriter slides;
		int pages = 0;
		int firstW = 0, firstH = 0;
		for (const auto& path : paths) {
			const std::filesystem::path ip(path);
			std::error_code iec;
			if (!ip.is_absolute() || !std::filesystem::exists(ip, iec)) {
				SendToolResult(id, "Invalid image path: it must be an existing absolute path: " + Utf8(path), true);
				return true;
			}
			auto loaded = Util::loadImagePixels(path);
			const int iw = std::get<0>(loaded), ih = std::get<1>(loaded);
			std::vector<BYTE> imgPx = std::move(std::get<2>(loaded));
			if (iw <= 0 || ih <= 0 || imgPx.size() < (size_t)iw * (size_t)ih * 4u) {
				SendToolResult(id, "Could not decode an image file: " + Utf8(path), true);
				return true;
			}
			const int pw = hasW ? (int)pageW : iw;
			const int ph = hasH ? (int)pageH : ih;
			std::vector<BYTE> pagePx((size_t)pw * (size_t)ph * 4u);
			{
				const BYTE b = (BYTE)((bgRgba >> 8) & 0xFF);
				const BYTE g = (BYTE)((bgRgba >> 16) & 0xFF);
				const BYTE r = (BYTE)((bgRgba >> 24) & 0xFF);
				const BYTE a = (BYTE)(bgRgba & 0xFF);
				for (size_t i = 0; i + 3 < pagePx.size(); i += 4) {
					pagePx[i] = b; pagePx[i + 1] = g; pagePx[i + 2] = r; pagePx[i + 3] = a;
				}
			}
			const float pad = (float)border;
			const float availW = (std::max)(1.f, (float)pw - pad * 2.f);
			const float availH = (std::max)(1.f, (float)ph - pad * 2.f);
			float s = (std::min)(availW / (float)iw, availH / (float)ih);
			if (!hasW) s = (std::min)(1.f, s);   // 自动页面：小图不放大
			const int dw = (std::max)(1, (int)std::lround((double)iw * s));
			const int dh = (std::max)(1, (int)std::lround((double)ih * s));
			std::vector<BYTE> scaled;
			if (!ResizeImage(imgPx, iw, ih, dw, dh, scaled)) {
				SendToolResult(id, "Could not scale an image for its document page.", true);
				return true;
			}
			const int ox = (int)pad + (int)((availW - (float)dw) * 0.5f);
			const int oy = (int)pad + (int)((availH - (float)dh) * 0.5f);
			CompositeOver(pagePx, pw, ph, scaled, dw, dh, ox, oy);
			std::vector<BYTE> jpeg;
			if (!ImageExport::encodeJpeg(pagePx, pw, ph, (int)quality, jpeg)) {
				SendToolResult(id, "JPEG encoding failed for a document page.", true);
				return true;
			}
			if (pptx) slides.addPage(std::move(jpeg), pw, ph);
			else pdf.addPage(std::move(jpeg), pw, ph);
			if (pages == 0) { firstW = pw; firstH = ph; }
			++pages;
		}
		const bool ok = pptx ? slides.save(out) : pdf.save(out);
		if (!ok) {
			SendToolResult(id, "Saving the document failed.", true);
			return true;
		}
		SendToolResult(id, "{\"ok\":true,\"out\":" + Quote(Utf8(out))
			+ ",\"format\":" + Quote(pptx ? "pptx" : "pdf")
			+ ",\"pages\":" + std::to_string(pages)
			+ ",\"pageWidth\":" + std::to_string(firstW)
			+ ",\"pageHeight\":" + std::to_string(firstH) + "}", false);
		return true;
	}

	bool ToolPick(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"x", L"y", L"image", L"radius" })) return false;
		std::wstring image;
		bool hasX = false, hasY = false, hasImage = false, hasRadius = false;
		long long x = 0, y = 0, radius = 0;
		if (!OptInt(args, L"x", hasX, x)) return false;
		if (!OptInt(args, L"y", hasY, y)) return false;
		if (!OptString(args, L"image", hasImage, image)) return false;
		if (!OptInt(args, L"radius", hasRadius, radius)) return false;
		if (!hasX || !hasY) return false;
		if (!hasRadius) radius = 0;
		if (radius < 0 || radius > 50) {
			SendToolResult(id, "Invalid radius: expected 0-50.", true);
			return true;
		}
		if (x < -1000000 || x > 1000000 || y < -1000000 || y > 1000000) {
			SendToolResult(id, "Invalid coordinates.", true);
			return true;
		}
		const int sx = (int)x, sy = (int)y, r = (int)radius;
		int w = 0, h = 0;
		std::vector<BYTE> pixels;
		int x0 = 0, x1 = 0, y0 = 0, y1 = 0;
		if (hasImage) {
			const std::filesystem::path p(image);
			std::error_code ec;
			if (!p.is_absolute() || !std::filesystem::exists(p, ec)) {
				SendToolResult(id, "Invalid image path: it must be an existing absolute path.", true);
				return true;
			}
			auto loaded = Util::loadImagePixels(image);
			w = std::get<0>(loaded);
			h = std::get<1>(loaded);
			pixels = std::move(std::get<2>(loaded));
			if (w <= 0 || h <= 0 || pixels.empty()) {
				SendToolResult(id, "Could not decode the image file.", true);
				return true;
			}
			if (sx < 0 || sy < 0 || sx >= w || sy >= h) {
				SendToolResult(id, "The point is outside the image.", true);
				return true;
			}
			x0 = (std::max)(0, sx - r);
			x1 = (std::min)(w - 1, sx + r);
			y0 = (std::max)(0, sy - r);
			y1 = (std::min)(h - 1, sy + r);
		}
		else {
			RECT desk = VirtualDesktop();
			if (sx < desk.left || sx >= desk.right || sy < desk.top || sy >= desk.bottom) {
				SendToolResult(id, "The point is outside the desktop.", true);
				return true;
			}
			RECT rct{ (LONG)(std::max)(desk.left, (LONG)(sx - r)), (LONG)(std::max)(desk.top, (LONG)(sy - r)),
				(LONG)(std::min)(desk.right, (LONG)(sx + r + 1)), (LONG)(std::min)(desk.bottom, (LONG)(sy + r + 1)) };
			if (!CaptureRect(rct, w, h, pixels)) {
				SendToolResult(id, "Screen capture failed or returned no pixels.", true);
				return true;
			}
			x0 = 0;
			x1 = w - 1;
			y0 = 0;
			y1 = h - 1;
		}
		unsigned long long sb = 0, sg = 0, sr = 0, sa = 0, count = 0;
		for (int py = y0; py <= y1; ++py) {
			for (int px = x0; px <= x1; ++px) {
				const size_t i = ((size_t)py * (size_t)w + (size_t)px) * 4u;
				sb += pixels[i + 0];
				sg += pixels[i + 1];
				sr += pixels[i + 2];
				sa += pixels[i + 3];
				++count;
			}
		}
		if (count == 0) {
			SendToolResult(id, "No pixels were sampled.", true);
			return true;
		}
		const int b = (int)((sb + count / 2) / count);
		const int g = (int)((sg + count / 2) / count);
		const int rr = (int)((sr + count / 2) / count);
		const int a = (int)((sa + count / 2) / count);
		char hex[16]{};
		snprintf(hex, sizeof(hex), "#%02X%02X%02X", rr, g, b);
		const std::string out = std::string("{\"ok\":true,\"hex\":\"") + hex
			+ "\",\"r\":" + std::to_string(rr) + ",\"g\":" + std::to_string(g)
			+ ",\"b\":" + std::to_string(b) + ",\"a\":" + std::to_string(a)
			+ ",\"x\":" + std::to_string(sx) + ",\"y\":" + std::to_string(sy)
			+ ",\"radius\":" + std::to_string(r) + "}";
		SendToolResult(id, out, false);
		return true;
	}

	bool ToolWait(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"ms" })) return false;
		bool hasMs = false;
		long long ms = 0;
		if (!OptInt(args, L"ms", hasMs, ms) || !hasMs) return false;
		if (ms < 0 || ms > 55000) {
			SendToolResult(id, "Invalid ms: expected 0-55000.", true);
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(ms));
		SendToolResult(id, "{\"ok\":true,\"waitedMs\":" + std::to_string(ms) + "}", false);
		return true;
	}

	bool ToolPin(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"action", L"image", L"rect", L"full", L"x", L"y", L"maxWidth", L"maxHeight",
			L"text", L"files" })) return false;
		std::wstring action, image, rectStr, text;
		std::vector<std::wstring> files;
		bool hasAction = false, hasImage = false, hasRect = false, full = false, hasText = false, hasFiles = false;
		bool hasX = false, hasY = false, hasMaxW = false, hasMaxH = false;
		long long x = 0, y = 0, maxW = 0, maxH = 0;
		if (!OptString(args, L"action", hasAction, action)) return false;
		if (!OptString(args, L"image", hasImage, image)) return false;
		if (!OptString(args, L"rect", hasRect, rectStr)) return false;
		if (!OptBool(args, L"full", false, full)) return false;
		if (!OptInt(args, L"x", hasX, x)) return false;
		if (!OptInt(args, L"y", hasY, y)) return false;
		if (!OptInt(args, L"maxWidth", hasMaxW, maxW)) return false;
		if (!OptInt(args, L"maxHeight", hasMaxH, maxH)) return false;
		if (!OptString(args, L"text", hasText, text)) return false;
		if (!OptStringArray(args, L"files", hasFiles, files)) return false;
		if (!hasAction || action.empty()) return false;
		const bool hasCreateArg = hasImage || hasRect || full || hasX || hasY || hasMaxW || hasMaxH || hasText || hasFiles;
		if (action == L"status") {
			if (hasCreateArg) return false;
			const bool hasPin = McpPin::HasAny();
			SendToolResult(id, std::string("{\"ok\":true,\"hasPin\":") + (hasPin ? "true" : "false") + "}", false);
			return true;
		}
		if (action == L"close" || action == L"toggle") {
			if (hasCreateArg) return false;
			std::wstring err;
			const bool ok = action == L"close" ? McpPin::CloseAll(err) : McpPin::ToggleHidden(err);
			if (!ok) {
				SendToolResult(id, Utf8(err), true);
				return true;
			}
			SendToolResult(id, "{\"ok\":true}", false);
			return true;
		}
		if (action == L"restore") {
			if (hasCreateArg) return false;
			bool hasPin = false;
			std::wstring err;
			if (!McpPin::RestoreLast(hasPin, err)) {
				SendToolResult(id, Utf8(err), true);
				return true;
			}
			SendToolResult(id, std::string("{\"ok\":true,\"hasPin\":") + (hasPin ? "true" : "false") + "}", false);
			return true;
		}
		if (action == L"text") {
			if (!hasText || text.empty()) {
				SendToolResult(id, "text is required for a text pin card.", true);
				return true;
			}
			std::wstring err;
			if (!McpPin::ShowText(text, err)) {
				SendToolResult(id, Utf8(err), true);
				return true;
			}
			SendToolResult(id, "{\"ok\":true}", false);
			return true;
		}
		if (action == L"files") {
			if (!hasFiles || files.empty()) {
				SendToolResult(id, "files is required for a file pin card.", true);
				return true;
			}
			for (const auto& f : files) {
				const std::filesystem::path p(f);
				std::error_code ec;
				if (!p.is_absolute() || !std::filesystem::exists(p, ec)) {
					SendToolResult(id, "Invalid files entry: each entry must be an existing absolute path.", true);
					return true;
				}
			}
			std::wstring err;
			if (!McpPin::ShowFiles(files, err)) {
				SendToolResult(id, Utf8(err), true);
				return true;
			}
			SendToolResult(id, "{\"ok\":true}", false);
			return true;
		}
		if (action != L"create") return false;
		if (hasImage && (hasRect || full)) {
			SendToolResult(id, "Use only one source: image, rect, or full.", true);
			return true;
		}
		if (hasRect && full) {
			SendToolResult(id, "Use only one source: image, rect, or full.", true);
			return true;
		}
		if (hasMaxW && (maxW < 32 || maxW > 16384)) {
			SendToolResult(id, "Invalid maxWidth: expected 32-16384.", true);
			return true;
		}
		if (hasMaxH && (maxH < 32 || maxH > 16384)) {
			SendToolResult(id, "Invalid maxHeight: expected 32-16384.", true);
			return true;
		}
		if (hasX && (x < -100000 || x > 100000)) return false;
		if (hasY && (y < -100000 || y > 100000)) return false;

		int w = 0, h = 0;
		std::vector<BYTE> pixels;
		if (hasImage) {
			const std::filesystem::path p(image);
			std::error_code ec;
			if (!p.is_absolute() || !std::filesystem::exists(p, ec)) {
				SendToolResult(id, "Invalid image path: it must be an existing absolute path.", true);
				return true;
			}
			auto loaded = Util::loadImagePixels(image);
			w = std::get<0>(loaded);
			h = std::get<1>(loaded);
			pixels = std::move(std::get<2>(loaded));
			if (w <= 0 || h <= 0 || pixels.empty()) {
				SendToolResult(id, "Could not decode the image file.", true);
				return true;
			}
		}
		else {
			RECT r = VirtualDesktop();
			if (hasRect) {
				if (!ParseRect(rectStr, r)) {
					SendToolResult(id, "Invalid rect: expected x,y,width,height with positive width and height.", true);
					return true;
				}
				if (!ClipToDesktop(r)) {
					SendToolResult(id, "The rect does not intersect the desktop.", true);
					return true;
				}
			}
			if (!CaptureRect(r, w, h, pixels)) {
				SendToolResult(id, "Screen capture failed or returned no pixels.", true);
				return true;
			}
		}
		RECT work{};
		if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
			work = RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
		}
		const int limitW = hasMaxW ? (int)maxW : (std::max)(32, (int)std::lround((double)(work.right - work.left) * 0.9));
		const int limitH = hasMaxH ? (int)maxH : (std::max)(32, (int)std::lround((double)(work.bottom - work.top) * 0.9));
		double scale = 1.0;
		if (w > limitW) scale = (std::min)(scale, (double)limitW / (double)w);
		if (h > limitH) scale = (std::min)(scale, (double)limitH / (double)h);
		if (scale < 1.0) {
			const int nw = (std::max)(1, (int)std::lround((double)w * scale));
			const int nh = (std::max)(1, (int)std::lround((double)h * scale));
			std::vector<BYTE> resized;
			if (!ResizeImage(pixels, w, h, nw, nh, resized)) {
				SendToolResult(id, "Could not resize the pin image.", true);
				return true;
			}
			pixels.swap(resized);
			w = nw;
			h = nh;
		}
		if (!hasX) x = work.left + (LONG)((work.right - work.left - w) / 2);
		if (!hasY) y = work.top + (LONG)((work.bottom - work.top - h) / 2);
		if (!Setting::get()) Setting::initMinimal();
		if (!Setting::get()) {
			SendToolResult(id, "Settings could not be loaded for pinning.", true);
			return true;
		}
		std::wstring err;
		if (!McpPin::Create((int)x, (int)y, w, h, pixels.data(), L"", err)) {
			SendToolResult(id, Utf8(err), true);
			return true;
		}
		SendToolResult(id, "{\"ok\":true,\"width\":" + std::to_string(w)
			+ ",\"height\":" + std::to_string(h) + ",\"x\":" + std::to_string(x)
			+ ",\"y\":" + std::to_string(y) + "}", false);
		return true;
	}

	bool ToolBoard(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"width", L"height", L"background", L"backgroundImage", L"shapes", L"out", L"copy" })) return false;
		std::wstring background, backgroundImage, out;
		bool hasW = false, hasH = false, hasBg = false, hasBgImg = false, hasOut = false, copy = false;
		long long width = 0, height = 0;
		if (!OptInt(args, L"width", hasW, width)) return false;
		if (!OptInt(args, L"height", hasH, height)) return false;
		if (!OptString(args, L"background", hasBg, background)) return false;
		if (!OptString(args, L"backgroundImage", hasBgImg, backgroundImage)) return false;
		if (!OptBool(args, L"copy", false, copy)) return false;
		if (!OptString(args, L"out", hasOut, out)) return false;
		if (hasW && (width <= 0 || width > 8192)) {
			SendToolResult(id, "Invalid width: expected 1-8192.", true);
			return true;
		}
		if (hasH && (height <= 0 || height > 8192)) {
			SendToolResult(id, "Invalid height: expected 1-8192.", true);
			return true;
		}
		const auto shapesVal = args.GetNamedValue(L"shapes", nullptr);
		if (!shapesVal || shapesVal.ValueType() != JsonValueType::Array) {
			SendToolResult(id, "shapes is required and must be an array.", true);
			return true;
		}
		std::vector<McpAnnotate::ShapeSpec> shapes;
		int shapeIndex = 0;
		for (const auto& item : shapesVal.GetArray()) {
			++shapeIndex;
			if (!item || item.ValueType() != JsonValueType::Object) {
				SendToolResult(id, "shape " + std::to_string(shapeIndex) + ": expected an object.", true);
				return true;
			}
			McpAnnotate::ShapeSpec spec;
			std::wstring parseError;
			if (!ParseShape(item.GetObject(), spec, shapeIndex, parseError)) {
				SendToolResult(id, Utf8(parseError), true);
				return true;
			}
			shapes.push_back(std::move(spec));
		}

		int w = 0, h = 0;
		std::vector<BYTE> pixels;
		if (hasBgImg) {
			const std::filesystem::path p(backgroundImage);
			std::error_code ec;
			if (!p.is_absolute() || !std::filesystem::exists(p, ec)) {
				SendToolResult(id, "Invalid backgroundImage: it must be an existing absolute path.", true);
				return true;
			}
			auto loaded = Util::loadImagePixels(backgroundImage);
			w = std::get<0>(loaded);
			h = std::get<1>(loaded);
			pixels = std::move(std::get<2>(loaded));
			if (w <= 0 || h <= 0 || pixels.empty()) {
				SendToolResult(id, "Could not decode the background image.", true);
				return true;
			}
			if (hasW || hasH) {
				const int tw = hasW ? (int)width : w;
				const int th = hasH ? (int)height : h;
				if ((long long)tw * (long long)th > 50000000ll) {
					SendToolResult(id, "The target canvas is too large.", true);
					return true;
				}
				if (tw != w || th != h) {
					std::vector<BYTE> resized;
					if (!ResizeImage(pixels, w, h, tw, th, resized)) {
						SendToolResult(id, "Could not resize the background image.", true);
						return true;
					}
					pixels.swap(resized);
					w = tw;
					h = th;
				}
			}
			if ((long long)w * (long long)h > 100000000ll) {
				SendToolResult(id, "The canvas is too large.", true);
				return true;
			}
		}
		else {
			w = hasW ? (int)width : 1280;
			h = hasH ? (int)height : 720;
			if ((long long)w * (long long)h > 50000000ll) {
				SendToolResult(id, "The canvas is too large.", true);
				return true;
			}
			UINT32 rgba = 0xFFFFFFFFu;
			if (hasBg && !ParseColorString(background, rgba)) {
				SendToolResult(id, "Invalid background color.", true);
				return true;
			}
			const BYTE r = (BYTE)((rgba >> 24) & 0xFF);
			const BYTE g = (BYTE)((rgba >> 16) & 0xFF);
			const BYTE b = (BYTE)((rgba >> 8) & 0xFF);
			const BYTE a = (BYTE)(rgba & 0xFF);
			pixels.resize((size_t)w * (size_t)h * 4u);
			for (size_t i = 0; i + 3 < pixels.size(); i += 4) {
				pixels[i] = b;
				pixels[i + 1] = g;
				pixels[i + 2] = r;
				pixels[i + 3] = a;
			}
		}
		if (!Setting::get()) Setting::initMinimal();
		if (!Setting::get()) {
			SendToolResult(id, "Settings could not be loaded for the board renderer.", true);
			return true;
		}
		const size_t shapeCount = shapes.size();
		McpAnnotate::Request req;
		req.width = w;
		req.height = h;
		req.pixels = pixels.data();
		req.shapes = std::move(shapes);
		std::vector<BYTE> rendered;
		int ow = 0, oh = 0;
		std::wstring renderError;
		if (!McpAnnotate::Render(req, rendered, ow, oh, renderError)) {
			SendToolResult(id, Utf8(renderError), true);
			return true;
		}
		std::string outJson;
		if (hasOut) {
			const std::filesystem::path p(out);
			std::wstring ext = p.extension().wstring();
			for (auto& ch : ext) ch = (wchar_t)towlower(ch);
			if (!p.is_absolute() || !IsSupportedOutExt(ext)) {
				SendToolResult(id, "Invalid out path: it must be an absolute .png, .jpg, .jpeg, .bmp, or .webp path.", true);
				return true;
			}
			std::error_code ec;
			if (std::filesystem::exists(p, ec)) {
				SendToolResult(id, "The out file already exists; existing files are not replaced.", true);
				return true;
			}
			if (p.has_parent_path()) {
				std::filesystem::create_directories(p.parent_path(), ec);
				if (ec) {
					SendToolResult(id, "Could not create the out directory.", true);
					return true;
				}
			}
			if (!Util::saveToFile(out, ow, oh, rendered.data(), 0)) {
				SendToolResult(id, "Saving the slide image failed.", true);
				return true;
			}
			outJson = ",\"out\":" + Quote(Utf8(out));
		}
		bool copied = false;
		if (copy) {
			if (!Util::saveToClipboard(ow, oh, rendered.data(), false, false)) {
				SendToolResult(id, "The slide was rendered, but copying it to the clipboard failed.", true);
				return true;
			}
			copied = true;
		}
		const std::string summary = "{\"ok\":true,\"width\":" + std::to_string(ow)
			+ ",\"height\":" + std::to_string(oh)
			+ ",\"shapes\":" + std::to_string(shapeCount)
			+ ",\"copied\":" + (copied ? "true" : "false") + outJson + "}";
		if (!hasOut && !copy) {
			std::vector<BYTE> png;
			if (!EncodePngMemory(ow, oh, rendered.data(), png)) {
				SendToolResult(id, "PNG encoding failed.", true);
				return true;
			}
			SendToolResult(id, summary, false, &png);
		}
		else {
			SendToolResult(id, summary, false);
		}
		return true;
	}

	bool ToolLongScreenshot(const std::string& id, const JsonObject& args)
	{
		if (!CheckKeys(args, { L"action", L"rect", L"images", L"out", L"copy", L"maxSteps",
			L"stepPx", L"wheel", L"intervalMs", L"scrollAt", L"maxHeight" })) return false;
		std::wstring action, rectStr, out, scrollAtStr;
		bool hasAction = false, hasRect = false, hasImages = false, hasOut = false, copy = false;
		bool hasMaxSteps = false, hasStepPx = false, hasWheel = false, hasInterval = false;
		bool hasScrollAt = false, hasMaxHeight = false;
		long long maxSteps = 8, stepPx = 0, wheel = 3, intervalMs = 400, maxHeight = 0;
		std::vector<std::wstring> imagePaths;
		if (!OptString(args, L"action", hasAction, action)) return false;
		if (!OptString(args, L"rect", hasRect, rectStr)) return false;
		if (!OptStringArray(args, L"images", hasImages, imagePaths)) return false;
		if (!OptString(args, L"out", hasOut, out)) return false;
		if (!OptBool(args, L"copy", false, copy)) return false;
		if (!OptInt(args, L"maxSteps", hasMaxSteps, maxSteps)) return false;
		if (!OptInt(args, L"stepPx", hasStepPx, stepPx)) return false;
		if (!OptInt(args, L"wheel", hasWheel, wheel)) return false;
		if (!OptInt(args, L"intervalMs", hasInterval, intervalMs)) return false;
		if (!OptString(args, L"scrollAt", hasScrollAt, scrollAtStr)) return false;
		if (!OptInt(args, L"maxHeight", hasMaxHeight, maxHeight)) return false;
		if (!hasAction || (action != L"capture" && action != L"stitch")) return false;
		if (hasMaxHeight && (maxHeight < 24 || maxHeight > 100000)) {
			SendToolResult(id, "Invalid maxHeight: expected 24-100000.", true);
			return true;
		}

		McpLong::Result result;
		std::wstring longError;
		if (action == L"capture") {
			if (hasImages) {
				SendToolResult(id, "images is only valid for action=stitch.", true);
				return true;
			}
			if (!hasRect) {
				SendToolResult(id, "rect is required for action=capture.", true);
				return true;
			}
			RECT r = VirtualDesktop();
			if (!ParseRect(rectStr, r)) {
				SendToolResult(id, "Invalid rect: expected x,y,width,height with positive width and height.", true);
				return true;
			}
			if (!ClipToDesktop(r)) {
				SendToolResult(id, "The rect does not intersect the desktop.", true);
				return true;
			}
			if (hasMaxSteps && (maxSteps < 1 || maxSteps > 50)) {
				SendToolResult(id, "Invalid maxSteps: expected 1-50.", true);
				return true;
			}
			if (hasStepPx && (stepPx < 0 || stepPx > 10000)) {
				SendToolResult(id, "Invalid stepPx: expected 0-10000.", true);
				return true;
			}
			if (hasWheel && (wheel < 1 || wheel > 20)) {
				SendToolResult(id, "Invalid wheel: expected 1-20.", true);
				return true;
			}
			if (hasInterval && (intervalMs < 50 || intervalMs > 3000)) {
				SendToolResult(id, "Invalid intervalMs: expected 50-3000.", true);
				return true;
			}
			POINT scrollPoint{ (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
			if (hasScrollAt) {
				float sx = 0, sy = 0;
				if (!ParsePoint(scrollAtStr, sx, sy)) {
					SendToolResult(id, "Invalid scrollAt: expected x,y.", true);
					return true;
				}
				scrollPoint = POINT{ (LONG)std::lround(sx), (LONG)std::lround(sy) };
			}
			McpLong::CaptureOptions opt;
			opt.rect = r;
			opt.maxSteps = hasMaxSteps ? (int)maxSteps : 8;
			opt.stepPx = hasStepPx ? (int)stepPx : 0;
			opt.wheelNotches = hasWheel ? (int)wheel : 3;
			opt.intervalMs = hasInterval ? (int)intervalMs : 400;
			opt.scrollPoint = scrollPoint;
			opt.maxHeight = hasMaxHeight ? (int)maxHeight : 20000;
			if (!McpLong::Capture(opt, result, longError)) {
				SendToolResult(id, Utf8(longError), true);
				return true;
			}
		}
		else {
			if (hasRect || hasScrollAt || hasMaxSteps || hasStepPx || hasWheel || hasInterval) {
				SendToolResult(id, "rect, scrollAt, maxSteps, stepPx, wheel, and intervalMs are only valid for action=capture.", true);
				return true;
			}
			if (!hasImages || imagePaths.size() < 2) {
				SendToolResult(id, "stitch requires images: at least two absolute image paths.", true);
				return true;
			}
			std::vector<McpLong::ImagePixels> frames;
			for (const auto& image : imagePaths) {
				const std::filesystem::path p(image);
				std::error_code ec;
				if (!p.is_absolute() || !std::filesystem::exists(p, ec)) {
					SendToolResult(id, "Invalid images entry: every path must be an existing absolute path.", true);
					return true;
				}
				auto loaded = Util::loadImagePixels(image);
				McpLong::ImagePixels frame;
				frame.width = std::get<0>(loaded);
				frame.height = std::get<1>(loaded);
				frame.pixels = std::move(std::get<2>(loaded));
				if (frame.width <= 0 || frame.height <= 0 || frame.pixels.empty()) {
					SendToolResult(id, "Could not decode an image for stitch.", true);
					return true;
				}
				frames.push_back(std::move(frame));
			}
			const int limit = hasMaxHeight ? (int)maxHeight : 50000;
			if (!McpLong::Concat(frames, limit, result, longError)) {
				SendToolResult(id, Utf8(longError), true);
				return true;
			}
		}

		std::string outJson;
		if (hasOut) {
			const std::filesystem::path p(out);
			std::wstring ext = p.extension().wstring();
			for (auto& ch : ext) ch = (wchar_t)towlower(ch);
			if (!p.is_absolute() || !IsSupportedOutExt(ext)) {
				SendToolResult(id, "Invalid out path: it must be an absolute .png, .jpg, .jpeg, .bmp, or .webp path.", true);
				return true;
			}
			std::error_code ec;
			if (std::filesystem::exists(p, ec)) {
				SendToolResult(id, "The out file already exists; existing files are not replaced.", true);
				return true;
			}
			if (p.has_parent_path()) {
				std::filesystem::create_directories(p.parent_path(), ec);
				if (ec) {
					SendToolResult(id, "Could not create the out directory.", true);
					return true;
				}
			}
			if (!Util::saveToFile(out, result.width, result.height, result.pixels.data(), 0)) {
				SendToolResult(id, "Saving the long screenshot failed.", true);
				return true;
			}
			outJson = ",\"out\":" + Quote(Utf8(out));
		}
		bool copied = false;
		if (copy) {
			if (!Util::saveToClipboard(result.width, result.height, result.pixels.data(), false, false)) {
				SendToolResult(id, "The long screenshot was rendered, but copying it to the clipboard failed.", true);
				return true;
			}
			copied = true;
		}
		const std::string summary = "{\"ok\":true,\"width\":" + std::to_string(result.width)
			+ ",\"height\":" + std::to_string(result.height)
			+ ",\"steps\":" + std::to_string(result.steps)
			+ ",\"reachedEnd\":" + (result.reachedEnd ? "true" : "false")
			+ ",\"tooLong\":" + (result.tooLong ? "true" : "false")
			+ ",\"note\":" + Quote(Utf8(result.note))
			+ ",\"copied\":" + (copied ? "true" : "false") + outJson + "}";
		if (!hasOut && !copy) {
			std::vector<BYTE> png;
			if (!EncodePngMemory(result.width, result.height, result.pixels.data(), png)) {
				SendToolResult(id, "PNG encoding failed.", true);
				return true;
			}
			SendToolResult(id, summary, false, &png);
		}
		else {
			SendToolResult(id, summary, false);
		}
		return true;
	}

	void HandleToolCall(const std::string& id, const IJsonValue& params)
	{
		if (!McpEnabled()) {
			LogMcpLine(L"W", L"tool call rejected: MCP disabled");
			SendToolResult(id, "MCP is disabled in SnowAir settings (Models -> Model Services -> MCP Server).", true);
			return;
		}
		if (!params || params.ValueType() != JsonValueType::Object) {
			SendError(id, -32602, "Unknown tool or invalid arguments");
			return;
		}
		const JsonObject p = params.GetObject();
		std::wstring name;
		bool hasName = false;
		if (!OptString(p, L"name", hasName, name) || !hasName || name.empty()) {
			SendError(id, -32602, "Unknown tool or invalid arguments");
			return;
		}
		g_mcpCall = {};
		g_mcpCall.active = true;
		g_mcpCall.tool = name;
		g_mcpCall.start = GetTickCount64();
		JsonObject args{ nullptr };
		if (p.HasKey(L"arguments")) {
			const auto av = p.GetNamedValue(L"arguments", nullptr);
			if (av && av.ValueType() == JsonValueType::Object) args = av.GetObject();
			else if (av && av.ValueType() != JsonValueType::Null) {
				SendError(id, -32602, "Unknown tool or invalid arguments");
				g_mcpCall.active = false;
				return;
			}
		}
		g_mcpCall.action = SafeMcpAction(args);
		bool ok = false;
		if (name == L"snowair_status") ok = ToolStatus(id, args);
		else if (name == L"snowair_capture") ok = ToolCapture(id, args);
		else if (name == L"snowair_ocr") ok = ToolOcr(id, args);
		else if (name == L"snowair_scan") ok = ToolScan(id, args);
		else if (name == L"snowair_clipboard") ok = ToolClipboard(id, args);
		else if (name == L"snowair_translate") ok = ToolTranslate(id, args);
		else if (name == L"snowair_record") ok = ToolRecord(id, args);
		else if (name == L"snowair_image") ok = ToolImage(id, args);
		else if (name == L"snowair_annotate") ok = ToolAnnotate(id, args);
		else if (name == L"snowair_pin") ok = ToolPin(id, args);
		else if (name == L"snowair_board") ok = ToolBoard(id, args);
		else if (name == L"snowair_long") ok = ToolLongScreenshot(id, args);
		else if (name == L"snowair_demo_canvas") ok = ToolDemoCanvas(id, args);
		else if (name == L"snowair_history") ok = ToolHistory(id, args);
		else if (name == L"snowair_collage") ok = ToolCollage(id, args);
		else if (name == L"snowair_open") ok = ToolOpen(id, args);
		else if (name == L"snowair_document") ok = ToolDocument(id, args);
		else if (name == L"snowair_pick") ok = ToolPick(id, args);
		else if (name == L"snowair_wait") ok = ToolWait(id, args);
		if (!ok) SendError(id, -32602, "Unknown tool or invalid arguments");
		if (!g_mcpCall.responded)
			LogMcpCallResult(L"W", L"isError=0 response=none");
		g_mcpCall.active = false;
	}

	void HandleLine(const std::string& line)
	{
		std::string id = "null";
		try {
			JsonValue reqVal{ nullptr };
			try {
				reqVal = JsonValue::Parse(winrt::hstring(Wide(line)));
			}
			catch (...) {
				SendError("null", -32700, "Parse error");
				return;
			}
			if (!reqVal || reqVal.ValueType() != JsonValueType::Object) {
				SendError("null", -32600, "Invalid request");
				return;
			}
			const JsonObject req = reqVal.GetObject();
			auto jsonrpc = req.GetNamedString(L"jsonrpc", L"");
			auto method = req.GetNamedString(L"method", L"");
			if (jsonrpc != L"2.0" || method.empty()) {
				SendError("null", -32600, "Invalid request");
				return;
			}
			IJsonValue idVal{ nullptr };
			bool hasId = false;
			if (req.HasKey(L"id")) {
				idVal = req.GetNamedValue(L"id", nullptr);
				if (idVal && idVal.ValueType() == JsonValueType::String) {
					hasId = true;
					id = Utf8(idVal.GetString().c_str());
					id = Quote(id);
				}
				else if (idVal && idVal.ValueType() == JsonValueType::Number) {
					hasId = true;
					id = Utf8(idVal.Stringify().c_str());
				}
				else if (idVal && idVal.ValueType() == JsonValueType::Null) {
					hasId = false;
				}
				else {
					SendError("null", -32600, "Invalid request");
					return;
				}
			}
			IJsonValue params{ nullptr };
			if (req.HasKey(L"params")) params = req.GetNamedValue(L"params", nullptr);
			if (!hasId) {
				if (g_initialized && method == L"notifications/initialized") {
					g_ready = true;
					LogMcpLine(L"I", L"rpc method=notifications/initialized");
				}
				return;
			}
			if (method == L"initialize") {
				std::wstring requested;
				if (params && params.ValueType() == JsonValueType::Object) {
					try { requested = params.GetObject().GetNamedString(L"protocolVersion", L""); } catch (...) {}
				}
				std::wstring protocol = L"2025-11-25";
				for (const wchar_t* version : { L"2025-11-25", L"2025-06-18", L"2025-03-26", L"2024-11-05" }) {
					if (requested == version) { protocol = version; break; }
				}
				g_initialized = true;
				g_ready = false;
				LogMcpLine(L"I", L"rpc method=initialize protocol=" + protocol);
				SendResultRaw(id, "{\"protocolVersion\":" + Quote(Utf8(protocol))
					+ ",\"capabilities\":{\"tools\":{\"listChanged\":false}},\"serverInfo\":{\"name\":\"snowair\",\"version\":"
					+ Quote(Utf8(VersionString())) + "}}");
				return;
			}
			if (method == L"ping") {
				LogMcpLine(L"I", L"rpc method=ping");
				SendResultRaw(id, "{}");
				return;
			}
			if (!g_ready) {
				SendError(id, -32002, "Not initialized");
				return;
			}
			if (method == L"tools/list") {
				LogMcpLine(L"I", L"rpc method=tools/list");
				SendResultRaw(id, std::string("{\"tools\":") + CompactJson(kToolsJson) + "}");
				return;
			}
			if (method == L"tools/call") {
				HandleToolCall(id, params);
				return;
			}
			SendError(id, -32601, "Method not found");
		}
		catch (...) {
			SendError(id, -32603, "Internal error");
		}
	}

	int Serve()
	{
		const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
		if (in == INVALID_HANDLE_VALUE || !in) return 1;
		LogMcpLine(L"I", L"session start version=" + VersionString());
		std::string pending;
		char buf[65536];
		for (;;) {
			DWORD got = 0;
			if (!ReadFile(in, buf, sizeof(buf), &got, nullptr) || got == 0) break;
			pending.append(buf, got);
			for (;;) {
				const size_t pos = pending.find('\n');
				if (pos == std::string::npos) break;
				std::string line = pending.substr(0, pos);
				pending.erase(0, pos + 1);
				if (!line.empty() && line.back() == '\r') line.pop_back();
				if (!line.empty()) HandleLine(line);
			}
			if (pending.size() > kMaxLineBytes) {
				pending.clear();
				SendError("null", -32700, "Parse error");
			}
		}
		if (!pending.empty()) {
			if (pending.back() == '\r') pending.pop_back();
			if (!pending.empty()) HandleLine(pending);
		}
		// 客户端关闭了 stdin：把仍在进行的录屏收尾，保证输出文件可播放
		McpRecord::Shutdown();
		LogMcpLine(L"I", L"session end");
		return 0;
	}
}

std::wstring McpServer::ClientConfigJson()
{
	const std::wstring exe = ModulePath();
	JsonObject srv;
	srv.SetNamedValue(L"command", JsonValue::CreateStringValue(winrt::hstring(exe)));
	JsonArray args;
	args.Append(JsonValue::CreateStringValue(L"mcp"));
	srv.SetNamedValue(L"args", args);
	JsonObject servers;
	servers.SetNamedValue(L"snowair", srv);
	JsonObject root;
	root.SetNamedValue(L"mcpServers", servers);
	return root.Stringify().c_str();
}

bool McpServer::CopyTextToClipboard(const std::wstring& text)
{
	if (!Util::openClipboardWithRetry(nullptr)) return false;
	EmptyClipboard();
	const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
	HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
	if (!h) {
		CloseClipboard();
		return false;
	}
	void* dst = GlobalLock(h);
	if (!dst) {
		GlobalFree(h);
		CloseClipboard();
		return false;
	}
	memcpy(dst, text.c_str(), bytes);
	GlobalUnlock(h);
	if (!SetClipboardData(CF_UNICODETEXT, h)) {
		GlobalFree(h);
		CloseClipboard();
		return false;
	}
	CloseClipboard();
	return true;
}

int McpServer::RunCommandLine()
{
	int mode = 0;
	int argc = 0;
	if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
		if (argc >= 3) {
			if (_wcsicmp(argv[2], L"config") == 0) mode = 1;
			else if (_wcsicmp(argv[2], L"tools") == 0) mode = 2;
			else mode = -1;
		}
		LocalFree(argv);
	}
	if (mode < 0) return 2;

	bool apartment = false;
	try {
		winrt::init_apartment(winrt::apartment_type::multi_threaded);
		apartment = true;
	}
	catch (...) {}

	int code = 0;
	if (mode == 0) {
		// 开关关闭时连服务进程都不要常驻：外部客户端即使还保留启动配置，
		// 拉起来的进程也会立刻退出，不会在后台留下一个只拒绝调用的空进程。
		if (McpEnabled()) {
			CreateMarkerWindow();
			g_out = GetStdHandle(STD_OUTPUT_HANDLE);
			if (g_out == INVALID_HANDLE_VALUE || !g_out) {
				code = 1;
			}
			else {
				code = Serve();
			}
			if (g_marker && IsWindow(g_marker)) DestroyWindow(g_marker);
		}
	}
	else {
		HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
		if (out == INVALID_HANDLE_VALUE || !out || GetFileType(out) == FILE_TYPE_UNKNOWN) {
			if (AttachConsole(ATTACH_PARENT_PROCESS)) {
				out = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
					nullptr, OPEN_EXISTING, 0, nullptr);
			}
		}
		g_out = out;
		if (g_out == INVALID_HANDLE_VALUE || !g_out) {
			code = 1;
		}
		else if (mode == 1) {
			std::string text = Utf8(ClientConfigJson());
			text.push_back('\n');
			code = WriteStr(text) ? 0 : 1;
		}
		else {
			std::string text = kToolsJson;
			text.push_back('\n');
			code = WriteStr(text) ? 0 : 1;
		}
	}

	McpAnnotate::Shutdown();
	if (Setting::get()) Setting::disposeMinimal();
	if (apartment) {
		try { winrt::uninit_apartment(); } catch (...) {}
	}
	return code;
}
