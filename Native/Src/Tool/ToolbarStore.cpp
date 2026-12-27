#include "pch.h"
#include <algorithm>
#include "ToolbarStore.h"
#include "IconCodes.h"
#include "../Setting.h"
#include "../Win/SettingTheme.h"

namespace ToolbarStore {

	// ==================== 布局 ====================

	namespace {
		std::vector<std::wstring> splitIds(const std::wstring& s)
		{
			std::vector<std::wstring> out;
			std::wstring cur;
			for (wchar_t c : s) {
				if (c == L',') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
				else cur += c;
			}
			if (!cur.empty()) out.push_back(cur);
			return out;
		}
		std::wstring joinIds(const std::vector<std::wstring>& v)
		{
			std::wstring s;
			for (size_t i = 0; i < v.size(); i++) {
				if (i) s += L",";
				s += v[i];
			}
			return s;
		}
	}

	LayoutState defaultLayout(int kind)
	{
		LayoutState st;
		st.inactive = { L"split-extra" };
		if (kind == 0) {
			// 截图栏（kind=0）：
			//   椭圆已并入「矩形」的属性栏变体，**不再是独立槽位**；橡皮擦是独立槽位。
			st.active = { L"show-cursor", L"rect", L"arrow", L"pen",
				L"text", L"serial-number", L"mosaic", L"eraser", L"split-0", L"undo", L"split-1",
				L"extra", L"fixed", L"ocr", L"translate", L"scroll-screenshot",
				L"save", L"cancel", L"confirm" };
		}
		else if (kind == 1) {
			// 录屏栏（kind=1）：鼠标穿透 ┊ 录制/暂停（**同一个按钮**，
			// 不再是播放/暂停两个）・时长・系统声・麦克风 ┊ 标注… ┊ 动图/保存/取消/确认
			st.active = { L"mouse-through", L"split-3", L"video-play", L"record-time",
				L"video-audio", L"video-mic",
				L"split-0", L"rect", L"arrow", L"pen", L"text",
				L"serial-number", L"mosaic", L"eraser", L"split-1", L"undo", L"split-2",
				L"video-gif", L"save", L"cancel", L"confirm" };
		}
		else if (kind == 2) {
			// 演示画布（kind=2）：椭圆同样并入矩形，不单列；
			// 穿透独立放在最左边，后面跟一个分隔符，与演示工具栏一致
			st.active = { L"mouse-through", L"whiteboard", L"split-4", L"rect", L"arrow", L"pen", L"text",
				L"serial-number", L"mosaic", L"eraser", L"laser-pointer", L"split-0",
				L"undo", L"split-1", L"snapshot", L"extra", L"reset-canvas", L"cancel" };
		}
		else {
			// 贴图栏（kind=3）：椭圆不单列。
			// 识别/翻译**不属于**贴图栏：运行时 isPinHidden() 会把 ocr/translate/long/extra/pin/
			// show-cursor 整体隐藏（识别走贴图右键菜单），列进来只会是点不出东西的死槽位。
			// save 反过来 —— 它在运行时槽位表里，这里必须也有名字，否则会被 kept 规则
			// 强制插到最前、且用户在编辑器里既看不到也移不走。
			st.active = { L"show-border", L"opacity", L"split-0", L"rect", L"arrow",
				L"pen", L"text", L"serial-number", L"mosaic", L"eraser", L"split-1",
				L"undo", L"split-2", L"save", L"cancel", L"confirm" };
		}
		return st;
	}

	LayoutState loadLayout(int kind)
	{
		auto def = defaultLayout(kind);
		LayoutState st;
		std::wstring key = std::to_wstring(kind);
		st.active = splitIds(Setting::get()->getToolStr(L"toolbarLayout", key + L"a", L""));
		if (st.active.empty()) return def;
		st.inactive = splitIds(Setting::get()->getToolStr(L"toolbarLayout", key + L"i", L""));
		if (st.inactive.empty()) st.inactive = { L"split-extra" };
		// 兼容旧配置：ellipse 已并入「矩形」（属性栏里的变体），不再是独立槽位。
		// 旧布局里残留的 ellipse 读进来就清掉，不必让用户点「恢复默认」重置整个布局。
		bool dropped = false;
		auto dropMerged = [&dropped](std::vector<std::wstring>& v) {
			const size_t n = v.size();
			v.erase(std::remove(v.begin(), v.end(), L"ellipse"), v.end());
			if (v.size() != n) dropped = true;
		};
		dropMerged(st.active);
		dropMerged(st.inactive);
		if (st.active.empty()) return def;
		// 兼容旧配置：白板槽位是后加的，旧布局里没有。补在「穿透」右边，
		// 设置页的工具栏编辑器里才看得到它。
		if (kind == 2) {
			auto hasBoard = [&]() {
				return std::find(st.active.begin(), st.active.end(), L"whiteboard") != st.active.end()
					|| std::find(st.inactive.begin(), st.inactive.end(), L"whiteboard") != st.inactive.end();
			};
			if (!hasBoard()) {
				auto it = std::find(st.active.begin(), st.active.end(), L"mouse-through");
				const size_t pos = (it == st.active.end()) ? 0 : (size_t)(it - st.active.begin()) + 1;
				st.active.insert(st.active.begin() + pos, L"whiteboard");
				dropped = true;
			}
			// 屏幕录制槽位也是后加的：旧布局里没有就补在「重置画布」前面
			const bool hasRec = std::find(st.active.begin(), st.active.end(), L"extra") != st.active.end()
				|| std::find(st.inactive.begin(), st.inactive.end(), L"extra") != st.inactive.end();
			if (!hasRec) {
				auto it = std::find(st.active.begin(), st.active.end(), L"reset-canvas");
				const size_t pos = (it == st.active.end()) ? st.active.size() : (size_t)(it - st.active.begin());
				st.active.insert(st.active.begin() + pos, L"extra");
				dropped = true;
			}
			// 快照槽位同样是后加的：补在「屏幕录制」左边（没有录屏就补在「重置画布」前）
			const bool hasSnap = std::find(st.active.begin(), st.active.end(), L"snapshot") != st.active.end()
				|| std::find(st.inactive.begin(), st.inactive.end(), L"snapshot") != st.inactive.end();
			if (!hasSnap) {
				auto it = std::find(st.active.begin(), st.active.end(), L"extra");
				if (it == st.active.end()) it = std::find(st.active.begin(), st.active.end(), L"reset-canvas");
				const size_t pos = (it == st.active.end()) ? st.active.size() : (size_t)(it - st.active.begin());
				st.active.insert(st.active.begin() + pos, L"snapshot");
				dropped = true;
			}
		}
		if (dropped) saveLayout(kind, st);
		return st;
	}

	void saveLayout(int kind, const LayoutState& st)
	{
		std::wstring key = std::to_wstring(kind);
		Setting::get()->setToolStr(L"toolbarLayout", key + L"a", joinIds(st.active));
		Setting::get()->setToolStr(L"toolbarLayout", key + L"i", joinIds(st.inactive));
	}

	bool hasSavedLayout(int kind)
	{
		std::wstring key = std::to_wstring(kind);
		return !Setting::get()->getToolStr(L"toolbarLayout", key + L"a", L"").empty();
	}

	bool isDefault(int kind)
	{
		auto def = defaultLayout(kind);
		auto cur = loadLayout(kind);
		return cur.active == def.active && cur.inactive == def.inactive;
	}

	void restoreDefaults(int kind)
	{
		// 「恢复默认」= 把用户的覆盖项删掉，而不是写一份等于默认的配置：
		// 删掉之后 loadLayout 会回落到 defaultLayout，运行时也会因 hasSavedLayout=false
		// 而继续用工具栏自己的内置默认，两边口径天然一致。
		std::wstring key = std::to_wstring(kind);
		Setting::get()->removeToolKey(L"toolbarLayout", key + L"a");
		Setting::get()->removeToolKey(L"toolbarLayout", key + L"i");
	}

	// ==================== 主题色板 ====================

	namespace {
		Colors g_custom{};
		int g_mode{ 0 };
		bool g_loaded{ false };
	}

	// 顺序：背景 / 停悬 / 图标 / 选中 / 框选
	Colors darkPreset()
	{
		// 与软件主题共用 neutral 深色：popover 底 / accent 悬停 / foreground 图标 + 官方绿
		const auto& p = SettingTheme::kDark;
		return { p.popover, p.accent, p.foreground, p.accentGreen, p.accentGreen };
	}

	Colors lightPreset()
	{
		// 与软件主题共用 neutral 浅色：popover 底 / accent 悬停 / foreground 图标 + 官方绿
		const auto& p = SettingTheme::kLight;
		return { p.popover, p.accent, p.foreground, p.accentGreen, p.accentGreen };
	}

	Colors systemPreset()
	{
		// 读系统深浅色：AppsUseLightTheme=0 深色，否则浅色
		DWORD light = 1;
		HKEY hKey = nullptr;
		if (RegOpenKeyExW(HKEY_CURRENT_USER,
			L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
			0, KEY_READ, &hKey) == ERROR_SUCCESS) {
			DWORD size = sizeof(DWORD);
			RegQueryValueExW(hKey, L"AppsUseLightTheme", nullptr, nullptr,
				reinterpret_cast<LPBYTE>(&light), &size);
			RegCloseKey(hKey);
		}
		return light ? lightPreset() : darkPreset();
	}

	namespace {
		void loadOnce()
		{
			if (g_loaded) return;
			g_loaded = true;
			auto* s = Setting::get();
			g_mode = std::clamp(s->getToolUInt(L"toolbarPalette", L"mode", 0), 0u, 3u);
			auto& c = g_custom;
			// 键名沿用 c0/c1/c3/c4/c5：旧的 c2＝"停悬图标"已并入图标色，不再读取（老配置不丢色）。
			c.primary = s->getToolUInt(L"toolbarPalette", L"c0", darkPreset().primary);
			c.hover = s->getToolUInt(L"toolbarPalette", L"c1", darkPreset().hover);
			c.icon = s->getToolUInt(L"toolbarPalette", L"c3", darkPreset().icon);
			c.accent = s->getToolUInt(L"toolbarPalette", L"c4", darkPreset().accent);
			c.selection = s->getToolUInt(L"toolbarPalette", L"c5", darkPreset().selection);
		}
	}

	int modeId()
	{
		loadOnce();
		return g_mode;
	}

	Colors custom()
	{
		loadOnce();
		return g_custom;
	}

	Colors current()
	{
		loadOnce();
		switch (Mode(g_mode)) {
		case Mode::System: return systemPreset();
		case Mode::Light:  return lightPreset();
		case Mode::Custom: return g_custom;
		case Mode::Dark:
		default:           return darkPreset();
		}
	}

	void setModeId(int id)
	{
		loadOnce();
		if (id < 0 || id > 3) return;
		g_mode = id;
		Setting::get()->setToolUInt(L"toolbarPalette", L"mode", id);
	}

	void applyCustom(const Colors& c, bool persist)
	{
		loadOnce();
		g_mode = 3;
		g_custom = c;
		if (!persist) return;
		auto* s = Setting::get();
		s->setToolUInt(L"toolbarPalette", L"mode", 3);
		s->setToolUInt(L"toolbarPalette", L"c0", c.primary);
		s->setToolUInt(L"toolbarPalette", L"c1", c.hover);
		s->setToolUInt(L"toolbarPalette", L"c3", c.icon);   // c2 为旧的"停悬图标"，不再写入
		s->setToolUInt(L"toolbarPalette", L"c4", c.accent);
		s->setToolUInt(L"toolbarPalette", L"c5", c.selection);
	}

	const wchar_t* slotName(int slot)
	{
		static const wchar_t* names[] = { L"背景", L"停悬", L"图标", L"选中", L"框选" };
		return (slot >= 0 && slot < 5) ? names[slot] : L"";
	}

	std::wstring iconOf(const std::wstring& id)
	{
		if (id == L"show-cursor") return Icon::Cursor;
		if (id == L"rect") return Icon::Rect;
		if (id == L"ellipse") return Icon::Ellipse;
		if (id == L"arrow") return Icon::Arrow;
		if (id == L"pen") return Icon::Pen;
		if (id == L"text") return Icon::Text;
		if (id == L"serial-number") return Icon::Number;
		if (id == L"mosaic") return Icon::Mosaic;
		if (id == L"eraser") return Icon::Eraser;
		if (id == L"undo") return Icon::Undo;
		if (id == L"snapshot") return Icon::Snapshot;
		if (id == L"extra") return Icon::Video;
		if (id == L"fixed") return Icon::Pin;
		if (id == L"ocr") return Icon::Ocr;
		if (id == L"translate") return Icon::Translate;
		if (id == L"scroll-screenshot") return Icon::LongShot;
		if (id == L"save") return Icon::Save;
		if (id == L"cancel") return Icon::Cancel;
		if (id == L"confirm") return Icon::Done;
		if (id == L"video-play") return Icon::Play;   // 录制/暂停同一按钮
		if (id == L"video-pause") return Icon::Pause;
		if (id == L"video-audio") return Icon::Audio;
		if (id == L"video-mic") return Icon::MicOn;
		if (id == L"video-folder") return Icon::Folder;
		if (id == L"video-gif") {
			// 工具栏外观预览里的「录制动图」图标也跟随动图格式选项。
			auto* s = Setting::get();
			return Icon::GifFormat(s ? s->getGifFormat() : 0);
		}
		if (id == L"laser-pointer") return Icon::FadePen;
		if (id == L"reset-canvas") return Icon::Redo;
		if (id == L"mouse-through") return Icon::Cursor;   // 与截图栏「显示光标」同一图标
		if (id == L"whiteboard") return Icon::Board;
		if (id == L"show-border") return Icon::DashRect;
		if (id == L"opacity") return Icon::Opacity;
		return L"";
	}
}
