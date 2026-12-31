#include "pch.h"
#include "WinClipboard.h"
#include "ClipboardPlacement.h"
#include "ClipTagWindow.h"
#include "ClipEmojiData.h"
#include "ShotPreview.h"
#include "ClipPin.h"
#include "WinPin.h"
#include "../Lang.h"
#include "../Util.h"
#include "../ClipboardCategory.h"
#include "../TextInitials.h"
#include "../Tool/DpiUtil.h"
#include "../Tool/IconCodes.h"
#include "../ColorText.h"
#include "../Tool/ToolbarChrome.h"
#include "SettingTheme.h"
#include "SettingWidgets.h"
#include "HotkeyHook.h"
#include "../RunLog.h"
#include "../App.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <cwctype>
#include <filesystem>
#include <imm.h>
#include <limits>
#include <set>

namespace { std::wstring CategoryKey(const std::wstring& name, int builtin);
	int BuiltinFromKey(const std::wstring& key); void SendCtrlV(); }

using Microsoft::WRL::ComPtr;

namespace
{
	// 「呼出剪切板」耗时探针：只有设置环境变量 SNOWAIR_CLIP_PERF=1 才写日志，
	// 用来定位用户反馈的「按了热键要等一下才出来」。日志写到运行日志（Logs）里，
	// 标注 [clip-perf]，不含任何剪贴板正文。
	bool ClipPerfOn()
	{
		static const bool on = []()
		{
			wchar_t buf[16]{};
			const DWORD n = GetEnvironmentVariableW(L"SNOWAIR_CLIP_PERF", buf, 16);
			if (n > 0 && buf[0] != L'0') return true;
			// 提权重启（runas）后的进程不继承调用方的自定义环境变量：也认临时目录里的开关文件。
			wchar_t tmp[MAX_PATH]{};
			const DWORD m = GetTempPathW(MAX_PATH, tmp);
			if (m > 0 && m < MAX_PATH)
			{
				std::error_code ec;
				if (std::filesystem::exists(std::filesystem::path(tmp) / L"SnowAir-clip-perf.on", ec))
					return true;
			}
			return false;
		}();
		return on;
	}

	long long ClipPerfNowUs()
	{
		static const long long freq = []()
		{
			LARGE_INTEGER f{};
			QueryPerformanceFrequency(&f);
			return f.QuadPart > 0 ? f.QuadPart : 1LL;
		}();
		LARGE_INTEGER c{};
		QueryPerformanceCounter(&c);
		return c.QuadPart * 1000000LL / freq;
	}

	void ClipPerf(const wchar_t* fmt, ...)
	{
		if (!ClipPerfOn()) return;
		wchar_t buf[512]{};
		va_list ap;
		va_start(ap, fmt);
		_vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
		va_end(ap);
		RunLog::info(std::wstring(L"[clip-perf] ") + buf);
	}

	struct ClipPerfScope
	{
		const wchar_t* name;
		long long start;
		explicit ClipPerfScope(const wchar_t* n) : name(n), start(ClipPerfOn() ? ClipPerfNowUs() : 0) {}
		~ClipPerfScope()
		{
			if (start) ClipPerf(L"%s=%lldus", name, ClipPerfNowUs() - start);
		}
	};
}

namespace

{
	std::unique_ptr<WinClipboard> gClip;
	unsigned long long gClipUid{ 0 };
	bool gQuitHooked{ false };

	// 面板打开后，键盘钩子会把可打印按键当成搜索输入。若这个键正好是
	// 「呼出剪切板」的全局热键（尤其是单键），必须放行，否则第二次按下会被
	// 面板自己吞掉，全局热键收不到，面板就关不掉。
	bool isClipboardToggleKey(UINT vk, unsigned live)
	{
		auto* s = Setting::get();
		if (!s) return false;
		std::wstring chord = s->getShortcutKey(L"open_clipboard");
		if (chord.empty()) return false;
		std::wstring lower = chord;
		std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
		unsigned mods = 0;
		UINT key = 0;
		for (auto& part : Ling::Util::splitStr(lower, L'+'))
		{
			if (part.empty()) continue;
			if (part == L"ctrl") mods |= MOD_CONTROL;
			else if (part == L"alt") mods |= MOD_ALT;
			else if (part == L"shift") mods |= MOD_SHIFT;
			else if (part == L"win" || part == L"lwin" || part == L"rwin") mods |= MOD_WIN;
			else key = Ling::Util::strToKey(part);
		}
		if (key != vk) return false;
		return mods == live;
	}

	// 分类胶囊是否只有一个字形（汉字 / 字母 / 单个 Emoji）：这种宽度应等于高度，呈方形。
	bool categorySingleGlyph(const std::wstring& s)
	{
		int glyphs = 0;
		for (size_t i = 0; i < s.size();)
		{
			const wchar_t c = s[i];
			const unsigned cp = static_cast<unsigned>(c);
			if (cp == 0x200D) { ++i; continue; }                 // ZWJ
			if (cp >= 0xFE00 && cp <= 0xFE0F) { ++i; continue; } // variation selector
			if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.size())
			{
				const wchar_t lo = s[i + 1];
				if (lo >= 0xDC00 && lo <= 0xDFFF) i += 2;
				else ++i;
			}
			else ++i;
			if (++glyphs > 1) return false;
		}
		return glyphs == 1;
	}

	// 面板尺寸与间距（逻辑像素，绘制时统一 × dpi）。
	constexpr float kPanelW{ 360.f };
	constexpr float kPanelH{ 520.f };
	// 自适应托边：最小窗口、单栏最小宽（再宽就加一栏）、头部并成一行的宽度。
	constexpr float kMinPanelW{ 320.f };
	constexpr float kMinPanelH{ 280.f };
	constexpr float kMinCardW{ 280.f };
	constexpr float kHeaderMergeW{ 872.f };   // 恰好是三栏出现的宽度（852 内容宽 + 20 内边距）
	constexpr float kHeaderSearchMinW{ 240.f };
	constexpr float kHeaderSearchMaxW{ 380.f };
	constexpr float kEdgeGrab{ 4.f };         // 拖边命中带宽（逻辑像素）
	constexpr float kPad{ 10.f };
	constexpr float kTitleH{ 40.f };
	constexpr float kSearchTop{ kTitleH + 8.f };
	constexpr float kTitleButton{ 26.f };
	constexpr float kTitleButtonGap{ 6.f };
	constexpr float kSearchH{ 32.f };
	constexpr float kSearchGap{ 10.f };
	constexpr float kFilterW{ 32.f };
	constexpr float kFilterGap{ 8.f };
	constexpr float kChipH{ 26.f };
	constexpr float kChipGap{ 5.f };
	constexpr float kListGap{ 10.f };
	constexpr float kCardGap{ 6.f };
	constexpr float kCardPadX{ 10.f };
	constexpr float kCardRadius{ 8.f };
	constexpr float kCardHeaderTop{ 10.f };
	constexpr float kCardHeaderH{ 20.f };
	// 正文上下留白：日期那一行有 20px 的按钮高度、日期字本身只有 11px，标签行又是带底色的胶囊，
	// 所以画面上看着等距的是 2 / 12（正文盒到上方日期盒 2、到下方胶囊 12）。
	constexpr float kCardHeaderGap{ 2.f };    // 日期行 → 正文
	constexpr float kCardTagGap{ 12.f };      // 正文 → 标签行
	// 正文行距固定 18px（DWRITE_LINE_SPACING_METHOD_UNIFORM）：微软雅黑自然行距 17.2，
	// 但遇到 ☑ / emoji 这类回退字形会被撑到 17.4+，同一张卡片里行距就会一宽一窄。
	constexpr float kCardLineSpacing{ 18.f };
	constexpr float kPartGap{ 6.f };          // 图文卡：左侧图片列与右侧文字列的间距
	constexpr float kPartTextGap{ 2.f };      // 图文卡：右侧多段文字之间的间距
	constexpr float kCardTagH{ 16.f };
	constexpr float kCardBottomPad{ 10.f };
	// 卡高 = 顶部 10 + 日期 20 + 正文上留白 + 正文实测高 + 正文下留白 + 标签 16 + 底部 10
	constexpr float kCardBaseH{ kCardHeaderTop + kCardHeaderH + kCardHeaderGap
		+ kCardTagGap + kCardTagH + kCardBottomPad };   // 70（与信封气泡一致）
	constexpr float kFilesContentH{ 44.f };   // 与贴屏的文件行同高（36 图标槽 + 上下各 4）
	// 一次复制多项文件/图片：逐行显示小缩略图或系统图标 + 文件名；超过上限时追加数量提示。
	constexpr float kMultiFileRowH{ 44.f };
	constexpr float kMultiFileRowGap{ 6.f };
	constexpr float kMultiFileMoreH{ 18.f };
	constexpr float kMultiFileTextGap{ 10.f };
	constexpr size_t kMultiFileLimit{ 8 };
	constexpr float kColorContentH{ 44.f };   // 色值卡：色块 + HEX/RGB 两行，同贴屏色值行
	constexpr int kCardMaxLines{ 3 };
	constexpr float kPanelRadius{ 12.f };
	constexpr float kThumbW{ 220.f };      // 卡片里图片预览的最大宽/高（逻辑像素）
	constexpr float kThumbH{ 200.f };
	constexpr float kThumbRadius{ 5.f };   // 卡片里图片预览的小圆角
	constexpr float kActionSize{ 20.f };
	constexpr float kActionGap{ 4.f };
	constexpr int kQueryCap{ 128 };
	constexpr int kPreviewCap{ 320 };
	// 轻量分页每行最多读回多少个正文字符：卡片只画前三行（kPreviewCap 320 字已足够），
	// 色值判定要 ≤64 字全文，链接 / 长文在 SQL 里另存 textKind，不靠这段前缀猜。
	constexpr size_t kPreviewLoadChars{ 480 };
	// 搜索输入防抖：连打 / 输入法组字时每按一键就查一次库、重建整张列表（图片条目还要读文件头），
	// 条目一多面板就会卡住甚至被系统标成「未响应」。停手 kSearchDelayMs 再查，中间只取最后一次。
	constexpr UINT kSearchTimerId{ 12 };
	constexpr UINT kSearchDelayMs{ 160 };
	// 过期清理被推到首帧之后（保留天数到点后的第一次呼出可能整表读写），不挡呼出。
	constexpr UINT kPruneTimerId{ 13 };
	// 停悬预览与面板之间的间距：24 逻辑像素，实际物理间距 = 24 × DPI。
	// 图片 / 文字 / 文件共用同一个值、同一侧摆放（见 WinClipboard::UpdateHoverPreview +
	// ShotPreviewWindow 的 gapPx()）；任何类型都不许单独加偏移。
	constexpr float kHoverPreviewGap{ 24.f };

	// 文本大小：按 UTF-8 字节数（和复制出去的内容一致），<1KB 显示 B，之后 KB / MB
	std::wstring FormatByteSize(unsigned long long bytes)
	{
		wchar_t buf[32]{};
		if (bytes < 1024)
			swprintf_s(buf, L"%llu B", bytes);
		else if (bytes < 1024 * 1024)
			swprintf_s(buf, L"%.1f KB", static_cast<double>(bytes) / 1024.0);
		else
			swprintf_s(buf, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
		return buf;
	}
	std::wstring FormatTextByteSize(const std::wstring& text)
	{
		if (text.empty()) return {};
		const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(),
			static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
		return FormatByteSize(n > 0 ? static_cast<unsigned long long>(n) : 0ULL);
	}
	// 「刚复制过」的卡片高亮时长与定时器 id（复制按钮不收起面板；
	// 点卡片内容输出后会先让这圈绿描边走完，再自动收面板）。
	constexpr UINT kCopiedTimerId{ 7 };
	constexpr UINT kCopiedFlashMs{ 300 };    // 绿描边总时长：快速一闪就收
	// 方向键选中：卡片保持 1px 实心绿边；最后一次按键 1.2 秒后自动退出方向选择。
	constexpr UINT kKeyboardSelTimerId{ 14 };
	constexpr UINT kKeyboardSelIdleMs{ 1200 };
	// 绿描边的缓入缓出：50ms 渐显 + 保持 + 100ms 渐隐，用 16ms 的节拍器重绘
	constexpr UINT kFlashTickId{ 10 };
	constexpr UINT kFlashTickMs{ 16 };
	constexpr double kFlashInMs{ 50.0 };
	constexpr double kFlashOutMs{ 100.0 };
	// 点卡片后延迟一点再发 Ctrl+V：SetForegroundWindow 是异步的，立刻发可能打到面板自己。
	constexpr UINT kPasteTimerId{ 8 };
	constexpr UINT kPasteDelayMs{ 80 };
	// 点卡片内容输出后延迟收起面板：与绿描边总时长一致，先让提示走完再收。
	// 固定面板（pinned_）不排这个定时器。
	constexpr UINT kOutputCloseTimerId{ 11 };
	constexpr UINT kOutputCloseDelayMs{ kCopiedFlashMs };
	// 点标签编辑窗外面：只收编辑窗，面板保留；目标窗口激活带来的面板 onBlur
	// 在这段时间内忽略。
	constexpr ULONGLONG kEditorDismissBlurGraceMs{ 300 };
	// 浮层淡入淡出：根 Visual 的 Opacity 只分 2 步走完（8ms/步，WM_TIMER 实际约 15.6ms 一拍），
	// 一进一出都在 30ms 量级：快到基本察觉不到等待，只是避免硬切那一下闪。
	constexpr UINT kFadeTimerId{ 9 };
	constexpr UINT kFadeStepMs{ 8 };
	constexpr int kFadeSteps{ 2 };
	// 分类弹窗的图标选择层：7 列、4 行可视；禁止/无图标格子排第一个
	constexpr int kEmojiCols{ 7 };
	constexpr float kEmojiCell{ 38.f };
	constexpr float kEmojiGap{ 2.f };
	constexpr float kEmojiHeaderH{ 22.f };
	constexpr float kEmojiViewRows{ 4.f };
	constexpr float kModalSwitchH{ 18.f };   // 标题右侧「显示标题」开关的逻辑高度（设置页是 24）

	float ChipTopLogical() { return kSearchTop + kSearchH + kSearchGap; }
	float ListTopLogical() { return ChipTopLogical() + kChipH + kListGap; }

	uint32_t CardBgColor()
	{
		// 浮层底是 #262626 深色时，卡片要比它更深一档（neutral900 #171717），
		// 不是反过来让卡片比面板更亮；浅色仍用 neutral100 #F5F5F5。
		return SettingTheme::isDark() ? SettingTheme::card : SettingTheme::secondary;
	}
	uint32_t SearchBgColor()
	{
		// 搜索框和卡片同属内嵌层：深色 neutral900 #171717 / 浅色 neutral100 #F5F5F5。
		return SettingTheme::isDark() ? SettingTheme::card : SettingTheme::accent;
	}
	uint32_t ChipSelectedColor()
	{
		return SettingTheme::contentBorderHover; // 比悬停强一档：浅 #D4D4D4 / 深 #404040
	}
	uint32_t ChipHoverColor()
	{
		// 悬停必须同时和「卡片底」「标签常态底」拉开，不能用和卡片同色的 #F5F5F5。
		// 取 neutral 的中灰档：浅色 #D4D4D4（比卡片 #F5F5F5、标签 #E7E4E4 都深），
		// 深色 #525252（比卡片 #171717、标签 #333333 都亮）。
		return SettingTheme::isDark() ? SettingTheme::chart3 : SettingTheme::chart1;
	}
	uint32_t TagBgColor()
	{
		// 旧版标签胶囊的底色比卡片更明显：深色 neutral #333333 / 浅色 #E7E4E4。
		return SettingTheme::sidebarBorder;
	}

	std::wstring PreviewText(const std::wstring& text)
	{
		// 卡片正文最多显示 3 行：真实换行必须保留（代码 / 列表 / 分段文字按原结构显示），
		// 而不是将 \n 替换为空格，导致所有行连成一段。制表符按 4 列展开，保留缩进。
		std::wstring out;
		out.reserve(std::min<size_t>(text.size(), kPreviewCap));
		int column = 0;
		for (size_t i = 0; i < text.size(); )
		{
			if (out.size() >= static_cast<size_t>(kPreviewCap)) break;
			wchar_t ch = text[i++];
			if (ch == L'\r')
			{
				if (i < text.size() && text[i] == L'\n') ++i;
				ch = L'\n';
			}
			if (ch == L'\t')
			{
				int spaces = 4 - column % 4;
				while (spaces-- > 0 && out.size() < static_cast<size_t>(kPreviewCap))
				{
					out.push_back(L' ');
					++column;
				}
				continue;
			}
			out.push_back(ch);
			if (ch == L'\n') column = 0;
			else ++column;
		}
		// 末尾换行只是行终止符，不要因此在小小卡片里多出一条空行。
		while (!out.empty() && out.back() == L'\n') out.pop_back();
		return out;
	}

	// 给前台窗口补一次 Ctrl+V：点卡片 = 直接把这条内容贴进对方输入栏（不是只放剪贴板）。
	// 合成出来的按键会被本面板的 WH_KEYBOARD_LL 看到，但带 Ctrl 的组合键一律放行（见 HandleCapturedKey）。
	void SendCtrlV()
	{
		INPUT inputs[4]{};
		inputs[0].type = INPUT_KEYBOARD;
		inputs[0].ki.wVk = VK_CONTROL;
		inputs[1].type = INPUT_KEYBOARD;
		inputs[1].ki.wVk = 'V';
		inputs[2].type = INPUT_KEYBOARD;
		inputs[2].ki.wVk = 'V';
		inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
		inputs[3].type = INPUT_KEYBOARD;
		inputs[3].ki.wVk = VK_CONTROL;
		inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
		SendInput(4, inputs, sizeof(INPUT));
	}

	// 图文卡的第二次粘贴放到后台定时器里：面板正常收起后，再把剪贴板换成另一部分
	// 补发一次 Ctrl+V，界面上只看到一次点击/一次绿闪。顺序按最初复制时的顺序。
	constexpr UINT_PTR kSecondPasteTimerId{ 0x5A2C };
	// 第一次 Ctrl+V 发出去后很快补第二次，整体粘贴观感与普通卡片基本一致。
	constexpr UINT kSecondPasteGapMs{ 80 };
	struct SecondPasteStep
	{
		int part{ 0 };   // 1 = 文字，2 = 图片
		std::wstring text;
		std::wstring imagePath;
	};
	struct SecondPasteState
	{
		std::vector<SecondPasteStep> steps;
		size_t next{ 0 };
		std::wstring clipboardId;
		bool clipboard{ false };
		HWND target{ nullptr };
		bool active{ false };
	};
	SecondPasteState gSecondPaste;

	void CancelSecondPaste()
	{
		if (!gSecondPaste.active) return;
		KillTimer(nullptr, kSecondPasteTimerId);
		gSecondPaste = SecondPasteState{};
	}

	VOID CALLBACK SecondPasteProc(HWND, UINT, UINT_PTR id, DWORD)
	{
		KillTimer(nullptr, id);
		SecondPasteState st = std::move(gSecondPaste);
		gSecondPaste = SecondPasteState{};
		if (!st.active) return;
		// 期间用户切走了窗口：不把迟到的内容贴到别的程序里
		if (st.target && GetForegroundWindow() != st.target) return;
		if (st.next >= st.steps.size()) return;
		const auto& step = st.steps[st.next];
		auto* setting = Setting::get();
		if (step.part == 1)
		{
			if (step.text.empty()) return;
			Ling::Util::setTextToClipboard(step.text);
			if (setting)
			{
				setting->markOwnClipboardWrite();
				if (st.clipboard && !st.clipboardId.empty())
					setting->touchClipboardItem(st.clipboardId);
			}
		}
		else if (step.part == 2)
		{
			auto [w, h, pixels] = Util::loadImagePixels(step.imagePath);
			if (w <= 0 || h <= 0 || pixels.empty()) return;
			if (!Util::saveToClipboard(w, h, pixels.data())) return;
			if (setting && st.clipboard && !st.clipboardId.empty())
				setting->touchClipboardItem(st.clipboardId);
		}
		else return;
		SendCtrlV();
		++st.next;
		if (st.next < st.steps.size())
		{
			if (SetTimer(nullptr, kSecondPasteTimerId, kSecondPasteGapMs, SecondPasteProc))
			{
				st.active = true;
				gSecondPaste = std::move(st);
			}
		}
	}

	void StartSecondPasteSteps(std::vector<SecondPasteStep> steps,
		const std::wstring& clipboardId, bool clipboard)
	{
		if (steps.empty()) return;
		CancelSecondPaste();
		SecondPasteState st;
		st.steps = std::move(steps);
		st.clipboardId = clipboardId;
		st.clipboard = clipboard;
		st.active = true;
		st.next = 0;
		st.target = GetForegroundWindow();
		gSecondPaste = std::move(st);
		if (!SetTimer(nullptr, kSecondPasteTimerId, kSecondPasteGapMs, SecondPasteProc))
			gSecondPaste = SecondPasteState{};
	}

	std::wstring FormatWhen(long long ms)
	{
		if (ms <= 0) return L"";
		const time_t tt = static_cast<time_t>(ms / 1000);
		struct tm local{};
		localtime_s(&local, &tt);
		const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::system_clock::now().time_since_epoch()).count();
		const time_t nowTt = static_cast<time_t>(nowMs / 1000);
		struct tm now{};
		localtime_s(&now, &nowTt);

		wchar_t buf[64]{};
		if (local.tm_year == now.tm_year && local.tm_yday == now.tm_yday)
			wcsftime(buf, 64, L"%H:%M", &local);
		else if (local.tm_year == now.tm_year)
			wcsftime(buf, 64, L"%m-%d %H:%M", &local);
		else
			wcsftime(buf, 64, L"%Y-%m-%d", &local);
		return buf;
	}

	std::wstring FileNameOf(const wchar_t* path)
	{
		if (!path || !*path) return L"";
		return std::filesystem::path(path).filename().wstring();
	}

	std::wstring ParentNameOf(const wchar_t* path)
	{
		if (!path || !*path) return L"";
		auto parent = std::filesystem::path(path).parent_path();
		std::wstring name = parent.filename().wstring();
		return name.empty() ? parent.wstring() : name;
	}

	std::wstring FmtOne(const wchar_t* key, const std::wstring& value)
	{
		std::wstring fmt = Lang::get(key);
		const auto pos = fmt.find(L"%1");
		if (pos != std::wstring::npos) fmt.replace(pos, 2, value);
		return fmt;
	}

	std::wstring FmtTwo(const wchar_t* key, const std::wstring& a, const std::wstring& b)
	{
		std::wstring fmt = Lang::get(key);
		const auto p1 = fmt.find(L"%1");
		if (p1 != std::wstring::npos) fmt.replace(p1, 2, a);
		const auto p2 = fmt.find(L"%2");
		if (p2 != std::wstring::npos) fmt.replace(p2, 2, b);
		return fmt;
	}

	// 内置分类的默认名（语言资源 key）。id 与 Category::builtin 一致。
	const wchar_t* BuiltinLangKey(int builtin)
	{
		switch (builtin)
		{
		case 0: return L"setting.historyTabAll";
		case 1: return L"setting.historyTabShots";
		case 2: return L"setting.tagText";
		case 3: return L"setting.tagImage";
		case 4: return L"setting.tagFile";
		case 5: return L"setting.historyTabRecord";
		case 6: return L"setting.historyTabOther";
		case 7: return L"setting.historyTabPin";
		case 8: return L"setting.favorite";
		case 9: return L"setting.tagColor";
		case 10: return L"setting.tagLink";
		default: return L"";
		}
	}

	// 历史条目的来源 → 卡片类型标签。文案与历史记录页的 sourceLabel 完全一致：
	// 截图 / 长截图 / 屏幕录制 / 贴图 / 截取全屏 / 焦点窗口 / 自动保存。
	std::wstring SourceTypeTag(const std::wstring& src)
	{
		if (src == L"fullscreen") return Lang::get(L"setting.srcFullscreen");
		if (src == L"focused") return Lang::get(L"setting.srcFocused");
		if (src == L"long") return Lang::get(L"setting.srcLong");
		if (src == L"record") return Lang::get(L"setting.srcRecord");
		if (src == L"autosave") return Lang::get(L"setting.srcAutoSave");
		if (src == L"pin") return Lang::get(L"setting.historyTabPin");
		if (src == L"clipboard") return Lang::get(L"setting.historyTabClipboard");
		return Lang::get(L"setting.srcCapture");
	}

	bool PtInRectF(const D2D1_RECT_F& r, POINT p)
	{
		return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom;
	}

	ComPtr<IWICImagingFactory> WicFactory()
	{
		static ComPtr<IWICImagingFactory> factory;
		if (!factory)
		{
			if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
				IID_PPV_ARGS(factory.GetAddressOf()))))
				factory.Reset();
		}
		return factory;
	}

	bool IsModifierOnly(UINT vk)
	{
		switch (vk)
		{
		case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT:
		case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
		case VK_MENU: case VK_LMENU: case VK_RMENU:
		case VK_LWIN: case VK_RWIN:
		case VK_CAPITAL:
			return true;
		default:
			return false;
		}
	}
}
// 悬停提示气泡：独立置顶小窗（不抢焦点、鼠标穿透），外壳与设置页「?」提示同一套
// （ToolbarChrome::paintPropBubble）。做成独立窗口，提示才不会被 360×520 的面板边界裁掉。
class ClipTipWindow : public Ling::WinBase
{
public:
	explicit ClipTipWindow(float ownerDpi)
	{
		dpi = ownerDpi > 0.f ? ownerDpi : 1.f;
		createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT,
			WS_POPUP);
	}
	~ClipTipWindow()
	{
		// WinBase 析构不销毁 HWND：不关就留一个幽灵窗
		if (hwnd) { close(); hwnd = nullptr; }
	}

	void showTip(const std::wstring& text, const RECT& anchor)
	{
		if (!hwnd || !label_) return;
		const float d = dpi > 0.f ? dpi : 1.f;
		constexpr float padX = 12.f;
		constexpr float padY = 8.f;
		constexpr float maxW = 300.f;
		constexpr float gap = 4.f;
		const float caret = ToolbarTheme::caretSize;

		float textW = 1.f;
		float textH = SettingTheme::fontSm;
		if (auto natural = Ling::D2D::makeTextLayout(text, SettingTheme::fontSm * d))
		{
			DWRITE_TEXT_METRICS m{};
			if (SUCCEEDED(natural->GetMetrics(&m)))
				textW = (std::min)(maxW, (std::max)(1.f, m.width / d));
		}
		if (auto wrapped = Ling::D2D::makeTextLayout(text, SettingTheme::fontSm * d, maxW * d, 4000.f))
		{
			DWRITE_TEXT_METRICS m{};
			if (SUCCEEDED(wrapped->GetMetrics(&m)))
				textH = (std::max)(1.f, m.height / d);
		}
		const float boxW = std::ceil(textW + padX * 2.f);
		const float boxH = std::ceil(textH + padY * 2.f + caret);

		MONITORINFO mi{ sizeof(MONITORINFO) };
		const HMONITOR mon = MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST);
		if (mon) GetMonitorInfoW(mon, &mi);
		// 默认往上弹（标题栏按钮的气泡正好落在面板外面，不挡搜索框）；
		// 上方放不下再翻到下方，两边都放不下时选空间大的一侧。
		const float need = (gap + boxH) * d;
		const float spaceAbove = anchor.top - (float)mi.rcWork.top;
		const float spaceBelow = (float)mi.rcWork.bottom - anchor.bottom;
		const bool above = (spaceAbove >= need) || (spaceBelow < need && spaceAbove > spaceBelow);
		const bool below = !above;
		float x = (anchor.left + anchor.right) * 0.5f - boxW * d * 0.5f;
		const float minX = (float)mi.rcWork.left + 4.f;
		const float maxX = (float)mi.rcWork.right - 4.f - boxW * d;
		if (maxX > minX) x = std::clamp(x, minX, maxX);
		const float y = below ? (anchor.bottom + gap * d) : (anchor.top - gap * d - boxH * d);

		label_->setText(text);
		tipDown_ = !below;   // 气泡在下方 → 尖端朝上（tipDown=false）
		if (content_)
			content_->setPadding(padX, below ? padY + caret : padY, padX, below ? padY : padY + caret);
		setSize(boxW, boxH);
		setPosition((int)std::lround(x), (int)std::lround(y));
		layout();
		ShowWindow(hwnd, SW_SHOWNOACTIVATE);
		SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
	}

	void hideTip()
	{
		if (hwnd) ShowWindow(hwnd, SW_HIDE);
	}

	void refreshTheme()
	{
		// 主题切换后，已建好的提示气泡也换成新主题的前景 / 背景色。
		const uint32_t bg = SettingTheme::primary;
		const uint32_t fg = SettingTheme::primaryForeground;
		if (brushBg_)
			brushBg_->SetColor(Ling::Color(bg).getD2DColor());
		if (label_) label_->setColor(Ling::Color(fg));
		refresh();
	}

protected:
	void onCreated() override
	{
		const uint32_t bg = SettingTheme::primary;            // 浅色 #171717 / 深色 #E5E5E5
		const uint32_t fg = SettingTheme::primaryForeground;  // 浅色 #FAFAFA / 深色 #171717
		if (auto* d2d = Ling::D2D::get())
		{
			if (d2d->deviceContext)
				d2d->deviceContext->CreateSolidColorBrush(
					Ling::Color(bg).getD2DColor(), brushBg_.GetAddressOf());
		}
		body->setBg(0);
		canvas_ = body->makeChild<Ling::Canvas>();
		canvas_->setPositionType(Ling::Position::Absolute);
		canvas_->setSizePercent(100.f, 100.f);
		content_ = body->makeChild<Ling::Node>();
		content_->setPositionType(Ling::Position::Absolute);
		content_->setPosition(Ling::Edge::Left, 0.f);
		content_->setPosition(Ling::Edge::Right, 0.f);
		content_->setFlexDirection(Ling::FlexDirection::Column);
		content_->setAlignItems(Ling::Align::Center);
		content_->setJustifyContent(Ling::Justify::Center);
		content_->setPadding(12.f, 8.f, 12.f, 8.f);
		label_ = content_->makeChild<Ling::Label>();
		label_->setWidthPercent(100.f);
		label_->setFontSize(SettingTheme::fontSm);
		label_->setColor(Ling::Color(fg));
	}

	void layout() override
	{
		Ling::WinBase::layout();
		if (!canvas_ || !brushBg_) return;
		auto ctx = canvas_->startPaint();
		if (!ctx) return;
		ctx->Clear(0);
		ToolbarChrome::paintPropBubble(ctx, w, h, dpi, brushBg_.Get(), w * 0.5f, tipDown_, 0.f);
		canvas_->finishPaint();
	}

private:
	Ling::Canvas* canvas_{ nullptr };
	Ling::Node* content_{ nullptr };
	Ling::Label* label_{ nullptr };
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushBg_;
	bool tipDown_{ false };
};


HHOOK WinClipboard::keyHook_{ nullptr };
HHOOK WinClipboard::mouseHook_{ nullptr };
WinClipboard* WinClipboard::hookOwner_{ nullptr };

// ========================================================================
//  生命周期
// ========================================================================

WinClipboard::WinClipboard() : Ling::WinBase()
{
	ClipPerfScope ctorScope(L"ctor.total");
	uid_ = ++gClipUid;
	title = L"SnowAir 剪切板";
	POINT pt{};
	GetCursorPos(&pt);
	dpi = DpiUtil::dpiForPoint(pt);
	if (dpi <= 0.f) dpi = 1.f;
	SettingTheme::apply(Setting::get() ? Setting::get()->getAppTheme() : 0);
	// hwnd 还不存在：这里只把物理尺寸记下来，CreateWindowEx 直接用
	setSize(kPanelW, kPanelH);
	long long createTick = ClipPerfOn() ? ClipPerfNowUs() : 0;
	createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP);
	if (createTick) { const long long n = ClipPerfNowUs(); ClipPerf(L"ctor.createWindow=%lldus", n - createTick); createTick = n; }
	disableWinAnimation();
	disableBorderRadius();
	if (createTick) { const long long n = ClipPerfNowUs(); ClipPerf(L"ctor.afterCreate=%lldus", n - createTick); createTick = n; }
	// 新剪切板内容通知：窗口两端的订阅/退订只在这里做，Open/Close 不再重复挂。
	if (auto* setting = Setting::get())
	{
		clipboardContentToken_ = setting->clipboardContentAdded.add([this]()
		{
			OnClipboardContentAdded();
		});
		clipboardContentSubscribed_ = true;
	}
	if (createTick) ClipPerf(L"ctor.subscribe=%lldus", ClipPerfNowUs() - createTick);
}

WinClipboard::~WinClipboard()
{
	if (clipboardContentSubscribed_)
	{
		clipboardContentSubscribed_ = false;
		if (auto* setting = Setting::get())
			setting->clipboardContentAdded.remove(clipboardContentToken_);
	}
	if (hoverPreview_) hoverPreview_.reset();
	if (tip_) tip_.reset();
	UninstallHooks();
	if (hwnd && IsWindow(hwnd))
	{
		DestroyWindow(hwnd);
		hwnd = nullptr;
	}
}

void WinClipboard::onCreated()
{
	ClipPerfScope createdScope(L"onCreated.total");
	long long createdTick = ClipPerfOn() ? ClipPerfNowUs() : 0;
	auto markCreated = [&](const wchar_t* label)
	{
		if (!createdTick) return;
		const long long now = ClipPerfNowUs();
		ClipPerf(L"onCreated.%s=%lldus", label, now - createdTick);
		createdTick = now;
	};
	body->setBg(0);

	canvas_ = body->makeChild<Ling::Canvas>();
	canvas_->setPositionType(Ling::Position::Absolute);
	canvas_->setSizePercent(100.f, 100.f);
	markCreated(L"canvas");

	// 键盘派发先于 TextBox 订阅：
	//   · 输入法正在组字时 Enter 让给输入法（上屏），面板不动；
	//   · 分类设置打开时 Esc/Enter 退回列表；
	//   · 其余情况 Enter = 复制选中项并关闭。
	onKeyDown.add([this](UINT vk)
	{
		// 删除分类确认：Esc 取消、Enter 确认
		if (categoryDeleteIndex_ >= 0)
		{
			if (vk == VK_ESCAPE) CancelDeleteCategory();
			else if (vk == VK_RETURN)
			{
				const int index = categoryDeleteIndex_;
				CancelDeleteCategory();
				DeleteCategory(index);
			}
			return;
		}
		if (modalKind_ != ModalKind::None)
		{
			if (IsImeComposing()) return;
			if (vk == VK_RETURN) { if (!modalEmojiOpen_) SaveModal(); }
			else if (vk == VK_ESCAPE)
			{
				if (modalEmojiOpen_)
				{
					modalEmojiOpen_ = false;
					LayoutModal();
					refresh();
				}
				else CloseModal(false);
			}
			return;
		}
		if (settingsOpen_)
		{
			if (vk == VK_ESCAPE || vk == VK_RETURN) ToggleCategorySettings();
			return;
		}
		// 打开面板时不预置光标；第一次输入键再把焦点交给搜索框。
		// 同一次 onKeyDown 还会继续派发给后订阅的 TextBox（退格等编辑键不会丢），
		// 字符则由随后的 WM_CHAR 落到已聚焦的搜索框里。
		if (search_ && !search_->isFocused() && !TagEditorOpen()) {
			const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
			const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
			const bool win = ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) != 0;
			bool textKey = !(ctrl || alt || win);
			if (textKey) {
				switch (vk) {
				case VK_ESCAPE: case VK_RETURN: case VK_TAB:
				case VK_UP: case VK_DOWN: case VK_PRIOR: case VK_NEXT:
				case VK_HOME: case VK_END:
				case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT:
				case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
				case VK_MENU: case VK_LMENU: case VK_RMENU:
				case VK_LWIN: case VK_RWIN: case VK_CAPITAL:
				case VK_NUMLOCK: case VK_SCROLL: case VK_SNAPSHOT: case VK_PAUSE:
					textKey = false;
					break;
				default:
					if (vk >= VK_F1 && vk <= VK_F24) textKey = false;
					break;
				}
			}
			if (textKey) ActivateForInput(true);
		}
		// 面板激活后键盘走真实窗口消息（未激活时是 HandleCapturedKey 那条钩子路径），
		// 列表导航键要在这里补上；输入法组字时不抢方向键，候选框要用。
		// 不要求搜索框已聚焦：打开面板时故意不预置光标，方向键仍要能选列表。
		if (search_ && !IsImeComposing())
		{
			const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
			switch (vk)
			{
			case VK_UP:
				if (alt) MoveInternalSelection(-1); else MoveSelection(-1);
				return;
			case VK_DOWN:
				if (alt) MoveInternalSelection(1); else MoveSelection(1);
				return;
			case VK_PRIOR: MoveSelection(-5); return;
			case VK_NEXT: MoveSelection(5); return;
			case VK_HOME:
				SetKeyboardSelection(0);
				return;
			case VK_END:
				SetKeyboardSelection(static_cast<int>(shown_.size()) - 1);
				return;
			default:
				break;
			}
		}
		if (vk == VK_RETURN)
		{
			if (IsImeComposing()) return;
			PasteSelected();
			return;
		}
		if (vk == VK_ESCAPE)
		{
			// 输入法正在组字时，Esc 先取消组字，不要在这一下就把面板关掉。
			if (!IsImeComposing()) RequestClose(true);
		}
	});

	// 打开面板时搜索框故意不聚焦（保留占位文字）；中文输入的第一下可能直接以
	// IME 组字到来、不经过 onKeyDown，这里再补一次聚焦。
	onIME.add([this]() {
		if (search_ && !search_->isFocused() && modalKind_ == ModalKind::None
			&& !settingsOpen_ && !TagEditorOpen())
			search_->focus();
	});

	// 搜索框点击的窗口激活必须抢在 search_ 构造之前订阅：
	// TextBox 在构造时就订阅了 onMouseDown，同一次按下里它会先 focus() → SetFocus(win->hwnd)。
	// 面板是用 SW_SHOWNOACTIVATE 弹出的 WS_EX_NOACTIVATE 浮层，进程还没有前台权限时，
	// 这个焦点会被系统在同一拍里收回 → WM_KILLFOCUS → onBlur → 面板被直接收掉
	// （症状：未固定时第一次点搜索框，整个面板消失；先固定再取消固定就正常）。
	// 这里先订阅一次，命中搜索框时先把窗口真正激活（同时设置失焦豁免），
	// TextBox 随后再取焦点才是稳定的。
	onMouseDown.add([this](POINT pos, bool right)
	{
		if (right || settingsOpen_) return;
		if (modalKind_ != ModalKind::None || TagEditorOpen() || categoryDeleteIndex_ >= 0) return;
		if (PtInRectF(searchRect_, pos)) ActivateForInput();
	});
	markCreated(L"eventsBeforeSearch");

	search_ = body->makeChild<Ling::TextBox>();
	markCreated(L"searchMakeChild");
	search_->setPositionType(Ling::Position::Absolute);
	search_->setPosition(Ling::Edge::Left, kPad);
	search_->setPosition(Ling::Edge::Top, kSearchTop);
	search_->setSize(kPanelW - kPad * 2.f - kFilterW * 2.f - kFilterGap * 2.f, kSearchH);
	search_->setBg(SearchBgColor());
	search_->setBorderRadius(8.f);
	search_->setFontSize(13.f);
	search_->setColor(SettingTheme::foreground);
	search_->setCaretColor(SettingTheme::foreground);
	search_->setPlaceholderColor(SettingTheme::mutedForeground);
	search_->setPlaceholder(Lang::get(L"clip.searchPlaceholder"));
	search_->setSingleLine(true);
	search_->setVerticalCenter(true);
	// 占位文字的左边距要和「分类设置」页里 Canvas 补画的那份对齐（那里是 +10px），
	// 否则两种状态下同一句「搜索剪切板…」会左右跳 4px（TextBox 默认内边距是 6）
	// 右侧给清除按钮留位，文字输入到这里也不会被按钮压住。
	search_->setPadding(10.f, 0.f, 34.f, 0.f);
	markCreated(L"searchBox");

	// 复用设置页下拉的搜索清除按钮（同一套尺寸、图标、悬停配色），
	// 只在输入框有内容时出现；点击后清空并保持搜索框焦点。
	searchClear_ = SettingUi::makeSearchClearButton(body.get(), kSearchH, 34.f);
	// 这个按钮挂在整块面板上，而 makeSearchClearButton 默认按“搜索行容器”给 Top；
	// 必须补成搜索框当前行的垂直居中位置，否则会落在标题栏上。
	searchClear_->setPosition(Ling::Edge::Top, kSearchTop + (kSearchH - 18.f) * 0.5f);
	searchClear_->onClick.add([this](Ling::Button*)
	{
		if (!search_) return;
		search_->setText(L"");
		search_->focus();
		SyncSearchClearVisibility();
	});
	markCreated(L"searchClear");

	// 分类拖拽 ghost：和设置页外观拖拽一样用独立 Ling 节点，
	// 鼠标移动只改这个节点的位置，不重绘整张 Canvas，避免卡顿。
	managerGhost_ = body->makeChild<Ling::Node>();
	managerGhost_->setPositionType(Ling::Position::Absolute);
	managerGhost_->setSize(120.f, 38.f);
	managerGhost_->setBg(SettingTheme::secondary);
	managerGhost_->setBorder(1.f, SettingTheme::accentGreen);
	managerGhost_->setBorderRadius(8.f);
	managerGhost_->setFlexDirection(Ling::FlexDirection::Row);
	managerGhost_->setAlignItems(Ling::Align::Center);
	managerGhost_->setJustifyContent(Ling::Justify::Center);
	managerGhost_->hide();
	managerGhostLabel_ = managerGhost_->makeChild<Ling::Label>();
	managerGhostLabel_->setFontSize(12.f);
	managerGhostLabel_->setColor(SettingTheme::foreground);
	managerGhostLabel_->setFlexGrow(1.f);
	managerGhostLabel_->setHeightPercent(100.f);
	managerGhostLabel_->setAlignItems(Ling::Align::Center);
	managerGhostLabel_->setJustifyContent(Ling::Justify::Center);
	markCreated(L"managerGhost");

	// 标签/新建分类的输入框：和搜索框一样用 Ling TextBox，打开模态时再显示/聚焦
	modalEdit_ = body->makeChild<Ling::TextBox>();
	modalEdit_->setPositionType(Ling::Position::Absolute);
	modalEdit_->setBg(SearchBgColor());
	modalEdit_->setBorderRadius(8.f);
	modalEdit_->setFontSize(13.f);
	modalEdit_->setColor(SettingTheme::foreground);
	modalEdit_->setCaretColor(SettingTheme::foreground);
	modalEdit_->setPlaceholderColor(SettingTheme::mutedForeground);
	modalEdit_->setSingleLine(true);
	modalEdit_->setVerticalCenter(true);
	// 内联输入框只有 20px 高：上下内边距必须为 0，否则 13px 文字会被上下裁切
	modalEdit_->setPadding(4.f, 0.f, 6.f, 0.f);
	modalEdit_->hide();
	markCreated(L"modalEdit");

	// 标题右侧的「隐藏标题」开关：复用设置页的胶囊开关（styleToggle），高度 18
	modalSwitchBtn_ = body->makeChild<Ling::Button>();
	modalSwitchBtn_->setPositionType(Ling::Position::Absolute);
	SettingUi::styleToggle(modalSwitchBtn_, false, kModalSwitchH);
	modalSwitchBtn_->hide();
	markCreated(L"modalSwitch");
	modalSwitchBtn_->onClick.add([this](Ling::Button*)
	{
		// 开关随时可以切换：开 = 隐藏标题。没有图标时隐藏标题不会让胶囊变空，
		// 胶囊会退回到显示文字（有图标之后隐藏才生效）。
		modalShowTitle_ = !modalShowTitle_;
		if (modalSwitchBtn_)
			SettingUi::styleToggle(modalSwitchBtn_, !modalShowTitle_, kModalSwitchH);
		refresh();
	});

	search_->onTextChanged.add([this](Ling::TextBox*, const std::wstring& text)
	{
		if (syncingSearch_) return;
		if (modalKind_ != ModalKind::None)
		{
			// 弹窗输入串到搜索框的兜底：直接丢掉，并把搜索框恢复成原查询
			syncingSearch_ = true;
			search_->setText(query_);
			syncingSearch_ = false;
			return;
		}
		SetQuery(text);
	});
	markCreated(L"searchEvents");

	// 点搜索框才临时激活窗口（中文输入法需要真实焦点）；其余区域一律不抢焦点。
	onMouseDown.add([this](POINT pos, bool right)
	{
		// 与快捷翻译浮层统一：点击任何按钮都先收起气泡；被点的那条提示
		// 在光标离开该目标 / 换到别的提示前不再弹，避开点击+布局刷新造成的闪烁。
		{
			std::wstring tipText;
			D2D1_RECT_F tipAnchor{};
			if (currentTip(tipText, tipAnchor)) tipSuppressText_ = tipText;
			tipSuppressUntil_ = GetTickCount64() + 600;
			HideTip();
		}
		if (closeQueued_) return;
		// 鼠标参与后方向键选中立即结束，后续 Enter / 点击仍按原来的鼠标逻辑工作。
		if (keyboardSelActive_)
		{
			ClearKeyboardSelection(false);
			refresh();
		}
		// 打完字马上点卡片：先让防抖里的搜索落地，接下来命中的才是新列表里的那张卡
		FlushPendingQuery();
		// 自适应托边：窗口四周 4px 命中优先于卡片/标题拖动。弹窗 / 标签编辑 / 删除确认
		// 期间先不缩放，免得跟这些模态抢鼠标。
		if (!right && modalKind_ == ModalKind::None && !TagEditorOpen()
			&& categoryDeleteIndex_ < 0)
		{
			const int edges = ResizeEdgesAt(pos);
			if (edges != 0)
			{
				BeginResize(pos, edges);
				return;
			}
		}
		// 删除分类确认开着：只认「取消 / 删除」，点卡片外或面板其它地方都算取消
		if (categoryDeleteIndex_ >= 0)
		{
			if (PtInRectF(categoryDeleteOkRect_, pos))
			{
				const int index = categoryDeleteIndex_;
				CancelDeleteCategory();
				DeleteCategory(index);
				return;
			}
			if (PtInRectF(categoryDeleteCancelRect_, pos)
				|| !PtInRectF(categoryDeleteCardRect_, pos))
			{
				CancelDeleteCategory();
				return;
			}
			return;
		}
		// 标签编辑窗开着：点面板任意位置 = 收掉弹窗；这次点击不再触发复制 / 删除 / 拖窗口
		if (TagEditorOpen())
		{
			CloseTagEditor(false);
			return;
		}
		if (modalKind_ != ModalKind::None)
		{
			// 标题开关是真正的 Button（modalSwitchBtn_），点击全部交给它；
			// 面板这里再走一遍会把「没图标时点开关 → 打开选择层」立刻收掉。
			if (PtInRectF(modalSwitchRect_, pos)) return;
			// 图标选择层开着：只认格子 / 图标按钮，其余点击先收选择层
			if (modalEmojiOpen_)
			{
				const int cell = ModalEmojiAt(pos);
				if (cell >= 0)
				{
					modalIcon_ = (cell < static_cast<int>(modalEmojiTexts_.size()))
						? modalEmojiTexts_[static_cast<size_t>(cell)] : std::wstring{};
					if (modalIcon_.empty()) modalShowTitle_ = true;
					modalEmojiOpen_ = false;
					hoverModalEmoji_ = -1;
					LayoutModal();
					refresh();
					return;
				}
				if (PtInRectF(modalIconRect_, pos))
				{
					modalEmojiOpen_ = false;
					hoverModalEmoji_ = -1;
					LayoutModal();
					refresh();
					return;
				}
				if (!PtInRectF(modalCardRect_, pos))
				{
					CloseModal(false);
					return;
				}
				modalEmojiOpen_ = false;
				hoverModalEmoji_ = -1;
				LayoutModal();
				refresh();
				return;
			}
			const int button = ModalButtonAt(pos);
			if (button == 1) { CloseModal(false); return; }
			if (button == 2) { SaveModal(); return; }
			if (PtInRectF(modalIconRect_, pos))
			{
				HideTip();
				modalEmojiOpen_ = true;
				modalEmojiScroll_ = 0.f;
				hoverModalEmoji_ = -1;
				LayoutModal();
				refresh();
				return;
			}
			// 标题开关是真正的 Button（modalSwitchBtn_），点击由它自己处理
			if (PtInRectF(modalEditRect_, pos) || PtInRectF(modalFieldRect_, pos))
			{
				if (modalEdit_) modalEdit_->focus();
				return;
			}
			if (!PtInRectF(modalCardRect_, pos)) CloseModal(false);
			return;
		}
		// 标题栏按钮最先命中（分类设置页里也要能用）
		if (PtInRectF(pinButtonRect_, pos))
		{
			TogglePin();
			return;
		}
		if (PtInRectF(closeButtonRect_, pos))
		{
			RequestClose(true);
			return;
		}
		if (!right && pos.y < kTitleH * dpi)
		{
			// 标题栏空白：拖动窗口（不关闭）
			titleDragging_ = true;
			GetCursorPos(&titleDragStart_);
			titleDragWinX_ = x;
			titleDragWinY_ = y;
			SetCapture(hwnd);
			return;
		}
		if (right)
		{
			// 右键也不收面板：关闭只走标题栏 ×、Esc、点面板外、再按一次 Alt+V
			return;
		}
		if (settingsOpen_)
		{
			// 分类设置页：胶囊拖拽移动/排序；自定义分类右上角 x 删除；漏斗再点退出。
			const int chip = ManagerChipAt(pos);
			if (chip >= 0)
			{
				if (ManagerDeleteAt(chip, pos))
				{
					// 空分类直接删；分类下还有条目时先弹确认
					managerLastClick_ = -1;
					if (CountCategoryItems(chip) > 0) BeginDeleteCategory(chip);
					else DeleteCategory(chip);
					return;
				}
				// 双击任意分类 = 重命名（默认分类也能改显示名，和晾衣架一致）
				const ULONGLONG now = GetTickCount64();
				if (managerLastClick_ == chip && now - managerLastClickAt_ < 450)
				{
					managerLastClick_ = -1;
					renameCategory_ = chip; OpenCategoryModal();
					return;
				}
				managerLastClick_ = chip;
				managerLastClickAt_ = now;
				managerDrag_ = chip;
				managerDragging_ = false;
				managerDragStart_ = pos;
				SetCapture(hwnd);
				return;
			}
			if (PtInRectF(settingsButtonRect_, pos))
			{
				ToggleCategorySettings();
				return;
			}
			if (PtInRectF(filterButtonRect_, pos))
			{
				ToggleTagFilter();   // 内部会先关掉分类设置，实现互斥切换
				return;
			}
			if (IsAddCategoryAt(pos))
			{
				OpenCategoryModal();
				return;
			}
			return;
		}
		// 搜索框的窗口激活已在 onCreated 的抢先处理器里做完（必须先于 TextBox::focus），这里只吞掉点击
		if (PtInRectF(searchRect_, pos)) return;
		if (PtInRectF(settingsButtonRect_, pos))
		{
			ToggleCategorySettings();
			return;
		}
		if (PtInRectF(filterButtonRect_, pos))
		{
			ToggleTagFilter();
			return;
		}
		if (tagFilterOpen_)
		{
			// 删除确认：只认「取消 / 删除」两个按钮，点卡片其它地方也算取消
			if (!tagDeleteName_.empty())
			{
				if (PtInRectF(tagDeleteOkRect_, pos))
				{
					DeleteTagEverywhere(tagDeleteName_);
					return;
				}
				if (PtInRectF(tagDeleteCancelRect_, pos))
				{
					tagDeleteName_.clear();
					hoverTagDeleteButton_ = 0;
					refresh();
					return;
				}
				if (!PtInRectF(tagFilterPanelRect_, pos))
				{
					tagFilterOpen_ = false;
					tagFilterPanelRect_ = D2D1_RECT_F{};
					tagFilterRects_.clear();
				}
				tagDeleteName_.clear();
				hoverTagDeleteButton_ = 0;
				refresh();
				return;
			}
			// 胶囊右上角的小 ×：先弹删除确认，别误触成「筛选」
			const int closeRow = TagFilterCloseAt(pos);
			if (closeRow >= 0 && closeRow < static_cast<int>(tagFilterIndices_.size()))
			{
				const int tagIndex = tagFilterIndices_[static_cast<size_t>(closeRow)];
				if (tagIndex >= 0 && tagIndex < static_cast<int>(tagFilterNames_.size()))
				{
					tagDeleteName_ = tagFilterNames_[static_cast<size_t>(tagIndex)];
					hoverTagDeleteButton_ = 0;
					refresh();
					return;
				}
			}
			const int row = TagFilterRowAt(pos);
			const int index = (row >= 0 && row < static_cast<int>(tagFilterIndices_.size()))
				? tagFilterIndices_[static_cast<size_t>(row)] : -1;
			if (index >= 0 && index < static_cast<int>(tagFilterNames_.size()))
			{
				const std::wstring name = tagFilterNames_[static_cast<size_t>(index)];
				// 筛选 != 搜索：只按标签筛条目，搜索框内容一点都不动
				tagFilterTag_ = (tagFilterTag_ == name) ? std::wstring{} : name;
				tagFilterOpen_ = false;
				hoverTagFilterRow_ = -1;
				ReloadClipboardPage();
				RebuildShown();
				refresh();
				return;
			}
			if (!PtInRectF(tagFilterPanelRect_, pos))
			{
				tagFilterOpen_ = false;
				refresh();
			}
			return;   // 点在卡片里但没点胶囊：吞掉
		}
		// 分类行：可拖拽横向滚动；没拖动就是点选
		if (chipScrollMax_ > 0.f && PtInRectF(chipsRowRect_, pos))
		{
			chipDragActive_ = true;
			chipDragMoved_ = false;
			chipDragStart_ = pos;
			chipDragScroll_ = chipScroll_;
			SetCapture(hwnd);
			return;
		}
		const int chip = ChipAt(pos);
		if (chip >= 0)
		{
			// 点导航胶囊 = 显示该分类下的全部内容：清掉标签临时筛选
			SelectCategory(chip);
			refresh();
			return;
		}
		const int action = ActionAt(pos, hover_);
		if (action == 1)
		{
			CopyShown(hover_);
			return;
		}
		if (action == 2)
		{
			// 收藏：只切换收藏状态，不关闭面板；收藏项不受保留天数与清空影响。
			if (hover_ >= 0 && hover_ < static_cast<int>(shown_.size())) {
				auto* s = Setting::get();
				const auto& entry = items_[static_cast<size_t>(shown_[static_cast<size_t>(hover_)])];
				if (s) {
					s->setItemFavorite(entry.item, !s->isFavoriteItem(entry.item));
					refresh();
				}
			}
			return;
		}
		if (action == 3)
		{
			// 置顶（复制成贴屏）也不收面板：面板只在用户明确关闭时消失。
			if (hover_ >= 0 && hover_ < static_cast<int>(shown_.size()))
				PinItem(items_[static_cast<size_t>(shown_[static_cast<size_t>(hover_)])]);
			return;
		}
		if (action == 4)
		{
			DeleteShown(hover_);
			return;
		}
		if (hover_ >= 0)
		{
			// 标签行最右边的置顶按钮：置顶/取消置顶，不复制成贴屏，面板也不收起。
			// 剪贴板条目写库里的 pinned，历史/截图/图片条目写本地置顶表 —— 两类都能置顶。
			const D2D1_RECT_F pin = TagPinRectForShown(hover_);
			if (pin.right > pin.left && PtInRectF(pin, pos))
			{
				if (hover_ < static_cast<int>(shown_.size()))
				{
					const auto& entry = items_[static_cast<size_t>(shown_[static_cast<size_t>(hover_)])];
					if (auto* setting = Setting::get())
					{
						if (entry.clipboard && entry.clip)
							setting->setClipboardPinned(entry.item.id, !entry.pinned);
						else
							setting->setHistoryItemPinned(entry.item, !entry.pinned);
						ReloadClipboardPage();
						RebuildShown();
						scrollY_ = 0.f;
						hover_ = -1;
						hoverTagPin_ = -1;
						ClearKeyboardSelection(false);
						sel_ = -1;
						refresh();
					}
				}
				return;
			}
			const D2D1_RECT_F plus = TagPlusRectForShown(hover_);
			if (plus.right > plus.left && PtInRectF(plus, pos))
			{
				OpenTagEditor(hover_);
				return;
			}
			const int tagOwner = TagAt(pos);
			if (tagOwner >= 0)
			{
				OpenTagEditor(tagOwner);
				return;
			}
		}
		// 色值卡的两行：点 HEX 行输出 HEX、点 RGB 行输出 RGB
		{
			const int line = ColorLineAt(pos);
			if (line >= 0 && static_cast<size_t>(line) < colorLineTexts_.size())
			{
				const int owner = (static_cast<size_t>(line) < colorLineOwners_.size())
					? colorLineOwners_[static_cast<size_t>(line)] : -1;
				if (owner >= 0)
					HandleCardOutputClick(owner, 0, line, &colorLineTexts_[static_cast<size_t>(line)], pos);
				return;
			}
		}

		// 滚动条：滑块拖动 / 轨道翻页（不关闭面板）
		const bool overTrack = scrollTrackRect_.right > scrollTrackRect_.left
			&& PtInRectF(scrollTrackRect_, pos);
		if (overTrack && pos.y >= scrollThumbRect_.top && pos.y < scrollThumbRect_.bottom)
		{
			scrollDragging_ = true;
			scrollDragGrab_ = pos.y - scrollThumbRect_.top;
			SetCapture(hwnd);
			return;
		}
		if (overTrack)
		{
			const float viewport = listRect_.bottom - listRect_.top;
			ScrollBy(pos.y < scrollThumbRect_.top ? -viewport * 0.9f : viewport * 0.9f);
			return;
		}
		// 多图片/多文件卡：点中某一项的缩略图或文件名只输出这一项；
		// 没点中项目才继续走后面的整卡输出。
		for (size_t i = 0; i < rowFileItemRects_.size(); ++i)
		{
			if (!PtInRectF(rowFileItemRects_[i], pos)) continue;
			const int owner = (i < rowFileItemOwners_.size()) ? rowFileItemOwners_[i] : -1;
			const int item = (i < rowFileItemIndices_.size()) ? rowFileItemIndices_[i] : -1;
			if (owner >= 0 && item >= 0)
			{
				HandleCardOutputClick(owner, 2 + item, -1, nullptr, pos);
				return;
			}
		}
		// 图文卡按块点击：文字块 → 只输出这段文字；图片块 → 只输出这张图；
		// 其余部分（含标题行 / 空白）→ 按原始顺序整体输出。
		for (size_t i = 0; i < rowPartRects_.size(); ++i)
		{
			if (!PtInRectF(rowPartRects_[i], pos)) continue;
			const int owner = (i < rowPartOwners_.size()) ? rowPartOwners_[i] : -1;
			const int seg = (i < rowPartIndices_.size()) ? rowPartIndices_[i] : -1;
			if (owner >= 0 && seg >= 0)
			{
				HandleCardOutputClick(owner, 2 + seg, -1, nullptr, pos);
				return;
			}
		}
		const int row = RowAt(pos);
		if (row >= 0)
		{
			HandleCardOutputClick(row, 0, -1, nullptr, pos);
			return;
		}
		// 面板内的空白区域不响应点击；关闭面板请点标题栏 ×、点面板外空白、按 Esc 或再按一次 Alt+V。
	});

	onMouseMove.add([this](POINT pos)
	{
		// 拖边缩放：按屏幕坐标算新的窗口矩形（窗口自己在动，客户区坐标会跟着变形）。
		if (resizing_)
		{
			UpdateResize();
			return;
		}
		hoverResizeEdges_ = (pos.x == INT_MAX || pos.y == INT_MAX) ? 0 : ResizeEdgesAt(pos);
		// 拖动 / 弹窗 / 分类设置等状态：停悬预览一律收起
		if (TagEditorOpen() || titleDragging_ || modalKind_ != ModalKind::None
			|| scrollDragging_ || managerDrag_ >= 0 || chipDragActive_)
			HideHoverPreview();
		if (chipDragActive_)
		{
			const float dx = static_cast<float>(pos.x - chipDragStart_.x);
			if (!chipDragMoved_ && std::abs(dx) > 4.f * dpi) chipDragMoved_ = true;
			if (chipDragMoved_)
			{
				chipScroll_ = std::clamp(chipDragScroll_ - dx, 0.f, chipScrollMax_);
				SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
				refresh();
				return;
			}
		}
		if (pos.x == INT_MAX && pos.y == INT_MAX)
		{
			HideTip();
			// 单击打开的临时预览要保持，直到再单击关闭；普通悬停预览仍随鼠标离开收起。
			if (clickPreviewShown_ < 0) HideHoverPreview();
			if (hover_ >= 0 || hoverAction_ != 0 || hoverChip_ >= 0 || hoverSearch_
				|| hoverFilterButton_ || hoverTagFilter_ || hoverManagerChip_ >= 0 || hoverAddCategory_
				|| hoverManagerDelete_ >= 0 || hoverTagPlus_ >= 0 || hoverTagPin_ >= 0 || hoverPin_ || hoverClose_
				|| hoverModalButton_ != 0)
			{
				hover_ = -1;
				hoverAction_ = 0;
				hoverChip_ = -1;
				hoverFilterButton_ = false;
				hoverManagerChip_ = -1;
				hoverManagerDelete_ = -1;
				hoverAddCategory_ = false;
				hoverModalButton_ = 0;
				hoverTagPlus_ = -1;
				hoverTagPin_ = -1;
				hoverTagBar_ = false;
				hoverTagChip_ = -1;
				hoverColorLine_ = -1;
				hoverPart_ = -1;
				hoverPin_ = false;
				hoverClose_ = false;
				hoverSearch_ = false;
				refresh();
			}
			return;
		}
		if (TagEditorOpen()) return;   // 标签编辑窗开着：面板只是背景，不跟悬停
		if (titleDragging_)
		{
			POINT now{};
			GetCursorPos(&now);
			setPosition(titleDragWinX_ + now.x - titleDragStart_.x,
				titleDragWinY_ + now.y - titleDragStart_.y);
			return;
		}
		if (modalKind_ != ModalKind::None)
		{
			const int button = ModalButtonAt(pos);
			const bool overIcon = !modalEmojiOpen_ && PtInRectF(modalIconRect_, pos);
			const bool overSwitch = !modalEmojiOpen_ && PtInRectF(modalSwitchRect_, pos);
			const int overEmoji = modalEmojiOpen_ ? ModalEmojiAt(pos) : -1;
			if (button != hoverModalButton_ || overIcon != hoverModalIcon_
				|| overSwitch != hoverModalSwitch_ || overEmoji != hoverModalEmoji_)
			{
				hoverModalButton_ = button;
				hoverModalIcon_ = overIcon;
				hoverModalSwitch_ = overSwitch;
				hoverModalEmoji_ = overEmoji;
				refresh();
			}
			UpdateTip(pos);   // 弹窗里的图标按钮 / 标题开关也有气泡
			return;
		}
		if (scrollDragging_)
		{
			const float viewport = listRect_.bottom - listRect_.top;
			const float total = ContentHeightLogical() * dpi;
			const float maxScroll = (std::max)(0.f, total - viewport);
			const float thumbH = scrollThumbRect_.bottom - scrollThumbRect_.top;
			const float usable = viewport - thumbH;
			if (usable > 0.f && maxScroll > 0.f)
			{
				const float thumbTop = std::clamp(pos.y - scrollDragGrab_,
					listRect_.top, listRect_.top + usable);
				scrollY_ = (thumbTop - listRect_.top) / usable * maxScroll;
				if (scrollY_ + viewport >= total - 900.f * dpi) MaybeLoadMore();
				refresh();
			}
			return;
		}
		if (managerDrag_ >= 0)
		{
			const int dx = pos.x - managerDragStart_.x;
			const int dy = pos.y - managerDragStart_.y;
			if (!managerDragging_ && dx * dx + dy * dy > 16)
			{
				managerDragging_ = true;
				ShowManagerGhost(managerDrag_, pos);
			}
			if (managerDragging_)
			{
				MoveManagerGhost(pos);
				UpdateManagerDrop(pos);
			}
			return;
		}
		UpdateHover(pos);
	UpdateTip(pos);
	UpdateHoverPreview();
	});

	onMouseUp.add([this](POINT pos, bool)
	{
		if (resizing_)
		{
			EndResize();
			return;
		}
		if (chipDragActive_)
		{
			const bool moved = chipDragMoved_;
			const POINT start = chipDragStart_;
			chipDragActive_ = false;
			chipDragMoved_ = false;
			ReleaseCapture();
			if (!moved)
			{
				const int chip = ChipAt(start);
				if (chip >= 0)
				{
					// 和普通点击同一条规则：点导航 = 该分类全部内容，清掉标签临时筛选
					SelectCategory(chip);
				}
			}
			refresh();
			return;
		}
		if (managerDrag_ >= 0)
		{
			if (managerDragging_)
			{
				// 松开这一拍按当前光标重算落点：快速拖拽时最后一个 WM_MOUSEMOVE
				// 可能还停在原来的分区（隐藏/可见），导致拖到上层却仍按隐藏保存。
				UpdateManagerDrop(pos);
				MoveCategory(managerDrag_, managerDrop_, managerDropAfter_, managerDropHidden_);
			}
			ClearManagerDrag();
			ReleaseCapture();
			refresh();
			return;
		}
		if (scrollDragging_)
		{
			scrollDragging_ = false;
			ReleaseCapture();
		}
		if (titleDragging_)
		{
			titleDragging_ = false;
			ReleaseCapture();
		}
	});

	onCaptureLost.add([this]()
	{
		resizing_ = false;
		resizeEdges_ = 0;
		hoverResizeEdges_ = 0;
		chipDragActive_ = false;
		chipDragMoved_ = false;
		scrollDragging_ = false;
		titleDragging_ = false;
		ClearManagerDrag();
	});

	onMouseWheel.add([this](POINT pos, float space)
	{
		HandleWheel(pos, space);
	});

	// 光标：只有可点的控件/按钮给手型，卡片本体用普通箭头
	onCursor.add([this](bool* handled)
	{
		// 拖边：悬停在窗口边缘 / 正在缩放时给缩放箭头（优先于控件手型）
		const int edgeCursor = resizing_ ? resizeEdges_ : hoverResizeEdges_;
		if (edgeCursor != 0)
		{
			LPCTSTR id = (edgeCursor == 1 || edgeCursor == 2) ? IDC_SIZEWE
				: (edgeCursor == 4 || edgeCursor == 8) ? IDC_SIZENS
				: (edgeCursor == 5 || edgeCursor == 10) ? IDC_SIZENWSE : IDC_SIZENESW;
			SetCursor(LoadCursorW(nullptr, id));
			*handled = true;
			return;
		}
		if (TagEditorOpen()) return;   // 标签编辑窗叠在面板上，面板本体不参与悬停
		if (hoverSearch_ && !settingsOpen_) return;   // 搜索框自己会给 I 形光标
		// 分类弹窗里的图标按钮 / 标题开关 / emoji 选择层都给手型
		if (modalKind_ != ModalKind::None)
		{
			// 分类弹窗里的图标按钮 / 标题开关 / emoji 选择层都给手型
			if (modalEmojiOpen_)
			{
				if (hoverModalEmoji_ >= 0) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); *handled = true; }
				return;
			}
			if (hoverModalButton_ != 0 || hoverModalIcon_ || hoverModalSwitch_)
			{
				SetCursor(LoadCursorW(nullptr, IDC_HAND));
				*handled = true;
			}
			return;
		}
		if (hoverModalButton_ != 0) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); *handled = true; return; }
		if (hoverChip_ >= 0 || hoverAction_ != 0
			|| hoverFilterButton_ || hoverTagFilter_ || hoverManagerChip_ >= 0 || hoverAddCategory_
			|| hoverManagerDelete_ >= 0 || hoverTagPlus_ >= 0 || hoverTagPin_ >= 0 || hoverTagChip_ >= 0
			|| hoverColorLine_ >= 0 || hoverTagDeleteButton_ != 0
			|| hoverCategoryDeleteButton_ != 0
			|| hoverPin_ || hoverClose_)
		{
			SetCursor(LoadCursorW(nullptr, IDC_HAND));
			*handled = true;
		}
	});

	// 失焦：没固定就收面板。
	// 标签编辑窗会主动抢焦点（输入法需要），那一刻面板失焦不能把自己收掉。
	onBlur.add([this]()
	{
		if (HasTransientUi()) return;   // 标签窗/分类弹窗/筛选卡片开着：面板只是背景
		if (GetTickCount64() < suppressBlurUntil_) return;
		// 鼠标正按在面板里（典型是点搜索框）：这次失焦是窗口抢焦点被系统收回引起的，
		// 不是用户切走，不能把面板收掉。点面板外的关闭由 WH_MOUSE_LL 负责。
		if (GetAsyncKeyState(VK_LBUTTON) & 0x8000)
		{
			POINT pt{};
			RECT rc{};
			if (GetCursorPos(&pt) && GetWindowRect(hwnd, &rc) && PtInRect(&rc, pt)) return;
		}
		if (!pinned_ && !closeQueued_ && !suppressBlurClose_) RequestClose(false);
	});
	// 面板失去激活（用户切换到其他程序 / 焦点被标签编辑窗接管）后，立即恢复
	// “点击面板不抢前台”。固定面板会长期保留，若未恢复，下一次点击卡片时
	// Windows 会先激活面板，Ctrl+V 将落到面板而不是原输入框。
	// 注意不要在这里清除 activated_：标签编辑窗 / 分类弹窗关闭时会把前台还给面板，
	// 之后点击卡片仍需把焦点归还给打开面板前的窗口。
	onActivate.add([this](bool active)
	{
		if (active) return;
		SetNoActivate(true);
	});
	// 定时器：复制闪绿 / 色值行闪绿 / Ctrl+V 补发 / 淡入淡出
	onTimer.add([this](UINT id)
	{
		if (id == kPruneTimerId)
		{
			killTimer(kPruneTimerId);
			pruneDeferred_ = false;
			if (auto* setting = Setting::get()) setting->pruneExpiredClipboardIfDue();
			return;
		}
		if (id == kSearchTimerId)
		{
			FlushPendingQuery();
			return;
		}
		if (id == kOutputCloseTimerId)
		{
			killTimer(kOutputCloseTimerId);
			suppressBlurClose_ = false;
			if (!pinned_) RequestClose(false);
			return;
		}
		if (id == kCopiedTimerId)
		{
			killTimer(kCopiedTimerId);
			if (copiedShown_ < 0) return;
			copiedShown_ = -1;
			copiedItem_ = -1;
			refresh();
			return;
		}
		if (id == kKeyboardSelTimerId)
		{
			if (!keyboardSelActive_)
			{
				killTimer(kKeyboardSelTimerId);
				return;
			}
			// 超时后退出方向选择：鼠标在卡片上就交还给悬停，否则清空选中。
			ClearKeyboardSelection(true);
			refresh();
			return;
		}
		if (id == kFlashTickId)
		{
			if (!hwnd) { killTimer(kFlashTickId); return; }
			if (colorFlashLine_ >= 0 && GetTickCount64() - colorFlashStart_ >= kCopiedFlashMs)
				colorFlashLine_ = -1;
			if (copiedShown_ < 0 && colorFlashLine_ < 0)
			{
				killTimer(kFlashTickId);
				return;
			}
			refresh();
			return;
		}
		if (id == kPasteTimerId)
		{
			killTimer(kPasteTimerId);
			if (!pastePending_) return;
			if (GetForegroundWindow() == hwnd)
			{
				// 面板仍是前台：此时发送 Ctrl+V 会落到搜索框。有限次等待目标窗口
				// 重新取得前台；超时则放弃，避免用户之后切换到其他窗口时收到迟到的粘贴。
				if (++pasteRetries_ < 8)
				{
					setTimer(kPasteDelayMs * 3, kPasteTimerId);
					return;
				}
				pastePending_ = false;
				pasteRetries_ = 0;
				pendingSecondShown_ = -1;
				pendingSecondParts_.clear();
				return;
			}
			pastePending_ = false;
			pasteRetries_ = 0;
			SendCtrlV();
			// 图文卡：第一块已经粘出去，按原始顺序把剩余的文字 / 图片块依次补粘。
			if (pendingSecondShown_ >= 0)
			{
				const int owner = pendingSecondShown_;
				std::vector<int> codes = std::move(pendingSecondParts_);
				pendingSecondShown_ = -1;
				pendingSecondParts_.clear();
				if (owner >= 0 && owner < static_cast<int>(shown_.size()))
				{
					const auto& item = items_[static_cast<size_t>(shown_[static_cast<size_t>(owner)])];
					const std::wstring clipboardId = item.clipboard ? item.item.id : std::wstring{};
					std::vector<SecondPasteStep> steps;
					for (const int code : codes)
					{
						if (code < 2) continue;
						const size_t index = static_cast<size_t>(code - 2);
						if (index >= item.parts.size()) continue;
						const auto& seg = item.parts[index];
						SecondPasteStep step;
						if (seg.image) {
							if (seg.imagePath.empty()) continue;
							step.part = 2;
							step.imagePath = seg.imagePath;
						}
						else {
							const std::wstring& t = PartText(item, index);
							if (t.empty()) continue;
							step.part = 1;
							step.text = t;
						}
						steps.push_back(std::move(step));
					}
					StartSecondPasteSteps(std::move(steps), clipboardId, item.clipboard);
				}
			}
			return;
		}
		if (id == kFadeTimerId)
		{
			killTimer(kFadeTimerId);
			const float step = 1.f / static_cast<float>(kFadeSteps);
			if (fadeIn_)
			{
				fadeValue_ = (std::min)(1.f, fadeValue_ + step);
				if (body && body->visual) body->visual.Opacity(fadeValue_);
				if (fadeValue_ < 1.f) setTimer(kFadeStepMs, kFadeTimerId);
				return;
			}
			fadeValue_ = (std::max)(0.f, fadeValue_ - step);
			if (body && body->visual) body->visual.Opacity(fadeValue_);
			if (fadeValue_ > 0.f)
			{
				setTimer(kFadeStepMs, kFadeTimerId);
				return;
			}
			DoClose(pendingRestoreFocus_);
			return;
		}
	});

	onDestroy.add([uid = uid_]()
	{
		if (auto* app = Ling::App::get())
		{
			app->dq.TryEnqueue([uid]()
			{
				if (gClip && gClip->uid_ == uid) gClip.reset();
				// 剪切板浮层也是「用完即关」的窗口：关闭后如果已经没有别的窗口，
				// 把空闲的图形设备放掉，并把工作集里的闲页换出去。否则打开过剪切板后
				// 内存会一直挂在高位，只有再打开/关闭设置页才会回落（设置页走的是同一套处理）。
				auto* app2 = Ling::App::get();
				const size_t wins = app2 ? app2->windows.size() : (size_t)-1;
				if (app2 && wins == 0)
				{
					// 刚关就拆 D2D/DWrite 的话，下一次呼出要重建 D3D 设备 + D2D + DWrite 工厂和字体
					// （实测 ~50ms，占一次呼出的大头）。这里先立刻把工作集还给系统（内存观感马上回落），
					// 但把图形设备留一小段“热”时间，紧接着再次呼出就走热路径；超时后照旧空闲回收。
					// 期间只要又开了别的窗口，releaseIdleGraphicsNow 的 windows.empty() 检查会跳过。
					SetProcessWorkingSetSize(GetCurrentProcess(),
						static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
					// 热时长取 2 分钟：连续复制/呼出的常见节奏都走热路径，闲置后照常回收。
					App::scheduleIdleRelease(120000);
				}
			});
		}
	});

	onDpiChanged.add([this]()
	{
		HideTip();
		tip_.reset();
		// 停悬预览按旧 dpi 算的尺寸作废：直接销毁，下次停悬按新 dpi 重建
		if (hoverPreview_) hoverPreview_.reset();
		hoverPreviewShown_ = -1;
		clickPreviewShown_ = -1;
		suppressHoverPreviewRow_ = -1;
		lastCardClickShown_ = -1;
		lastCardClickAt_ = 0;
		// 标签编辑窗按旧 dpi 算的几何/字号都作废：直接收起并销毁，下次按新 dpi 重建
		if (tagEditor_)
		{
			tagEditor_->closeEditor(false, false);
			tagEditor_.reset();
		}
		formatScale_ = 0.f;
		if (modalKind_ != ModalKind::None) LayoutModal();   // 弹窗/选择层按新 dpi 重排
		refresh();
	});
}

namespace
{
	bool LooksLikeImage(const std::wstring& path)
	{
		// 分类口径统一放到 Util：DB 里的 kind 列（Setting::clipboardKindOf）用同一份判断，
		// 否则会出现「全部里标成图片、图片分类却查不到」的两套标准。
		return Util::isImagePath(path);
	}

	std::wstring LowerCopy(const std::wstring& text)
	{
		std::wstring out = text;
		for (auto& c : out) c = static_cast<wchar_t>(towlower(c));
		return out;
	}

	std::wstring FormatVideoMeta(int width, int height, int durationSec)
	{
		std::wstring out;
		if (width > 0 && height > 0)
			out = std::to_wstring(width) + L"×" + std::to_wstring(height);
		if (durationSec > 0)
		{
			if (!out.empty()) out += L" · ";
			out += Util::formatDuration(durationSec);
		}
		return out;
	}

	bool LooksLikeVideoPath(const std::wstring& path)
	{
		const size_t dot = path.find_last_of(L'.');
		if (dot == std::wstring::npos) return false;
		const std::wstring ext = LowerCopy(path.substr(dot));
		return ext == L".mp4" || ext == L".mkv" || ext == L".mov" || ext == L".avi"
			|| ext == L".webm" || ext == L".flv" || ext == L".wmv" || ext == L".m4v";
	}

	// 大小写不敏感的子串查找（不复制正文）：先按原文精确匹配，未命中再逐字符比较。
	bool ContainsNoCase(const std::wstring& haystack, const std::wstring& needleLower)
	{
		if (needleLower.empty()) return true;
		if (haystack.empty()) return false;
		if (haystack.size() < needleLower.size()) return false;
		if (haystack.find(needleLower) != std::wstring::npos) return true;
		const size_t last = haystack.size() - needleLower.size();
		for (size_t i = 0; i <= last; ++i)
		{
			size_t k = 0;
			while (k < needleLower.size()
				&& static_cast<wchar_t>(towlower(haystack[i + k])) == needleLower[k]) ++k;
			if (k == needleLower.size()) return true;
		}
		return false;
	}

}

bool WinClipboard::isOpen()
{
	return gClip && gClip->hwnd;
}

void WinClipboard::onSearchTagsUpdated(const std::wstring& id, const std::vector<std::wstring>& tags,
	const std::wstring& ocrText)
{
	if (!gClip || !gClip->hwnd) return;
	bool changed = false;
	for (auto& item : gClip->clipStore_) {
		if (item.id != id) continue;
		item.searchTags = tags;
		if (!ocrText.empty()) item.ocrText = ocrText;
		changed = true;
		break;
	}
	if (!changed) return;
	gClip->RebuildEntries();
	gClip->RebuildShown();
	gClip->refresh();
}

void WinClipboard::onHistoryOcrUpdated()
{
	if (!gClip || !gClip->hwnd || gClip->closeQueued_ || gClip->TagEditorOpen()) return;
	gClip->ReloadItems();
	gClip->refresh();
}

void WinClipboard::onAppThemeChanged()
{
	if (!gClip || !gClip->hwnd) return;
	SettingTheme::apply(Setting::get() ? Setting::get()->getAppTheme() : 0);
	gClip->applyThemeToControls();
}

void WinClipboard::applyThemeToControls()
{
	// 面板主体由 PaintPanel() 自绘，重绘时直接读取新主题；这里只需重新设置创建时
	// 使用固定颜色的常驻 Ling 控件。
	if (search_) {
		search_->setBg(SearchBgColor());
		search_->setColor(SettingTheme::foreground);
		search_->setCaretColor(SettingTheme::foreground);
		search_->setPlaceholderColor(SettingTheme::mutedForeground);
	}
	if (searchClear_) {
		searchClear_->setColor(SettingTheme::textMuted);
		searchClear_->setHoverColor(SettingTheme::popupFg);
		searchClear_->setHoverBg(SettingTheme::border);
	}
	if (managerGhost_) {
		managerGhost_->setBg(SettingTheme::secondary);
		managerGhost_->setBorder(1.f, SettingTheme::accentGreen);
	}
	if (managerGhostLabel_) managerGhostLabel_->setColor(SettingTheme::foreground);
	if (modalEdit_) {
		modalEdit_->setBg(SearchBgColor());
		modalEdit_->setColor(SettingTheme::foreground);
		modalEdit_->setCaretColor(SettingTheme::foreground);
		modalEdit_->setPlaceholderColor(SettingTheme::mutedForeground);
	}
	if (modalSwitchBtn_) SettingUi::styleToggle(modalSwitchBtn_, !modalShowTitle_, kModalSwitchH);
	if (tagEditor_) tagEditor_->refreshTheme();
	if (tip_) tip_->refreshTheme();
	refresh();
}

void WinClipboard::toggle()
{
	if (gClip && gClip->hwnd)
	{
		if (gClip->closeQueued_) return;
		gClip->RequestClose(true);
		return;
	}
	if (!gClip)
	{
		ClipPerfScope newScope(L"toggle.newWindow");
		gClip = std::unique_ptr<WinClipboard>(new WinClipboard());
		if (!gClip->hwnd) { gClip.reset(); return; }
	}
	gClip->OpenPanel();
}

void WinClipboard::warmupOnce()
{
	if (gClip && gClip->hwnd) return;
	ClipPerfScope totalScope(L"warmup.total");
	auto warm = std::unique_ptr<WinClipboard>(new WinClipboard());
	if (!warm->hwnd) return;
	warm->LoadCategoryPrefs();
	warm->filter_ = warm->FirstVisibleCategory();
	warm->ReloadItems();
	ClipPerf(L"warmup.done items=%zu shown=%zu", warm->items_.size(), warm->shown_.size());
}

void WinClipboard::closeIfOpenUnlessPinned()
{
	if (gClip && gClip->hwnd && !gClip->pinned_) gClip->RequestClose(true);
}

void WinClipboard::OpenPanel()
{
	if (!hwnd) return;
	ClipPerfScope totalScope(L"openPanel.total");
	long long lastTick = ClipPerfOn() ? ClipPerfNowUs() : 0;
	auto mark = [&](const wchar_t* label)
	{
		if (!lastTick) return;
		const long long now = ClipPerfNowUs();
		ClipPerf(L"openPanel.%s=%lldus", label, now - lastTick);
		lastTick = now;
	};
	pinned_ = Setting::get() ? Setting::get()->getClipboardPinned() : false;
	closeQueued_ = false;
	if (auto* setting = Setting::get())
	{
		// 开了保留天数时，每小时的第一次呼出可能要把整份剪贴板读出来裁剪——这一步放在首帧画完之后，
		// 否则正好赶上那一次的用户会等得特别久（正常没有过期条目时只是一条索引查询）。
		if (!pruneDeferred_)
		{
			pruneDeferred_ = true;
			setTimer(1, kPruneTimerId);
		}
	}
	mark(L"prune");
	LoadCategoryPrefs();
	mark(L"prefs");
	filter_ = FirstVisibleCategory();
	// 上次关闭时可能还有一次没执行的防抖查询：重开按已生效的关键词显示
	queryPending_ = false;
	pendingQuery_.clear();
	killTimer(kSearchTimerId);
	ReloadItems();   // 内部已含 RebuildShown()
	mark(L"reload");
	ShowAtCursor();
	mark(L"show");
	StartFadeIn();
	InstallHooks();
	mark(L"hooks");
	// 固定与不固定统一处理：呼出后都拿到键盘焦点，方向键/回车直接走窗口的 onKeyDown。
	// 不固定面板在失焦时照旧自动收起；固定面板失焦后仍常驻，不抢别的程序的键盘。
	ActivateForInput(false);
	refresh();
	mark(L"refresh");
	ClipPerf(L"openPanel.items=%zu shown=%zu clipStore=%zu history=%zu",
		items_.size(), shown_.size(), clipStore_.size(), historyEntries_.size());
}

void WinClipboard::ShowAtCursor()
{
	if (!hwnd) return;
	POINT pt{};
	GetCursorPos(&pt);
	dpi = DpiUtil::dpiForPoint(pt);
	if (dpi <= 0.f) dpi = 1.f;
	// 记住浮窗尺寸：上次拖过的大小（开关打开且有记录）优先，否则用默认 360×520
	float panelW = kPanelW, panelH = kPanelH;
	if (auto* st = Setting::get(); st && st->getRememberFloatSize()) {
		const int savedW = st->getClipboardPanelW();
		const int savedH = st->getClipboardPanelH();
		if (savedW > 0) panelW = static_cast<float>(savedW);
		if (savedH > 0) panelH = static_cast<float>(savedH);
	}
	panelW = std::clamp(panelW, kMinPanelW, 2000.f);
	panelH = std::clamp(panelH, kMinPanelH, 2000.f);
	const int wpx = static_cast<int>(std::lround(panelW * dpi));
	const int hpx = static_cast<int>(std::lround(panelH * dpi));
	MONITORINFO mi{ sizeof(MONITORINFO) };
	if (GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi))
	{
		// 记住的尺寸比工作区还大时按工作区收：从超宽屏换回小屏也不会整块露出屏幕
		const int workW = static_cast<int>(mi.rcWork.right - mi.rcWork.left);
		const int workH = static_cast<int>(mi.rcWork.bottom - mi.rcWork.top);
		const int useW = (std::min)(wpx, workW);
		const int useH = (std::min)(hpx, workH);
		const int position = Setting::get() ? Setting::get()->getClipboardFloatPosition() : 0;
		const int gap = static_cast<int>(std::lround(12.f * dpi));
		int x = 0, y = 0;
		ClipboardPlacement::resolve(mi.rcWork, pt, useW, useH, gap, position, x, y);
		setPosition(x, y);
		setSize(static_cast<float>(useW) / dpi, static_cast<float>(useH) / dpi);
		ShowWindow(hwnd, SW_SHOWNOACTIVATE);
		return;
	}
	setSize(panelW, panelH);
	ShowWindow(hwnd, SW_SHOWNOACTIVATE);
}

void WinClipboard::InstallHooks()
{
	if (!hwnd) return;
	hookOwner_ = this;
	// 重装钩子时先按当前物理按键恢复修饰键状态：按住 Win 连续开关面板时，
	// 面板重开时 Win 的按下事件已经过去了，必须从全局热键钩子那边取回「Win 还按着」。
	liveMods_ = 0;
	if (GetAsyncKeyState(VK_CONTROL) & 0x8000) liveMods_ |= MOD_CONTROL;
	if (GetAsyncKeyState(VK_MENU) & 0x8000) liveMods_ |= MOD_ALT;
	if (GetAsyncKeyState(VK_SHIFT) & 0x8000) liveMods_ |= MOD_SHIFT;
	if (HotkeyHook::winHeld()
		|| (((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) != 0))
		liveMods_ |= MOD_WIN;
	auto mod = GetModuleHandleW(nullptr);
	if (!mouseHook_) mouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, MouseHookProc, mod, 0);
	if (!keyHook_) keyHook_ = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHookProc, mod, 0);
}

void WinClipboard::UninstallHooks()
{
	if (hookOwner_ != this) return;
	if (keyHook_) { UnhookWindowsHookEx(keyHook_); keyHook_ = nullptr; }
	if (mouseHook_) { UnhookWindowsHookEx(mouseHook_); mouseHook_ = nullptr; }
	hookOwner_ = nullptr;
	liveMods_ = 0;
}

void WinClipboard::ActivateForInput(bool focusInput)
{
	if (!hwnd) return;
	activated_ = true;
	// 每次「从面板以外的前台切回来」都重新记下目标窗口：固定面板可能开着很久，
	// 只记第一次会把内容贴回很久以前那个窗口（用户就会觉得要再点一下对话框才行）。
	// 顶层窗口之外再记一份真正拥有输入焦点的子窗口：浏览器的输入框是子窗口，
	// 只恢复顶层窗口时若焦点被菜单/地址栏拿走，Ctrl+V 就进不了原来的输入框。
	const HWND fgNow = GetForegroundWindow();
	if (fgNow && fgNow != hwnd) {
		prevForeground_ = fgNow;
		prevFocus_ = fgNow;
		const DWORD fgTid = GetWindowThreadProcessId(fgNow, nullptr);
		GUITHREADINFO gi{};
		gi.cbSize = sizeof(gi);
		if (fgTid && GetGUIThreadInfo(fgTid, &gi) && gi.hwndFocus
			&& gi.hwndFocus != hwnd && IsWindow(gi.hwndFocus)
			&& (gi.hwndFocus == fgNow || IsChild(fgNow, gi.hwndFocus)))
			prevFocus_ = gi.hwndFocus;
	}
	// 激活这一下 Windows 会在同一拍里做焦点切换：面板从"不激活"变成前台窗口时，
	// onBlur 可能被先投递过来（尤其是点搜索框首次激活）。这不是用户切走，
	// 若按失焦处理会把面板直接收掉，所以激活期间给 onBlur 一段豁免。
	suppressBlurUntil_ = GetTickCount64() + kEditorDismissBlurGraceMs;
	// 只有需要真实键盘焦点（输入法）的这段时间才摘掉 WS_EX_NOACTIVATE。
	// 失焦 / 把焦点还回去时由 SetNoActivate(true) 装回去（见 onActivate 订阅）。
	SetNoActivate(false);
	// 热键呼出的浮层没有前台权限：首次点搜索框时 SetForegroundWindow 可能被前台锁拒绝，
	// 于是 SetFocus 把焦点给了一个"非前台窗口"，随后系统把焦点还给前台程序，
	// 触发 WM_KILLFOCUS → onBlur → 面板被收掉。借前台线程的输入队列后再抢前台，
	// 保证第一次激活就真正成功（第二次点击之所以正常，是因为第一次点击已经让本进程拿到前台权限）。
	const HWND fgBefore = GetForegroundWindow();
	if (fgBefore != hwnd)
	{
		const DWORD fgTid = fgBefore ? GetWindowThreadProcessId(fgBefore, nullptr) : 0;
		const DWORD myTid = GetCurrentThreadId();
		const bool attached = fgTid && fgTid != myTid && AttachThreadInput(fgTid, myTid, TRUE) != FALSE;
		SetForegroundWindow(hwnd);
		SetFocus(hwnd);
		if (attached) AttachThreadInput(fgTid, myTid, FALSE);
	}
	else
	{
		SetFocus(hwnd);
	}
	if (!focusInput) return;
	if (modalKind_ != ModalKind::None)
	{
		if (modalEdit_) modalEdit_->focus();
	}
	else if (search_)
	{
		search_->focus();
	}
}

void WinClipboard::SetNoActivate(bool on)
{
	if (!hwnd) return;
	LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	const LONG_PTR next = on
		? (ex | static_cast<LONG_PTR>(WS_EX_NOACTIVATE))
		: (ex & ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE));
	if (next == ex) return;   // 已经是目标状态：不额外触发 WM_STYLECHANGED / 焦点抖动
	SetWindowLongPtrW(hwnd, GWL_EXSTYLE, next);
	SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE);
}

void WinClipboard::RestorePreviousFocus()
{
	const bool wasActivated = activated_;
	activated_ = false;
	// 固定面板通常会在归还焦点后继续显示：立即恢复 WS_EX_NOACTIVATE。
	// 否则下一次点击卡片时 Windows 会先激活面板，Ctrl+V 将落到面板而不是原输入框，
	// 表现为点击无响应，需要再次点击目标窗口才能粘贴。
	if (hwnd && GetForegroundWindow() == hwnd && wasActivated
		&& prevForeground_ && IsWindow(prevForeground_)) {
		SetForegroundWindow(prevForeground_);
		// 顶层窗口恢复前台后，再把焦点交还给原来的输入子窗口。跨线程 SetFocus
		// 需要先 AttachThreadInput，否则调用会失败，粘贴仍会落到浏览器菜单或地址栏。
		const HWND focus = prevFocus_;
		if (focus && IsWindow(focus)
			&& (focus == prevForeground_ || IsChild(prevForeground_, focus))) {
			const DWORD targetTid = GetWindowThreadProcessId(prevForeground_, nullptr);
			const DWORD myTid = GetCurrentThreadId();
			const bool attached = targetTid && targetTid != myTid
				&& AttachThreadInput(targetTid, myTid, TRUE) != FALSE;
			SetFocus(focus);
			if (attached) AttachThreadInput(targetTid, myTid, FALSE);
		}
	}
	SetNoActivate(true);
	prevForeground_ = nullptr;
	prevFocus_ = nullptr;
}

void WinClipboard::CancelOutputClose()
{
	suppressBlurClose_ = false;
	if (hwnd) killTimer(kOutputCloseTimerId);
}

void WinClipboard::ScheduleOutputClose()
{
	if (pinned_ || !hwnd) {
		suppressBlurClose_ = false;
		return;
	}
	// 先挂“别让 onBlur 立刻关”的闩，再把焦点还给上一个窗口；定时器到点后
	// 绿描边已经完整显示过，再走正常淡出。
	suppressBlurClose_ = true;
	killTimer(kOutputCloseTimerId);
	setTimer(kOutputCloseDelayMs, kOutputCloseTimerId);
}

void WinClipboard::RequestClose(bool restoreFocus)
{
	CancelOutputClose();
	if (!hwnd || closeQueued_) return;
	// 面板要收：贴在旁边的标签编辑窗一起收（不保存），别留一个孤立弹窗在桌面上
	if (TagEditorOpen()) CloseTagEditor(false, restoreFocus);
	if (fadeIn_ || fadeValue_ < 0.999f)
	{
		DoClose(restoreFocus);
		return;
	}
	StartFadeOut(restoreFocus);
}

void WinClipboard::StartFadeIn()
{
	if (!hwnd) return;
	fadeIn_ = true;
	fadeValue_ = 0.f;
	if (body && body->visual) body->visual.Opacity(0.f);
	setTimer(kFadeStepMs, kFadeTimerId);
}

void WinClipboard::StartFadeOut(bool restoreFocus)
{
	HideTip();
	HideHoverPreview();
	if (!hwnd) return;
	fadeIn_ = false;
	pendingRestoreFocus_ = restoreFocus;
	pendingRestoreFocus_ = restoreFocus;
	fadeValue_ = 1.f;
	setTimer(kFadeStepMs, kFadeTimerId);
}

void WinClipboard::DoClose(bool restoreFocus)
{
	if (!hwnd) return;
	CancelOutputClose();
	HideTip();
	HideHoverPreview();
	// 标签编辑窗先收（不保存、不还原焦点，下面一起还原）
	if (TagEditorOpen()) CloseTagEditor(false, false);
	if (restoreFocus) RestorePreviousFocus();
	closeQueued_ = true;
	UninstallHooks();
	// close() 之后不要再碰成员：onDestroy 会通过 DispatcherQueue 释放 gClip
	close();
	hwnd = nullptr;
}

// 内置分类的显示名：用户改过就用改后的；否则跟语言资源走。
std::wstring WinClipboard::BuiltinName(int builtin) const
{
	auto found = renamedBuiltins_.find(builtin);
	if (found != renamedBuiltins_.end() && !found->second.empty()) return found->second;
	const wchar_t* key = BuiltinLangKey(builtin);
	return key && *key ? Lang::get(key) : std::wstring{};
}

void WinClipboard::BuildCategories()
{
	categories_.clear();
	// 默认显示：全部 / 截图 / 文字 / 图片 / 文件
	categories_.push_back({ BuiltinName(0), 0, false });
	categories_.push_back({ BuiltinName(1), 1, false });
	categories_.push_back({ BuiltinName(2), 2, false });
	categories_.push_back({ BuiltinName(3), 3, false });
	categories_.push_back({ BuiltinName(4), 4, false });
	// 和历史导航一致：收藏 / 录屏 / 其他 / 贴图 / 色值 / 链接 默认收在下卡（隐藏栏）
	// 收藏的默认外观也用 emoji 星（不再画图标字体里的星），并隐藏标题 → 只显示一颗星
	categories_.push_back({ BuiltinName(8), 8, true, L"⭐", false });
	categories_.push_back({ BuiltinName(5), 5, true });
	categories_.push_back({ BuiltinName(6), 6, true });
	categories_.push_back({ BuiltinName(7), 7, true });
	categories_.push_back({ BuiltinName(9), 9, true });
	categories_.push_back({ BuiltinName(10), 10, true });
	for (const auto& name : customCategories_)
		categories_.push_back({ name, -1, false });
}

int WinClipboard::FirstVisibleCategory() const
{
	for (int i = 0; i < static_cast<int>(categories_.size()); ++i)
		if (!categories_[static_cast<size_t>(i)].hidden) return i;
	return 0;
}

void WinClipboard::EnsureVisibleCategory()
{
	if (categories_.empty()) return;
	for (const auto& category : categories_)
		if (!category.hidden) return;
	categories_[0].hidden = false;   // 不允许把所有分类都藏到看不见
}

void WinClipboard::ReloadItems()
{
	ClipPerfScope totalScope(L"reloadItems.total");
	long long lastTick = ClipPerfOn() ? ClipPerfNowUs() : 0;
	auto mark = [&](const wchar_t* label)
	{
		if (!lastTick) return;
		const long long now = ClipPerfNowUs();
		ClipPerf(L"reloadItems.%s=%lldus", label, now - lastTick);
		lastTick = now;
	};
	auto* setting = Setting::get();
	if (!setting) return;
	historyEntries_.clear();

	// 历史条目先拿一份：既给下面的历史卡片用，也用来识别剪切板里的文件是不是本软件产出的
	const auto history = setting->getHistoryItemsForUi();
	mark(L"historyFetch");
	sourceByPath_.clear();
	for (const auto& h : history)
		if (!h.filePath.empty()) sourceByPath_[LowerCopy(h.filePath)] = h.source;

	// 类型 / 来源标签只取一次，避免逐条重复 Lang::get。
	TagCache tags = MakeTagCache();

	// 历史记录（截图 / 长截图 / 录屏 / 贴图 / 其它文件）
	// 标签用 getHistoryTagsForPaths() 一次取回：getHistoryTags() 每次都会重读并解析整份 local.json。
	std::vector<std::wstring> historyPaths;
	historyPaths.reserve(history.size());
	for (const auto& h : history) historyPaths.push_back(h.filePath);
	const auto historyTags = setting->getHistoryTagsForPaths(historyPaths);
	mark(L"historyTags");
	historyEntries_.reserve(history.size());
	size_t historyIndex = 0;
	for (const auto& h : history)
	{
		const auto& itemTags = (historyIndex < historyTags.size())
			? historyTags[historyIndex] : std::vector<std::wstring>{};
		historyEntries_.push_back(MakeHistoryEntry(h, itemTags, tags));
		++historyIndex;
	}
	mark(L"historyEntries");

	// 剪切板只加载第一页（100 条）：滚动到底再取下一页；搜索/分类/标签在 SQL 里过滤
	ReloadClipboardPage();
	mark(L"clipboardPage");
	RebuildShown();
	mark(L"rebuildShown");
}

WinClipboard::TagCache WinClipboard::MakeTagCache() const
{
	TagCache tags;
	tags.image = Lang::get(L"setting.tagImage");
	tags.text = Lang::get(L"setting.tagText");
	tags.file = Lang::get(L"setting.tagFile");
	tags.video = Lang::get(L"setting.tagVideo");
	tags.color = Lang::get(L"setting.tagColor");
	tags.link = Lang::get(L"setting.tagLink");
	return tags;
}

const std::wstring& WinClipboard::FullBody(const Entry& item) const
{
	// 普通页 / 历史条目的正文本来就是全的；只有轻量分页的长文本需要补取。
	if (!item.clip || !item.clip->textTruncated) return item.body();
	if (!item.fullBodyLoaded)
	{
		std::wstring full;
		auto* setting = Setting::get();
		if (setting && setting->clipboardDbGetText(item.item.id, full))
		{
			item.fullBody = std::move(full);
			item.fullBodyLoaded = true;
		}
		else
		{
			// 读不出来（库被占 / 条目刚好被删）：退回已加载的前缀，不让界面崩，也不缓存这次失败。
			ClipPerf(L"fullBody.loadFailed id=%s", item.item.id.c_str());
			return item.body();
		}
	}
	return item.fullBody;
}

const std::wstring& WinClipboard::SourceTagOf(TagCache& tags, const std::wstring& src) const
{
	auto found = tags.bySource.find(src);
	if (found != tags.bySource.end()) return found->second;
	return tags.bySource.emplace(src, SourceTypeTag(src)).first->second;
}

WinClipboard::Entry WinClipboard::MakeClipboardEntry(const Setting::ClipboardItem& c,
	TagCache& tags)
{
	auto* setting = Setting::get();
	Entry e;
	e.clipboard = true;
	e.clip = &c;
	e.item.id = c.id;
	e.item.filePath = c.filePath;
	e.item.files = c.files;
	e.item.width = c.width;
	e.item.height = c.height;
	e.item.createdAt = c.createdAt;
	e.item.source = L"clipboard";
	e.tags = c.tags;

	auto tagForFile = [&](const std::wstring& path, const std::wstring& fallback) -> std::wstring
	{
		auto found = sourceByPath_.find(LowerCopy(path));
		if (found != sourceByPath_.end()) return SourceTagOf(tags, found->second);
		if (setting && setting->isOwnHistoryFile(path)) return SourceTagOf(tags, L"capture");
		return fallback;
	};

	if (c.type == L"image")
	{
		e.kind = L"image";
		e.typeTag = tags.image;
		e.imagePath = c.filePath;
	}
	else if (c.type == L"files")
	{
		bool allImages = !c.files.empty();
		for (const auto& path : c.files)
		{
			// 只按扩展名判断，不访问文件系统（is_directory 在网络盘/慢盘上很慢）
			if (!LooksLikeImage(path)) { allImages = false; break; }
		}
		if (allImages)
		{
			e.kind = L"image";
			// 从本软件历史目录里复制过来的截图/长截图/贴图：沿用它的来源标签；
			// 动图（GIF / 动画 WebP / APNG）统一标「动图」。
			// 来源标签单独放第二枚，和「图片」并列显示（例如「图片」「贴图」），
			// 不能像以前那样用来源标签顶掉「图片」——否则同一个图片有贴图记录时，
			// 卡片上就只剩「贴图」了。
			// 多张图片可能是不同类型，标签统一「图片」；单张才细分为「动图」。
			const bool animated = c.files.size() == 1 && Util::isAnimatedImage(c.files.front());
			e.typeTag = animated ? Lang::get(L"setting.tagAnimated") : tags.image;
			e.imagePath = c.files.front();
			e.item.filePath = c.files.front();
			// 文件条目只存了路径，宽高是 0：卡片高度会用兜底的 120，而缩略图按
			// 220×200 画，结果图片超出卡片被裁掉。这里补一次图片头尺寸（只读头，不解码像素），
			// 让 CardHeightLogical 能按真实宽高算高度。
			const auto imageSize = Util::imageSize(c.files.front());
			e.item.width = imageSize.first;
			e.item.height = imageSize.second;
			std::wstring srcTag;
			auto found = sourceByPath_.find(LowerCopy(c.files.front()));
			if (found != sourceByPath_.end()) {
				srcTag = SourceTagOf(tags, found->second);
			}
			else if (setting && setting->isOwnHistoryFile(c.files.front())) {
				srcTag = SourceTagOf(tags, L"capture");
			}
			if (!srcTag.empty() && srcTag != e.typeTag) e.typeTag2 = srcTag;
		}
		else
		{
			e.kind = L"files";
			e.typeTag = (c.files.size() == 1)
				? tagForFile(c.files.front(), tags.file)
				: tags.file;
			// 单个视频文件：显示分辨率与时长（和录屏卡片一致）
			if (c.files.size() == 1 && LooksLikeVideoPath(c.files.front()))
			{
				const auto info = Util::mediaInfo(c.files.front());
				e.meta = FormatVideoMeta(info.width, info.height, info.durationSec);
			}
		}
	}
	else
	{
		uint32_t rgb = 0;
		// 色值 / 链接 / 普通文字统一走 Util::clipboardTextKind（与历史页标签、库里的 textKind 同一套）
		// 轻量分页的正文只有前 N 个字符：优先用库里写好的 textKind（链接可能很长，不能靠前缀猜）。
		const auto textKind = c.textKind >= 0
			? static_cast<Util::TextKind>(c.textKind) : Util::clipboardTextKind(c.text);
		if (textKind == Util::TextKind::Color && ColorText::ParseToken(c.text, &rgb))
		{
			e.kind = L"text";
			e.typeTag = tags.color;
			e.isColor = true;
			e.colorRgb = rgb;
			e.colorRgbFirst = ColorText::IsRgbSource(c.text);
		}
		else
		{
			e.kind = L"text";
			e.isLink = (textKind == Util::TextKind::Link);
			e.typeTag = e.isLink ? tags.link : tags.text;
		}
		// 同一次复制里既有文字又有位图：这张卡按原始顺序画文字 / 图片块，
		// 每块分别可点、可悬停预览。新数据直接用 parts，老数据按 imageFirst 合成两块。
		if (!c.parts.empty()) {
			for (const auto& p : c.parts) {
				if (p.image) {
					std::error_code ec;
					if (p.imagePath.empty() || !std::filesystem::exists(p.imagePath, ec)) continue;
				}
				else if (p.text.empty()) {
					continue;
				}
				e.parts.push_back(p);
			}
			bool anyImage = false;
			for (const auto& p : e.parts) if (p.image) { anyImage = true; break; }
			if (!anyImage) e.parts.clear();
		}
		if (e.parts.empty() && !c.imagePath.empty()) {
			Setting::ClipboardPart img;
			img.image = true;
			img.imagePath = c.imagePath;
			img.imageW = c.imageW;
			img.imageH = c.imageH;
			Setting::ClipboardPart txt;
			if (c.imageFirst) { e.parts.push_back(img); e.parts.push_back(txt); }
			else { e.parts.push_back(txt); e.parts.push_back(img); }
			e.partsTextFromBody = true;
		}
		if (!e.parts.empty()) {
			for (const auto& p : e.parts) {
				if (!p.image) continue;
				e.attachedImage = p.imagePath;
				break;
			}
			// 标签显示「图片 + 文字」：第一个标签是图片，第二个保留原来的文字细分
			//（普通文字 / 链接 / 色值），卡片一眼能看出这份内容两种格式都有
			if (e.typeTag2.empty()) e.typeTag2 = e.typeTag;
			e.typeTag = tags.image;
		}
	}
	return e;
}

WinClipboard::Entry WinClipboard::MakeHistoryEntry(const Setting::HistoryItem& h,
	const std::vector<std::wstring>& itemTags, TagCache& tags)
{
	auto* setting = Setting::get();
	Entry e;
	e.clipboard = false;
	e.item = h;
	e.searchTags = h.searchTags;
	e.ocrText = h.ocrText;
	// 目录扫描出来的用户文件（id == 路径且不是本软件产出的）按「图片 / 视频 / 文件」；
	// 本软件产出的沿用历史记录页的来源标签（截图 / 长截图 / 屏幕录制 / 贴图…）。
	const bool userFile = (h.id == h.filePath) && !(setting && setting->isOwnHistoryFile(h.filePath));
	const bool isRecord = (h.source == L"record");
	const bool isPin = (h.source == L"pin");
	const bool image = !isRecord && LooksLikeImage(h.filePath);
	if (isRecord)
	{
		e.kind = L"record";
		const bool animatedRecord = Util::isAnimatedImage(h.filePath);
		e.animatedRecord = animatedRecord;
		e.typeTag = animatedRecord
			? Lang::get(L"setting.srcAnimatedRecord")
			: (userFile ? tags.video : SourceTagOf(tags, h.source));
		// 旧的录屏条目没记宽高/时长：从视频文件补一次（结果按路径缓存）
		int vw = h.width, vh = h.height, dur = h.durationSec;
		if ((vw <= 0 || vh <= 0 || dur <= 0) && !h.filePath.empty())
		{
			const auto info = Util::mediaInfo(h.filePath);
			if (vw <= 0 || vh <= 0) { vw = info.width; vh = info.height; }
			if (dur <= 0) dur = info.durationSec;
		}
		e.item.width = vw;
		e.item.height = vh;
		e.meta = FormatVideoMeta(vw, vh, dur);
		// 录屏在历史页有缩略图（Cache\Images\Thumb\<id>.png）：剪贴板面板也直接用，
		// 别再画一个「未知文件」图标。缩略图还没生成时退回文件图标/悬停信息。
		if (setting)
		{
			const auto thumb = setting->getHistoryThumbDir() / (h.id + L".png");
			std::error_code ec;
			if (std::filesystem::exists(thumb, ec))
			{
				e.imagePath = thumb.wstring();
				if (vw <= 0 || vh <= 0)
				{
					const auto size = Util::imageSize(e.imagePath);
					if (size.first > 0 && size.second > 0)
					{
						e.item.width = size.first;
						e.item.height = size.second;
					}
				}
			}
		}
	}
	else if (image)
	{
		e.kind = isPin ? L"image" : L"screenshot";
		e.typeTag = Util::isAnimatedImage(h.filePath)
			? Lang::get(L"setting.tagAnimated")
			: (userFile ? tags.image : SourceTagOf(tags, h.source));
		e.imagePath = h.filePath;
		// 目录扫描出来的用户图片可能没记宽高：补一次图片头尺寸，卡片才能按比例撑高。
		if (e.item.width <= 0 || e.item.height <= 0)
		{
			const auto imageSize = Util::imageSize(h.filePath);
			e.item.width = imageSize.first;
			e.item.height = imageSize.second;
		}
	}
	else
	{
		e.kind = L"files";
		e.typeTag = userFile ? tags.file : SourceTagOf(tags, h.source);
		// 用户目录里扫到的视频文件也给分辨率/时长
		if (LooksLikeVideoPath(h.filePath))
		{
			const auto info = Util::mediaInfo(h.filePath);
			e.meta = FormatVideoMeta(info.width, info.height, info.durationSec);
		}
	}
	e.tags = itemTags;
	return e;
}

void WinClipboard::BuildClipboardQuery()
{
	clipQuery_ = Setting::ClipboardQuery{};
	clipboardCategoryEmpty_ = false;
	if (filter_ >= 0 && filter_ < static_cast<int>(categories_.size()))
	{
		const auto& category = categories_[static_cast<size_t>(filter_)];
		if (ClipboardCategory::isAll(category.builtin))
		{
			// 全部：不按 kind 过滤
		}
		else if (ClipboardCategory::isHistoryOnly(category.builtin))
		{
			// 截图 / 录屏 / 其他 / 贴图：只有历史条目
			clipboardCategoryEmpty_ = true;
		}
		else if (const int kind = ClipboardCategory::kindOf(category.builtin))
		{
			clipQuery_.kind = kind;
		}
		else if (ClipboardCategory::isFavorites(category.builtin))
		{
			clipQuery_.favoritesOnly = true;
			if (auto* setting = Setting::get())
				clipQuery_.favoriteIds = setting->getFavoriteClipboardIds();
		}
		else
		{
			clipQuery_.tag = category.name;   // 自定义分类
		}
	}
	// 标签筛选优先（分类和标签同时存在时，分页以标签为准，内存里的 MatchesFilter 会再兜一次）
	if (!tagFilterTag_.empty()) clipQuery_.tag = tagFilterTag_;
	clipQuery_.search = query_;

	// 关键词顺带命中「分类名」：输入 tp 也能把图片类条目搜出来（和字体搜索同一套首字母）。
	// 标签名不必在这里算：标签是逐条存在库里的，SQL 侧用 snowair_initials(tags) 直接匹配。
	searchAll_ = false;
	searchKinds_.clear();
	searchFavorites_ = false;
	const std::wstring needle = LowerCopy(query_);
	if (!needle.empty())
	{
		for (const auto& category : categories_)
		{
			if (!TextInitials::nameHits(category.name, needle)) continue;
			if (ClipboardCategory::isAll(category.builtin))
			{
				searchAll_ = true;
				continue;
			}
			if (const int kind = ClipboardCategory::kindOf(category.builtin))
			{
				if (std::find(searchKinds_.begin(), searchKinds_.end(), kind) == searchKinds_.end())
					searchKinds_.push_back(kind);
				continue;
			}
			if (ClipboardCategory::isFavorites(category.builtin)) searchFavorites_ = true;
			// 1/5/6/7 只属于历史页；自定义分类本身是标签，走 SQL 的标签匹配
		}
	}
	clipQuery_.searchAll = searchAll_;
	clipQuery_.searchKinds = searchKinds_;
	if (searchFavorites_)
	{
		if (auto* setting = Setting::get())
			clipQuery_.searchFavoriteIds = setting->getFavoriteClipboardIds();
	}
}

void WinClipboard::ReloadClipboardPage()
{
	auto* setting = Setting::get();
	if (!setting) return;
	clipStore_.clear();
	clipScanOffset_ = 0;
	clipTotal_ = 0;
	clipHasMore_ = false;
	clipPaged_ = false;
	BuildClipboardQuery();

	if (clipboardCategoryEmpty_)
	{
		clipPaged_ = true;
		clipTotal_ = 0;
		clipHasMore_ = false;
		RebuildEntries();
		return;
	}

	std::vector<Setting::ClipboardItem> page;
	size_t raw = 0;
	const int configuredPageSize = setting->getClipboardFloatPageSize();
	const size_t pageLimit = configuredPageSize < 0
		? (std::numeric_limits<size_t>::max)() / 2
		: static_cast<size_t>(configuredPageSize);
	const long long qStart = ClipPerfOn() ? ClipPerfNowUs() : 0;
	const bool ok = setting->clipboardDbQueryPage(
		clipQuery_, clipScanOffset_, pageLimit, page, &raw, kPreviewLoadChars);
	if (qStart) ClipPerf(L"clipboardPage.query=%lldus rows=%zu", ClipPerfNowUs() - qStart, page.size());
	if (!ok)
	{
		// 加密模式 / 库打不开：退回整份列表（行为和旧版一致，不分页）
		auto all = setting->getClipboardItems();
		for (auto& it : all) clipStore_.push_back(std::move(it));
		clipTotal_ = clipStore_.size();
		clipScanOffset_ = clipTotal_;
		clipHasMore_ = false;
		clipPaged_ = false;
	}
	else
	{
		clipPaged_ = true;
		for (auto& it : page) clipStore_.push_back(std::move(it));
		clipScanOffset_ += raw;
		size_t total = 0;
		const long long cStart = ClipPerfOn() ? ClipPerfNowUs() : 0;
		setting->clipboardDbQueryCount(clipQuery_, total);
		if (cStart) ClipPerf(L"clipboardPage.count=%lldus total=%zu", ClipPerfNowUs() - cStart, total);
		clipTotal_ = total;
		clipHasMore_ = clipScanOffset_ < clipTotal_;
	}
	RebuildEntries();
	ClipPerf(L"clipboardPage.entries=%zu", clipStore_.size());
}

void WinClipboard::RebuildEntries()
{
	ClipPerfScope entriesScope(L"rebuildEntries.total");
	TagCache tags = MakeTagCache();
	resolvedFileTargets_.clear();   // 快捷方式目标可能已改动，重载列表时重新解析

	droppedClipboardDupes_ = 0;
	auto* setting = Setting::get();
	const std::filesystem::path thumbDir = setting
		? setting->getHistoryThumbDir() : std::filesystem::path{};
	std::vector<Entry> list;
	list.reserve(clipStore_.size() + historyEntries_.size());
	for (const auto& c : clipStore_)
	{
		Entry entry = MakeClipboardEntry(c, tags);
		if (ClipboardFileCoveredByHistory(entry))
		{
			++droppedClipboardDupes_;
			continue;
		}
		entry.pinned = entry.clip && entry.clip->pinned;
		if (setting && !entry.item.id.empty()
			&& (entry.kind == L"image" || entry.kind == L"screenshot" || entry.kind == L"record"
				|| !entry.attachedImage.empty()))
			entry.thumbPath = (thumbDir / (entry.item.id + L".png")).wstring();
		list.push_back(std::move(entry));
	}
	// 同一个文件可能同时有「贴图」和「截图」两条历史记录（例如把一张截图贴到屏幕上）：
	// 先把每个路径拥有的来源收集起来，后面合并成一张卡。
	std::unordered_map<std::wstring, std::vector<std::wstring>> sourcesByPath;
	std::unordered_map<std::wstring, long long> newestByPath;
	mergedIdsByPath_.clear();
	for (const auto& h : historyEntries_)
	{
		if (h.item.filePath.empty() || h.item.source.empty()) continue;
		const std::wstring key = LowerCopy(h.item.filePath);
		auto& srcs = sourcesByPath[key];
		if (std::find(srcs.begin(), srcs.end(), h.item.source) == srcs.end())
			srcs.push_back(h.item.source);
		auto& newest = newestByPath[key];
		if (h.item.createdAt > newest) newest = h.item.createdAt;
		if (!h.item.id.empty()) mergedIdsByPath_[key].push_back(h.item.id);
	}
	for (const auto& h : historyEntries_)
	{
		Entry entry = h;
		const std::wstring pathKey = entry.item.filePath.empty()
			? std::wstring{} : LowerCopy(entry.item.filePath);
		if (!pathKey.empty())
		{
			const auto& srcs = sourcesByPath[pathKey];
			const bool hasPin = std::find(srcs.begin(), srcs.end(), L"pin") != srcs.end();
			const bool hasOther = std::any_of(srcs.begin(), srcs.end(),
				[](const std::wstring& s) { return s != L"pin"; });
			// 「贴图」只是同一张图的另一种用法：已有原始来源（截图 / 录屏…）时不再单独成卡
			if (entry.item.source == L"pin" && hasOther) continue;
			// 有贴图记录就把「贴图」并到同一张卡的第二枚标签，两个标签同时显示
			if (entry.typeTag2.empty() && hasPin && entry.item.source != L"pin")
				entry.typeTag2 = SourceTagOf(tags, L"pin");
			// 合并后按这张图最近一次被用到的时刻排序（贴屏往往比截图晚）
			if (auto found = newestByPath.find(pathKey); found != newestByPath.end())
				entry.item.createdAt = (std::max)(entry.item.createdAt, found->second);
		}
		// 历史 / 截图 / 录屏卡片也能置顶（图片卡最常见）：置顶表在本地历史索引里，
		// 剪贴板库里的 pinned 只覆盖剪贴板条目。
		entry.pinned = setting && setting->isHistoryItemPinned(entry.item);
		if (setting && !entry.item.id.empty()
			&& entry.item.id.find_first_of(L"\\/:") == std::wstring::npos
			&& (entry.kind == L"image" || entry.kind == L"screenshot" || entry.kind == L"record"))
			entry.thumbPath = (thumbDir / (entry.item.id + L".png")).wstring();
		list.push_back(std::move(entry));
	}
	// 置顶的卡片永远排在最上面；同组内按时间倒序（同时间保持原顺序）
	std::stable_sort(list.begin(), list.end(), [](const Entry& a, const Entry& b)
	{
		if (a.pinned != b.pinned) return a.pinned > b.pinned;
		return a.item.createdAt > b.item.createdAt;
	});
	items_ = std::move(list);
	ClipPerf(L"rebuildEntries.items=%zu dropDupes=%zu", items_.size(), droppedClipboardDupes_);
}

bool WinClipboard::ClipboardFileCoveredByHistory(const Entry& item) const
{
	// 只处理剪贴板来源的文件条目；图片 / 文字条目不在去重范围内。
	if (!item.clipboard || item.item.files.empty()) return false;
	// 手动置顶的卡片保留，不参与自动去重。
	if (item.clip && item.clip->pinned) return false;
	// 录屏 / 截图收尾会先把成片放进剪贴板，剪贴板监听可能再记录一条。
	// 历史中已有同一文件的条目（带缩略图），这条文件卡属于重复项。
	// 所有路径都能在历史中找到时才丢弃，混合文件组保持原样。
	for (const auto& path : item.item.files)
	{
		if (sourceByPath_.find(LowerCopy(path)) == sourceByPath_.end()) return false;
	}
	return true;
}

bool WinClipboard::AppendClipboardPage()
{
	if (!clipPaged_ || !clipHasMore_ || clipLoading_) return false;
	auto* setting = Setting::get();
	if (!setting) return false;
	clipLoading_ = true;
	std::vector<Setting::ClipboardItem> page;
	size_t raw = 0;
	const int configuredPageSize = setting->getClipboardFloatPageSize();
	const size_t pageLimit = configuredPageSize < 0
		? (std::numeric_limits<size_t>::max)() / 2
		: static_cast<size_t>(configuredPageSize);
	const bool ok = setting->clipboardDbQueryPage(
		clipQuery_, clipScanOffset_, pageLimit, page, &raw, kPreviewLoadChars);
	if (ok)
	{
		for (auto& it : page) clipStore_.push_back(std::move(it));
		clipScanOffset_ += raw;
		// raw 是本次扫描过的库行数（含被过滤掉的）。查成功但没有扫描进度时
		// 必须结束分页，否则调用方会一直以为还有下一页。
		clipHasMore_ = raw > 0 && clipScanOffset_ < clipTotal_;
	}
	clipLoading_ = false;
	return ok && raw > 0;
}

void WinClipboard::MaybeLoadMore()
{
	if (!AppendClipboardPage()) return;
	RebuildEntries();
	RebuildShown();
}

void WinClipboard::RefreshForQueryChange()
{
	// 搜索时临时滚到顶部，并记录进入搜索前的滚动位置；清空搜索词后恢复该位置。
	const float restoreY = query_.empty() ? preSearchScrollY_ : -1.f;
	if (!query_.empty()) {
		// 进入搜索（或继续改关键词）：只记第一次进入时的位置，并临时滚到顶部
		if (preSearchScrollY_ < 0.f) preSearchScrollY_ = scrollY_;
	}
	else {
		// 清空搜索：本次会话结束，准备恢复
		preSearchScrollY_ = -1.f;
	}

	ReloadClipboardPage();
	RebuildShown();
	if (restoreY >= 0.f) {
		// 清空搜索后重新按分页加载，必要时补几页，保证能回到离开时的位置
		const float d = (dpi > 0.f) ? dpi : 1.f;
		const float viewport = listRect_.bottom - listRect_.top;
		const float need = restoreY + (viewport > 0.f ? viewport : 0.f);
		constexpr int pagesPerBatch{ 8 };
		for (;;) {
			if (!clipHasMore_ || cardsContentH_ * d >= need) break;
			// 每批只重建一次列表：回补多页时不能每页都 Sort/Relayout 整份数据。
			int loaded = 0;
			while (loaded < pagesPerBatch && AppendClipboardPage()) ++loaded;
			if (loaded == 0) break;
			RebuildEntries();
			RebuildShown();
		}
		scrollY_ = restoreY;
		ClampScroll();
	}
	else if (!query_.empty()) {
		scrollY_ = 0.f;
	}
	refresh();
}

// 剪贴板监听在隐藏窗的 WndProc 里同步写库：这里只标脏并投递到下一拍，
// 不在写入路径里重排列表（否则可能和当前这次写入 / 面板点击处理交错）。
void WinClipboard::OnClipboardContentAdded()
{
	if (!hwnd || closeQueued_ || !fadeIn_ || clipboardRefreshQueued_) return;
	clipboardRefreshQueued_ = true;
	auto weak = body ? body->getWeakThis() : std::weak_ptr<bool>{};
	auto run = [this, weak]()
	{
		if (!weak.lock()) return;
		clipboardRefreshQueued_ = false;
		RefreshAfterClipboardContentAdded();
	};
	if (auto* app = Ling::App::get(); app && app->dq.TryEnqueue(run)) return;
	clipboardRefreshQueued_ = false;   // 退出中 / App 已拆：下次打开会重新读库
}

void WinClipboard::RefreshAfterClipboardContentAdded()
{
	if (!hwnd || closeQueued_ || !fadeIn_) return;
	// 标签编辑窗的保存按「卡片下标」找目标：编辑期间先别重排，避免保存到别的条目。
	if (TagEditorOpen()) return;
	HideTip();
	// 只重载剪切板分页，截图 / 录屏等历史条目不用跟着重扫目录。
	ReloadClipboardPage();
	RebuildShown();
	// 新内容固定出现在顶部：回到列表顶部，用户不用再滚回去找。
	scrollY_ = 0.f;
	// 搜索中仍要保留进入搜索前的滚动位置，清空关键词后才有位置可回。
	if (query_.empty()) preSearchScrollY_ = -1.f;
	// 新卡片插在最前面，原下标会整体后移：清掉键盘选中，避免 Enter 误贴到别的条目。
	ClearKeyboardSelection(false);
	sel_ = -1;
	refresh();
}

void WinClipboard::RebuildShown()
{
	ClipPerfScope totalScope(L"rebuildShown.total");
	// 卡片和 shown_ 下标的对应关系要从头重排了：停悬预览是按「卡片下标」缓存当前内容的
	// （hoverPreviewShown_），而它只在鼠标移动时才重算。所以这里必须先收起 ——
	// 否则删掉当前这张卡、鼠标又没动时，右边会一直挂着已经删掉的那条内容；
	// 更糟的是下标顺移后，新占用同一位置的那条会被误判成「同一张卡」而不再更新。
	HideHoverPreview();
	lastCardClickShown_ = -1;
	lastCardClickPart_ = 0;
	lastCardClickLine_ = -1;
	lastCardClickAt_ = 0;
	shown_.clear();
	rowHeights_.clear();
	rowTops_.clear();
	rowTextH_.clear();
	copiedShown_ = -1;   // 下标会变，绿描边不再指向原来那条
	copiedItem_ = -1;

	// 搜索已经在 SQL 里过滤过；这里只对当前已加载的条目做一次内存兜底。
	const std::wstring needle = query_.empty() ? std::wstring{} : LowerCopy(query_);

	size_t historyShown = 0;
	auto append = [&](int i)
	{
		auto& item = items_[static_cast<size_t>(i)];
		if (!MatchesFilter(item) || !MatchesQuery(item, needle)) return;
		if (!tagFilterTag_.empty() &&
			std::find(item.tags.begin(), item.tags.end(), tagFilterTag_) == item.tags.end())
			return;
		shown_.push_back(i);
		if (!item.clipboard) ++historyShown;
	};

	for (int i = 0; i < static_cast<int>(items_.size()); ++i) append(i);
	ClipPerf(L"rebuildShown.filtered shown=%zu", shown_.size());

	// 高度、列位置、分栏都由同一处算：宽度变了只重排不重建 shown_。
	RelayoutRows();
	ClipPerf(L"rebuildShown.relayout done");

	// 右下角「共 N 条」：分页时用 SQL 的总数（而不是已加载的条数），历史条目按内存命中数补上；
	// 本页里被当成「历史已有」丢掉的文件条目要从剪贴板总数里减掉。
	const size_t effectiveClipTotal = clipTotal_ > droppedClipboardDupes_
		? clipTotal_ - droppedClipboardDupes_ : 0;
	totalShown_ = clipPaged_ ? (effectiveClipTotal + historyShown)
		: static_cast<size_t>(shown_.size());

	if (shown_.empty()) sel_ = -1;
	else if (sel_ >= 0) sel_ = std::clamp(sel_, 0, static_cast<int>(shown_.size()) - 1);
	hover_ = -1;
	hoverPart_ = -1;
	hoverAction_ = 0;
}

int WinClipboard::EstimatePreviewLines(const std::wstring& text, float contentW) const
{
	// 只按字符宽度粗估：13px 微软雅黑下全角≈13px、半角≈6.5px，栏宽取当前
	// 卡片内容宽（多栏时比单栏窄，估出来的行数会相应变多）。最多算到 3 行就停 ——
	// 超过 3 行的正文本来也只显示 3 行。显式换行也占一行，且行宽从新行重新算。
	if (text.empty()) return 1;
	const float lineW = (std::max)(40.f, contentW);
	float width = 0.f;
	int lines = 1;
	for (size_t i = 0; i < text.size() && lines < kCardMaxLines; ++i)
	{
		const wchar_t ch = text[i];
		if (ch == L'\r') continue;
		if (ch == L'\n') { ++lines; width = 0.f; continue; }
		width += (ch >= 0x2E80 && ch <= 0x9FFF) || (ch >= 0xA000 && ch <= 0xFFEF)
			? 13.f : 6.5f;
		while (width >= lineW && lines < kCardMaxLines) { ++lines; width -= lineW; }
	}
	return lines;
}

float WinClipboard::MeasureVisibleRow(int shownIndex)
{
	const long long mStart = ClipPerfOn() ? ClipPerfNowUs() : 0;
	if (shownIndex < 0 || shownIndex >= static_cast<int>(shown_.size())) return 0.f;
	const int itemIndex = shown_[static_cast<size_t>(shownIndex)];
	if (itemIndex < 0 || itemIndex >= static_cast<int>(items_.size())) return 0.f;
	auto& item = items_[static_cast<size_t>(itemIndex)];
	if (item.kind != L"text" || item.isColor) return rowHeights_[static_cast<size_t>(shownIndex)];
	// 只认「同一栏宽下量出来的」高度：换栏目宽度后按新宽重量一次。
	if (item.measuredH >= 0.f && item.measuredW == cardContentW_)
		return rowHeights_[static_cast<size_t>(shownIndex)];

	float totalH = 0.f;
	if (!item.parts.empty())
	{
		// 图文卡：保持「图片列在左、文字列在右」。左侧所有缩略图竖排，
		// 右侧各段文字竖排（每段最多前三行）；内容高取两列较高的一列。
		item.partH.assign(item.parts.size(), 0.f);
		const float leftW = PartsImageColumnWidth(item);
		const float textW = (std::max)(40.f,
			cardContentW_ - (leftW > 0.f ? leftW + kPartGap : 0.f));
		float textTotal = 0.f;
		int textNodes = 0;
		for (size_t i = 0; i < item.parts.size(); ++i)
		{
			const auto& part = item.parts[i];
			if (part.image) continue;
			if (textNodes++ > 0) textTotal += kPartTextGap;
			float th = 0.f;
			MeasurePreviewLines(PreviewText(PartText(item, i)), &th, textW);
			item.partH[i] = th / dpi;
			textTotal += th / dpi;
		}
		totalH = (std::max)(textTotal, PartsImageColumnHeight(item));
	}
	else
	{
		float textH = 0.f;
		MeasurePreviewLines(PreviewText(item.body()), &textH, 0.f);
		totalH = textH / dpi;
	}
	item.measuredH = totalH;
	item.measuredW = cardContentW_;
	// 高度变了会带动同列后面的卡（以及栏数里的「最长列」），整表重排最稳。
	RelayoutRows();
	if (mStart) ClipPerf(L"paint.measureRow idx=%d us=%lldus", shownIndex, ClipPerfNowUs() - mStart);
	return rowHeights_[static_cast<size_t>(shownIndex)];
}

bool WinClipboard::InBuiltinCategory(const Entry& item, int builtin) const
{
	switch (builtin)
	{
	// 「全部」代表全部内容，不是普通分类：不管它被拖到第几位，都匹配所有条目。
	case 0: return true;
	case 1: return item.kind == L"screenshot";
	case 5: return item.item.source == L"record";
	case 6:
		return item.item.source != L"record" && item.item.source != L"pin"
			&& item.kind != L"screenshot" && item.kind != L"image"
			&& item.kind != L"text" && item.kind != L"files";
	case 7: return item.item.source == L"pin";
	case 8: return Setting::get() && Setting::get()->isFavoriteItem(item.item);
	default: break;
	}
	// 2/3/4/9/10：分类号与 kind 同一套映射（ClipboardCategory::kindOf）
	switch (ClipboardCategory::kindOf(builtin))
	{
	// 「文字」保持包含全部文字条目（色值 / 链接也能在「文字」里找到，和以前一致）；
	// 色值 / 链接是额外的细分分类
	case 2: return item.kind == L"text";
	// 「图片」包含普通图片、截图、贴图，以及动图录屏
	case 3: return item.kind == L"image" || item.kind == L"screenshot" || item.animatedRecord;
	// 动图录屏算图片，不再出现在「文件」；普通视频/录屏仍在文件里
	case 4: return item.kind == L"files" || (item.kind == L"record" && !item.animatedRecord);
	case 9: return item.isColor;
	case 10: return item.isLink;
	default: return false;
	}
}

bool WinClipboard::MatchesFilter(const Entry& item) const
{
	if (filter_ < 0 || filter_ >= static_cast<int>(categories_.size())) return true;
	const auto& category = categories_[static_cast<size_t>(filter_)];
	if (category.builtin >= 0) return InBuiltinCategory(item, category.builtin);
	return std::find(item.tags.begin(), item.tags.end(), category.name) != item.tags.end();
}

bool WinClipboard::MatchesQuery(const Entry& item, const std::wstring& needle) const
{
	if (needle.empty()) return true;
	// 轻量分页的正文只加载了前 N 个字符、隐藏 OCR 全文也没读：当前页是 SQL 用全文过滤出来的，
	// 这里不能再拿前缀 / 空 OCR 去判「没命中」而把 SQL 选中的条目筛掉（历史条目仍走内存判定）。
	if (item.clip && clipPaged_) return true;
	// 关键词命中了「全部」分类：等同不过滤（输入 qb 也能把全部条目搜出来）
	if (searchAll_) return true;
	// 关键词命中了某个分类名（tp → 图片）：该分类下的条目都算命中
	for (const int kind : searchKinds_)
		if (InBuiltinCategory(item, kind)) return true;
	// 关键词命中了「收藏」：收藏条目都算命中
	if (searchFavorites_ && Setting::get() && Setting::get()->isFavoriteItem(item.item)) return true;
	// 卡片上的类型标签（图片 / 文字 / 文件 / 截图…）：按名字或首字母命中
	if (!item.typeTag.empty() && TextInitials::nameHits(item.typeTag, needle)) return true;
	if (ContainsNoCase(item.body(), needle)) return true;
	if (ContainsNoCase(item.item.filePath, needle)) return true;
	// 图片自动识别出的全文：搜图里的任意文字都能找到这张图
	if (ContainsNoCase(item.clip ? item.clip->ocrText : item.ocrText, needle)) return true;
	for (const auto& path : item.item.files)
		if (ContainsNoCase(path, needle)) return true;
	for (const auto& tag : item.tags)
		if (ContainsNoCase(tag, needle) || TextInitials::nameHits(tag, needle)) return true;
	// 隐藏搜索词（身份证 / 银行卡等）：要整词命中，输入「身份」「银行」不算
	if (item.clip)
	{
		for (const auto& tag : item.clip->searchTags)
			if (_wcsicmp(tag.c_str(), needle.c_str()) == 0) return true;
	}
	for (const auto& tag : item.searchTags)
		if (_wcsicmp(tag.c_str(), needle.c_str()) == 0) return true;
	return false;
}

int WinClipboard::MeasurePreviewLines(const std::wstring& text, float* outHeight, float widthLogical)
{
	if (outHeight) *outHeight = 0.f;
	if (text.empty() || !bodyFormat_) return 0;
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->dwriteFactory) return 0;
	const float d = dpi > 0.f ? dpi : 1.f;
	const float width = (std::max)(40.f, widthLogical > 0.f ? widthLogical : cardContentW_) * d;
	ComPtr<IDWriteTextLayout> layout;
	if (FAILED(d2d->dwriteFactory->CreateTextLayout(text.c_str(),
		static_cast<UINT32>(text.size()), bodyFormat_.Get(), width, 4096.f,
		layout.GetAddressOf())) || !layout)
		return 0;
	layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
	layout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM,
		kCardLineSpacing * d, kCardLineSpacing * d * 0.75f);
	DWRITE_LINE_METRICS lineMetrics[64]{};
	UINT32 lineCount = 0;
	if (FAILED(layout->GetLineMetrics(lineMetrics, 64, &lineCount)) || lineCount == 0) return 0;
	const int visible = (std::min)(kCardMaxLines, static_cast<int>(lineCount));
	if (outHeight)
	{
		float h = 0.f;
		for (int i = 0; i < visible; ++i) h += lineMetrics[i].height;
		*outHeight = h;
	}
	return visible;
}

// 图文卡里单张图片的缩略图尺寸（逻辑像素）：按原图比例装进 80×80 以内。
// 极扁 / 极窄的图给一个最小边，否则缩略图会细成一条、点不中。
D2D1_SIZE_F WinClipboard::AttachedThumbSize(int w, int h) const
{
	constexpr float kMax = 80.f;
	constexpr float kMinSide = 28.f;
	float fw = static_cast<float>(w > 0 ? w : 4);
	float fh = static_cast<float>(h > 0 ? h : 3);
	const float fit = (std::min)(kMax / fw, kMax / fh);
	float tw = fw * fit;
	float th = fh * fit;
	if (tw < kMinSide) { th *= kMinSide / tw; tw = kMinSide; }
	if (th < kMinSide) { tw *= kMinSide / th; th = kMinSide; }
	return D2D1::SizeF((std::min)(tw, kMax), (std::min)(th, kMax));
}

const std::wstring& WinClipboard::PartText(const Entry& item, size_t index) const
{
	static const std::wstring empty;
	if (index >= item.parts.size()) return empty;
	const auto& p = item.parts[index];
	if (!p.image && item.partsTextFromBody) return FullBody(item);
	return p.text;
}

bool WinClipboard::HasImageParts(const Entry& item) const
{
	for (const auto& p : item.parts) if (p.image) return true;
	return false;
}

float WinClipboard::EstimatePartsHeight(const Entry& item) const
{
	const float leftW = PartsImageColumnWidth(item);
	const float textW = (std::max)(40.f,
		cardContentW_ - (leftW > 0.f ? leftW + kPartGap : 0.f));
	float textH = 0.f;
	int textNodes = 0;
	for (size_t i = 0; i < item.parts.size(); ++i) {
		if (item.parts[i].image) continue;
		if (textNodes++ > 0) textH += kPartTextGap;
		textH += EstimatePreviewLines(PreviewText(PartText(item, i)), textW) * kCardLineSpacing;
	}
	return (std::max)(18.f, (std::max)(textH, PartsImageColumnHeight(item)));
}

float WinClipboard::PartsImageColumnWidth(const Entry& item) const
{
	float w = 0.f;
	for (const auto& p : item.parts)
		if (p.image) w = (std::max)(w, AttachedThumbSize(p.imageW, p.imageH).width);
	return w;
}

float WinClipboard::PartsImageColumnHeight(const Entry& item) const
{
	float h = 0.f;
	int images = 0;
	for (const auto& p : item.parts) {
		if (!p.image) continue;
		if (images++ > 0) h += kPartGap;
		h += AttachedThumbSize(p.imageW, p.imageH).height;
	}
	return h;
}

float WinClipboard::CardHeightLogical(const Entry& item, float textContentH) const
{
	float contentH = 18.f;
	if (item.isColor)
	{
		contentH = kColorContentH;
	}
	else if ((item.kind == L"files" || item.kind == L"image") && item.item.files.size() > 1)
	{
		const size_t visible = (std::min)(item.item.files.size(), kMultiFileLimit);
		contentH = static_cast<float>(visible) * kMultiFileRowH
			+ static_cast<float>(visible - 1) * kMultiFileRowGap;
		if (item.item.files.size() > visible)
			contentH += kMultiFileRowGap + kMultiFileMoreH;
	}
	else if (item.kind == L"files")
	{
		contentH = kFilesContentH;
	}
	else if (item.kind == L"image" || item.kind == L"screenshot" || item.kind == L"record")
	{
		float fit = 1.f;
		if (item.item.width > 0 && item.item.height > 0)
		{
			// 缩略图最大宽 = 栏内可用宽（多栏时小于 220）：卡高按实际能画出的
			// 尺寸算，否则窄栏里图按 220 的高度占位、下面留一大块空。
			const float maxW = (std::min)((std::max)(40.f, cardContentW_), kThumbW);
			fit = (std::min)({ 1.f,
				maxW / static_cast<float>(item.item.width),
				kThumbH / static_cast<float>(item.item.height) });
			contentH = static_cast<float>(item.item.height) * fit;
		}
		else
		{
			contentH = 120.f;
		}
		contentH = (std::max)(24.f, contentH);
	}
	else
	{
		contentH = (std::max)(18.f, textContentH);
	}
	return kCardBaseH + contentH;
}

float WinClipboard::ContentHeightLogical() const
{
	return cardsContentH_;
}

// 栏数 / 栏宽 / 卡片正文宽：只由面板宽决定，跟条目数无关的部分在这里，
// 头部（搜索框、胶囊）和卡片重排都读同一份，避免两处算出来的栏宽不一致。
void WinClipboard::ComputeColumns()
{
	const float s = dpi > 0.f ? dpi : 1.f;
	const float L = w / s;
	const float listW = (std::max)(kMinCardW, L - kPad * 2.f);
	int cols = static_cast<int>(std::floor((listW + kCardGap) / (kMinCardW + kCardGap)));
	cols = (std::max)(1, cols);
	// 不按条目数收窄栏数：只剩两三条时也让卡片保持正常栏宽，宁可右边空着；
	// 否则宽面板 + 少量结果会把单张卡拉成「大字报」。
	cardCols_ = cols;
	cardColW_ = (listW - kCardGap * (cols - 1)) / static_cast<float>(cols);
	cardContentW_ = (std::max)(60.f, cardColW_ - kCardPadX * 2.f);
}

// 依当前窗口宽算：栏数、栏宽、头部两种排法，以及搜索/图标/胶囊/列表矩形。
// 只依赖 w/h/dpi，绘制前调用一次即可；搜索 TextBox 的宽也在这里同步。
void WinClipboard::UpdateMetrics()
{
	const float s = dpi > 0.f ? dpi : 1.f;
	const float W = w;
	const float H = h;
	const float L = W / s;
	metricsPanelW_ = L;
	ComputeColumns();

	// 宽屏：搜索框不再拉满整行，和分类、设置/筛选并成一行；窄屏保留原两行头部。
	headerSingleRow_ = L >= kHeaderMergeW;

	float searchW = kPad * 2.f;
	if (headerSingleRow_)
	{
		// 搜索框正好对齐第 1 栏卡片宽：左边和卡片左缘齐、右边和第一栏右缘齐，
		// 宽屏下看着是一条整齐的竖线；至少给胶囊留 180px。
		const float maxSearch = L - kPad * 2.f
			- (kFilterW * 2.f + kFilterGap * 2.f) - 8.f - 180.f;
		searchW = (std::min)(std::clamp(cardColW_, kHeaderSearchMinW, kHeaderSearchMaxW),
			(std::max)(kHeaderSearchMinW, maxSearch));
	}
	else
	{
		searchW = L - kPad * 2.f - kFilterW * 2.f - kFilterGap * 2.f;
	}
	searchRect_ = D2D1::RectF(kPad * s, kSearchTop * s,
		(kPad + searchW) * s, (kSearchTop + kSearchH) * s);
	filterButtonRect_ = D2D1::RectF(W - (kPad + kFilterW) * s, kSearchTop * s,
		W - kPad * s, (kSearchTop + kSearchH) * s);
	settingsButtonRect_ = D2D1::RectF(filterButtonRect_.left - (kFilterW + kFilterGap) * s,
		kSearchTop * s, filterButtonRect_.left - kFilterGap * s, (kSearchTop + kSearchH) * s);

	if (headerSingleRow_)
	{
		// 胶囊和搜索框同一行、垂直居中；右侧留 8px 再接设置/筛选图标。
		const float chipTop = (kSearchTop + (kSearchH - kChipH) * 0.5f) * s;
		const float chipRight = settingsButtonRect_.left - 8.f * s;
		chipsRowRect_ = D2D1::RectF(searchRect_.right + kSearchGap * s, chipTop,
			(std::max)(searchRect_.right + kSearchGap * s + 40.f * s, chipRight),
			chipTop + kChipH * s);
		listRect_ = D2D1::RectF(kPad * s, (kSearchTop + kSearchH + kListGap) * s,
			W - kPad * s, H - kPad * s);
	}
	else
	{
		chipsRowRect_ = D2D1::RectF(kPad * s, ChipTopLogical() * s,
			W - kPad * s, (ChipTopLogical() + kChipH) * s);
		listRect_ = D2D1::RectF(kPad * s, ListTopLogical() * s, W - kPad * s, H - kPad * s);
	}
	if (listRect_.bottom < listRect_.top) listRect_.bottom = listRect_.top;

	// 搜索框是真正的 Ling TextBox：宽跟着几何走，只在变化时改节点（避免反复标脏）。
	if (search_)
	{
		const float nodeW = (searchRect_.right - searchRect_.left) / s;
		if (std::fabs(nodeW - searchNodeW_) > 0.01f)
		{
			searchNodeW_ = nodeW;
			search_->setSize(nodeW, kSearchH);
		}
	}
	// 清除按钮压在搜索框右侧内沿；父容器是整块面板，所以按搜索框右缘反算右边距。
	if (searchClear_)
	{
		const float clearRight = L - searchRect_.right / s + 6.f;
		if (std::fabs(clearRight - searchClearRightPad_) > 0.01f)
		{
			searchClearRightPad_ = clearRight;
			searchClear_->setPosition(Ling::Edge::Right, clearRight);
		}
	}
}

// 瀑布流重排（行优先）：先按栏宽算每张卡的高（正文按当前内容宽折行），再分列 ——
// 第 k 张进第 k%栏 栏，第一行从左到右是第 1、2、3 张，到最右一栏后回到第 1 栏往下接。
// 各栏独立向下堆，列尾高低不齐，滚动仍是一条。
void WinClipboard::RelayoutRows()
{
	ComputeColumns();
	const int n = static_cast<int>(shown_.size());
	const int cols = cardCols_;
	// 栏宽变了：上一档量出来的正文高度全部作废（下面会按新宽度重新估算/实测）。
	if (std::fabs(cardContentW_ - measuredContentW_) > 0.5f)
	{
		measuredContentW_ = cardContentW_;
		for (auto& item : items_)
		{
			item.measuredH = -1.f;
			item.measuredW = -1.f;
		}
	}

	rowTops_.assign(shown_.size(), 0.f);
	rowHeights_.assign(shown_.size(), 0.f);
	rowTextH_.assign(shown_.size(), 0.f);
	cardsContentH_ = 0.f;
	if (shown_.empty()) return;

	// 行优先（laundry-line）分栏：第 1 张进第 1 栏、第 2 张进第 2 栏……到最右一栏后
	// 回到第 1 栏、接在该栏上一张下面。于是第一行从左到右就是第 1、2、3 张，
	// 往下继续按同样顺序流；各栏独立向下堆，列尾高低不齐，就是瀑布流。
	std::vector<float> colY(static_cast<size_t>(cols), 0.f);
	for (int k = 0; k < n; ++k)
	{
		auto& item = items_[static_cast<size_t>(shown_[static_cast<size_t>(k)])];
		float textH = 0.f;
		if (item.kind == L"text" && !item.isColor)
		{
			if (item.measuredW == cardContentW_ && item.measuredH >= 0.f)
				textH = item.measuredH;
			else if (!item.parts.empty())
				textH = EstimatePartsHeight(item);
			else
				textH = EstimatePreviewLines(item.body(), cardContentW_) * kCardLineSpacing;
		}
		rowTextH_[static_cast<size_t>(k)] = textH;
		const float h = CardHeightLogical(item, textH);
		rowHeights_[static_cast<size_t>(k)] = h;
		const int col = k % cols;
		rowTops_[static_cast<size_t>(k)] = colY[static_cast<size_t>(col)];
		colY[static_cast<size_t>(col)] += h + kCardGap;
	}
	for (size_t c = 0; c < colY.size(); ++c)
	{
		const float h = colY[c] > 0.f ? colY[c] - kCardGap : 0.f;
		cardsContentH_ = (std::max)(cardsContentH_, h);
	}
	ClampScroll();
}

void WinClipboard::ClampScroll()
{
	const float viewport = listRect_.bottom > listRect_.top
		? (listRect_.bottom - listRect_.top) : 0.f;
	const float maxScroll = (std::max)(0.f, cardsContentH_ * (dpi > 0.f ? dpi : 1.f) - viewport);
	scrollY_ = std::clamp(scrollY_, 0.f, maxScroll);
}

// 拖边命中：窗口四周 4 逻辑像素。面板无原生边框，命中自己算。
int WinClipboard::ResizeEdgesAt(POINT pos) const
{
	if (w <= 0.f || h <= 0.f) return 0;
	const float m = kEdgeGrab * (dpi > 0.f ? dpi : 1.f);
	int edges = 0;
	if (pos.x <= m) edges |= 1;
	if (pos.x >= w - m) edges |= 2;
	if (pos.y <= m) edges |= 4;
	if (pos.y >= h - m) edges |= 8;
	return edges;
}

void WinClipboard::BeginResize(POINT pos, int edges)
{
	(void)pos;
	if (!hwnd) return;
	resizing_ = true;
	resizeEdges_ = edges;
	GetCursorPos(&resizeStartScreen_);
	resizeStartX_ = x;
	resizeStartY_ = y;
	resizeStartW_ = w;
	resizeStartH_ = h;
	// 缩放期间不该再有卡片的悬停态/气泡/停悬预览
	hover_ = -1;
	hoverAction_ = 0;
	hoverResizeEdges_ = edges;
	HideTip();
	HideHoverPreview();
	SetCapture(hwnd);
}

void WinClipboard::UpdateResize()
{
	if (!resizing_ || !hwnd) return;
	POINT cur{};
	GetCursorPos(&cur);
	const float dx = static_cast<float>(cur.x - resizeStartScreen_.x);
	const float dy = static_cast<float>(cur.y - resizeStartScreen_.y);
	float nx = static_cast<float>(resizeStartX_);
	float ny = static_cast<float>(resizeStartY_);
	float nw = resizeStartW_;
	float nh = resizeStartH_;
	if (resizeEdges_ & 1) { nx += dx; nw -= dx; }
	if (resizeEdges_ & 2) { nw += dx; }
	if (resizeEdges_ & 4) { ny += dy; nh -= dy; }
	if (resizeEdges_ & 8) { nh += dy; }

	const float minW = kMinPanelW * (dpi > 0.f ? dpi : 1.f);
	const float minH = kMinPanelH * (dpi > 0.f ? dpi : 1.f);
	if (nw < minW) { if (resizeEdges_ & 1) nx -= (minW - nw); nw = minW; }
	if (nh < minH) { if (resizeEdges_ & 4) ny -= (minH - nh); nh = minH; }

	const int ix = static_cast<int>(std::lround(nx));
	const int iy = static_cast<int>(std::lround(ny));
	const int iw = static_cast<int>(std::lround(nw));
	const int ih = static_cast<int>(std::lround(nh));
	// 一次 SetWindowPos 同时改位置和大小：WM_SIZE / WM_MOVE 会分别把 w/h、x/y 写回并重排。
	SetWindowPos(hwnd, nullptr, ix, iy, iw, ih,
		SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
	SetCursor(LoadCursorW(nullptr,
		(resizeEdges_ == 1 || resizeEdges_ == 2) ? IDC_SIZEWE
		: (resizeEdges_ == 4 || resizeEdges_ == 8) ? IDC_SIZENS
		: (resizeEdges_ == 5 || resizeEdges_ == 10) ? IDC_SIZENWSE : IDC_SIZENESW));
}

void WinClipboard::EndResize()
{
	if (!resizing_) return;
	resizing_ = false;
	resizeEdges_ = 0;
	if (GetCapture() == hwnd) ReleaseCapture();
	// 拖拽过程中为保持跟手只做了逐行估算；松手按最终栏宽把正文全部重量一遍。
	for (auto& item : items_)
	{
		item.measuredH = -1.f;
		item.measuredW = -1.f;
	}
	measuredContentW_ = -1.f;
	RelayoutRows();
	refresh();
	// 记住浮窗尺寸：拖完就把这次的大小存下来，下次呼出沿用（开关关闭时不记）
	if (auto* st = Setting::get(); st && st->getRememberFloatSize() && dpi > 0.f)
		st->setClipboardPanelSize((int)std::lround(w / dpi), (int)std::lround(h / dpi));
}


int WinClipboard::RowAt(POINT pos) const
{
	for (size_t i = 0; i < rowRects_.size(); ++i)
		if (PtInRectF(rowRects_[i], pos))
			return i < rowRectIndex_.size() ? rowRectIndex_[i] : -1;
	return -1;
}

// 点中导航胶囊时，如果它被裁掉（被首个可见分类盖住或超出右边），自动横向滚一点让它完整显示
void WinClipboard::EnsureChipVisible(int chip)
{
	if (chip <= 0 || chipScrollMax_ <= 0.f) return;
	int idx = -1;
	for (size_t i = 0; i < chipIndices_.size() && i < chipRects_.size(); ++i)
	{
		if (chipIndices_[i] == chip) { idx = static_cast<int>(i); break; }
	}
	if (idx <= 0) return;
	const float bandLeft = chipRects_.empty() ? kPad * dpi
		: chipRects_[0].right + kChipGap * dpi;      // 首个可见分类右侧就是可视区左界
	const float bandRight = chipsRowRect_.right > chipsRowRect_.left
		? chipsRowRect_.right : (w - kPad * dpi);
	const D2D1_RECT_F& r = chipRects_[static_cast<size_t>(idx)];
	const float margin = 4.f * dpi;
	float delta = 0.f;
	if (r.right > bandRight - margin) delta = r.right - (bandRight - margin);
	else if (r.left < bandLeft + margin) delta = r.left - (bandLeft + margin);
	if (std::abs(delta) <= 0.5f) return;
	chipScroll_ = std::clamp(chipScroll_ + delta, 0.f, chipScrollMax_);
	refresh();
}
// 点导航胶囊的统一入口：清掉标签临时筛选，切分类，回到列表顶部。
void WinClipboard::SelectCategory(int chip)
{
	if (chip < 0 || chip >= static_cast<int>(categories_.size())) return;
	tagFilterTag_.clear();
	filter_ = chip;
	EnsureChipVisible(chip);
	ReloadClipboardPage();
	RebuildShown();
	scrollY_ = 0.f;
	preSearchScrollY_ = -1.f;
}

int WinClipboard::ChipAt(POINT pos) const
{
	for (size_t i = 0; i < chipRects_.size(); ++i)
		if (PtInRectF(chipRects_[i], pos))
			return i < chipIndices_.size() ? chipIndices_[i] : -1;
	return -1;
}

int WinClipboard::ActionAt(POINT pos, int row) const
{
	if (row < 0) return 0;
	for (int k = 0; k < 4; ++k)
		if (PtInRectF(actionRects_[k], pos)) return k + 1;
	return 0;
}

int WinClipboard::ColorLineAt(POINT pos) const
{
	for (size_t i = 0; i < colorLineRects_.size(); ++i)
		if (PtInRectF(colorLineRects_[i], pos)) return static_cast<int>(i);
	return -1;
}

float WinClipboard::ColorLineFlashFactor() const
{
	if (colorFlashLine_ < 0 || colorFlashStart_ == 0) return 0.f;
	const double t = static_cast<double>(GetTickCount64() - colorFlashStart_);
	const double total = static_cast<double>(kCopiedFlashMs);
	auto smooth = [](double x) {
		x = std::clamp(x, 0.0, 1.0);
		return x * x * (3.0 - 2.0 * x);
	};
	if (t < kFlashInMs) return static_cast<float>(smooth(t / kFlashInMs));
	if (t > total - kFlashOutMs) return static_cast<float>(smooth((total - t) / kFlashOutMs));
	return 1.f;
}

namespace
{
	// 把一张 BGRA（top-down、行紧凑）位图放进剪贴板：
	// 走统一的 Util::saveToClipboard —— PNG + 24bpp 自下而上 CF_DIB，不透明图另含 CF_DIBV5。
	// 之前这里只写一份 32bpp 自上而下的 CF_DIB，部分聊天/办公软件不认，
	// 表现为「点图片卡片/缩略图后粘贴不出图片」。
	bool PutBgraOnClipboard(int width, int height, const BYTE* bgra)
	{
		if (width <= 0 || height <= 0 || !bgra) return false;
		return Util::saveToClipboard(width, height, const_cast<BYTE*>(bgra));
	}
}
int WinClipboard::InternalItemCount(const Entry& entry) const
{
	if ((entry.kind != L"files" && entry.kind != L"image") || entry.item.files.size() <= 1)
		return 0;
	return static_cast<int>((std::min)(entry.item.files.size(), kMultiFileLimit));
}

bool WinClipboard::CopyEntryItem(const Entry& entry, size_t index)
{
	if (index >= entry.item.files.size()) return false;
	const std::wstring& path = entry.item.files[index];
	const std::wstring target = ResolvedFileTarget(path);
	std::wstring outputPath = target;
	if (target != path)
	{
		std::error_code ec;
		if (!std::filesystem::exists(target, ec) || ec) outputPath = path;
	}
	auto* setting = Setting::get();
	// 图片项按单张图片输出位图；文件夹和其他文件按解析后的目标本体输出，
	// 只有快捷方式损坏/目标不存在时才退回 .lnk 本体。
	if (LooksLikeImage(outputPath))
	{
		auto [width, height, pixels] = Util::loadImagePixels(outputPath);
		if (width > 0 && height > 0 && !pixels.empty()
			&& PutBgraOnClipboard(width, height, pixels.data()))
		{
			if (setting)
			{
				setting->markOwnClipboardWrite();
				setting->markOwnClipboardImage(width, height, pixels.data());
				if (entry.clipboard) setting->touchClipboardItem(entry.item.id);
			}
			return true;
		}
	}
	if (Util::addFilesToClipboard(std::vector<std::wstring>{ outputPath }))
	{
		if (setting && entry.clipboard) setting->touchClipboardItem(entry.item.id);
		return true;
	}
	return false;
}

bool WinClipboard::CopyItem(const Entry& entry)
{
	// 带图的文字卡：整体 = 按原始顺序排列的文字 / 图片块（见 CopyItemPart）
	if (HasImageParts(entry)) return CopyItemPart(entry, 0);
	// 多张图片文件：卡片按图片分类展示，但整体复制仍是一组文件（CF_HDROP），
	// 才能和复制文件一样一次粘出多张，而不是退化成只复制第一张位图。
	if (entry.kind == L"image" && entry.item.files.size() > 1)
	{
		if (Util::addFilesToClipboard(ResolvedFileList(entry.item.files)))
		{
			if (auto* setting = Setting::get(); setting && entry.clipboard)
				setting->touchClipboardItem(entry.item.id);
			return true;
		}
	}
	// 图片 / 截图：把像素放进剪贴板，粘贴到对话框就是图片本身。
	// 图片不存在或解码失败时返回失败，不回退成「把路径当文字贴出去」——
	// 那会让用户以为截图只复制出了一串路径。
	if (entry.kind == L"image" || entry.kind == L"screenshot")
	{
		auto [width, height, pixels] = Util::loadImagePixels(entry.imagePath);
		if (width <= 0 || height <= 0 || pixels.empty()) return false;
		if (!PutBgraOnClipboard(width, height, pixels.data())) return false;

		if (auto* setting = Setting::get())
		{
			setting->markOwnClipboardWrite();
			// 同 Util::saveToClipboard：再按像素指纹记一份，别让这次复制在剪贴板历史里多出一条
			setting->markOwnClipboardImage(width, height, pixels.data());
			if (entry.clipboard) setting->touchClipboardItem(entry.item.id);
		}
		return true;
	}
	// 文件卡片：放文件本体（CF_HDROP），粘贴出来是文件而不是路径
	if (entry.kind == L"files" || entry.kind == L"record")
	{
		std::vector<std::wstring> paths = entry.item.files;
		if (paths.empty() && !entry.item.filePath.empty()) paths.push_back(entry.item.filePath);
		paths = ResolvedFileList(paths);
		if (!paths.empty() && Util::addFilesToClipboard(paths))
		{
			// Util::addFilesToClipboard() 内部已 markOwnClipboardWrite()，这里只更新索引。
			if (auto* setting = Setting::get(); setting && entry.clipboard)
				setting->touchClipboardItem(entry.item.id);
			return true;
		}
	}
	std::wstring text;
	const std::wstring& body = FullBody(entry);
	if (!body.empty()) text = body;
	else if (!entry.item.files.empty())
	{
		for (size_t i = 0; i < entry.item.files.size(); ++i)
		{
			if (i) text += L"\r\n";
			text += entry.item.files[i];
		}
	}
	else if (!entry.item.filePath.empty())
	{
		text = entry.item.filePath;
	}
	if (text.empty()) return false;
	Ling::Util::setTextToClipboard(text);
	if (auto* setting = Setting::get())
	{
		setting->markOwnClipboardWrite();
		if (entry.clipboard) setting->touchClipboardItem(entry.item.id);
	}
	return true;
}

// 分区输出：part 0 = 整体（按原始顺序的文字 + 图片），1 = 全部文字，
// part >= 2 表示只输出图文卡的第 (part - 2) 个内容块（文字块或图片块）。
// 只有带图的文字卡才有分区；其余条目一律按整体处理。
bool WinClipboard::CopyItemPart(const Entry& entry, int part)
{
	const int itemCount = InternalItemCount(entry);
	if (itemCount > 0 && part >= 2)
	{
		const int index = part - 2;
		if (index < 0 || index >= itemCount) return false;
		return CopyEntryItem(entry, static_cast<size_t>(index));
	}
	if (!HasImageParts(entry))
	{
		if (part == 2) return false;
		return CopyItem(entry);
	}
	auto* setting = Setting::get();
	auto copyText = [&](const std::wstring& text) -> bool
	{
		if (text.empty()) return false;
		Ling::Util::setTextToClipboard(text);
		if (setting)
		{
			setting->markOwnClipboardWrite();
			if (entry.clipboard) setting->touchClipboardItem(entry.item.id);
		}
		return true;
	};
	auto copyImage = [&](const std::wstring& path) -> bool
	{
		auto [width, height, pixels] = Util::loadImagePixels(path);
		if (width <= 0 || height <= 0 || pixels.empty()) return false;
		if (!PutBgraOnClipboard(width, height, pixels.data())) return false;
		if (setting)
		{
			setting->markOwnClipboardWrite();
			setting->markOwnClipboardImage(width, height, pixels.data());
			if (entry.clipboard) setting->touchClipboardItem(entry.item.id);
		}
		return true;
	};
	if (part == 1)
		return copyText(FullBody(entry));
	if (part >= 2)
	{
		const size_t index = static_cast<size_t>(part - 2);
		if (index >= entry.parts.size()) return false;
		const auto& seg = entry.parts[index];
		if (seg.image) return copyImage(seg.imagePath);
		return copyText(PartText(entry, index));
	}
	// 整体：按原始顺序生成 HTML 富文本（文字 / 多张图片可任意穿插），
	// 同时在剪贴板里放一份纯文字与第一张图的位图格式，兼顾各类接收端。
	std::vector<Util::ClipboardRichPart> richParts;
	richParts.reserve(entry.parts.size());
	for (size_t i = 0; i < entry.parts.size(); ++i)
	{
		const auto& seg = entry.parts[i];
		Util::ClipboardRichPart rp;
		if (seg.image) rp.imagePath = seg.imagePath;
		else rp.text = PartText(entry, i);
		if ((rp.image && !rp.imagePath.empty()) || (!rp.image && !rp.text.empty()))
			richParts.push_back(std::move(rp));
	}
	const std::wstring& text = FullBody(entry);
	if (text.empty())
	{
		// 老 / 异常数据可能正文为空，仍按块拼出纯文字兜底。
		std::wstring joined;
		for (const auto& rp : richParts)
		{
			if (rp.image) continue;
			if (!joined.empty()) joined += L"\n";
			joined += rp.text;
		}
		if (joined.empty()) return false;
		if (!richParts.empty() && richParts.front().image)
			return Util::saveRichToClipboard(joined, richParts, 0, 0, nullptr);
		return copyText(joined);
	}
	int width = 0, height = 0;
	std::vector<BYTE> pixels;
	std::wstring firstImage;
	for (const auto& seg : entry.parts)
		if (seg.image) { firstImage = seg.imagePath; break; }
	if (!firstImage.empty()) {
		auto loaded = Util::loadImagePixels(firstImage);
		width = std::get<0>(loaded);
		height = std::get<1>(loaded);
		pixels = std::move(std::get<2>(loaded));
	}
	const bool ok = Util::saveRichToClipboard(text, richParts, width, height,
		pixels.empty() ? nullptr : pixels.data());
	if (ok && setting && entry.clipboard) setting->touchClipboardItem(entry.item.id);
	return ok;
}

namespace {
// 把一张图片文件直接贴成 WinPin（贴图）。// 图片条目走这里而不是 ClipPin 文件名卡片：用户点「上屏」要看到的是图本身。
// 动图（GIF / 动画 WebP / APNG）也走同一条路，WinPin 自己会播放。
bool pinImageFile(const std::wstring& path)
{
	if (path.empty()) return false;
	auto [w, h, px] = Util::loadImagePixels(path);
	if (w <= 0 || h <= 0 || px.empty()) return false;
	POINT cur{};
	GetCursorPos(&cur);
	RECT work{};
	MONITORINFO mi{ sizeof(MONITORINFO) };
	if (GetMonitorInfoW(MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST), &mi)) work = mi.rcWork;
	else SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
	const int areaW = (int)work.right - (int)work.left;
	const int areaH = (int)work.bottom - (int)work.top;
	return WinPin::initFromData(work.left + (std::max)(0, (areaW - w) / 2),
		work.top + (std::max)(0, (areaH - h) / 2), w, h, px, path) != nullptr;
}

// 动图（GIF / 动画 WebP / APNG）直接贴成会播放的 WinPin；其余视频文件仍钉文件卡片。
bool pinAnimatedFile(const std::wstring& path)
{
	if (!Util::isAnimatedImage(path)) return false;
	return pinImageFile(path);
}
}

bool WinClipboard::PinItem(const Entry& entry)
{
	// 图片 / 截图：点「上屏」直接贴成一枚贴图（WinPin），不再生成带文件名的卡片
	if (entry.kind == L"image" || entry.kind == L"screenshot")
		return pinImageFile(entry.imagePath);
	// 录屏：动图录制直接贴成会播放的 WinPin；视频仍钉文件本身（缩略图只用于显示）
	if (entry.kind == L"record" && !entry.item.filePath.empty())
	{
		if (pinAnimatedFile(entry.item.filePath)) return true;
		ClipPin::showFiles({ entry.item.filePath });
		return true;
	}
	if (!entry.item.files.empty())
	{
		ClipPin::showFiles(entry.item.files);
		return true;
	}
	const std::wstring& body = FullBody(entry);
	if (!body.empty())
	{
		ClipPin::showText(body);
		return true;
	}
	return false;
}

bool WinClipboard::CopyShown(int shownIndex, bool flash)
{
	if (shownIndex < 0 || shownIndex >= static_cast<int>(shown_.size())) return false;
	if (!CopyItem(items_[static_cast<size_t>(shown_[static_cast<size_t>(shownIndex)])])) return false;
	sel_ = shownIndex;
	if (flash)
	{
		copiedShown_ = shownIndex;
		copiedItem_ = -1;
		flashStart_ = GetTickCount64();
		if (hwnd)
		{
			setTimer(kCopiedFlashMs, kCopiedTimerId);
			setTimer(kFlashTickMs, kFlashTickId);
		}
	}
	else if (copiedShown_ == shownIndex)
	{
		// 方向键选中后回车：不再补一次复制闪绿；之前残留的同一张卡高亮也一并收掉。
		copiedShown_ = -1;
		copiedItem_ = -1;
		if (hwnd)
		{
			killTimer(kCopiedTimerId);
			if (colorFlashLine_ < 0) killTimer(kFlashTickId);
		}
	}
	refresh();
	return true;
}

bool WinClipboard::CopyShownPart(int shownIndex, int part, bool flash)
{
	if (shownIndex < 0 || shownIndex >= static_cast<int>(shown_.size())) return false;
	if (!CopyItemPart(items_[static_cast<size_t>(shown_[static_cast<size_t>(shownIndex)])], part)) return false;
	sel_ = shownIndex;
	if (flash)
	{
		copiedShown_ = shownIndex;
		const auto& entry = items_[static_cast<size_t>(shown_[static_cast<size_t>(shownIndex)])];
		copiedItem_ = (part >= 2 && InternalItemCount(entry) > 0) ? part - 2 : -1;
		flashStart_ = GetTickCount64();
		if (hwnd)
		{
			setTimer(kCopiedFlashMs, kCopiedTimerId);
			setTimer(kFlashTickMs, kFlashTickId);
		}
	}
	else if (copiedShown_ == shownIndex)
	{
		copiedShown_ = -1;
		copiedItem_ = -1;
		if (hwnd)
		{
			killTimer(kCopiedTimerId);
			if (colorFlashLine_ < 0) killTimer(kFlashTickId);
		}
	}
	refresh();
	return true;
}

void WinClipboard::PasteShownPart(int shownIndex, int part, bool flash)
{
	if (!CopyShownPart(shownIndex, part, flash)) return;
	BeginPaste();
}

void WinClipboard::HandleCardOutputClick(int shownIndex, int part, int line,
	const std::wstring* lineText, POINT pos)
{
	if (shownIndex < 0 || shownIndex >= static_cast<int>(shown_.size())) return;
	auto* setting = Setting::get();
	const int outputMode = setting ? setting->getClipboardOutputMode() : 0;
	const bool doubleClickMode = outputMode >= 2;
	auto performOutput = [&]() {
		// 输出时收起点击预览，避免它继续挂在输出结果旁边。
		if (clickPreviewShown_ >= 0 || suppressHoverPreviewRow_ >= 0) {
			clickPreviewShown_ = -1;
			suppressHoverPreviewRow_ = -1;
			HideHoverPreview();
		}
		if (line >= 0 && lineText) PasteText(*lineText, shownIndex, line);
		else if (part > 0) PasteShownPart(shownIndex, part);
		else PasteShown(shownIndex);
	};
	if (!doubleClickMode) {
		performOutput();
		return;
	}

	const ULONGLONG now = GetTickCount64();
	const ULONGLONG dblMs = static_cast<ULONGLONG>((std::max)(1, static_cast<int>(GetDoubleClickTime())));
	const int dblW = (std::max)(1, GetSystemMetrics(SM_CXDOUBLECLK));
	const int dblH = (std::max)(1, GetSystemMetrics(SM_CYDOUBLECLK));
	const bool isDouble = lastCardClickShown_ == shownIndex
		&& lastCardClickPart_ == part && lastCardClickLine_ == line
		&& lastCardClickAt_ != 0
		&& now - lastCardClickAt_ <= dblMs
		&& std::abs(pos.x - lastCardClickPos_.x) <= dblW
		&& std::abs(pos.y - lastCardClickPos_.y) <= dblH;
	if (isDouble) {
		lastCardClickShown_ = -1;
		lastCardClickPart_ = 0;
		lastCardClickLine_ = -1;
		lastCardClickAt_ = 0;
		performOutput();
		return;
	}

	lastCardClickShown_ = shownIndex;
	lastCardClickPart_ = part;
	lastCardClickLine_ = line;
	lastCardClickAt_ = now;
	lastCardClickPos_ = pos;
	if (clickPreviewShown_ == shownIndex) {
		// 再单击一次同一张卡 = 关闭单击打开的临时预览；如果此时悬停预览是开着的，
		// 先压住这张卡，避免鼠标还没移开就立刻被悬停预览重新弹出来。
		clickPreviewShown_ = -1;
		suppressHoverPreviewRow_ = shownIndex;
		HideHoverPreview(false);
	}
	else {
		suppressHoverPreviewRow_ = -1;
		clickPreviewShown_ = shownIndex;
		UpdateHoverPreview();
	}
}

void WinClipboard::BeginPaste(int secondShown, std::vector<int> secondParts)
{
	CancelSecondPaste();
	pendingSecondShown_ = secondShown;
	pendingSecondParts_ = std::move(secondParts);
	ScheduleOutputClose();
	if (activated_) RestorePreviousFocus();
	pastePending_ = true;
	pasteRetries_ = 0;
	if (hwnd) setTimer(kPasteDelayMs, kPasteTimerId);
}

void WinClipboard::PasteShown(int shownIndex, bool flash)
{
	// 图文卡整体输出：合并模式一次粘出完整富文本；连续模式按原始顺序逐块补粘，
	// 这样只认文字或只认图片的接收端也都能按 [文字 / 图片 / 文字] 的顺序收到。
	if (shownIndex >= 0 && shownIndex < static_cast<int>(shown_.size()))
	{
		const auto& entry = items_[static_cast<size_t>(shown_[static_cast<size_t>(shownIndex)])];
		if (HasImageParts(entry))
		{
			auto* setting = Setting::get();
			const int outputMode = setting ? setting->getClipboardOutputMode() : 0;
			if (outputMode == 1 || outputMode == 3)
			{
				// 合并输出：文字 + 图片放进同一次剪贴板，一次 Ctrl+V 完成
				// （富文本里仍按最初复制顺序排列）。
				if (!CopyShown(shownIndex, flash)) return;
				BeginPaste();
				return;
			}
			std::vector<int> codes;
			for (size_t i = 0; i < entry.parts.size(); ++i)
			{
				const auto& seg = entry.parts[i];
				if (seg.image ? !seg.imagePath.empty() : !PartText(entry, i).empty())
					codes.push_back(2 + static_cast<int>(i));
			}
			if (codes.empty()) return;
			if (!CopyShownPart(shownIndex, codes.front(), flash)) return;
			std::vector<int> rest(codes.begin() + 1, codes.end());
			BeginPaste(shownIndex, std::move(rest));
			return;
		}
	}
	if (!CopyShown(shownIndex, flash)) return;
	BeginPaste();
}

void WinClipboard::PasteText(const std::wstring& text, int shownIndex, int lineIndex)
{
	if (text.empty()) return;
	Ling::Util::setTextToClipboard(text);
	auto* setting = Setting::get();
	if (setting)
	{
		setting->markOwnClipboardWrite();
		if (shownIndex >= 0 && shownIndex < static_cast<int>(shown_.size()))
		{
			const auto& item = items_[static_cast<size_t>(shown_[static_cast<size_t>(shownIndex)])];
			if (item.clipboard) setting->touchClipboardItem(item.item.id);
		}
	}
	colorFlashLine_ = lineIndex;
	colorFlashStart_ = GetTickCount64();
	if (hwnd) setTimer(kFlashTickMs, kFlashTickId);
	refresh();
	BeginPaste();
}

void WinClipboard::PasteSelected()
{
	const bool keyboardConfirm = keyboardSelActive_;
	const int item = selItem_;
	// 刚打完字就回车：先把防抖里的关键词查出来，粘的才是当前列表里的那一条
	FlushPendingQuery();
	// 回车确认后方向选择结束；方向键选中后的回车不再补一次卡片闪绿。
	ClearKeyboardSelection(false);
	if (sel_ < 0) return;
	if (item >= 0 && item < InternalItemCount(items_[static_cast<size_t>(shown_[static_cast<size_t>(sel_)])]))
		PasteShownPart(sel_, 2 + item, !keyboardConfirm);
	else
		PasteShown(sel_, !keyboardConfirm);
}

void WinClipboard::DeleteShown(int shownIndex)
{
	if (shownIndex < 0 || shownIndex >= static_cast<int>(shown_.size())) return;
	auto* setting = Setting::get();
	if (!setting) return;
	const auto& item = items_[static_cast<size_t>(shown_[static_cast<size_t>(shownIndex)])];
	const std::wstring id = item.item.id;
	const bool wasClipboard = item.clipboard;
	// 同一张图可能合并了「截图」「贴图」等多条记录：删卡片时一起清掉，
	// 否则会留下指向已删文件的死记录
	std::vector<std::wstring> ids{ id };
	if (!wasClipboard && !item.item.filePath.empty())
	{
		if (auto found = mergedIdsByPath_.find(LowerCopy(item.item.filePath));
			found != mergedIdsByPath_.end())
		{
			for (const auto& other : found->second)
				if (other != id) ids.push_back(other);
		}
	}
	if (wasClipboard) setting->removeClipboardItem(id);
	else
	{
		bool deleteFile = true;
		for (const auto& each : ids)
		{
			setting->removeHistoryItem(each, deleteFile);
			deleteFile = false;   // 文件只在第一条时删
		}
	}

	// 分页时只从已加载的窗口里摘掉这一条，不回到第一页（否则删一条就跳回顶部）
	if (clipPaged_)
	{
		if (wasClipboard)
		{
			for (auto it = clipStore_.begin(); it != clipStore_.end(); ++it)
			{
				if (it->id != id) continue;
				clipStore_.erase(it);
				if (clipTotal_ > 0) --clipTotal_;
				if (clipScanOffset_ > 0) --clipScanOffset_;
				break;
			}
		}
		else
		{
			historyEntries_.erase(std::remove_if(historyEntries_.begin(), historyEntries_.end(),
				[&ids](const Entry& e) {
					return std::find(ids.begin(), ids.end(), e.item.id) != ids.end();
				}), historyEntries_.end());
		}
		RebuildEntries();
		RebuildShown();
		refresh();
		return;
	}

	ReloadItems();
	refresh();
}

void WinClipboard::LoadCategoryPrefs()
{
	customCategories_.clear();
	renamedBuiltins_.clear();
	BuildCategories();
	auto* setting = Setting::get();
	if (!setting) return;
	const std::wstring text = setting->getLocalDataText(L"clipCategories");
	std::wstring savedOrder;
	bool dirty = false;   // 清理/迁移过就写回，下次打开不再重复算
	if (!text.empty())
	{
		JsonObject obj{ nullptr };
		if (JsonObject::TryParse(text, obj) && obj)
		{
			const std::wstring custom{ obj.GetNamedString(L"custom", L"") };
			for (const auto& part : Ling::Util::splitStr(custom, L','))
			{
				if (part.empty()) continue;
				customCategories_.push_back(part);
			}
			// 内置分类的改名：按稳定 key（CategoryKey）存，语言切换不受影响
			JsonArray names{ nullptr };
			if (obj.HasKey(L"names")) names = obj.GetNamedArray(L"names", nullptr);
			if (names)
			{
				for (uint32_t i = 0; i < names.Size(); ++i)
				{
					if (names.GetAt(i).ValueType() != JsonValueType::Object) continue;
					const auto one = names.GetObjectAt(i);
					const std::wstring key{ one.GetNamedString(L"k", L"") };
					const std::wstring name{ one.GetNamedString(L"n", L"") };
					const int builtin = BuiltinFromKey(key);
					if (builtin >= 0 && !name.empty()) renamedBuiltins_[builtin] = name;
				}
			}
			BuildCategories();

			// 内置分类和自定义分类重名（「色值 / 链接」变成内置之前，用户可能自己建过同名分类）：
			// 以内置分类为准，把那条同名自定义分类丢掉，避免出现两个一模一样的胶囊。
			{
				std::set<std::wstring> builtinNames;
				for (const auto& category : categories_)
					if (category.builtin >= 0) builtinNames.insert(category.name);
				const size_t before = customCategories_.size();
				customCategories_.erase(std::remove_if(customCategories_.begin(),
					customCategories_.end(),
					[&](const std::wstring& name) { return builtinNames.count(name) > 0; }),
					customCategories_.end());
				if (customCategories_.size() != before)
				{
					BuildCategories();
					dirty = true;
				}
			}

			// 顺序：先按保存的 order 排，后面再补上新出现的分类/标签。
			// 第一个可见分类就是打开面板时的默认分类；「全部」也可以放在任意位置。
			// 只有旧配置的 order 里还没有 all 时，才把它补到首位。
			const std::wstring order{ obj.GetNamedString(L"order", L"") };
			savedOrder = order;
			if (!order.empty())
			{
				std::vector<Category> sorted;
				std::vector<bool> used(categories_.size(), false);
				bool hasAllKey = false;
				for (const auto& key : Ling::Util::splitStr(order, L','))
				{
					if (key == L"all") hasAllKey = true;
					for (size_t i = 0; i < categories_.size(); ++i)
					{
						if (used[i]) continue;
						if (CategoryKey(categories_[i].name, categories_[i].builtin) != key) continue;
						sorted.push_back(categories_[i]);
						used[i] = true;
						break;
					}
				}
				for (size_t i = 0; i < categories_.size(); ++i)
					if (!used[i]) sorted.push_back(categories_[i]);
				categories_ = std::move(sorted);
				if (!hasAllKey)
				{
					auto all = std::find_if(categories_.begin(), categories_.end(),
						[](const Category& c) { return c.builtin == 0; });
					if (all != categories_.end())
					{
						Category allCategory = *all;
						categories_.erase(all);
						categories_.insert(categories_.begin(), std::move(allCategory));
					}
				}
			}

			// hidden 是完整快照：配置里只要有这个键，就先按“全部可见”重建，
			// 再只把列出的分类设为隐藏。否则从隐藏栏拖出来的「收藏 / 录屏 / 其他 / 贴图 /
			// 色值 / 链接」会因为 BuildCategories 的默认 hidden 而再次消失。
			const bool hasHiddenPref = obj.HasKey(L"hidden");
			if (hasHiddenPref)
			{
				for (auto& category : categories_) category.hidden = false;
			}
			const std::wstring hidden{ obj.GetNamedString(L"hidden", L"") };
			for (const auto& part : Ling::Util::splitStr(hidden, L','))
			{
				if (part.empty()) continue;
				const int builtin = BuiltinFromKey(part);   // -1 = 自定义分类名
				for (auto& category : categories_)
				{
					if (builtin >= 0 && category.builtin == builtin) category.hidden = true;
					else if (builtin < 0 && category.builtin < 0 && category.name == part)
						category.hidden = true;
				}
			}

			// 分类外观：图标 emoji + 是否在胶囊上显示文字（按稳定 key 匹配）
			JsonArray looks{ nullptr };
			if (obj.HasKey(L"looks")) looks = obj.GetNamedArray(L"looks", nullptr);
			if (looks)
			{
				for (uint32_t i = 0; i < looks.Size(); ++i)
				{
					if (looks.GetAt(i).ValueType() != JsonValueType::Object) continue;
					const auto one = looks.GetObjectAt(i);
					const std::wstring key{ one.GetNamedString(L"k", L"") };
					std::wstring icon{ one.GetNamedString(L"icon", L"") };
					if (icon.size() > 24) icon.clear();   // 防脏数据撑爆胶囊
					bool showTitle = true;
					if (one.HasKey(L"title"))
					{
						const auto v = one.GetNamedValue(L"title");
						if (v.ValueType() == JsonValueType::Boolean) showTitle = v.GetBoolean();
					}
					for (auto& category : categories_)
					{
						if (CategoryKey(category.name, category.builtin) != key) continue;
						category.icon = icon;
						category.showTitle = showTitle;
						break;
					}
				}
			}
		}
	}
	// 「全部」始终可见，但位置可以拖动调整，也不会被隐藏栏收走。
	for (auto& category : categories_)
		if (category.builtin == 0) category.hidden = false;
	// 旧配置里还没有 favorite 这个稳定 key 时，把它迁到隐藏组第一位；
	// 用户已经拖过它（order 里已有）则保留用户的位置。
	if (!savedOrder.empty())
	{
		bool hasFavoriteKey = false;
		for (const auto& key : Ling::Util::splitStr(savedOrder, L','))
			if (key == L"favorite") { hasFavoriteKey = true; break; }
		if (!hasFavoriteKey)
		{
			auto fav = std::find_if(categories_.begin(), categories_.end(),
				[](const Category& c) { return c.builtin == 8; });
			if (fav != categories_.end())
			{
				Category movedFav = *fav;
				// 旧配置没有 favorite 键：按旧版默认放回隐藏组，避免升级后突然出现在顶栏。
				movedFav.hidden = true;
				categories_.erase(fav);
				auto firstHidden = std::find_if(categories_.begin(), categories_.end(),
					[](const Category& c) { return c.hidden; });
				categories_.insert(firstHidden, std::move(movedFav));
				dirty = true;
			}
		}
	}
	// 新增的内置分类（色值 / 链接）：老配置的 order 里没有它们的 key 时默认收进隐藏组，
	// 不让它们升级后突然出现在顶栏。之后用户拖出来/拖进去都按 order + hidden 记住。
	if (!savedOrder.empty())
	{
		const auto keys = Ling::Util::splitStr(savedOrder, L',');
		auto hasOrderKey = [&](int builtin)
		{
			const std::wstring key = CategoryKey(L"", builtin);
			return std::find(keys.begin(), keys.end(), key) != keys.end();
		};
		for (int builtin : { 9, 10 })
		{
			if (hasOrderKey(builtin)) continue;
			for (auto& category : categories_)
				if (category.builtin == builtin) { category.hidden = true; dirty = true; }
		}
	}
	EnsureVisibleCategory();
	// 首个可见分类就是默认分类：打开面板默认选它，而不是固定选「全部」。
	filter_ = FirstVisibleCategory();
	if (dirty) SaveCategoryPrefs();
}

namespace
{
	// 分类在 clipCategories 里的稳定 key：内置分类用英文键，自定义分类用名字
	std::wstring CategoryKey(const std::wstring& name, int builtin)
	{
		switch (builtin)
		{
		case 0: return L"all";
		case 1: return L"screenshot";
		case 2: return L"text";
		case 3: return L"image";
		case 4: return L"files";
		case 5: return L"record";
		case 6: return L"other";
		case 7: return L"pin";
		case 8: return L"favorite";
		case 9: return L"color";
		case 10: return L"link";
		default: return name;
		}
	}

	// CategoryKey 的反向：把 clipCategories 里保存的稳定 key 还原成内置 id（-1 = 自定义分类名）
	int BuiltinFromKey(const std::wstring& key)
	{
		for (int builtin = 0; builtin <= 10; ++builtin)
			if (CategoryKey(L"", builtin) == key) return builtin;
		return -1;
	}
}
void WinClipboard::SaveCategoryPrefs()
{
	auto* setting = Setting::get();
	if (!setting) return;
	std::wstring custom;
	for (const auto& name : customCategories_)
	{
		if (!custom.empty()) custom.push_back(L',');
		custom += name;
	}
	std::wstring order;
	for (size_t i = 0; i < categories_.size(); ++i)
	{
		if (!order.empty()) order.push_back(L',');
		order += CategoryKey(categories_[i].name, categories_[i].builtin);
	}
	std::wstring hidden;
	auto appendHidden = [&](const std::wstring& key)
	{
		if (!hidden.empty()) hidden.push_back(L',');
		hidden += key;
	};
	for (const auto& category : categories_)
	{
		if (!category.hidden || category.builtin == 0) continue;
		appendHidden(CategoryKey(category.name, category.builtin));
	}
	JsonObject obj;
	obj.SetNamedValue(L"custom", JsonValue::CreateStringValue(custom));
	obj.SetNamedValue(L"order", JsonValue::CreateStringValue(order));
	obj.SetNamedValue(L"hidden", JsonValue::CreateStringValue(hidden));
	// 内置分类的改名：只存改过的，默认名继续跟语言资源走
	JsonArray namesArr;
	for (const auto& kv : renamedBuiltins_)
	{
		if (kv.second.empty()) continue;
		JsonObject one;
		one.SetNamedValue(L"k", JsonValue::CreateStringValue(CategoryKey(L"", kv.first)));
		one.SetNamedValue(L"n", JsonValue::CreateStringValue(kv.second));
		namesArr.Append(one);
	}
	obj.SetNamedValue(L"names", namesArr);
	// 分类图标 / 是否显示文字：按稳定 key 存（内置分类用 CategoryKey，自定义分类用名字）
	JsonArray looksArr;
	for (const auto& category : categories_)
	{
		// 收藏的默认外观是 emoji 星 + 隐藏标题；即使被清成「无图标 + 显示文字」也要记下来，
		// 否则下次打开又会被 BuildCategories 的默认星恢复。
		if (category.icon.empty() && category.showTitle && category.builtin != 8) continue;
		JsonObject one;
		one.SetNamedValue(L"k", JsonValue::CreateStringValue(
			CategoryKey(category.name, category.builtin)));
		if (!category.icon.empty())
			one.SetNamedValue(L"icon", JsonValue::CreateStringValue(category.icon));
		if (!category.showTitle)
			one.SetNamedValue(L"title", JsonValue::CreateBooleanValue(false));
		looksArr.Append(one);
	}
	obj.SetNamedValue(L"looks", looksArr);
	setting->setLocalDataText(L"clipCategories", std::wstring{ obj.Stringify() });
}

void WinClipboard::ClearManagerDrag()
{
	managerDrag_ = -1;
	managerDragging_ = false;
	managerDrop_ = -1;
	managerDropAfter_ = false;
	managerDropHidden_ = false;
	HideManagerGhost();
}

void WinClipboard::ShowManagerGhost(int categoryIndex, POINT pos)
{
	if (!managerGhost_ || !managerGhostLabel_) return;
	if (categoryIndex < 0 || categoryIndex >= static_cast<int>(categories_.size())) return;
	const auto& category = categories_[static_cast<size_t>(categoryIndex)];
	const float d = dpi > 0.f ? dpi : 1.f;
	const float h = 38.f;
	const float textW = MeasureTextWidth(category.name, chipFormat_.Get()) / d;
	// 拖拽 ghost 只显示分类名：Ling 的 Label 画 emoji 一定是彩色字形，
	// 而分类图标现在是单色的，混在一起很跳；名字本身也足够认出在拖哪个分类。
	const float wLogical = (std::max)(h, textW + 24.f);
	managerGhostLabel_->setText(category.name);
	managerGhostLabel_->setFontFamily(L"Microsoft YaHei");
	managerGhostLabel_->setFontSize(12.f);
	managerGhostW_ = wLogical * d;
	managerGhost_->setSize(wLogical, h);
	managerGhost_->show();
	MoveManagerGhost(pos);
}

void WinClipboard::MoveManagerGhost(POINT pos)
{
	if (!managerGhost_ || managerGhostW_ <= 0.f) return;
	const float d = dpi > 0.f ? dpi : 1.f;
	const float half = managerGhostW_ * 0.5f;
	// pos / managerGhostW_ 都是物理像素，setPosition 收逻辑像素（布局时再乘 dpi）：
	// 不先除 dpi，150% 下幽灵会按 1.5 倍偏移，拖到哪都追不上鼠标。
	managerGhost_->setPosition(Ling::Edge::Left, (static_cast<float>(pos.x) - half) / d);
	managerGhost_->setPosition(Ling::Edge::Top, (static_cast<float>(pos.y) - 19.f * d) / d);
}

void WinClipboard::HideManagerGhost()
{
	if (managerGhost_) managerGhost_->hide();
	managerGhostW_ = 0.f;
}

void WinClipboard::UpdateManagerDrop(POINT pos)
{
	if (managerDrag_ < 0) return;
	const bool hidden = PtInRectF(hiddenCardRect_, pos)
		|| pos.y >= hiddenCardRect_.top;
	int best = -1;
	float bestDist = 1e30f;
	bool after = false;
	for (size_t k = 0; k < managerChipIndices_.size() && k < managerChipRects_.size(); ++k)
	{
		const int index = managerChipIndices_[k];
		if (index == managerDrag_) continue;
		if (index < 0 || index >= static_cast<int>(categories_.size())) continue;
		if (categories_[static_cast<size_t>(index)].hidden != hidden) continue;
		const auto& r = managerChipRects_[k];
		const float cx = (r.left + r.right) * 0.5f;
		const float cy = (r.top + r.bottom) * 0.5f;
		const float d = (pos.x - cx) * (pos.x - cx) + (pos.y - cy) * (pos.y - cy);
		if (d < bestDist)
		{
			bestDist = d;
			best = index;
			after = pos.x > cx;
		}
	}
	if (best != managerDrop_ || after != managerDropAfter_
		|| hidden != managerDropHidden_)
	{
		managerDrop_ = best;
		managerDropAfter_ = after;
		managerDropHidden_ = hidden;
		refresh();
	}
}

void WinClipboard::MoveCategory(int from, int dropIndex, bool dropAfter, bool dropHidden)
{
	if (from < 0 || from >= static_cast<int>(categories_.size())) return;
	if (dropIndex == from) return;
	const std::wstring filterName = (filter_ >= 0 && filter_ < static_cast<int>(categories_.size()))
		? categories_[static_cast<size_t>(filter_)].name : std::wstring{};
	const std::wstring dropName = (dropIndex >= 0 && dropIndex < static_cast<int>(categories_.size()))
		? categories_[static_cast<size_t>(dropIndex)].name : std::wstring{};
	Category moved = categories_[static_cast<size_t>(from)];
	// 落点所在分类的分区才是最终分区：拖到可见分类旁就一定是可见，
	// 不能沿用拖拽过程中可能过期的 dropHidden。
	bool targetHidden = dropHidden;
	if (dropIndex >= 0 && dropIndex < static_cast<int>(categories_.size()))
		targetHidden = categories_[static_cast<size_t>(dropIndex)].hidden;
	// 「全部」可以调整位置，但不允许拖进隐藏栏，保证「全部内容」视图始终可用。
	if (moved.builtin == 0 && targetHidden) return;
	categories_.erase(categories_.begin() + from);

	int insert = static_cast<int>(categories_.size());
	if (!dropName.empty())
	{
		for (int i = 0; i < static_cast<int>(categories_.size()); ++i)
		{
			if (categories_[static_cast<size_t>(i)].name != dropName) continue;
			insert = i + (dropAfter ? 1 : 0);
			break;
		}
	}
	insert = std::clamp(insert, 0, static_cast<int>(categories_.size()));
	moved.hidden = targetHidden;
	categories_.insert(categories_.begin() + insert, moved);

	EnsureVisibleCategory();
	filter_ = FirstVisibleCategory();
	for (int i = 0; i < static_cast<int>(categories_.size()); ++i)
	{
		if (categories_[static_cast<size_t>(i)].name != filterName) continue;
		if (!categories_[static_cast<size_t>(i)].hidden) filter_ = i;
		break;
	}
	SaveCategoryPrefs();
	ReloadClipboardPage();
	RebuildShown();
	refresh();
}

void WinClipboard::CreateCategory(const std::wstring& name, const std::wstring& icon, bool showTitle)
{
	std::wstring trimmed = name;
	while (!trimmed.empty() && (trimmed.front() == L' ' || trimmed.front() == L'\t'))
		trimmed.erase(trimmed.begin());
	while (!trimmed.empty() && (trimmed.back() == L' ' || trimmed.back() == L'\t'))
		trimmed.pop_back();
	if (trimmed.empty()) return;
	for (const auto& category : categories_)
		if (category.name == trimmed) return;
	customCategories_.push_back(trimmed);
	categories_.push_back({ trimmed, -1, false });
	auto& added = categories_.back();
	added.icon = icon.size() <= 24 ? icon : std::wstring{};
	added.showTitle = showTitle;
	SaveCategoryPrefs();
}

void WinClipboard::DeleteCategory(int index)
{
	if (index < 0 || index >= static_cast<int>(categories_.size())) return;
	if (categories_[static_cast<size_t>(index)].builtin >= 0) return;
	if (categoryDeleteIndex_ == index) { categoryDeleteIndex_ = -1; hoverCategoryDeleteButton_ = 0; }
	auto* setting = Setting::get();
	if (!setting) return;
	const std::wstring name = categories_[static_cast<size_t>(index)].name;
	for (const auto& entry : items_)
	{
		const auto found = std::find(entry.tags.begin(), entry.tags.end(), name);
		if (found == entry.tags.end()) continue;
		std::vector<std::wstring> tags = entry.tags;
		tags.erase(tags.begin() + (found - entry.tags.begin()));
		if (entry.clipboard) setting->setClipboardTags(entry.item.id, tags);
		else setting->setHistoryTags(entry.item.filePath, tags);
	}
	categories_.erase(categories_.begin() + index);
	customCategories_.erase(std::remove(customCategories_.begin(), customCategories_.end(), name),
		customCategories_.end());
	EnsureVisibleCategory();
	if (filter_ >= index) filter_ = (filter_ == index) ? FirstVisibleCategory() : filter_ - 1;
	if (filter_ < 0 || filter_ >= static_cast<int>(categories_.size())
		|| categories_[static_cast<size_t>(filter_)].hidden)
		filter_ = FirstVisibleCategory();
	SaveCategoryPrefs();
	ReloadItems();
	refresh();
}

// 分类下有多少条内容：0 就是空分类，点 × 直接删；有内容才弹确认。
int WinClipboard::CountCategoryItems(int index) const
{
	if (index < 0 || index >= static_cast<int>(categories_.size())) return 0;
	const std::wstring& name = categories_[static_cast<size_t>(index)].name;
	int count = 0;
	for (const auto& entry : items_)
		if (std::find(entry.tags.begin(), entry.tags.end(), name) != entry.tags.end())
			++count;
	return count;
}

void WinClipboard::BeginDeleteCategory(int index)
{
	if (index < 0 || index >= static_cast<int>(categories_.size())) return;
	if (categories_[static_cast<size_t>(index)].builtin >= 0) return;
	HideHoverPreview();
	categoryDeleteIndex_ = index;
	hoverCategoryDeleteButton_ = 0;
	refresh();
}

void WinClipboard::CancelDeleteCategory()
{
	if (categoryDeleteIndex_ < 0) return;
	categoryDeleteIndex_ = -1;
	hoverCategoryDeleteButton_ = 0;
	categoryDeleteCardRect_ = D2D1_RECT_F{};
	categoryDeleteCancelRect_ = D2D1_RECT_F{};
	categoryDeleteOkRect_ = D2D1_RECT_F{};
	refresh();
}

D2D1_RECT_F WinClipboard::TagPlusRectForShown(int shownIndex) const
{
	for (size_t k = 0; k < rowRectIndex_.size(); ++k)
	{
		if (rowRectIndex_[k] != shownIndex) continue;
		if (k < rowPlusRects_.size()) return rowPlusRects_[k];
	}
	return D2D1_RECT_F{};
}

D2D1_RECT_F WinClipboard::TagPinRectForShown(int shownIndex) const
{
	for (size_t k = 0; k < rowRectIndex_.size(); ++k)
	{
		if (rowRectIndex_[k] != shownIndex) continue;
		if (k < rowPinRects_.size()) return rowPinRects_[k];
	}
	return D2D1_RECT_F{};
}

D2D1_RECT_F WinClipboard::RowRectForShown(int shownIndex) const
{
	for (size_t k = 0; k < rowRectIndex_.size(); ++k)
	{
		if (rowRectIndex_[k] != shownIndex) continue;
		if (k < rowRects_.size()) return rowRects_[k];
	}
	return D2D1_RECT_F{};
}

void WinClipboard::HideHoverPreview(bool clearClickPreview)
{
	if (clearClickPreview) {
		clickPreviewShown_ = -1;
		suppressHoverPreviewRow_ = -1;
	}
	hoverPreviewShown_ = -1;
	hoverPreviewPart_ = -1;
	if (hoverPreview_) hoverPreview_->hideNow();
}

// 停悬预览：和历史记录页一样，鼠标停在卡片上时在旁边弹大图 / 文字 / 文件卡。
// 设置里开了「悬停预览」时随鼠标停悬；双击输出模式下，单击卡片打开的临时预览
// 不受该开关影响，并优先于悬停预览保持显示，直到再次单击或其它操作收起。
void WinClipboard::UpdateHoverPreview()
{
	auto* setting = Setting::get();
	if (!setting || TagEditorOpen() || settingsOpen_ || tagFilterOpen_
		|| modalKind_ != ModalKind::None || categoryDeleteIndex_ >= 0
		|| scrollDragging_ || chipDragActive_ || managerDrag_ >= 0
		|| titleDragging_ || closeQueued_ || !fadeIn_)
	{
		HideHoverPreview();
		return;
	}
	if (suppressHoverPreviewRow_ >= 0 && hover_ != suppressHoverPreviewRow_)
		suppressHoverPreviewRow_ = -1;
	int previewIndex = -1;
	if (clickPreviewShown_ >= 0) {
		if (clickPreviewShown_ < static_cast<int>(shown_.size()))
			previewIndex = clickPreviewShown_;
		else
			clickPreviewShown_ = -1;
	}
	if (previewIndex < 0 && setting->getHoverPreview()
		&& hover_ >= 0 && hover_ < static_cast<int>(shown_.size())
		&& hover_ != suppressHoverPreviewRow_)
		previewIndex = hover_;
	// 悬停在图文卡的某一块上时只预览这一块；卡片其余位置（-1）预览整卡。
	int previewPart = -1;
	if (previewIndex >= 0 && previewIndex == hover_) previewPart = hoverPart_;
	if (previewIndex < 0)
	{
		// 只隐藏窗口，不把单击预览的状态一起清掉：鼠标暂时移出卡片/面板后，
		// 预览仍应保持，直到用户再次单击关闭。
		HideHoverPreview(false);
		return;
	}
	// 同一张卡、同一块不重复摆窗；但同一张卡里从文字块移到图片块必须换预览。
	if (hoverPreviewShown_ == previewIndex && hoverPreviewPart_ == previewPart) return;
	const D2D1_RECT_F card = RowRectForShown(previewIndex);
	if (card.right <= card.left || card.bottom <= card.top || !hwnd)
	{
		HideHoverPreview();
		return;
	}

	const auto& item = items_[static_cast<size_t>(shown_[static_cast<size_t>(previewIndex)])];
	POINT tl{ static_cast<LONG>(card.left), static_cast<LONG>(card.top) };
	ClientToScreen(hwnd, &tl);
	RECT cellScreen{};
	cellScreen.top = tl.y;
	cellScreen.bottom = tl.y + static_cast<LONG>(card.bottom - card.top);
	// 横向一律按「面板可见边缘」算间距：多栏时卡片在中间某一列，预览仍贴在面板
	// 外侧（否则会盖住旁边那一列的卡）。窗口客户区就是面板本体，直接用 0..w。
	POINT panelTL{ 0, 0 };
	ClientToScreen(hwnd, &panelTL);
	cellScreen.left = panelTL.x;
	cellScreen.right = panelTL.x + static_cast<LONG>(w);

	// 间距 = kHoverPreviewGap × DPI（ShotPreview 内部 gapLogical*dpi）；图片 / 文字 / 文件同一口径。
	if (!hoverPreview_) hoverPreview_ = std::make_unique<ShotPreview>(dpi, kHoverPreviewGap);
	hoverPreviewShown_ = previewIndex;
	hoverPreviewPart_ = previewPart;

	auto showImageFile = [&](const std::wstring& path, int fallbackW, int fallbackH) -> bool
	{
		if (path.empty()) return false;
		int pw = 0;
		int ph = 0;
		const auto size = Util::imageSize(path);
		if (size.first > 0 && size.second > 0)
		{
			pw = size.first;
			ph = size.second;
		}
		else
		{
			pw = fallbackW;
			ph = fallbackH;
		}
		if (pw <= 0 || ph <= 0) return false;
		hoverPreview_->showImage(path, pw, ph, cellScreen);
		return true;
	};

	// 图文卡里单独一块：停在图片上只显这张图，停在文字上只显这段文字。
	if (previewPart >= 0 && previewPart < static_cast<int>(item.parts.size()))
	{
		const auto& part = item.parts[static_cast<size_t>(previewPart)];
		if (part.image)
		{
			if (showImageFile(part.imagePath, part.imageW, part.imageH)) return;
		}
		else
		{
			const std::wstring& text = PartText(item, static_cast<size_t>(previewPart));
			if (!text.empty())
			{
				hoverPreview_->showText(text, cellScreen);
				return;
			}
		}
		// 这一块读不出来（文件缺失 / 空文字）：退回整卡预览，而不是把预览收起。
	}

	// 图片 / 截图：1:1 大图。尺寸必须用图片文件的真实宽高：条目里记的是剪贴板位图尺寸，
	// 和磁盘上的 PNG 在 DPI 缩放下可能不一致，传错会让 loadImg 先等比缩进窗口、四周留透明边，
	// 看上去就是预览离面板忽远忽近（间距被透明边放大了）。
	if (!item.imagePath.empty()
		&& (item.kind == L"screenshot" || item.kind == L"image" || item.kind == L"record"))
	{
		if (showImageFile(item.imagePath, item.item.width, item.item.height)) return;
	}
	// 图文卡整体（停卡片空白 / 标题 / 标签，或单击打开的临时预览）：
	// 按原始顺序排成 [文字, 图片, 文字] 这样的混排预览，不再只显示文字。
	if (item.kind == L"text")
	{
		if (!item.parts.empty())
		{
			std::vector<ShotPreviewPart> shotParts;
			shotParts.reserve(item.parts.size());
			for (size_t i = 0; i < item.parts.size(); ++i)
			{
				const auto& part = item.parts[i];
				ShotPreviewPart sp;
				if (part.image)
				{
					sp.image = true;
					sp.imagePath = part.imagePath;
					sp.imageW = part.imageW;
					sp.imageH = part.imageH;
					const auto size = Util::imageSize(part.imagePath);
					if (size.first > 0 && size.second > 0)
					{
						sp.imageW = size.first;
						sp.imageH = size.second;
					}
					if (sp.imageW <= 0 || sp.imageH <= 0) continue;
				}
				else
				{
					sp.text = PartText(item, i);
					if (sp.text.empty()) continue;
				}
				shotParts.push_back(std::move(sp));
			}
			if (!shotParts.empty())
			{
				hoverPreview_->showRich(shotParts, cellScreen);
				return;
			}
		}
		// 纯文字：复用历史记录页的文字气泡（长文按工作区取可见前缀）
		const std::wstring& body = FullBody(item);
		if (!body.empty())
		{
			hoverPreview_->showText(body, cellScreen);
			return;
		}
	}
	// 文件 / 文件夹 / 录屏：图标 + 名字 + 来源
	if (item.kind == L"files" || item.kind == L"record")
	{
		std::vector<std::wstring> files = item.item.files;
		if (files.empty() && !item.item.filePath.empty()) files.push_back(item.item.filePath);
		if (!files.empty())
		{
			hoverPreview_->showFiles(files, cellScreen);
			return;
		}
	}
	HideHoverPreview();
}

int WinClipboard::ManagerChipAt(POINT pos) const
{
	for (size_t i = 0; i < managerChipRects_.size(); ++i)
		if (PtInRectF(managerChipRects_[i], pos))
			return i < managerChipIndices_.size() ? managerChipIndices_[i] : -1;
	return -1;
}

bool WinClipboard::IsAddCategoryAt(POINT pos) const
{
	return PtInRectF(addCategoryRect_, pos);
}

bool WinClipboard::ManagerDeleteAt(int index, POINT pos) const
{
	if (index < 0 || index >= static_cast<int>(categories_.size())) return false;
	if (categories_[static_cast<size_t>(index)].builtin >= 0) return false;
	for (size_t k = 0; k < managerChipIndices_.size() && k < managerChipRects_.size(); ++k)
	{
		if (managerChipIndices_[k] != index) continue;
		const auto& chip = managerChipRects_[k];
		const D2D1_RECT_F xr = D2D1::RectF(chip.right - 14.f * dpi, chip.top + 2.f * dpi,
			chip.right - 3.f * dpi, chip.top + 13.f * dpi);
		return PtInRectF(xr, pos);
	}
	return false;
}

int WinClipboard::TagAt(POINT pos) const
{
	for (size_t i = 0; i < rowTagRects_.size(); ++i)
		if (PtInRectF(rowTagRects_[i], pos))
			return i < rowTagOwners_.size() ? rowTagOwners_[i] : -1;
	return -1;
}

int WinClipboard::ModalButtonAt(POINT pos) const
{
	if (modalKind_ == ModalKind::None) return 0;
	if (PtInRectF(modalCancelRect_, pos)) return 1;
	if (PtInRectF(modalSaveRect_, pos)) return 2;
	return 0;
}

// 分类弹窗的图标选择层：7 列、4 行可视；禁止/无图标格子排第一个。
int WinClipboard::ModalEmojiAt(POINT pos) const
{
	if (!modalEmojiOpen_) return -1;
	for (size_t i = 0; i < modalEmojiRects_.size(); ++i)
		if (PtInRectF(modalEmojiRects_[i], pos)) return static_cast<int>(i);
	return -1;
}

// 当前系统的 Segoe UI Emoji 是否有该 emoji 的字形。
// Windows 10 各版本的 emoji 字体覆盖不同：1803 只有 Emoji 5.0，1809 才加 11.0，1903 加 12.0。
// 老系统上不支持的 emoji 直接不排进选择层，避免出现方框。
bool WinClipboard::EmojiGlyphAvailable(const std::wstring& emoji) const
{
	if (emoji.empty()) return false;
	auto found = emojiAvailable_.find(emoji);
	if (found != emojiAvailable_.end()) return found->second;

	if (!emojiFont_)
	{
		auto* d2d = Ling::D2D::get();
		if (d2d && d2d->dwriteFactory)
		{
			Microsoft::WRL::ComPtr<IDWriteFontCollection> collection;
			UINT32 index = 0;
			BOOL exists = FALSE;
			if (SUCCEEDED(d2d->dwriteFactory->GetSystemFontCollection(collection.GetAddressOf(), FALSE))
				&& collection
				&& SUCCEEDED(collection->FindFamilyName(L"Segoe UI Emoji", &index, &exists))
				&& exists)
			{
				Microsoft::WRL::ComPtr<IDWriteFontFamily> family;
				if (SUCCEEDED(collection->GetFontFamily(index, family.GetAddressOf())) && family)
					family->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL,
						DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL,
						emojiFont_.GetAddressOf());
			}
		}
	}

	bool available = true;
	if (emojiFont_)
	{
		for (size_t i = 0; i < emoji.size() && available; ++i)
		{
			UINT32 cp = static_cast<UINT32>(emoji[i]);
			if (emoji[i] >= 0xD800 && emoji[i] <= 0xDBFF && i + 1 < emoji.size())
			{
				const wchar_t lo = emoji[i + 1];
				if (lo >= 0xDC00 && lo <= 0xDFFF)
				{
					cp = 0x10000u + ((cp - 0xD800u) << 10) + (static_cast<UINT32>(lo) - 0xDC00u);
					++i;
				}
			}
			// 变体选择符 / 零宽连接符本身不需要字形
			if (cp == 0xFE0E || cp == 0xFE0F || cp == 0x200D) continue;
			BOOL has = FALSE;
			if (FAILED(emojiFont_->HasCharacter(cp, &has)) || !has)
				available = false;
		}
	}
	emojiAvailable_[emoji] = available;
	return available;
}

void WinClipboard::LayoutEmojiGrid()
{
	modalEmojiRects_.clear();
	modalEmojiTexts_.clear();
	modalEmojiHeaders_.clear();
	modalEmojiContentH_ = 0.f;
	const D2D1_RECT_F panel = modalEmojiPanelRect_;
	if (panel.right <= panel.left || panel.bottom <= panel.top) return;
	const float d = dpi > 0.f ? dpi : 1.f;
	const float cell = kEmojiCell * d;
	const float gap = kEmojiGap * d;
	const float headerH = kEmojiHeaderH * d;
	const float pad = 8.f * d;
	const float padTop = 4.f * d;   // 顶部只留一点点，别让第一行看着离面板顶太远
	const float gridW = kEmojiCols * cell + (kEmojiCols - 1) * gap;
	const float x0 = panel.left + (panel.right - panel.left - gridW) * 0.5f;
	const float viewTop = panel.top + padTop;
	const float viewH = (panel.bottom - pad) - viewTop;
	modalEmojiViewH_ = viewH;
	const float scroll = modalEmojiScroll_;
	auto visible = [&](float t, float b) { return b > panel.top + 2.f && t < panel.bottom - 2.f; };

	// 内容坐标从选择层顶部开始（滚动只影响绘制/命中，不影响内容高度）
	float contentY = 0.f;

	// 第一个：禁止 / 无图标
	{
		const D2D1_RECT_F r{ x0, viewTop + contentY - scroll,
			x0 + cell, viewTop + contentY - scroll + cell };
		if (visible(r.top, r.bottom))
		{
			modalEmojiRects_.push_back(r);
			modalEmojiTexts_.push_back(L"");
		}
	}
	// 当前图标在本机没有字形（配置迁移）：临时排在禁止右边，直接按字体缺字方框画，
	// 不单独做占位框；用户能看到原来的图标并替换掉。
	if (!modalIcon_.empty() && !EmojiGlyphAvailable(modalIcon_))
	{
		const float left = x0 + cell + gap;
		const D2D1_RECT_F r{ left, viewTop + contentY - scroll,
			left + cell, viewTop + contentY - scroll + cell };
		if (visible(r.top, r.bottom))
		{
			modalEmojiRects_.push_back(r);
			modalEmojiTexts_.push_back(modalIcon_);
		}
	}
	contentY += cell + gap;

	for (int g = 0; g < ClipEmoji::kGroupCount; ++g)
	{
		const auto& group = ClipEmoji::kGroups[g];
		const D2D1_RECT_F header{ x0, viewTop + contentY - scroll,
			x0 + gridW, viewTop + contentY - scroll + headerH };
		if (visible(header.top, header.bottom))
			modalEmojiHeaders_.push_back({ header, Lang::get(group.langKey) });
		contentY += headerH;
		int col = 0;
		for (int i = 0; i < group.count; ++i)
		{
			// 当前系统字体没有这个 emoji（老 Windows）就跳过，别画成方框
			if (!EmojiGlyphAvailable(group.items[i])) continue;
			const float left = x0 + col * (cell + gap);
			const D2D1_RECT_F r{ left, viewTop + contentY - scroll,
				left + cell, viewTop + contentY - scroll + cell };
			if (visible(r.top, r.bottom))
			{
				modalEmojiRects_.push_back(r);
				modalEmojiTexts_.push_back(group.items[i]);
			}
			if (++col == kEmojiCols)
			{
				col = 0;
				contentY += cell + gap;
			}
		}
		if (col != 0) contentY += cell + gap;
	}
	modalEmojiContentH_ = contentY;
	const float maxScroll = (std::max)(0.f, modalEmojiContentH_ - viewH);
	modalEmojiScroll_ = std::clamp(modalEmojiScroll_, 0.f, maxScroll);
}

// 「新建分类 / 重命名」小弹窗：标题（右侧胶囊开关）+ 图标按钮/输入框 + 图标选择层 + 取消/确定。
// （「分类与标签」不再画在面板里：标签多了会被 360×520 的面板裁掉，见 ClipTagWindow）
void WinClipboard::LayoutModal()
{
	if (!modalEdit_ || modalKind_ == ModalKind::None) return;
	const float d = dpi > 0.f ? dpi : 1.f;
	const float padX = 18.f * d;
	const float padY = 16.f * d;
	const float cardW = 320.f * d;
	const float right = cardW - padX;
	const float titleH = 20.f * d;
	const float switchH = kModalSwitchH * d;
	const float switchW = 44.f * (switchH / (24.f * d));   // 与 styleToggle 的比例一致
	const float fieldH = 32.f * d;
	const float iconBtn = 32.f * d;
	const float iconGap = 8.f * d;
	const float buttonH = 30.f * d;
	const float buttonW = 72.f * d;
	const float gridViewH = (kEmojiCell * kEmojiViewRows + kEmojiGap * (kEmojiViewRows - 1.f)) * d;

	float y = padY;
	modalTitleRect_ = D2D1::RectF(padX, y, right - (switchW + 10.f * d), y + titleH);
	modalSwitchRect_ = D2D1::RectF(right - switchW, y + (titleH - switchH) * 0.5f,
		right, y + (titleH + switchH) * 0.5f);
	y += titleH + 14.f * d;
	modalIconRect_ = D2D1::RectF(padX, y, padX + iconBtn, y + iconBtn);
	modalFieldRect_ = D2D1::RectF(padX + iconBtn + iconGap, y, right, y + fieldH);
	modalEditRect_ = modalFieldRect_;
	y += fieldH + (modalEmojiOpen_ ? 12.f : 14.f) * d;

	modalEmojiPanelRect_ = D2D1_RECT_F{};
	if (modalEmojiOpen_)
	{
		modalEmojiPanelRect_ = D2D1::RectF(padX, y, right, y + gridViewH);
		y = modalEmojiPanelRect_.bottom + 12.f * d;
	}

	const float buttonTop = y;
	modalSaveRect_ = D2D1::RectF(right - buttonW, buttonTop, right, buttonTop + buttonH);
	modalCancelRect_ = D2D1::RectF(modalSaveRect_.left - 8.f * d - buttonW, buttonTop,
		modalSaveRect_.left - 8.f * d, buttonTop + buttonH);
	const float cardH = buttonTop + buttonH + padY;
	// 关闭状态的高度：打开选择层时卡片向下长，标题和输入框不跳
	const float baseH = padY * 2.f + titleH + 14.f * d + fieldH + 14.f * d + buttonH;
	const float left = (w - cardW) * 0.5f;
	float top = (h - baseH) * 0.5f;
	if (top + cardH > h - 6.f * d) top = h - 6.f * d - cardH;
	if (top < 6.f * d) top = 6.f * d;
	modalCardRect_ = D2D1::RectF(left, top, left + cardW, top + cardH);
	auto shift = [&](D2D1_RECT_F& r)
	{
		if (r.right <= r.left && r.bottom <= r.top) return;
		r = D2D1::RectF(r.left + left, r.top + top, r.right + left, r.bottom + top);
	};
	shift(modalTitleRect_);
	shift(modalSwitchRect_);
	shift(modalIconRect_);
	shift(modalFieldRect_);
	shift(modalEditRect_);
	shift(modalCancelRect_);
	shift(modalSaveRect_);
	shift(modalEmojiPanelRect_);
	modalEdit_->setPosition(Ling::Edge::Left, modalEditRect_.left / d);
	modalEdit_->setPosition(Ling::Edge::Top, modalEditRect_.top / d);
	modalEdit_->setSize((modalEditRect_.right - modalEditRect_.left) / d,
		(modalEditRect_.bottom - modalEditRect_.top) / d);
	// 真正的胶囊开关控件（和设置页同一个 styleToggle），跟着弹窗走
	if (modalSwitchBtn_)
	{
		modalSwitchBtn_->setPosition(Ling::Edge::Left, modalSwitchRect_.left / d);
		modalSwitchBtn_->setPosition(Ling::Edge::Top, modalSwitchRect_.top / d);
		// 开关语义：开 = 隐藏标题；没有图标时也允许切（胶囊会退回显示文字）
		SettingUi::styleToggle(modalSwitchBtn_, !modalShowTitle_, switchH / d);
		modalSwitchBtn_->show();
	}
	if (modalEmojiOpen_) LayoutEmojiGrid();
	else
	{
		modalEmojiRects_.clear();
		modalEmojiTexts_.clear();
		modalEmojiHeaders_.clear();
		modalEmojiContentH_ = 0.f;
	}
}

void WinClipboard::OpenCategoryModal()
{
	HideTip();
	HideHoverPreview();
	modalKind_ = ModalKind::Category;
	modalIcon_.clear();
	modalShowTitle_ = true;
	modalEmojiOpen_ = false;
	modalEmojiScroll_ = 0.f;
	hoverModalIcon_ = false;
	hoverModalSwitch_ = false;
	hoverModalEmoji_ = -1;
	LayoutModal();
	SetSearchVisible(false);
	if (modalEdit_)
	{
		modalEdit_->setPlaceholder(Lang::get(L"clip.categoryPlaceholder"));
		std::wstring prefill;
		if (renameCategory_ >= 0 && renameCategory_ < static_cast<int>(categories_.size()))
		{
			const auto& category = categories_[static_cast<size_t>(renameCategory_)];
			prefill = category.name;
			modalIcon_ = category.icon;
			modalShowTitle_ = category.showTitle;
		}
		modalEdit_->setText(prefill);
		modalEdit_->show();
	}
	ActivateForInput();
	if (modalEdit_)
	{
		modalEdit_->focus();
		// setText 后光标默认停在开头；双击改名时光标应落在文字末尾，方便直接改
		if (renameCategory_ >= 0)
		{
			const int len = static_cast<int>(modalEdit_->getText().size());
			modalEdit_->setSelectionRange(len, len);
		}
	}
	LayoutModal();
	refresh();
}

// 标签编辑：单独开一个窗（ClipTagWindow），贴在面板里（正对面板居中、限制在面板范围内）。
// 标签越攒越多时，标签区自己滚动，底部输入框 / 取消 / 确定始终可见 —— 不会再被 360×520 裁掉。
void WinClipboard::OpenTagEditor(int shownIndex)
{
	if (shownIndex < 0 || shownIndex >= static_cast<int>(shown_.size())) return;
	HideTip();
	HideHoverPreview();
	if (TagEditorOpen()) CloseTagEditor(false, false);
	if (search_) search_->blur();
	SetSearchVisible(false);

	// 「标签」区：所有条目上用过的标签（分类名除外），带「有多少条内容」
	std::set<std::wstring> seen;
	for (const auto& category : categories_) seen.insert(category.name);
	std::vector<std::wstring> pool;
	for (const auto& entry : items_)
		for (const auto& tag : entry.tags)
		{
			if (tag.empty() || !seen.insert(tag).second) continue;
			pool.push_back(tag);
		}
	std::vector<int> counts;
	for (const auto& name : pool)
	{
		int count = 0;
		for (const auto& entry : items_)
			if (std::find(entry.tags.begin(), entry.tags.end(), name) != entry.tags.end())
				++count;
		counts.push_back(count);
	}

	if (tagEditor_ && tagEditor_->dpi != dpi) tagEditor_.reset();
	if (!tagEditor_) tagEditor_ = std::make_unique<ClipTagWindow>(hwnd, dpi);
	// 编辑窗可能在自身按钮 / Esc / 失焦路径里关闭：切换焦点前先给面板加 onBlur 豁免，
	// 避免连带关闭面板。
	tagEditor_->setOnBeforeClose([this]() {
		suppressBlurUntil_ = GetTickCount64() + kEditorDismissBlurGraceMs;
	});

	RECT panelRect{};
	GetWindowRect(hwnd, &panelRect);
	const int ownerShown = shownIndex;
	const auto& item = items_[static_cast<size_t>(shown_[static_cast<size_t>(ownerShown)])];
	tagEditor_->openEditor(item.tags, customCategories_, pool, counts, panelRect,
		[this, ownerShown](const std::vector<std::wstring>& tags)
		{
			// 保存：当前输入词已经由弹窗提交进来，这里只做去重与落盘
			if (ownerShown < 0 || ownerShown >= static_cast<int>(shown_.size())) return;
			auto* setting = Setting::get();
			if (!setting) return;
			std::vector<std::wstring> unique;
			for (const auto& tag : tags)
				if (!tag.empty() && std::find(unique.begin(), unique.end(), tag) == unique.end())
					unique.push_back(tag);
			const auto& entry = items_[static_cast<size_t>(shown_[static_cast<size_t>(ownerShown)])];
			if (entry.clipboard) setting->setClipboardTags(entry.item.id, unique);
			else setting->setHistoryTags(entry.item.filePath, unique);
			ReloadItems();
			refresh();
		},
		[this]()
		{
			// 编辑窗属于面板：收起时不还原焦点，并给这次焦点切换一个 onBlur 豁免，
			// 避免面板被连带关掉。
			suppressBlurUntil_ = GetTickCount64() + kEditorDismissBlurGraceMs;
			SetSearchVisible(!settingsOpen_);
			refresh();
		});
	refresh();
}

void WinClipboard::CloseTagEditor(bool save, bool restoreFocus)
{
	// 宿主主动收编辑窗（面板点击 / 请求关闭 / 点外部）时，同样在切焦点前上豁免。
	suppressBlurUntil_ = GetTickCount64() + kEditorDismissBlurGraceMs;
	if (tagEditor_) tagEditor_->closeEditor(save, restoreFocus);
}

bool WinClipboard::HasTransientUi() const
{
	return TagEditorOpen() || modalKind_ != ModalKind::None
		|| tagFilterOpen_ || categoryDeleteIndex_ >= 0;
}

bool WinClipboard::DismissTransientUi()
{
	// 只收最上面的一层；面板本体不动。下一次再点外面才会收面板。
	if (TagEditorOpen())
	{
		CloseTagEditor(false, false);
		return true;
	}
	if (modalKind_ != ModalKind::None)
	{
		CloseModal(false);
		return true;
	}
	if (categoryDeleteIndex_ >= 0)
	{
		CancelDeleteCategory();
		return true;
	}
	if (tagFilterOpen_)
	{
		SetFilterOpen(false);
		return true;
	}
	return false;
}

bool WinClipboard::TagEditorOpen() const
{
	return tagEditor_ && tagEditor_->isOpen();
}

void WinClipboard::SaveModal()
{
	if (modalKind_ != ModalKind::Category || !modalEdit_) return;
	std::wstring text = modalEdit_->getText();
	while (!text.empty() && iswspace(text.front())) text.erase(text.begin());
	while (!text.empty() && iswspace(text.back())) text.pop_back();

	const int index = renameCategory_;
	// 弹窗里的图标 / 是否显示文字写回分类；返回是否真的变了
	auto applyLook = [&](Category& category) -> bool
	{
		const std::wstring icon = modalIcon_.size() <= 24 ? modalIcon_ : std::wstring{};
		const bool showTitle = modalShowTitle_;
		if (category.icon == icon && category.showTitle == showTitle) return false;
		category.icon = icon;
		category.showTitle = showTitle;
		return true;
	};

	if (index >= 0 && index < static_cast<int>(categories_.size()))
	{
		auto& category = categories_[static_cast<size_t>(index)];
		if (category.builtin >= 0)
		{
			// 默认分类（内置）：改名只改显示名（筛选按 builtin id 走，标签不动）；
			// 清空文字点确定 = 恢复默认名（比如「截图」改成了图标，清空后又是「截图」）。
			const bool lookChanged = applyLook(category);
			const wchar_t* key = BuiltinLangKey(category.builtin);
			const std::wstring defaultName = (key && *key) ? Lang::get(key) : std::wstring{};
			const std::wstring target = text.empty() ? defaultName : text;
			bool nameChanged = false;
			if (!target.empty() && target != category.name)
			{
				// 不允许和其他分类重名；恢复默认名时不查（默认名归内置分类所有）
				bool duplicate = false;
				if (target != defaultName)
				{
					for (int i = 0; i < static_cast<int>(categories_.size()); ++i)
						if (i != index && categories_[static_cast<size_t>(i)].name == target)
						{ duplicate = true; break; }
				}
				if (!duplicate)
				{
					if (target == defaultName) renamedBuiltins_.erase(category.builtin);
					else renamedBuiltins_[category.builtin] = target;
					category.name = target;
					nameChanged = true;
				}
			}
			if (nameChanged || lookChanged) SaveCategoryPrefs();
		}
		else
		{
			// 自定义分类：清空文字点确定 = 取消（图标等也一起不生效）
			if (text.empty()) { /* cancel */ }
			else if (text != category.name)
			{
				bool duplicate = false;
				for (int i = 0; i < static_cast<int>(categories_.size()); ++i)
					if (i != index && categories_[static_cast<size_t>(i)].name == text)
					{ duplicate = true; break; }
				if (!duplicate)
				{
					applyLook(category);
					const std::wstring oldName = category.name;
					category.name = text;
					for (auto& name : customCategories_)
						if (name == oldName) name = text;
					// 条目上的同名标签一起改
					auto* setting = Setting::get();
					for (const auto& entry : items_)
					{
						auto tags = entry.tags;
						for (auto& tag : tags)
							if (tag == oldName) tag = text;
						if (tags == entry.tags) continue;
						if (entry.clipboard && setting) setting->setClipboardTags(entry.item.id, tags);
						else if (setting) setting->setHistoryTags(entry.item.filePath, tags);
					}
					SaveCategoryPrefs();
					ReloadItems();
				}
			}
			else if (applyLook(category))
			{
				SaveCategoryPrefs();
			}
		}
	}
	else if (!text.empty())
	{
		// 新建分类：空文字点确定 = 取消
		CreateCategory(text, modalIcon_, modalShowTitle_);
		ReloadItems();
	}
	CloseModal(false);
}

void WinClipboard::CloseModal(bool save)
{
	if (save) { SaveModal(); return; }
	modalKind_ = ModalKind::None;
	renameCategory_ = -1;
	hoverModalButton_ = 0;
	hoverModalIcon_ = false;
	hoverModalSwitch_ = false;
	hoverModalEmoji_ = -1;
	modalEmojiOpen_ = false;
	modalEmojiScroll_ = 0.f;
	modalIcon_.clear();
	modalShowTitle_ = true;
	modalEmojiRects_.clear();
	modalEmojiTexts_.clear();
	modalEmojiHeaders_.clear();
	modalEmojiContentH_ = 0.f;
	HideTip();
	if (modalEdit_) { modalEdit_->blur(); modalEdit_->hide(); }
	if (modalSwitchBtn_) modalSwitchBtn_->hide();
	SetSearchVisible(!settingsOpen_);
	// 「新建分类 / 重命名」是盖在「分类设置」上的一层小弹窗，和标签编辑窗同一套语义：
	// 收弹窗只回到分类设置页，面板和键盘焦点都留在面板里。
	// 以前这里会把焦点还给原窗口，面板紧接着收到 onBlur → 整个剪切板被收掉，
	// 用户刚建完分类就被踢出面板。现在不再还原焦点，只给这次焦点切换一个豁免，
	// 万一还有别的窗口抢焦点也不会连带收面板。
	suppressBlurUntil_ = GetTickCount64() + kEditorDismissBlurGraceMs;
	if (hwnd) SetFocus(hwnd);
	refresh();
}


int WinClipboard::TagFilterRowAt(POINT pos) const
{
	for (size_t i = 0; i < tagFilterRects_.size(); ++i)
		if (PtInRectF(tagFilterRects_[i], pos)) return static_cast<int>(i);
	return -1;
}

// 筛选胶囊右上角的删除小 ×：悬停时才画出来。位置/大小与「分类设置」里的分类 × 一致
// （圆心在胶囊右上角往内缩 5px，半径 7），所以命中区也按这个圆来。
D2D1_RECT_F WinClipboard::TagFilterCloseRect(const D2D1_RECT_F& chip) const
{
	const float r = 7.f * dpi;
	const float cx = chip.right - 5.f * dpi;
	const float cy = chip.top + 5.f * dpi;
	return D2D1::RectF(cx - r, cy - r, cx + r, cy + r);
}

int WinClipboard::TagFilterCloseAt(POINT pos) const
{
	for (size_t i = 0; i < tagFilterRects_.size(); ++i)
		if (PtInRectF(TagFilterCloseRect(tagFilterRects_[i]), pos)) return static_cast<int>(i);
	return -1;
}

// 从所有条目上删掉这个标签；如果它还是自定义分类，连分类胶囊一起删。
// 调用方负责先确认（tagDeleteName_）。
void WinClipboard::DeleteTagEverywhere(const std::wstring& name)
{
	if (name.empty()) return;
	auto* setting = Setting::get();
	if (setting)
	{
		for (const auto& entry : items_)
		{
			const auto found = std::find(entry.tags.begin(), entry.tags.end(), name);
			if (found == entry.tags.end()) continue;
			auto tags = entry.tags;
			tags.erase(tags.begin() + (found - entry.tags.begin()));
			if (entry.clipboard) setting->setClipboardTags(entry.item.id, tags);
			else setting->setHistoryTags(entry.item.filePath, tags);
		}
	}
	for (int i = 0; i < static_cast<int>(categories_.size()); ++i)
	{
		if (categories_[static_cast<size_t>(i)].builtin >= 0
			|| categories_[static_cast<size_t>(i)].name != name)
			continue;
		categories_.erase(categories_.begin() + i);
		customCategories_.erase(
			std::remove(customCategories_.begin(), customCategories_.end(), name),
			customCategories_.end());
		if (filter_ >= i) filter_ = (filter_ == i) ? 0 : filter_ - 1;
		SaveCategoryPrefs();
		break;
	}
	if (tagFilterTag_ == name) tagFilterTag_.clear();
	tagDeleteName_.clear();
	hoverTagDeleteButton_ = 0;
	ReloadItems();
	ReloadTagFilterData();
	if (tagFilterNames_.empty())
	{
		tagFilterOpen_ = false;
		tagFilterPanelRect_ = D2D1_RECT_F{};
		tagFilterRects_.clear();
	}
	refresh();
}

void WinClipboard::ToggleTagFilter()
{
	if (tagFilterOpen_)
	{
		SetFilterOpen(false);
		return;
	}
	ReloadTagFilterData();
	SetFilterOpen(true);
}

// 收集筛选胶囊：所有自定义标签（排除内置分类名）+ 每个标签的条数。
// 打开筛选、删掉一个标签之后都走这里，保证列表和条目数据一致。
void WinClipboard::ReloadTagFilterData()
{
	tagFilterNames_.clear();
	tagFilterCounts_.clear();
	std::set<std::wstring> skip;
	skip.insert(Lang::get(L"setting.historyTabAll"));
	skip.insert(Lang::get(L"setting.tagText"));
	skip.insert(Lang::get(L"setting.tagImage"));
	skip.insert(Lang::get(L"setting.tagFile"));
	skip.insert(Lang::get(L"setting.tagVideo"));

	std::map<std::wstring, int> counts;
	bool fromDb = false;
	if (auto* setting = Setting::get())
		if (!setting->getClipboardEncrypt())
			fromDb = setting->clipboardDbTagCounts(counts);
	if (fromDb)
	{
		// 历史条目的标签在内存里（全量），补上计数；剪贴板用 SQL 统计，和分页无关
		for (const auto& entry : items_)
		{
			if (entry.clipboard) continue;
			for (const auto& tag : entry.tags)
				if (!tag.empty()) ++counts[tag];
		}
	}
	else
	{
		// 加密模式 / 库不可用：退回按内存列表统计
		std::set<std::wstring> seen;
		for (const auto& entry : items_)
		{
			for (const auto& tag : entry.tags)
			{
				if (tag.empty() || skip.count(tag) || !seen.insert(tag).second) continue;
				int count = 0;
				for (const auto& other : items_)
					if (std::find(other.tags.begin(), other.tags.end(), tag) != other.tags.end())
						++count;
				tagFilterNames_.push_back(tag);
				tagFilterCounts_.push_back(count);
			}
		}
		return;
	}
	for (const auto& kv : counts)
	{
		if (kv.first.empty() || skip.count(kv.first)) continue;
		tagFilterNames_.push_back(kv.first);
		tagFilterCounts_.push_back(kv.second);
	}
}
// 视图切换只从这里走，两个按钮的互斥逻辑只存在一份
void WinClipboard::SetFilterOpen(bool open)
{
	HideHoverPreview();
	if (open && settingsOpen_)
	{
		settingsOpen_ = false;
		hoverFilterButton_ = false;
		hoverManagerChip_ = -1;
		hoverManagerDelete_ = -1;
		hoverAddCategory_ = false;
		ClearManagerDrag();
	}
	tagFilterOpen_ = open;
	// 筛选打开时搜索框也收起，标题位置改画「标签筛选」。
	if (open && search_) search_->blur();
	SetSearchVisible(!open && !settingsOpen_);
	hoverTagFilter_ = false;
	hoverTagFilterRow_ = -1;
	tagDeleteName_.clear();
	hoverTagDeleteButton_ = 0;
	if (!open)
	{
		tagFilterPanelRect_ = D2D1_RECT_F{};
		tagFilterRects_.clear();
	}
	refresh();
}

void WinClipboard::ToggleCategorySettings()
{
	HideHoverPreview();
	// 两个按钮互斥：打开分类设置就关掉筛选
	tagFilterOpen_ = false;
	hoverTagFilter_ = false;
	hoverTagFilterRow_ = -1;
	tagDeleteName_.clear();
	hoverTagDeleteButton_ = 0;
	categoryDeleteIndex_ = -1;
	hoverCategoryDeleteButton_ = 0;
	settingsOpen_ = !settingsOpen_;
	hoverManagerChip_ = -1;
	hoverManagerDelete_ = -1;
	hoverAddCategory_ = false;
	ClearManagerDrag();
	if (GetCapture() == hwnd) ReleaseCapture();
	hover_ = -1;
	hoverChip_ = -1;
	hoverAction_ = 0;
	hoverFilterButton_ = settingsOpen_;
	if (settingsOpen_ && search_) search_->blur();
	SetSearchVisible(!settingsOpen_);
	refresh();
}

void WinClipboard::TogglePin()
{
	// 「窗口固定」= 固定这块浮层：点面板外/失去焦点时不自动关闭，直到点关闭、Esc 或再按 Alt+V。
	// 不是切换置顶 —— 浮层始终是 WS_EX_TOPMOST。
	pinned_ = !pinned_;
	// 持久化：下次打开浮层继续沿用这个状态，而不是每次重开都回到「不固定」
	if (auto* s = Setting::get()) s->setClipboardPinned(pinned_);
	refresh();
}

// ========================================================================
//  交互
// ========================================================================

void WinClipboard::SetSearchVisible(bool visible)
{
	searchShown_ = visible;
	if (search_) search_->setVisible(visible);
	SyncSearchClearVisibility();
}

void WinClipboard::SyncSearchClearVisibility()
{
	if (!searchClear_) return;
	searchClear_->setVisible(searchShown_ && search_ && !search_->getText().empty());
}

void WinClipboard::SetQuery(const std::wstring& query)
{
	std::wstring next = query.substr(0, kQueryCap);
	if (next == query_) {
		// 又输回了当前生效的关键词：撤回还没执行的那次防抖查询
		queryPending_ = false;
		pendingQuery_.clear();
		killTimer(kSearchTimerId);
		SyncSearchClearVisibility();
		return;
	}
	// 输入框立刻跟上（连打 / 输入法组字时要跟手）；查库 + 重建整张列表最费时间，
	// 等停手 kSearchDelayMs 再做（见 onTimer），否则每按一键都卡一下。
	pendingQuery_ = std::move(next);
	queryPending_ = true;
	if (search_) {
		syncingSearch_ = true;
		search_->setText(pendingQuery_);
		syncingSearch_ = false;
	}
	SyncSearchClearVisibility();
	setTimer(kSearchDelayMs, kSearchTimerId);
}

// 防抖到点，或需要立刻按最新关键词出结果（回车 / 点击卡片）时执行一次真正的查询。
void WinClipboard::FlushPendingQuery()
{
	killTimer(kSearchTimerId);
	if (!queryPending_) return;
	queryPending_ = false;
	std::wstring next = std::move(pendingQuery_);
	pendingQuery_.clear();
	if (next == query_) return;
	ClearKeyboardSelection(false);
	query_ = std::move(next);
	SyncSearchText();
	// 搜索在 SQL 里做：回到第一页，后续滚动继续按页取
	RefreshForQueryChange();
}

void WinClipboard::SyncSearchText()
{
	if (!search_) return;
	syncingSearch_ = true;
	search_->setText(query_);
	syncingSearch_ = false;
}

void WinClipboard::MoveSelection(int delta)
{
	if (shown_.empty()) return;
	const int current = sel_ < 0 ? -1 : sel_;
	const int next = std::clamp(current + delta, 0, static_cast<int>(shown_.size()) - 1);
	SetKeyboardSelection(next);
}

bool WinClipboard::MoveInternalSelection(int delta)
{
	if (shown_.empty()) return false;
	if (sel_ < 0 || sel_ >= static_cast<int>(shown_.size()))
	{
		// Alt 直接进入时，落到第一张有多个项目的卡片上。
		int first = -1;
		for (size_t i = 0; i < shown_.size(); ++i)
		{
			const auto& entry = items_[static_cast<size_t>(shown_[i])];
			if (InternalItemCount(entry) > 0) { first = static_cast<int>(i); break; }
		}
		if (first < 0) return false;
		SetKeyboardSelection(first);
	}
	const auto& entry = items_[static_cast<size_t>(shown_[static_cast<size_t>(sel_)])];
	const int count = InternalItemCount(entry);
	if (count <= 0) return false;
	if (selItem_ < 0)
		selItem_ = delta > 0 ? 0 : count - 1;
	else
		selItem_ = std::clamp(selItem_ + delta, 0, count - 1);
	keyboardSelActive_ = true;
	if (hwnd) setTimer(kKeyboardSelIdleMs, kKeyboardSelTimerId);
	EnsureSelectionVisible();
	refresh();
	return true;
}

void WinClipboard::SetKeyboardSelection(int index)
{
	if (shown_.empty())
	{
		ClearKeyboardSelection(false);
		sel_ = -1;
		refresh();
		return;
	}
	index = std::clamp(index, 0, static_cast<int>(shown_.size()) - 1);
	// 同一个条目也要重新计时：连续按方向键时绿色描边不能在第一次按键后 1.2 秒消失。
	keyboardSelActive_ = true;
	if (hwnd) setTimer(kKeyboardSelIdleMs, kKeyboardSelTimerId);
	sel_ = index;
	selItem_ = -1;
	EnsureSelectionVisible();
	refresh();
}

void WinClipboard::ClearKeyboardSelection(bool restoreHover)
{
	keyboardSelActive_ = false;
	selItem_ = -1;
	if (hwnd) killTimer(kKeyboardSelTimerId);
	if (restoreHover)
		sel_ = (hover_ >= 0 && hover_ < static_cast<int>(shown_.size())) ? hover_ : -1;
}

void WinClipboard::EnsureSelectionVisible()
{
	if (sel_ < 0 || sel_ >= static_cast<int>(rowTops_.size())) return;
	const float viewport = listRect_.bottom - listRect_.top;
	if (viewport <= 0.f) return;
	const float top = rowTops_[static_cast<size_t>(sel_)] * dpi;
	const float bottom = top + rowHeights_[static_cast<size_t>(sel_)] * dpi;
	if (top < scrollY_) scrollY_ = top;
	else if (bottom > scrollY_ + viewport) scrollY_ = bottom - viewport;
	const float maxScroll = (std::max)(0.f, ContentHeightLogical() * dpi - viewport);
	scrollY_ = std::clamp(scrollY_, 0.f, maxScroll);
}

void WinClipboard::ScrollBy(float delta)
{
	const float viewport = listRect_.bottom - listRect_.top;
	if (viewport <= 0.f) return;
	const float maxScroll = (std::max)(0.f, ContentHeightLogical() * dpi - viewport);
	const float next = std::clamp(scrollY_ + delta, 0.f, maxScroll);
	if (next == scrollY_) return;
	scrollY_ = next;
	refresh();
}

void WinClipboard::UpdateHover(POINT pos)
{
	if (TagEditorOpen()) return;   // 标签编辑窗开着：面板只是背景，不更新悬停，也不弹提示
	// 分类弹窗开着：只更新弹窗里的图标按钮 / 标题开关（气泡靠它们）
	if (modalKind_ != ModalKind::None)
	{
		const bool overIcon = !modalEmojiOpen_ && PtInRectF(modalIconRect_, pos);
		const bool overSwitch = !modalEmojiOpen_ && PtInRectF(modalSwitchRect_, pos);
		if (overIcon != hoverModalIcon_ || overSwitch != hoverModalSwitch_)
		{
			hoverModalIcon_ = overIcon;
			hoverModalSwitch_ = overSwitch;
			refresh();
		}
		return;
	}
	// 删除分类确认开着：只更新「取消 / 删除」两个按钮的悬停
	if (categoryDeleteIndex_ >= 0)
	{
		const int overButton = PtInRectF(categoryDeleteOkRect_, pos) ? 2
			: (PtInRectF(categoryDeleteCancelRect_, pos) ? 1 : 0);
		if (overButton != hoverCategoryDeleteButton_)
		{
			hoverCategoryDeleteButton_ = overButton;
			refresh();
		}
		return;
	}
	// 鼠标移动即退出方向选择；下面末尾会把选中项同步成鼠标悬停项。
	const bool wasKeyboardSelection = keyboardSelActive_;
	if (wasKeyboardSelection) ClearKeyboardSelection(false);

	const bool overPin = PtInRectF(pinButtonRect_, pos);
	const bool overClose = PtInRectF(closeButtonRect_, pos);

	// 筛选胶囊的删除确认开着：只更新「取消 / 删除」两个按钮的悬停，其它冻结
	if (tagFilterOpen_ && !tagDeleteName_.empty())
	{
		const int overButton = PtInRectF(tagDeleteOkRect_, pos) ? 2
			: (PtInRectF(tagDeleteCancelRect_, pos) ? 1 : 0);
		bool dirty = false;
		if (overButton != hoverTagDeleteButton_) { hoverTagDeleteButton_ = overButton; dirty = true; }
		if (hoverTagFilterRow_ != -1) { hoverTagFilterRow_ = -1; dirty = true; }
		if (dirty) refresh();
		return;
	}

	const bool overFilter = PtInRectF(settingsButtonRect_, pos);
	const bool overTagFilter = PtInRectF(filterButtonRect_, pos);
	int managerChip = -1;
	bool overAdd = false;
	int managerDelete = -1;
	const bool overSearch = !settingsOpen_ && PtInRectF(searchRect_, pos);
	int overTagRow = tagFilterOpen_ ? TagFilterRowAt(pos) : -1;
	// 悬停到胶囊右上角的小 × 上时也算悬停这个胶囊（小 × 只在悬停时出现）
	if (overTagRow < 0 && tagFilterOpen_) overTagRow = TagFilterCloseAt(pos);
	int chip = -1;
	int row = -1;
	int action = 0;
	int tagPlus = -1;
	int tagPin = -1;
	bool overTagBar = false;
	int tagChip = -1;
	int colorLine = -1;
	int overPart = -1;
	if (settingsOpen_)
	{
		managerChip = ManagerChipAt(pos);
		overAdd = IsAddCategoryAt(pos);
		if (managerChip >= 0 && ManagerDeleteAt(managerChip, pos)) managerDelete = managerChip;
	}
	else
	{
		chip = ChipAt(pos);
		if (PtInRectF(listRect_, pos))
		{
			row = RowAt(pos);
			if (row >= 0)
			{
				action = ActionAt(pos, row);
				const D2D1_RECT_F plus = TagPlusRectForShown(row);
				if (plus.right > plus.left && PtInRectF(plus, pos)) tagPlus = row;
				const D2D1_RECT_F pin = TagPinRectForShown(row);
				if (pin.right > pin.left && PtInRectF(pin, pos)) tagPin = row;
				// 底部标签栏区域：置顶按钮只在这条横栏里才显示
				const D2D1_RECT_F cardRect = RowRectForShown(row);
				if (cardRect.bottom > cardRect.top)
				{
					const float tagTop = cardRect.bottom - (kCardBottomPad + kCardTagH) * dpi;
					const float tagBottom = cardRect.bottom - kCardBottomPad * dpi;
					overTagBar = pos.y >= tagTop - 2.f * dpi && pos.y <= tagBottom + 2.f * dpi;
				}
				// 标签胶囊：光标落在这张卡的某个标签上时记下它（提示 / 手型光标都靠它）
				for (size_t i = 0; i < rowTagRects_.size(); ++i)
				{
					if (i >= rowTagOwners_.size() || rowTagOwners_[i] != row) continue;
					if (PtInRectF(rowTagRects_[i], pos)) { tagChip = static_cast<int>(i); break; }
				}
				colorLine = ColorLineAt(pos);
				// 图文卡里当前停在哪一块（文字 / 图片）；卡片空白处保持 -1。
				for (size_t i = 0; i < rowPartRects_.size(); ++i)
				{
					if (i >= rowPartOwners_.size() || i >= rowPartIndices_.size()) continue;
					if (rowPartOwners_[i] != row) continue;
					if (PtInRectF(rowPartRects_[i], pos)) { overPart = rowPartIndices_[i]; break; }
				}
			}
		}
	}

	const bool changed = overPin != hoverPin_ || overClose != hoverClose_ || wasKeyboardSelection
		|| overFilter != hoverFilterButton_ || overTagFilter != hoverTagFilter_ || managerChip != hoverManagerChip_
		|| managerDelete != hoverManagerDelete_
		|| overAdd != hoverAddCategory_ || tagPlus != hoverTagPlus_ || tagPin != hoverTagPin_
		|| overTagBar != hoverTagBar_
		|| tagChip != hoverTagChip_
		|| colorLine != hoverColorLine_
		|| overPart != hoverPart_
		|| overTagRow != hoverTagFilterRow_
		|| overSearch != hoverSearch_ || chip != hoverChip_
		|| row != hover_ || action != hoverAction_ || row != sel_;
	hoverPin_ = overPin;
	hoverClose_ = overClose;
	hoverFilterButton_ = overFilter;
	hoverTagFilter_ = overTagFilter;
	hoverManagerChip_ = managerChip;
	hoverManagerDelete_ = managerDelete;
	hoverAddCategory_ = overAdd;
	hoverTagPlus_ = tagPlus;
	hoverTagPin_ = tagPin;
	hoverTagBar_ = overTagBar;
	hoverTagChip_ = tagChip;
	hoverColorLine_ = colorLine;
	hoverPart_ = overPart;
	hoverTagFilterRow_ = overTagRow;
	hoverSearch_ = overSearch;
	hoverChip_ = chip;
	hover_ = row;
	hoverAction_ = action;
	// 鼠标不在卡片上（row = -1）就清掉选中：右下角回到「共 XX 条」
	sel_ = row;
	if (changed) refresh();
}

// —— 悬停提示：命中什么就提示什么，气泡画在独立小窗里（可以超出面板边界）——
bool WinClipboard::currentTip(std::wstring& text, D2D1_RECT_F& anchor) const
{
	text.clear();
	anchor = D2D1_RECT_F{};
	// 分类弹窗开着：只有图标按钮 / 标题开关有气泡
	if (modalKind_ != ModalKind::None)
	{
		if (modalEmojiOpen_) return false;
		if (hoverModalSwitch_)
		{
			text = Lang::get(L"clip.hideTitle");
			anchor = modalSwitchRect_;
		}
		else if (hoverModalIcon_)
		{
			text = Lang::get(L"clip.pickIcon");
			anchor = modalIconRect_;
		}
		return !text.empty() && anchor.right > anchor.left;
	}
	// 分类设置里才提示：改名后的原名 / 隐藏标题后的文字。
	// 导航栏不提示——分类是用户自己排的，导航上看图标就知道是什么。
	auto renamedDefaultTip = [&](int index) -> std::wstring
	{
		if (index < 0 || index >= static_cast<int>(categories_.size())) return {};
		const auto& category = categories_[static_cast<size_t>(index)];
		// 只有「有图标 + 隐藏了标题」的胶囊才需要气泡补文字；没图标时胶囊本来就显示文字。
		// 图标在本机没有字形时胶囊会退回「禁止 + 文字」，也不需要气泡。
		const bool hiddenTitle = !category.icon.empty() && !category.showTitle
			&& EmojiGlyphAvailable(category.icon);
		const bool first = (index == FirstVisibleCategory());
		if (category.builtin < 0) return hiddenTitle ? category.name : std::wstring{};
		const bool renamed = renamedBuiltins_.find(category.builtin) != renamedBuiltins_.end();
		if (!renamed)
		{
			// 第一个默认分类（打开面板时默认选中的那个）提示「默认分类」，其它默认分类不提示
			if (first) return Lang::get(L"clip.defaultCategory");
			return hiddenTitle ? category.name : std::wstring{};
		}
		const wchar_t* key = BuiltinLangKey(category.builtin);
		if (!key || !*key) return {};
		const std::wstring original = Lang::get(key);
		if (first) return FmtOne(L"clip.defaultCategoryNamed", original);
		return original;
	};
	if (hoverPin_)
	{
		// 与快捷翻译统一：固定显示「窗口固定」，不随固定状态切换「取消固定」
		text = Lang::get(L"clip.pinWindow");
		anchor = pinButtonRect_;
	}
	else if (hoverClose_)
	{
		text = Lang::get(L"clip.close");
		anchor = closeButtonRect_;
	}
	else if (settingsOpen_ && hoverManagerChip_ >= 0
		&& hoverManagerChip_ < static_cast<int>(categories_.size())
		&& hoverManagerDelete_ < 0)
	{
		text = renamedDefaultTip(hoverManagerChip_);
		if (!text.empty())
		{
			for (size_t k = 0; k < managerChipIndices_.size() && k < managerChipRects_.size(); ++k)
			{
				if (managerChipIndices_[k] != hoverManagerChip_) continue;
				anchor = managerChipRects_[k];
				break;
			}
		}
	}
	else if (hoverAddCategory_ && addCategoryRect_.right > addCategoryRect_.left)
	{
		text = Lang::get(L"clip.addShort");
		anchor = addCategoryRect_;
	}
	else if (hoverTagFilter_)
	{
		text = Lang::get(L"setting.filter");
		anchor = filterButtonRect_;
	}
	else if (hoverFilterButton_)
	{
		text = Lang::get(L"clip.categorySettings");
		anchor = settingsButtonRect_;
	}
	else if (hover_ >= 0 && hoverAction_ >= 1 && hoverAction_ <= 4)
	{
		// 卡片右上角的复制 / 收藏 / 贴图 / 删除
		static const wchar_t* kActionKeys[4] = { L"setting.copy", L"setting.favorite", L"clip.pinToScreen", L"setting.delete" };
		text = Lang::get(kActionKeys[hoverAction_ - 1]);
		anchor = actionRects_[hoverAction_ - 1];
	}
	else if (hoverTagPin_ >= 0)
	{
		// 标签行最右边的置顶按钮：气泡固定叫「置顶」，不区分当前状态
		text = Lang::get(L"clip.pinTop");
		anchor = TagPinRectForShown(hoverTagPin_);
	}
	else if (hoverTagPlus_ >= 0)
	{
		// 标签行末尾的「+」：打开标签编辑（新增标签）
		text = Lang::get(L"clip.tagAdd");
		anchor = TagPlusRectForShown(hoverTagPlus_);
	}
	else if (hoverTagChip_ >= 0 && static_cast<size_t>(hoverTagChip_) < rowTagRects_.size())
	{
		// 标签胶囊的提示统一是「修改标签」，不显示标签自身文字
		text = Lang::get(L"clip.tagEdit");
		anchor = rowTagRects_[static_cast<size_t>(hoverTagChip_)];
	}
	return !text.empty() && anchor.right > anchor.left;
}

void WinClipboard::UpdateTip(POINT pos)
{
	(void)pos;
	if (!hwnd) { HideTip(); return; }
	if (TagEditorOpen()
		|| titleDragging_ || scrollDragging_ || managerDrag_ >= 0)
	{
		HideTip();
		return;
	}

	std::wstring text;
	D2D1_RECT_F anchor{};
	if (!currentTip(text, anchor))
	{
		tipSuppressText_.clear();
		HideTip();
		return;
	}
	// 与快捷翻译浮层统一：点击后 600ms 静默期 + 被点的那条提示在光标离开/换目标前不再弹
	if (GetTickCount64() < tipSuppressUntil_)
	{
		HideTip();
		return;
	}
	if (!tipSuppressText_.empty())
	{
		if (text == tipSuppressText_) { HideTip(); return; }
		tipSuppressText_.clear();
	}
	ShowTip(text, anchor);
}

void WinClipboard::ShowTip(const std::wstring& text, const D2D1_RECT_F& anchorInClient)
{
	if (text.empty() || !hwnd) { HideTip(); return; }
	if (text == tipText_
		&& anchorInClient.left == tipAnchor_.left && anchorInClient.top == tipAnchor_.top
		&& anchorInClient.right == tipAnchor_.right && anchorInClient.bottom == tipAnchor_.bottom)
		return;   // 同一个锚点、同一句提示：不重复搬窗口
	tipText_ = text;
	tipAnchor_ = anchorInClient;
	if (!tip_)
	{
		tip_ = std::make_unique<ClipTipWindow>(dpi);
		if (!tip_->hwnd) { tip_.reset(); return; }
	}
	POINT p1{ (LONG)std::lround(anchorInClient.left), (LONG)std::lround(anchorInClient.top) };
	POINT p2{ (LONG)std::lround(anchorInClient.right), (LONG)std::lround(anchorInClient.bottom) };
	ClientToScreen(hwnd, &p1);
	ClientToScreen(hwnd, &p2);
	const RECT anchor{ p1.x, p1.y, p2.x, p2.y };
	tip_->showTip(text, anchor);
}

void WinClipboard::HideTip()
{
	tipText_.clear();
	tipAnchor_ = D2D1_RECT_F{};
	if (tip_) tip_->hideTip();
}
// 滚轮统一入口：导航行横滚 / 分类设置滚胶囊 / 其余滚内容
void WinClipboard::HandleWheel(POINT pos, float space)
{
	HideTip();
	HideHoverPreview();   // 滚动后卡片位置变了，先收起，下一次鼠标移动再按新位置弹
	// 分类弹窗的图标选择层：滚轮翻 emoji
	if (modalKind_ != ModalKind::None && modalEmojiOpen_)
	{
		const float maxScroll = (std::max)(0.f, modalEmojiContentH_ - modalEmojiViewH_);
		const float step = (space > 0.f ? -1.f : 1.f) * 40.f * dpi;
		const float next = std::clamp(modalEmojiScroll_ + step, 0.f, maxScroll);
		if (next != modalEmojiScroll_)
		{
			modalEmojiScroll_ = next;
			hoverModalEmoji_ = -1;   // 滚动后光标下面的格子变了，下次移动再算
			LayoutModal();
			refresh();
		}
		return;
	}
	if (modalKind_ != ModalKind::None) return;   // 弹窗开着时不滚背景的分类卡
	if (categoryDeleteIndex_ >= 0) return;   // 删除分类确认开着时不让背后的分类卡片滚动
	if (tagFilterOpen_)
	{
		// 删除确认开着时不滚标签（按钮位置是固定的，别滚跑）
		if (!tagDeleteName_.empty()) return;
		// 筛选卡片：滚轮纵向翻看所有标签
		const float pad = 12.f * dpi;
		const float innerH = (filterCardRect_.bottom - pad) - (filterCardRect_.top + pad);
		const float maxScroll = (std::max)(0.f, tagFilterContentH_ - innerH);
		tagFilterScrollV_ = std::clamp(tagFilterScrollV_ + (space > 0.f ? -1.f : 1.f) * 40.f * dpi,
			0.f, maxScroll);
		refresh();
		return;
	}

	// 导航（分类胶囊行）：横向滚动，首个可见分类固定
	if (!settingsOpen_)
	{
		// 胶囊带随头部一起走：宽屏时它在搜索框同一行，不能再用固定的逻辑高度判断。
		const float bandTop = chipsRowRect_.top;
		const float bandBottom = chipsRowRect_.bottom;
		if (chipScrollMax_ > 0.f && pos.y >= bandTop && pos.y <= bandBottom
			&& pos.x >= chipsRowRect_.left && pos.x <= chipsRowRect_.right)
		{
			// 反向：滚轮向下 = 往右看后面的分类
			const float step = 48.f * dpi * (space > 0.f ? -1.f : 1.f);
			chipScroll_ = std::clamp(chipScroll_ + step, 0.f, chipScrollMax_);
			refresh();
			return;
		}
	}

	// 分类设置页：悬停在哪张卡上就滚哪张卡里的分类胶囊
	if (settingsOpen_)
	{
		const float pad = 8.f * dpi;
		const float step = (space > 0.f ? -1.f : 1.f) * 40.f * dpi;
		if (PtInRectF(hiddenCardRect_, pos))
		{
			const float innerH = (hiddenCardRect_.bottom - pad) - (hiddenCardRect_.top + pad);
			const float maxScroll = (std::max)(0.f, managerContentHHidden_ - innerH);
			managerScrollHidden_ = std::clamp(managerScrollHidden_ + step, 0.f, maxScroll);
		}
		else
		{
			const float innerH = (visibleCardRect_.bottom - pad) - (visibleCardRect_.top + pad);
			const float maxScroll = (std::max)(0.f, managerContentH_ - innerH);
			managerScroll_ = std::clamp(managerScroll_ + step, 0.f, maxScroll);
		}
		refresh();
		return;
	}

	ScrollBy(-space);
	// 快到底了就把下一页取回来（追加在列表末尾，滚动位置不变）
	{
		const float viewport = listRect_.bottom - listRect_.top;
		const float content = ContentHeightLogical() * dpi;
		if (viewport > 0.f && scrollY_ + viewport >= content - 900.f * dpi)
			MaybeLoadMore();
	}
}
// 绿描边当前的透明度：50ms 缓入 → 保持 → 100ms 缓出（smoothstep，两端都柔和）
float WinClipboard::FlashAlpha() const
{
	if (copiedShown_ < 0 || flashStart_ == 0) return 0.f;
	const double t = static_cast<double>(GetTickCount64() - flashStart_);
	const double total = static_cast<double>(kCopiedFlashMs);
	auto smooth = [](double x) {
		x = std::clamp(x, 0.0, 1.0);
		return x * x * (3.0 - 2.0 * x);
	};
	if (t < kFlashInMs) return static_cast<float>(smooth(t / kFlashInMs));
	if (t > total - kFlashOutMs) return static_cast<float>(smooth((total - t) / kFlashOutMs));
	return 1.f;
}

bool WinClipboard::HandleCapturedKey(UINT vk, bool down, bool repeat)
{
	(void)repeat;
	if (vk >= 256) return false;
	const bool isDown = down;
	if (!isDown)
	{
		if (consumedKey_[vk])
		{
			consumedKey_[vk] = false;
			return true;
		}
		return false;
	}

	// 单键/组合键的「呼出剪切板」热键必须交给全局热键处理，不能在面板里当搜索输入吞掉。
	if (isClipboardToggleKey(vk, liveMods_)) return false;

	// 修饰键本身不消耗；组合键（Ctrl+… / Alt+… / Win+…）一律放行：
	// 其中 Alt+V / Win+V 会命中全局热键，toggle() 自己把面板关掉。
	// 修饰键状态用钩子事件流里的 liveMods_，不能查 GetAsyncKeyState（Win 的按下可能已被全局热键钩子吞掉）。
	if (IsModifierOnly(vk)) return false;
	const bool ctrl = (liveMods_ & MOD_CONTROL) != 0;
	const bool alt = (liveMods_ & MOD_ALT) != 0;
	const bool win = (liveMods_ & MOD_WIN) != 0;
	// Alt+上下只细化到当前多项目卡片内部；普通上下仍整卡切换。
	if (alt && !ctrl && !win && (vk == VK_UP || vk == VK_DOWN))
	{
		MoveInternalSelection(vk == VK_DOWN ? 1 : -1);
		consumedKey_[vk] = true;
		return true;
	}
	if (ctrl || alt || win) return false;

	if (TagEditorOpen()) return false;   // 标签编辑窗接管键盘
	// 删除分类确认：Esc 取消、Enter 确认
	if (categoryDeleteIndex_ >= 0)
	{
		if (vk == VK_ESCAPE)
		{
			CancelDeleteCategory();
			return true;
		}
		if (vk == VK_RETURN)
		{
			const int index = categoryDeleteIndex_;
			CancelDeleteCategory();
			DeleteCategory(index);
			return true;
		}
		return false;
	}
	// 筛选标签的删除确认：Esc 取消、Enter 确认（面板通常不抢焦点，键盘走这里）
	if (tagFilterOpen_ && !tagDeleteName_.empty())
	{
		if (vk == VK_ESCAPE)
		{
			tagDeleteName_.clear();
			hoverTagDeleteButton_ = 0;
			refresh();
			return true;
		}
		if (vk == VK_RETURN)
		{
			DeleteTagEverywhere(tagDeleteName_);
			return true;
		}
		return false;
	}
	if (modalKind_ != ModalKind::None)
	{
		if (IsImeComposing()) return false;
		if (vk == VK_RETURN) { if (!modalEmojiOpen_) SaveModal(); return true; }
		if (vk == VK_ESCAPE)
		{
			if (modalEmojiOpen_)
			{
				modalEmojiOpen_ = false;
				LayoutModal();
				refresh();
			}
			else CloseModal(false);
			return true;
		}
		// 面板没抢到焦点时，模态输入框靠这里兜底收字符
		if (modalEdit_)
		{
			std::wstring text = modalEdit_->getText();
			if (vk == VK_BACK)
			{
				if (!text.empty()) text.pop_back();
				modalEdit_->setText(text);
				return true;
			}
			wchar_t chars[8]{};
			BYTE state[256]{};
			GetKeyboardState(state);
			const HWND fg = GetForegroundWindow();
			const DWORD tid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
			const HKL layout = tid ? GetKeyboardLayout(tid) : GetKeyboardLayout(0);
			const UINT scan = static_cast<UINT>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
			const int count = ToUnicodeEx(vk, scan, state, chars, 8, 0, layout);
			if (count > 0)
			{
				for (int i = 0; i < count; ++i)
					if (chars[i] >= 0x20) text.push_back(chars[i]);
				modalEdit_->setText(text);
				return true;
			}
		}
		return false;
	}
	if (settingsOpen_)
	{
		// 分类设置打开时：Esc/Enter 退回列表；其它键也先退回，再按原逻辑处理
		if (vk == VK_ESCAPE || vk == VK_RETURN)
		{
			ToggleCategorySettings();
			return true;
		}
		ToggleCategorySettings();
	}

	switch (vk)
	{
	case VK_ESCAPE:
		DoClose(true);
		return true;
	case VK_RETURN:
		PasteSelected();
		return true;
	case VK_SPACE:
		break;   // 空格按普通字符进搜索框
	case VK_UP:
		MoveSelection(-1);
		consumedKey_[vk] = true;
		return true;
	case VK_DOWN:
		MoveSelection(1);
		consumedKey_[vk] = true;
		return true;
	case VK_PRIOR:
		MoveSelection(-5);
		consumedKey_[vk] = true;
		return true;
	case VK_NEXT:
		MoveSelection(5);
		consumedKey_[vk] = true;
		return true;
	case VK_HOME:
		SetKeyboardSelection(0);
		consumedKey_[vk] = true;
		return true;
	case VK_END:
		SetKeyboardSelection(static_cast<int>(shown_.size()) - 1);
		consumedKey_[vk] = true;
		return true;
	case VK_BACK:
	{
		if (query_.empty()) return true;
		std::wstring next = query_;
		next.pop_back();
		if (!next.empty())
		{
			const wchar_t last = next.back();
			if (last >= 0xD800 && last <= 0xDBFF) next.pop_back();
		}
		SetQuery(next);
		return true;
	}
	default:
		break;
	}

	// 普通字符：面板还没激活（刚呼出，前台仍是原来的程序，键盘走的是这条钩子路径）时，
	// 先把面板真正激活、焦点交给搜索框，再把这一下按键原样放行 —— 只有按键回到真实窗口，
	// 输入法才会进入组字状态，才能「唤出后不点搜索框直接打中文」。
	// 不能在这里自己转字符：那样输入法的第一下会被吃掉，中文也就永远起不了字。
	if (vk == VK_PROCESSKEY || vk == VK_PACKET) return false;
	if (GetForegroundWindow() != hwnd)
	{
		ActivateForInput(true);
		if (GetForegroundWindow() == hwnd) return false;   // 放行：交给输入法处理这一下
		// 抢前台失败（极少数）：退回下面的"只转 ASCII"路径，至少不丢按键
	}
	wchar_t chars[8]{};
	BYTE state[256]{};
	GetKeyboardState(state);
	const HWND foreground = GetForegroundWindow();
	const DWORD threadId = foreground ? GetWindowThreadProcessId(foreground, nullptr) : 0;
	const HKL layout = threadId ? GetKeyboardLayout(threadId) : GetKeyboardLayout(0);
	UINT scanCode = static_cast<UINT>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
	const int count = ToUnicodeEx(vk, scanCode, state, chars, 8, 0, layout);
	if (count == -1) return false;   // 死键（重音等）：不吃，交给系统
	if (count > 0)
	{
		std::wstring text;
		for (int i = 0; i < count; ++i)
			if (chars[i] >= 0x20) text.push_back(chars[i]);
		if (!text.empty())
		{
			SetQuery(query_ + text);
			consumedKey_[vk] = true;
			return true;
		}
	}

	// 不是可打印字符：收起面板，把按键让给系统（截图/录屏等热键要能正常触发）；
	// 插入/删除这类编辑键则直接吃掉，避免把按键漏给后面的程序。
	DoClose(true);
	const bool globalHotkeyKey = (vk >= VK_F1 && vk <= VK_F24)
		|| vk == VK_SNAPSHOT || vk == VK_SCROLL || vk == VK_PAUSE;
	return !globalHotkeyKey;
}

bool WinClipboard::IsImeComposing() const
{
	if (!hwnd) return false;
	HIMC himc = ImmGetContext(hwnd);
	if (!himc) return false;
	const LONG length = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
	ImmReleaseContext(hwnd, himc);
	return length > 0;
}

LRESULT CALLBACK WinClipboard::KeyboardHookProc(int code, WPARAM wParam, LPARAM lParam)
{
	auto* self = hookOwner_;
	if (code == HC_ACTION && self && self->hwnd)
	{
		const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
		const bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
		if (isDown || isUp)
		{
			auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);
			// 合成按键（Win 延迟补发、Ctrl+Shift 掩码键、面板自己的 Ctrl+V）一律不参与
			// 面板的搜索输入/收起判断：只放行，让系统照常分发。
			if (kb->flags & LLKHF_INJECTED) return CallNextHookEx(nullptr, code, wParam, lParam);
			// 先按事件流维护修饰键状态：带 Win 的组合键里，Win 的按下会被全局热键钩子吞掉，
			// GetAsyncKeyState 事后查不到它；这里跟踪物理事件，后面判断热键/组合键才可靠。
			switch (kb->vkCode)
			{
			case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
				if (isDown) self->liveMods_ |= MOD_CONTROL; else self->liveMods_ &= ~MOD_CONTROL;
				break;
			case VK_MENU: case VK_LMENU: case VK_RMENU:
				if (isDown) self->liveMods_ |= MOD_ALT; else self->liveMods_ &= ~MOD_ALT;
				break;
			case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT:
				if (isDown) self->liveMods_ |= MOD_SHIFT; else self->liveMods_ &= ~MOD_SHIFT;
				break;
			case VK_LWIN: case VK_RWIN:
				if (isDown) self->liveMods_ |= MOD_WIN; else self->liveMods_ &= ~MOD_WIN;
				break;
			default:
				break;
			}
			// 只有「刚呼出、尚未固定」的浮层才全局接管按键；固定后的浮动窗
			// 若已切到别的程序，不应继续吞键盘（否则会把用户输入打进搜索框）。
			// 标签编辑窗自己处理键盘（它是真实焦点窗），这里必须放行。
			const HWND editor = self->TagEditorOpen() ? self->tagEditor_->window() : nullptr;
			const HWND foreground = GetForegroundWindow();
			if (!self->pinned_ && foreground != self->hwnd && foreground != editor)
			{
				if (self->HandleCapturedKey(kb->vkCode, isDown, false)) return 1;
			}
		}
	}
	return CallNextHookEx(nullptr, code, wParam, lParam);
}

LRESULT CALLBACK WinClipboard::MouseHookProc(int code, WPARAM wParam, LPARAM lParam)
{
	auto* self = hookOwner_;
	if (code == HC_ACTION && self && self->hwnd)
	{
		auto* ms = reinterpret_cast<MSLLHOOKSTRUCT*>(lParam);
		if (wParam == WM_MOUSEWHEEL)
		{
			if (WindowFromPoint(ms->pt) == self->hwnd)
			{
				const int delta = static_cast<short>(HIWORD(ms->mouseData));
				POINT pt = ms->pt;
				ScreenToClient(self->hwnd, &pt);
				// 交给统一入口：导航横滚 / 设置页滚胶囊 / 内容区滚列表
				self->HandleWheel(pt, static_cast<float>(delta) / static_cast<float>(WHEEL_DELTA)
					* 60.f * self->dpi);
				return 1;
			}
		}
		else if (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN)
		{
			// 标签编辑窗是「面板的一部分」：点它不能把面板收掉
			const HWND target = WindowFromPoint(ms->pt);
			const HWND editor = self->TagEditorOpen() ? self->tagEditor_->window() : nullptr;
			if (target != self->hwnd && target != editor)
			{
				// 面板外：未固定 → 临时层和面板一起收；固定 → 只收临时层，面板留着。
				if (self->pinned_)
					self->DismissTransientUi();
				else
					self->RequestClose(false);
			}
		}
	}
	return CallNextHookEx(nullptr, code, wParam, lParam);
}

// ========================================================================
//  绘制
// ========================================================================

void WinClipboard::layout()
{
	ClipPerfScope layoutScope(L"layout.total");
	const float oldL = metricsPanelW_;
	// 先按窗口尺寸算头部/列表/栏位；搜索框的宽也在这里同步给 TextBox。
	UpdateMetrics();
	Ling::WinBase::layout();
	if (!canvas_) return;
	// 首次 layout 或 DPI 变化时把文字格式建好/重建；行高按逻辑像素估算，不需要重算。
	EnsureFormats();
	// 宽度变了（拖边缩放）：以当前滚到顶部、离视口上缘最近的那张卡为锚，重排后它仍停在
	// 原来的位置，免得从 1 栏变 2 栏时视野一跳。首次 layout 没有旧宽度，不锚。
	// 行优先分栏后 rowTops_ 不再是「下标越大越往下」，所以不能取第一个可见项，要取最近的。
	if (oldL > 0.f && std::fabs(metricsPanelW_ - oldL) > 0.01f)
	{
		int anchor = -1;
		float anchorOffset = 0.f;
		float bestDist = 3.4e38f;
		for (size_t k = 0; k < rowTops_.size() && k < rowHeights_.size(); ++k)
		{
			const float top = rowTops_[k] * dpi;
			const float bottom = top + rowHeights_[k] * dpi;
			if (bottom <= scrollY_ + 0.5f) continue;
			const float dist = std::fabs(top - scrollY_);
			if (dist >= bestDist) continue;
			bestDist = dist;
			anchor = static_cast<int>(k);
			anchorOffset = scrollY_ - top;
		}
		RelayoutRows();
		if (anchor >= 0 && anchor < static_cast<int>(rowTops_.size()))
		{
			const float viewport = listRect_.bottom - listRect_.top;
			const float maxScroll = (std::max)(0.f, cardsContentH_ * dpi - viewport);
			scrollY_ = std::clamp(rowTops_[static_cast<size_t>(anchor)] * dpi + anchorOffset,
				0.f, maxScroll);
		}
	}
	else
	{
		ClampScroll();
	}
	PaintPanel();
}

bool WinClipboard::EnsureFormats()
{
	if (formatScale_ == dpi && titleFormat_ && bodyFormat_ && metaFormat_ && chipFormat_
		&& tagFormat_ && emojiFormat_ && iconFormat_)
		return false;
	ClipPerfScope fmtScope(L"ensureFormats.total");
	formatScale_ = dpi;
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->dwriteFactory) return false;
	auto* dwrite = d2d->dwriteFactory.Get();
	auto make = [&](float size, Microsoft::WRL::ComPtr<IDWriteTextFormat>& out,
		DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL)
	{
		out.Reset();
		if (FAILED(dwrite->CreateTextFormat(L"Microsoft YaHei", nullptr,
			weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
			size * dpi, L"zh-CN", out.GetAddressOf())))
			return;
		out->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
		out->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
		out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
	};
	make(12.f, titleFormat_);
	make(13.f, bodyFormat_);
	make(11.f, metaFormat_);
	make(12.f, chipFormat_);
	make(11.f, tagFormat_);
	// 分类图标 / emoji 选择层：彩色 emoji 必须用 Segoe UI Emoji
	emojiFormat_.Reset();
	if (SUCCEEDED(dwrite->CreateTextFormat(L"Segoe UI Emoji", nullptr,
		DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
		16.f * dpi, L"zh-CN", emojiFormat_.GetAddressOf())) && emojiFormat_)
	{
		emojiFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
		emojiFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
		emojiFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	}
	iconFormat_ = d2d->getTextFormat(Icon::Family);
	return bodyFormat_ != nullptr;
}

float WinClipboard::MeasureTextWidth(const std::wstring& text, IDWriteTextFormat* format)
{
	if (!format || text.empty()) return 0.f;
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->dwriteFactory) return 0.f;
	ComPtr<IDWriteTextLayout> layout;
	if (FAILED(d2d->dwriteFactory->CreateTextLayout(text.c_str(),
		static_cast<UINT32>(text.size()), format, 4096.f, 128.f, layout.GetAddressOf())) || !layout)
		return 0.f;
	DWRITE_TEXT_METRICS metrics{};
	if (FAILED(layout->GetMetrics(&metrics))) return 0.f;
	return metrics.widthIncludingTrailingWhitespace;
}

void WinClipboard::DrawTextInRect(ID2D1DeviceContext* ctx, const std::wstring& text,
	IDWriteTextFormat* format, const D2D1_RECT_F& rect, ID2D1Brush* brush,
	DWRITE_TEXT_ALIGNMENT align, DWRITE_PARAGRAPH_ALIGNMENT paraAlign, bool wrap,
	float lineSpacing, DWRITE_FONT_WEIGHT weight)
{
	if (!ctx || !format || !brush || text.empty()) return;
	const float width = rect.right - rect.left;
	const float height = rect.bottom - rect.top;
	if (width <= 0.f || height <= 0.f) return;
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->dwriteFactory) return;
	ComPtr<IDWriteTextLayout> layout;
	if (FAILED(d2d->dwriteFactory->CreateTextLayout(text.c_str(),
		static_cast<UINT32>(text.size()), format, width, height, layout.GetAddressOf())) || !layout)
		return;
	layout->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
	layout->SetTextAlignment(align);
	layout->SetParagraphAlignment(paraAlign);
	// 正文卡片固定行距（与 MeasurePreviewLines 的测量口径一致），保证每行间距均匀
	if (lineSpacing > 0.f)
		layout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lineSpacing, lineSpacing * 0.75f);
	if (weight != DWRITE_FONT_WEIGHT_NORMAL)
		layout->SetFontWeight(weight, DWRITE_TEXT_RANGE{ 0, UINT32_MAX });
	ComPtr<IDWriteInlineObject> ellipsis;
	if (SUCCEEDED(d2d->dwriteFactory->CreateEllipsisTrimmingSign(format, ellipsis.GetAddressOf()))
		&& ellipsis)
	{
		DWRITE_TRIMMING trimming{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
		layout->SetTrimming(&trimming, ellipsis.Get());
	}
	// 彩色 emoji（Segoe UI Emoji 的 COLR 字形）必须显式打开 ENABLE_COLOR_FONT，
	// 否则 D2D 只画单色轮廓 —— 卡片里 😀 / ✅ 变成黑白就是这里少了这个 flag。
	ctx->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), layout.Get(), brush,
		D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
}

void WinClipboard::DrawIconGlyph(ID2D1DeviceContext* ctx, const wchar_t* glyph,
	const D2D1_RECT_F& rect, ID2D1Brush* brush, float size)
{
	if (!ctx || !glyph || !*glyph || !brush || !iconFormat_) return;
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->dwriteFactory) return;
	ComPtr<IDWriteTextLayout> layout;
	if (FAILED(d2d->dwriteFactory->CreateTextLayout(glyph,
		static_cast<UINT32>(wcslen(glyph)), iconFormat_,
		rect.right - rect.left, rect.bottom - rect.top, layout.GetAddressOf())) || !layout)
		return;
	layout->SetFontSize(size, DWRITE_TEXT_RANGE{ 0, 0xFFFFFFFF });
	layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
	layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	ctx->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), layout.Get(), brush);
}

namespace
{
	// 测量 emoji 字形真正着墨的包围盒（而不是字体行距框）。
	// DrawTextLayout 的居中是对「行盒」居中，而 Segoe UI Emoji 的字形常常探出/缩进行盒，
	// 直接按行盒居中看起来就会偏上或偏下；这里用 IDWriteGlyphRunAnalysis 拿到真实墨迹，
	// 再按墨迹中心去对齐目标矩形。
	class EmojiInkRenderer final : public IDWriteTextRenderer
	{
	public:
		explicit EmojiInkRenderer(IDWriteFactory* factory) : factory_(factory) {}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
		{
			if (!ppv) return E_POINTER;
			if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteTextRenderer)
				|| riid == __uuidof(IDWritePixelSnapping))
			{
				*ppv = static_cast<IDWriteTextRenderer*>(this);
				AddRef();
				return S_OK;
			}
			*ppv = nullptr;
			return E_NOINTERFACE;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
		ULONG STDMETHODCALLTYPE Release() override { return 1; }

		HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* disabled) override
		{
			if (disabled) *disabled = FALSE;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* matrix) override
		{
			if (matrix) *matrix = DWRITE_MATRIX{ 1.f, 0.f, 0.f, 1.f, 0.f, 0.f };
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* ppd) override
		{
			if (ppd) *ppd = 1.f;
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT baselineX, FLOAT baselineY,
			DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN* run,
			const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown*) override
		{
			if (!run || !factory_) return S_OK;
			ComPtr<IDWriteGlyphRunAnalysis> analysis;
			if (FAILED(factory_->CreateGlyphRunAnalysis(run, 1.f, nullptr,
				DWRITE_RENDERING_MODE_ALIASED, DWRITE_MEASURING_MODE_NATURAL,
				0.f, 0.f, analysis.GetAddressOf())) || !analysis)
				return S_OK;
			RECT rc{};
			if (FAILED(analysis->GetAlphaTextureBounds(DWRITE_TEXTURE_ALIASED_1x1, &rc)))
				return S_OK;
			if (rc.right <= rc.left || rc.bottom <= rc.top) return S_OK;
			const float l = baselineX + static_cast<float>(rc.left);
			const float t = baselineY + static_cast<float>(rc.top);
			const float r = baselineX + static_cast<float>(rc.right);
			const float b = baselineY + static_cast<float>(rc.bottom);
			if (!has)
			{
				left = l; top = t; right = r; bottom = b;
				has = true;
			}
			else
			{
				left = (std::min)(left, l);
				top = (std::min)(top, t);
				right = (std::max)(right, r);
				bottom = (std::max)(bottom, b);
			}
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT,
			const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT,
			const DWRITE_STRIKETHROUGH*, IUnknown*) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT,
			IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }

		bool has{ false };
		float left{ 0.f }, top{ 0.f }, right{ 0.f }, bottom{ 0.f };

	private:
		IDWriteFactory* factory_{ nullptr };
	};
}

// emoji：Segoe UI Emoji；color=false 时按单色字形画，颜色用 brush。
// 以字形真实墨迹的中心对齐 rect 中心，避免按行盒居中导致偏上/偏下。
void WinClipboard::DrawEmojiGlyph(ID2D1DeviceContext* ctx, const std::wstring& emoji,
	const D2D1_RECT_F& rect, ID2D1Brush* brush, float size, bool color)
{
	if (!ctx || emoji.empty() || !emojiFormat_ || !brush) return;
	auto* d2d = Ling::D2D::get();
	if (!d2d || !d2d->dwriteFactory) return;
	const float box = (std::max)(rect.right - rect.left, rect.bottom - rect.top) * 2.f + 8.f;
	ComPtr<IDWriteTextLayout> layout;
	if (FAILED(d2d->dwriteFactory->CreateTextLayout(emoji.c_str(),
		static_cast<UINT32>(emoji.size()), emojiFormat_.Get(),
		box, box, layout.GetAddressOf())) || !layout)
		return;
	layout->SetFontSize(size, DWRITE_TEXT_RANGE{ 0, UINT32_MAX });
	layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
	layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
	layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

	// 先用 NEAR 布局测出墨迹框（坐标相对于布局原点），再反推绘制原点
	float drawX = rect.left;
	float drawY = rect.top;
	EmojiInkRenderer measure(d2d->dwriteFactory.Get());
	const bool measured = SUCCEEDED(layout->Draw(nullptr, &measure, 0.f, 0.f)) && measure.has;
	if (measured)
	{
		const float cx = (measure.left + measure.right) * 0.5f;
		const float cy = (measure.top + measure.bottom) * 0.5f;
		drawX = (rect.left + rect.right) * 0.5f - cx;
		drawY = (rect.top + rect.bottom) * 0.5f - cy;
	}
	else
	{
		// 测不到墨迹（例如某些没有单色底层字形的符号）：退回按矩形行盒居中
		ComPtr<IDWriteTextLayout> fallback;
		if (SUCCEEDED(d2d->dwriteFactory->CreateTextLayout(emoji.c_str(),
			static_cast<UINT32>(emoji.size()), emojiFormat_.Get(),
			rect.right - rect.left, rect.bottom - rect.top, fallback.GetAddressOf())) && fallback)
		{
			fallback->SetFontSize(size, DWRITE_TEXT_RANGE{ 0, UINT32_MAX });
			fallback->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
			fallback->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
			fallback->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
			ctx->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), fallback.Get(), brush,
				color ? D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT : D2D1_DRAW_TEXT_OPTIONS_NONE);
			return;
		}
	}
	// color=false：不打开彩色字形，D2D 用 brush 颜色画 emoji 的单色底层字形
	ctx->DrawTextLayout(D2D1::Point2F(drawX, drawY), layout.Get(), brush,
		color ? D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT : D2D1_DRAW_TEXT_OPTIONS_NONE);
}

// 来源应用图标：从 exe 路径取系统小图标（16×16），转成 D2D 位图并按路径缓存。
// 取不到时返回 nullptr（卡片上退化成通用的「复制」小图标）。
ID2D1Bitmap* WinClipboard::SourceIconFor(ID2D1DeviceContext* ctx, const std::wstring& path)
{
	if (!ctx || path.empty()) return nullptr;
	auto found = sourceIcons_.find(path);
	if (found != sourceIcons_.end()) return found->second.Get();

	Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
	SHFILEINFOW info{};
	if (SHGetFileInfoW(path.c_str(), 0, &info, sizeof(info), SHGFI_ICON | SHGFI_SMALLICON)
		&& info.hIcon)
	{
		auto wic = WicFactory();
		if (wic)
		{
			Microsoft::WRL::ComPtr<IWICBitmap> wicBitmap;
			if (SUCCEEDED(wic->CreateBitmapFromHICON(info.hIcon, wicBitmap.GetAddressOf())) && wicBitmap)
			{
				// HICON 转出来是直通 alpha（BGRA），D2D 位图要预乘 alpha（PBGRA），先转一层
				Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
				if (SUCCEEDED(wic->CreateFormatConverter(converter.GetAddressOf())) && converter
					&& SUCCEEDED(converter->Initialize(wicBitmap.Get(),
						GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.f,
						WICBitmapPaletteTypeCustom)))
					ctx->CreateBitmapFromWicBitmap(converter.Get(), nullptr, bitmap.GetAddressOf());
			}
		}
		DestroyIcon(info.hIcon);
	}
	// 只有成功拿到位图才缓存；失败下次重试（避免一次临时失败把图标永久钉成空）
	if (bitmap) sourceIcons_[path] = bitmap;
	return bitmap.Get();
}

std::wstring WinClipboard::ResolvedFileTarget(const std::wstring& path)
{
	auto found = resolvedFileTargets_.find(path);
	if (found != resolvedFileTargets_.end()) return found->second;
	std::wstring target = Util::resolveFileTarget(path);
	resolvedFileTargets_.emplace(path, target);
	return target;
}

std::vector<std::wstring> WinClipboard::ResolvedFileList(const std::vector<std::wstring>& paths)
{
	std::vector<std::wstring> out;
	out.reserve(paths.size());
	for (const auto& path : paths)
	{
		std::wstring target = ResolvedFileTarget(path);
		if (target != path)
		{
			std::error_code ec;
			if (!std::filesystem::exists(target, ec) || ec) target = path;
		}
		out.push_back(std::move(target));
	}
	return out;
}

ID2D1Bitmap* WinClipboard::ThumbnailFor(ID2D1DeviceContext* ctx, const std::wstring& path,
	int& outW, int& outH)
{
	outW = outH = 0;
	auto found = thumbs_.find(path);
	if (found != thumbs_.end())
	{
		outW = found->second.width;
		outH = found->second.height;
		return found->second.bitmap.Get();
	}

	ThumbEntry entry;
	auto wic = WicFactory();
	if (wic && !path.empty())
	{
		std::error_code ec;
		if (std::filesystem::exists(path, ec))
		{
			ComPtr<IWICBitmapDecoder> decoder;
			if (SUCCEEDED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
				WICDecodeMetadataCacheOnDemand, decoder.GetAddressOf())) && decoder)
			{
				ComPtr<IWICBitmapFrameDecode> frame;
				if (SUCCEEDED(decoder->GetFrame(0, frame.GetAddressOf())) && frame)
				{
					UINT sw = 0, sh = 0;
					if (SUCCEEDED(frame->GetSize(&sw, &sh)) && sw > 0 && sh > 0)
					{
						const float maxW = kThumbW * dpi;
						const float maxH = kThumbH * dpi;
						float fit = (std::min)(maxW / static_cast<float>(sw),
							maxH / static_cast<float>(sh));
						if (fit > 1.f) fit = 1.f;   // 不放大
						const UINT tw = (std::max)(1u, static_cast<UINT>(std::lround(sw * fit)));
						const UINT th = (std::max)(1u, static_cast<UINT>(std::lround(sh * fit)));
						ComPtr<IWICBitmapScaler> scaler;
						if (SUCCEEDED(wic->CreateBitmapScaler(scaler.GetAddressOf())) && scaler
							&& SUCCEEDED(scaler->Initialize(frame.Get(), tw, th,
								WICBitmapInterpolationModeFant)))
						{
							ComPtr<IWICFormatConverter> converter;
							if (SUCCEEDED(wic->CreateFormatConverter(converter.GetAddressOf()))
								&& converter
								&& SUCCEEDED(converter->Initialize(scaler.Get(),
									GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
									nullptr, 0.f, WICBitmapPaletteTypeCustom)))
							{
								ComPtr<ID2D1Bitmap> bitmap;
								if (SUCCEEDED(ctx->CreateBitmapFromWicBitmap(converter.Get(),
									nullptr, bitmap.GetAddressOf())) && bitmap)
								{
									entry.bitmap = bitmap;
									entry.width = static_cast<int>(tw);
									entry.height = static_cast<int>(th);
								}
							}
						}
					}
				}
			}
		}
	}
	if (!entry.bitmap) entry.width = entry.height = 0;
	outW = entry.width;
	outH = entry.height;
	auto inserted = thumbs_.emplace(path, std::move(entry));
	return inserted.first->second.bitmap.Get();
}

void WinClipboard::PaintPanel()
{
	if (!canvas_ || !hwnd) return;
	const long long paintStart = ClipPerfOn() ? ClipPerfNowUs() : 0;
	ID2D1DeviceContext* ctx = canvas_->startPaint();
	if (!ctx) return;
	int paintedCards = 0;

	ctx->Clear(0);

	const bool dark = SettingTheme::isDark();
	// 浮窗保留旧版层次：深色面板 neutral800 #262626（高亮卡片 #171717 / 悬停 #404040），
	// 浅色返回白色 popover。不是设置页的内容底。
	const uint32_t panelBg = dark ? SettingTheme::canvas : SettingTheme::popover;
	const uint32_t borderColor = SettingTheme::sidebarBorder;
	const uint32_t cardBg = CardBgColor();
	const uint32_t fg = SettingTheme::foreground;
	const uint32_t muted = SettingTheme::mutedForeground;
	const uint32_t chipSel = ChipSelectedColor();
	const uint32_t chipHover = ChipHoverColor();
	const uint32_t tagBg = TagBgColor();
	const uint32_t danger = SettingTheme::destructive;
	const uint32_t scrollColor = dark ? SettingTheme::chart3 : SettingTheme::chart1;

	auto makeBrush = [&](uint32_t color)
	{
		ComPtr<ID2D1SolidColorBrush> brush;
		ctx->CreateSolidColorBrush(Ling::Color(color).getD2DColor(), brush.GetAddressOf());
		return brush;
	};
	auto panelBrush = makeBrush(panelBg);
	auto borderBrush = makeBrush(borderColor);
	auto cardBrush = makeBrush(cardBg);
	auto fgBrush = makeBrush(fg);
	auto mutedBrush = makeBrush(muted);
	auto chipSelBrush = makeBrush(chipSel);
	auto chipHoverBrush = makeBrush(chipHover);
	auto tagBgBrush = makeBrush(tagBg);
	auto dangerBrush = makeBrush(danger);
	auto scrollBrush = makeBrush(scrollColor);
	auto successBrush = makeBrush(SettingTheme::accentGreen);
	auto iconBgBrush = makeBrush(dark ? SettingTheme::sidebarBorder : SettingTheme::accent);
	auto iconHoverBrush = makeBrush(dark ? SettingTheme::chart4 : SettingTheme::contentBorderHover);

	const float s = dpi;
	const float W = w;
	const float H = h;

	// 面板底 + 描边
	const D2D1_ROUNDED_RECT panelRect = D2D1::RoundedRect(
		D2D1::RectF(0.5f, 0.5f, W - 0.5f, H - 0.5f), kPanelRadius * s, kPanelRadius * s);
	if (panelBrush) ctx->FillRoundedRectangle(panelRect, panelBrush.Get());
	if (borderBrush) ctx->DrawRoundedRectangle(panelRect, borderBrush.Get(), 1.f);

	// 命中区基准由 UpdateMetrics 按当前窗口尺寸算好（搜索框是绝对定位的 TextBox，
	// 位置跟 searchRect_ 一致）；宽屏时头部并成一行，这里只管画。

	// —— 标题栏：左「SnowAir 剪切板」，右「置顶 / 关闭」——
	{
		const float buttonTop = (kTitleH - kTitleButton) * 0.5f * s;
		closeButtonRect_ = D2D1::RectF(W - (kPad + kTitleButton) * s, buttonTop,
			W - kPad * s, buttonTop + kTitleButton * s);
		pinButtonRect_ = D2D1::RectF(
			closeButtonRect_.left - (kTitleButton + kTitleButtonGap) * s, buttonTop,
			closeButtonRect_.left - kTitleButtonGap * s, buttonTop + kTitleButton * s);

		const std::wstring title = L"SnowAir " + Lang::get(L"setting.historyTabClipboard");
		// 和设置窗口标题栏一致：Logo 16、标题 12（系统标题栏字号），不是品牌区的大 Logo
		auto logoBrush = makeBrush(0x34C759FFu);
		const float logoSize = 16.f * s;
		const D2D1_RECT_F logoRect = D2D1::RectF((kPad + 2.f) * s,
			(kTitleH * s - logoSize) * 0.5f, (kPad + 2.f) * s + logoSize,
			(kTitleH * s + logoSize) * 0.5f);
		DrawIconGlyph(ctx, Icon::Logo, logoRect, logoBrush.Get(), logoSize);
		DrawTextInRect(ctx, title, titleFormat_.Get(),
			D2D1::RectF(logoRect.right + 6.f * s, 0.f,
				pinButtonRect_.left - 8.f * s, kTitleH * s),
			fgBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
			DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);

		// 窗口固定：选中 = 绿色实心底 + 白色图标（不是图标变绿）
		if (pinned_)
		{
			if (successBrush)
				ctx->FillRoundedRectangle(
					D2D1::RoundedRect(pinButtonRect_, 7.f * s, 7.f * s), successBrush.Get());
			auto whitePin = makeBrush(0xFFFFFFFFu);
			DrawIconGlyph(ctx, Icon::Pin, pinButtonRect_,
				whitePin ? whitePin.Get() : fgBrush.Get(), 14.f * s);
		}
		else
		{
			if (hoverPin_ && iconHoverBrush)
				ctx->FillRoundedRectangle(
					D2D1::RoundedRect(pinButtonRect_, 7.f * s, 7.f * s), iconHoverBrush.Get());
			DrawIconGlyph(ctx, Icon::Pin, pinButtonRect_,
				hoverPin_ ? fgBrush.Get() : mutedBrush.Get(), 14.f * s);
		}

		if (hoverClose_)
		{
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(closeButtonRect_, 7.f * s, 7.f * s), iconHoverBrush.Get());
		}
		DrawIconGlyph(ctx, Icon::Cancel, closeButtonRect_,
			hoverClose_ ? fgBrush.Get() : mutedBrush.Get(), 14.f * s);

		// 标题栏与内容之间一条很淡的分隔线
		if (borderBrush)
		{
			ComPtr<ID2D1SolidColorBrush> separator;
			const uint32_t sepColor = (borderColor & 0xFFFFFF00u) | 0x66u;
			ctx->CreateSolidColorBrush(Ling::Color(sepColor).getD2DColor(),
				separator.GetAddressOf());
			if (separator)
				ctx->DrawLine(D2D1::Point2F(kPad * s, kTitleH * s),
					D2D1::Point2F(W - kPad * s, kTitleH * s), separator.Get(), 1.f);
		}
	}

	// —— 搜索框右侧两个按钮：漏斗（筛选自定义标签）+ 插件集成图标（分类设置）——
	{
		const bool hovered = hoverTagFilter_ || tagFilterOpen_;
		ID2D1Brush* fill = hovered ? iconHoverBrush.Get() : iconBgBrush.Get();
		if (fill)
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(filterButtonRect_, 8.f * s, 8.f * s), fill);
		DrawIconGlyph(ctx, Icon::Filter, filterButtonRect_,
			tagFilterOpen_ ? successBrush.Get() : (hovered ? fgBrush.Get() : mutedBrush.Get()),
			16.f * s);
	}
	{
		const bool active = settingsOpen_;
		const bool hovered = hoverFilterButton_ || active;
		ID2D1Brush* fill = hovered ? iconHoverBrush.Get() : iconBgBrush.Get();
		if (fill)
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(settingsButtonRect_, 8.f * s, 8.f * s), fill);
		DrawIconGlyph(ctx, Icon::Plugin, settingsButtonRect_,
			active ? successBrush.Get() : (hovered ? fgBrush.Get() : mutedBrush.Get()), 16.f * s);
	}


	// 分类设置 / 标签筛选时，搜索框收起，原位显示对应标题。
	if (settingsOpen_ || tagFilterOpen_)
	{
		const std::wstring header = settingsOpen_
			? Lang::get(L"clip.categorySettings") : Lang::get(L"clip.tagFilterTitle");
		DrawTextInRect(ctx, header, bodyFormat_.Get(),
			D2D1::RectF(searchRect_.left + 10.f * s, searchRect_.top,
				searchRect_.right - 10.f * s, searchRect_.bottom),
			fgBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
			DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, 0.f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
	}
	// 分类弹窗 / 标签编辑窗打开时 TextBox 会被隐藏，仍补一块搜索框底，避免露出空白。
	else if (modalKind_ != ModalKind::None || TagEditorOpen())
	{
		auto searchBgBrush = makeBrush(SearchBgColor());
		if (searchBgBrush)
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(searchRect_, 8.f * s, 8.f * s), searchBgBrush.Get());
		DrawTextInRect(ctx, Lang::get(L"clip.searchPlaceholder"), bodyFormat_.Get(),
			D2D1::RectF(searchRect_.left + 10.f * s, searchRect_.top,
				searchRect_.right - 10.f * s, searchRect_.bottom),
			mutedBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
			DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
	}

	chipRects_.clear();
	chipIndices_.clear();
	if (!settingsOpen_ && !tagFilterOpen_)
	{
		const float chipTop = chipsRowRect_.top;
		const float chipH = kChipH * s;
		const float rowLeft = chipsRowRect_.left;
		const float rowRight = chipsRowRect_.right;
		auto chipWidth = [&](const Category& category)
		{
			const float h = kChipH * s;
			const float textW = MeasureTextWidth(category.name, chipFormat_.Get());
			if (!category.icon.empty())
			{
				const bool iconUsable = EmojiGlyphAvailable(category.icon);
				// 图标在本机没有字形（配置从更高版本迁过来）：按「无图标」显示文字
				if (!iconUsable) return (std::max)(h, textW + 16.f * s);
				if (!category.showTitle) return h;
				return (std::max)(h, 15.f * s + textW + 18.f * s);
			}
			if (categorySingleGlyph(category.name)) return h;
			return (std::max)(h, textW + 16.f * s);
		};
		// 首个可见分类固定不滚；其余按 chipScroll_ 横向滚动
		float fixedW = 0.f;
		float scrollW = 0.f;
		bool firstSeen = false;
		for (int i = 0; i < static_cast<int>(categories_.size()); ++i)
		{
			const auto& category = categories_[static_cast<size_t>(i)];
			if (category.hidden) continue;
			const float w = chipWidth(category);
			if (!firstSeen) { fixedW = w; firstSeen = true; }
			else scrollW += w + kChipGap * s;
		}
		const float viewLeft = rowLeft + fixedW + kChipGap * s;
		chipsRowRect_ = D2D1::RectF(rowLeft, chipTop, rowRight, chipTop + chipH);
		chipScrollMax_ = (std::max)(0.f, scrollW - (rowRight - viewLeft));
		chipScroll_ = std::clamp(chipScroll_, 0.f, chipScrollMax_);

		auto drawChip = [&](int index, const D2D1_RECT_F& chip)
		{
			chipRects_.push_back(chip);
			chipIndices_.push_back(index);
			const bool selected = index == filter_;
			const bool hovered = index == hoverChip_;
			if (selected && chipSelBrush)
				ctx->FillRoundedRectangle(
					D2D1::RoundedRect(chip, 7.f * s, 7.f * s), chipSelBrush.Get());
			else if (hovered && chipHoverBrush)
				ctx->FillRoundedRectangle(
					D2D1::RoundedRect(chip, 7.f * s, 7.f * s), chipHoverBrush.Get());
			const auto& category = categories_[static_cast<size_t>(index)];
			ID2D1Brush* ink = selected ? fgBrush.Get() : mutedBrush.Get();
			if (!category.icon.empty())
			{
				const bool iconUsable = EmojiGlyphAvailable(category.icon);
				if (!iconUsable)
				{
					// 图标缺失：退回显示文字
					DrawTextInRect(ctx, category.name, chipFormat_.Get(), chip, ink,
						DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
				}
				else if (!category.showTitle)
				{
					// 导航行的纯图标胶囊 16px（分类设置页才是 18px）
					DrawEmojiGlyph(ctx, category.icon, chip, ink, 16.f * s, false);
				}
				else
				{
					const float iconW = 15.f * s;
					DrawEmojiGlyph(ctx, category.icon,
						D2D1::RectF(chip.left + 6.f * s, chip.top,
							chip.left + 6.f * s + iconW, chip.bottom), ink, 15.f * s, false);
					DrawTextInRect(ctx, category.name, chipFormat_.Get(),
						D2D1::RectF(chip.left + 6.f * s + iconW + 2.f * s, chip.top,
							chip.right - 5.f * s, chip.bottom),
						ink, DWRITE_TEXT_ALIGNMENT_LEADING,
						DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
				}
			}
			else
				DrawTextInRect(ctx, category.name, chipFormat_.Get(), chip, ink,
					DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
		};

		bool fixedDrawn = false;
		for (int i = 0; i < static_cast<int>(categories_.size()); ++i)
		{
			const auto& category = categories_[static_cast<size_t>(i)];
			if (category.hidden) continue;
			if (!fixedDrawn)
			{
				const float w = chipWidth(category);
				drawChip(i, D2D1::RectF(rowLeft, chipTop, rowLeft + w, chipTop + chipH));
				fixedDrawn = true;
				break;   // 首个可见分类先单独画，剩下的在裁剪区里滚
			}
		}
		ctx->PushAxisAlignedClip(D2D1::RectF(viewLeft, chipTop, rowRight, chipTop + chipH),
			D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
		float scrolled = 0.f;
		bool firstSkipped = false;
		for (int i = 0; i < static_cast<int>(categories_.size()); ++i)
		{
			const auto& category = categories_[static_cast<size_t>(i)];
			if (category.hidden) continue;
			const float w = chipWidth(category);
			if (!firstSkipped) { firstSkipped = true; continue; }
			const float left = viewLeft + scrolled - chipScroll_;
			drawChip(i, D2D1::RectF(left, chipTop, left + w, chipTop + chipH));
			scrolled += w + kChipGap * s;
		}
		ctx->PopAxisAlignedClip();
	}

	// 三个卡片（分类设置的上/下两张 + 筛选的一张）在这里用同一套几何算一次；
	// 绘制、命中都只读这些矩形。底边额外缩 4px，避开窗口 DWM 圆角的裁切弧。
	// 顶边固定在「搜索行下方」：宽屏头部并成一行时这里正好是列表顶，两行头部时
	// 正好占掉胶囊行 —— 两种头部的列表顶和卡片顶都差 0，不用分支。
	const float cardAreaTop = ChipTopLogical() * s;
	const float cardAreaBottom = H - kPad * s;
	{
		const float gap = 10.f * s;
		const float visibleH = (cardAreaBottom - cardAreaTop - gap) * 0.5f;
		visibleCardRect_ = D2D1::RectF(kPad * s, cardAreaTop, W - kPad * s, cardAreaTop + visibleH);
		hiddenCardRect_ = D2D1::RectF(kPad * s, cardAreaTop + visibleH + gap,
			W - kPad * s, cardAreaBottom);
		filterCardRect_ = D2D1::RectF(kPad * s, cardAreaTop, W - kPad * s, cardAreaBottom);
		tagFilterPanelRect_ = filterCardRect_;
	}
	// 卡片底：两种视图共用同一个画法（同一个刷子、同一个 8px 圆角）
	auto fillCard = [&](const D2D1_RECT_F& rect)
	{
		if (cardBrush)
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(rect, 8.f * s, 8.f * s), cardBrush.Get());
	};

	// —— 分类设置（插件集成图标打开，与信封气泡同款的两张分类卡）——
	if (settingsOpen_)
	{
		fillCard(visibleCardRect_);
		fillCard(hiddenCardRect_);

		managerChipRects_.clear();
		managerChipIndices_.clear();
		const float chipH = 38.f * s;
		const float chipGap = 5.f * s;
		const float pad = 8.f * s;
		// 默认分类右侧的分隔符：左 5 + 线 0.5 + 右 5
		const float defaultSepLeft = 5.f * s;
		const float defaultSepW = 0.5f * s;
		const float defaultSepRight = 5.f * s;
		// 极浅的描边色：60/255 透明度，隐约能看出分组即可
		auto defaultSepBrush = makeBrush((borderColor & 0xFFFFFF00u) | 0x3Cu);

		auto onDangerBrush = makeBrush(0xFFFFFFFFu);

		// —— 分类胶囊：两段式排版（先排全部算高度，再按滚动偏移画可见的）——
		struct MgrChip { int index; D2D1_RECT_F rect; bool isAdd; };
		auto layoutChips = [&](const D2D1_RECT_F& card, bool hiddenList, std::vector<MgrChip>& out, float& contentH)
		{
			float cx = card.left + pad;
			float cy = card.top + pad;
			for (int i = 0; i < static_cast<int>(categories_.size()); ++i)
			{
				if (categories_[static_cast<size_t>(i)].hidden != hiddenList) continue;
				const auto& category = categories_[static_cast<size_t>(i)];
				const float textW = MeasureTextWidth(category.name, chipFormat_.Get());
				float chipW = 0.f;
				if (!category.icon.empty())
				{
					const bool iconUsable = EmojiGlyphAvailable(category.icon);
					if (!iconUsable)
						chipW = (std::max)(chipH, textW + 24.f * s);
					else if (category.showTitle)
						chipW = (std::max)(chipH, 18.f * s + textW + 24.f * s);
					else
						chipW = chipH;
				}
				else if (categorySingleGlyph(category.name))
					chipW = chipH;
				else
					chipW = (std::max)(chipH, textW + 24.f * s);
				if (cx + chipW > card.right - pad)
				{
					cx = card.left + pad;
					cy += chipH + chipGap;
				}
				out.push_back({ i, D2D1::RectF(cx, cy, cx + chipW, cy + chipH), false });
				const bool isDefault = (!hiddenList && i == FirstVisibleCategory());
				cx += chipW + (isDefault
					? defaultSepLeft + defaultSepW + defaultSepRight : chipGap);
			}
			if (!hiddenList)
			{
				const float addW = chipH;   // 方形：宽=高
				if (cx + addW > card.right - pad)
				{
					cx = card.left + pad;
					cy += chipH + chipGap;
				}
				out.push_back({ -1, D2D1::RectF(cx, cy, cx + addW, cy + chipH), true });
			}
			contentH = (cy + chipH) - (card.top + pad);
		};

		// 上卡：显示中的分类 + 末尾「+」
		std::vector<MgrChip> topChips;
		layoutChips(visibleCardRect_, false, topChips, managerContentH_);
		{
			const float innerH = (visibleCardRect_.bottom - pad) - (visibleCardRect_.top + pad);
			managerScroll_ = std::clamp(managerScroll_, 0.f, (std::max)(0.f, managerContentH_ - innerH));
		}

		managerChipRects_.clear();
		managerChipIndices_.clear();
		addCategoryRect_ = D2D1_RECT_F{};

		auto drawChips = [&](const D2D1_RECT_F& card, const std::vector<MgrChip>& chips,
			float offset, bool showDefaultSeparator)
		{
			ctx->PushAxisAlignedClip(card, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
			for (const auto& c : chips)
			{
				const D2D1_RECT_F chip = D2D1::RectF(c.rect.left, c.rect.top - offset,
					c.rect.right, c.rect.bottom - offset);
				if (chip.bottom < card.top + 1.f * s || chip.top > card.bottom - 1.f * s) continue;
				if (c.isAdd)
				{
					addCategoryRect_ = chip;
					const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(chip, 8.f * s, 8.f * s);
					if (hoverAddCategory_ && chipHoverBrush) ctx->FillRoundedRectangle(rr, chipHoverBrush.Get());
					else if (tagBgBrush) ctx->FillRoundedRectangle(rr, tagBgBrush.Get());
					const float acx = (chip.left + chip.right) * 0.5f;
					const float acy = (chip.top + chip.bottom) * 0.5f;
					ID2D1Brush* ink = hoverAddCategory_ ? fgBrush.Get() : mutedBrush.Get();
					ctx->DrawLine(D2D1::Point2F(acx - 5.f * s, acy),
						D2D1::Point2F(acx + 5.f * s, acy), ink, 1.4f * s);
					ctx->DrawLine(D2D1::Point2F(acx, acy - 5.f * s),
						D2D1::Point2F(acx, acy + 5.f * s), ink, 1.4f * s);
					continue;
				}
				const int index = c.index;
				const auto& category = categories_[static_cast<size_t>(index)];
				const bool custom = category.builtin < 0;
				const bool hovered = hoverManagerChip_ == index;
				const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(chip, 8.f * s, 8.f * s);
				if (hovered && chipHoverBrush) ctx->FillRoundedRectangle(rr, chipHoverBrush.Get());
				else if (tagBgBrush) ctx->FillRoundedRectangle(rr, tagBgBrush.Get());
				if (!category.icon.empty())
				{
					const bool iconUsable = EmojiGlyphAvailable(category.icon);
					if (!iconUsable)
					{
						// 图标缺失：退回显示文字
						DrawTextInRect(ctx, category.name, chipFormat_.Get(), chip, fgBrush.Get(),
							DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
					}
					else if (!category.showTitle)
					{
						// 分类设置里的纯图标胶囊：18px
						DrawEmojiGlyph(ctx, category.icon, chip, fgBrush.Get(), 18.f * s, false);
					}
					else
					{
						const float iconW = 18.f * s;
						DrawEmojiGlyph(ctx, category.icon,
							D2D1::RectF(chip.left + 8.f * s, chip.top,
								chip.left + 8.f * s + iconW, chip.bottom), fgBrush.Get(), 18.f * s, false);
						DrawTextInRect(ctx, category.name, chipFormat_.Get(),
							D2D1::RectF(chip.left + 8.f * s + iconW + 3.f * s, chip.top,
								chip.right - 6.f * s, chip.bottom),
							fgBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
							DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
					}
				}
				else
					DrawTextInRect(ctx, category.name, chipFormat_.Get(), chip, fgBrush.Get(),
						DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
				if (custom && (hoverManagerChip_ == index || hoverManagerDelete_ == index))
				{
					// 角标：红色圆底 + 白叉，压在胶囊右上角（不占胶囊内部宽度）
					const float badgeR = 7.f * s;
					const float bcx = chip.right - 5.f * s;
					const float bcy = chip.top + 5.f * s;
					if (dangerBrush)
						ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bcx, bcy), badgeR, badgeR),
							dangerBrush.Get());
					if (onDangerBrush)
					{
						ctx->DrawLine(D2D1::Point2F(bcx - 2.4f * s, bcy - 2.4f * s),
							D2D1::Point2F(bcx + 2.4f * s, bcy + 2.4f * s),
							onDangerBrush.Get(), 1.4f * s);
						ctx->DrawLine(D2D1::Point2F(bcx - 2.4f * s, bcy + 2.4f * s),
							D2D1::Point2F(bcx + 2.4f * s, bcy - 2.4f * s),
							onDangerBrush.Get(), 1.4f * s);
					}
				}
				managerChipRects_.push_back(chip);
				managerChipIndices_.push_back(index);
				// 分类设置里第一个（默认/固定）分类右侧：左 5 + 线 0.5 + 右 5。
				if (showDefaultSeparator && index == FirstVisibleCategory() && defaultSepBrush)
				{
					const float sepX = chip.right + defaultSepLeft;
					ctx->DrawLine(D2D1::Point2F(sepX, chip.top + 5.f * s),
						D2D1::Point2F(sepX, chip.bottom - 5.f * s),
						defaultSepBrush.Get(), defaultSepW);
				}
			}
			ctx->PopAxisAlignedClip();
		};

		drawChips(visibleCardRect_, topChips, managerScroll_, true);

		// 下卡：隐藏的分类（同样两段式，独立滚动）
		std::vector<MgrChip> hiddenChips;
		layoutChips(hiddenCardRect_, true, hiddenChips, managerContentHHidden_);
		{
			const float innerH = (hiddenCardRect_.bottom - pad) - (hiddenCardRect_.top + pad);
			managerScrollHidden_ = std::clamp(managerScrollHidden_, 0.f,
				(std::max)(0.f, managerContentHHidden_ - innerH));
		}
		if (!hiddenChips.empty())
			drawChips(hiddenCardRect_, hiddenChips, managerScrollHidden_, false);
		// 提示文案：胶囊还没盖到它时一直显示（含滚动位置），快盖住才收起
		{
			const float contentBottom = hiddenCardRect_.top + pad
				+ (managerContentHHidden_ - managerScrollHidden_);
			const float hintTop = (hiddenCardRect_.top + hiddenCardRect_.bottom) * 0.5f - 10.f * s;
			if (hiddenChips.empty() || contentBottom < hintTop)
			{
				DrawTextInRect(ctx, Lang::get(L"clip.hiddenHint"), chipFormat_.Get(),
					D2D1::RectF(hiddenCardRect_.left + 12.f * s, hiddenCardRect_.top,
						hiddenCardRect_.right - 12.f * s, hiddenCardRect_.bottom),
					mutedBrush.Get(), DWRITE_TEXT_ALIGNMENT_CENTER,
					DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
			}
		}

		// 拖拽中的插入线（ghost 由独立 Ling 节点绘制，避免整张 Canvas 重绘）
		if (managerDragging_ && managerDrag_ >= 0
			&& managerDrag_ < static_cast<int>(categories_.size()) && successBrush)
		{
			D2D1_RECT_F bar{};
			if (managerDrop_ >= 0)
			{
				for (size_t k = 0; k < managerChipIndices_.size() && k < managerChipRects_.size(); ++k)
				{
					if (managerChipIndices_[k] != managerDrop_) continue;
					const auto& r = managerChipRects_[k];
					const float barX = managerDropAfter_ ? r.right + 1.f * s : r.left - 3.f * s;
					bar = D2D1::RectF(barX, r.top + 3.f * s, barX + 2.f * s, r.bottom - 3.f * s);
					break;
				}
			}
			if (bar.right <= bar.left)
			{
				const auto& card = managerDropHidden_ ? hiddenCardRect_ : visibleCardRect_;
				bar = D2D1::RectF(card.left + 8.f * s, card.top + 8.f * s,
					card.left + 10.f * s, card.top + 8.f * s + chipH);
			}
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(bar, 1.f * s, 1.f * s), successBrush.Get());
		}
	}
	else
	{
		managerChipRects_.clear();
		managerChipIndices_.clear();
		visibleCardRect_ = D2D1_RECT_F{};
		hiddenCardRect_ = D2D1_RECT_F{};
		addCategoryRect_ = D2D1_RECT_F{};
	}

	// —— 卡片列表 ——
	if (!settingsOpen_ && !tagFilterOpen_)
	{
	rowRects_.clear();
	rowRectIndex_.clear();
	rowPlusRects_.clear();
	rowPinRects_.clear();
	rowTagRects_.clear();
	rowPartRects_.clear();
	rowPartOwners_.clear();
	rowPartIndices_.clear();
	rowFileItemRects_.clear();
	rowFileItemOwners_.clear();
	rowFileItemIndices_.clear();
	colorLineRects_.clear();
	colorLineTexts_.clear();
	colorLineOwners_.clear();
	rowTagOwners_.clear();
	actionRects_[0] = D2D1_RECT_F{};
	actionRects_[1] = D2D1_RECT_F{};
	actionRects_[2] = D2D1_RECT_F{};
	actionRects_[3] = D2D1_RECT_F{};
	scrollTrackRect_ = D2D1_RECT_F{};
	scrollThumbRect_ = D2D1_RECT_F{};

	ctx->PushAxisAlignedClip(listRect_, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
	for (size_t k = 0; k < shown_.size(); ++k)
	{
		float itemTop = listRect_.top + rowTops_[k] * s - scrollY_;
		float itemH = rowHeights_[k] * s;
		if (itemTop + itemH < listRect_.top - 1.f) continue;
		// 多栏时后面的卡可能回到上面（另一列），不能 break，只能跳过这一张。
		if (itemTop > listRect_.bottom + 1.f) continue;

		const int shownIndex = static_cast<int>(k);
		// 进入可见区的文本卡才做真正的折行测量（每帧最多几行），
		// 打开面板时不需要为几万条记录逐条建 layout。
		if (items_[static_cast<size_t>(shown_[k])].kind == L"text")
		{
			MeasureVisibleRow(shownIndex);
			itemTop = listRect_.top + rowTops_[k] * s - scrollY_;
			itemH = rowHeights_[k] * s;
		}
		const auto& item = items_[static_cast<size_t>(shown_[k])];
		// 瀑布流（行优先）：第 k 张进第 k%栏数 栏（见 RelayoutRows），第一行从左到右
		// 就是第 1、2、3 张；列宽固定，卡片在各自列里贴左。
		const int col = cardCols_ > 0 ? static_cast<int>(k) % cardCols_ : 0;
		const float cardLeft = (kPad + col * (cardColW_ + kCardGap)) * s;
		const D2D1_RECT_F card = D2D1::RectF(cardLeft, itemTop,
			cardLeft + cardColW_ * s, itemTop + itemH);
		rowRects_.push_back(card);
		rowRectIndex_.push_back(shownIndex);
		++paintedCards;

		const bool hovered = (hover_ == shownIndex);
		// 悬停不换底色、不描边：只显示右上角操作与标签行右侧的「+」。
		ctx->FillRoundedRectangle(D2D1::RoundedRect(card, kCardRadius * s, kCardRadius * s),
			cardBrush.Get());
		// 刚复制过的那条：绿描边，透明度按 50ms 缓入 / 100ms 缓出逐帧算（总 300ms）
		const float flashA = (copiedShown_ == shownIndex) ? FlashAlpha() : 0.f;
		if (flashA > 0.01f && copiedItem_ < 0)
		{
			// 矩形先吸附到整像素、内收 1px、线宽 2px：直边正好盖满像素列，不会忽明忽暗
			const float inset = 1.f * s;
			const D2D1_RECT_F br = D2D1::RectF(
				std::round(card.left) + inset, std::round(card.top) + inset,
				std::round(card.right) - inset, std::round(card.bottom) - inset);
			const float brRadius = (std::max)(1.f, kCardRadius * s - inset);
			const uint32_t rgba = (SettingTheme::accentGreen & 0xFFFFFF00u)
				| static_cast<uint32_t>(std::lround(flashA * 255.f));
			auto flashBrush = makeBrush(rgba);
			if (flashBrush && br.right > br.left && br.bottom > br.top)
				ctx->DrawRoundedRectangle(
					D2D1::RoundedRect(br, brRadius, brRadius), flashBrush.Get(), 2.f * s);
		}

		// 置顶卡片：一圈半透明绿边。照截图工具栏：线宽内缩半个像素、圆角同步减小，描边整条落在卡片内；
		// 绿色先用卡片底色混成不透明色再画，避免圆角处半透明描边 alpha 叠加而显得格外亮。
		if (item.pinned)
		{
			const uint32_t ringBase = cardBg;   // 卡片真实底色（不是 SettingTheme::card）
			// 主题色是 RRGGBBAA（低字节是 alpha），混合时按 24/16/8 取 R/G/B，结果保持不透明
			auto mix = [](uint32_t fg, uint32_t bg, float a) {
				auto ch = [&](int shift) {
					return (int)std::lround(((fg >> shift) & 0xFF) * a
						+ ((bg >> shift) & 0xFF) * (1.f - a));
				};
				return (static_cast<uint32_t>(ch(24)) << 24)
					| (static_cast<uint32_t>(ch(16)) << 16)
					| (static_cast<uint32_t>(ch(8)) << 8) | 0xFFu;
			};
			if (auto pinnedRing = makeBrush(mix(SettingTheme::accentGreen, ringBase, 0.30f)))
			{
				const float bw = 1.f * s;
				const float hw = bw * 0.5f;
				const D2D1_RECT_F ringRect{ card.left + hw, card.top + hw,
					card.right - hw, card.bottom - hw };
				const float ringRadius = (std::max)(0.f, kCardRadius * s - hw);
				ctx->DrawRoundedRectangle(
					D2D1::RoundedRect(ringRect, ringRadius, ringRadius), pinnedRing.Get(), bw);
			}
		}

		// 方向键选中的卡片：整张卡片一圈 1px 实心绿边（与置顶环同一套内缩口径，
		// 整条描边都落在卡片内侧，不被圆角裁掉）。超时或鼠标接管后由定时器清掉。
		if (keyboardSelActive_ && sel_ == shownIndex && selItem_ < 0)
		{
			const uint32_t selectedRgba = (SettingTheme::accentGreen & 0xFFFFFF00u) | 0xFFu;
			if (auto selectedRing = makeBrush(selectedRgba))
			{
				const float bw = 1.f * s;
				const float hw = bw * 0.5f;
				const D2D1_RECT_F ringRect{ card.left + hw, card.top + hw,
					card.right - hw, card.bottom - hw };
				const float ringRadius = (std::max)(0.f, kCardRadius * s - hw);
				ctx->DrawRoundedRectangle(
					D2D1::RoundedRect(ringRect, ringRadius, ringRadius), selectedRing.Get(), bw);
			}
		}

		// 顶部：日期 + 截图元信息（尺寸在同一行、日期后面）+ 右上角悬停操作
		const float headerTop = itemTop + kCardHeaderTop * s;
		const std::wstring timeText = FormatWhen(item.item.createdAt);
		D2D1_RECT_F timeRect = D2D1::RectF(card.left + kCardPadX * s, headerTop - 2.f * s,
			card.right - kCardPadX * s - 110.f * s, headerTop + 16.f * s);
		// 剪贴板条目：时间左边显示来源应用图标（真实 exe 图标；没有来源就不画、不留空位）
		if (item.clipboard)
		{
			ID2D1Bitmap* appIcon = item.clip ? SourceIconFor(ctx, item.clip->sourceApp) : nullptr;
			if (appIcon)
			{
				const float iconSize = 14.f * s;
				const float iconTop = (timeRect.top + timeRect.bottom - iconSize) * 0.5f;
				const D2D1_RECT_F iconRect{ card.left + kCardPadX * s, iconTop,
					card.left + kCardPadX * s + iconSize, iconTop + iconSize };
				ctx->DrawBitmap(appIcon, iconRect, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
				timeRect.left += iconSize + 5.f * s;
			}
		}
		DrawTextInRect(ctx, timeText, metaFormat_.Get(), timeRect,
			mutedBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR, false);

		std::wstring info = item.meta;
		if (info.empty() && item.kind == L"text")
		{
			// 剪贴板条目用轻量分页时 SQL 已给出全文的 UTF-8 字节数（不用每帧再扫一遍正文）；
			// 加密回退等拿不到时才按当前正文现算。
			if (item.clip && item.clip->textBytes > 0)
				info = FormatByteSize(item.clip->textBytes);
			else
				info = FormatTextByteSize(item.body());
		}
		if (info.empty() && (item.kind == L"files" || item.kind == L"image")
			&& item.item.files.size() > 1)
		{
			// 多文件/多图卡：时间后面显示这次复制了多少项；每行第二个数字仍是文件夹内部数量。
			info = FmtOne(L"clip.itemCount", std::to_wstring(item.item.files.size()));
		}
		else if (info.empty() && (item.kind == L"screenshot" || item.kind == L"image")
			&& item.item.files.size() <= 1
			&& item.item.width > 0 && item.item.height > 0)
			info = std::to_wstring(item.item.width) + L"×" + std::to_wstring(item.item.height);
		if (!info.empty())
		{
			const float dateW = MeasureTextWidth(timeText, metaFormat_.Get());
			DrawTextInRect(ctx, info, metaFormat_.Get(),
				D2D1::RectF(timeRect.left + dateW + 8.f * s, timeRect.top,
					timeRect.right, timeRect.bottom),
				mutedBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
				DWRITE_PARAGRAPH_ALIGNMENT_NEAR, false);
		}

		if (hovered)
		{
			const float right = card.right - kCardPadX * s;
			const float top = headerTop + (kCardHeaderH - kActionSize) * 0.5f * s;
			const float size = kActionSize * s;
			const float groupW = 4.f * size + 3.f * kActionGap * s;
			const float start = right - groupW;
			const bool favorite = Setting::get()->isFavoriteItem(item.item);
			ComPtr<ID2D1SolidColorBrush> favoriteBrush;
			if (favorite) favoriteBrush = makeBrush(0xF5A623FFu);
			for (int i = 0; i < 4; ++i)
			{
				const float left = start + i * (size + kActionGap * s);
				actionRects_[i] = D2D1::RectF(left, top, left + size, top + size);
				const bool activeAction = (hoverAction_ == i + 1);
				if (activeAction && chipHoverBrush)
					ctx->FillRoundedRectangle(
						D2D1::RoundedRect(actionRects_[i], 6.f * s, 6.f * s), chipHoverBrush.Get());
				else if (tagBgBrush)
					ctx->FillRoundedRectangle(
						D2D1::RoundedRect(actionRects_[i], 6.f * s, 6.f * s), tagBgBrush.Get());
				// 顺序：复制 / 收藏 / 置顶 / 删除
				const wchar_t* glyph = i == 0 ? Icon::Copy
					: (i == 1 ? Icon::Favorite : (i == 2 ? Icon::Pin : Icon::Remove));
				// 已收藏的星标悬停时保持实心金色，不要被 active 态换成前景色。
				ID2D1Brush* ink = (i == 1 && favoriteBrush)
					? favoriteBrush.Get()
					: (activeAction
						? (i == 3 ? dangerBrush.Get() : fgBrush.Get())
						: mutedBrush.Get());
				DrawIconGlyph(ctx, glyph, actionRects_[i], ink, 12.f * s);
			}
		}

		// 内容
		const float contentTop = itemTop
			+ (kCardHeaderTop + kCardHeaderH + kCardHeaderGap) * s;
		const float contentLeft = card.left + kCardPadX * s;
		const float contentWidth = card.right - card.left - 2.f * kCardPadX * s;
		if ((item.kind == L"files" || item.kind == L"image") && item.item.files.size() > 1)
		{
			// 一次复制多项：逐行画小缩略图（非图片用系统图标）+ 文件名。
			// 不再把整组折叠成“第一项 + N 项”，文件夹和图片都按实际内容逐行展示。
			// 缩略图与详情卡共用同一份 WIC 缓存；超过上限的尾部只显示剩余数量。
			const size_t total = item.item.files.size();
			const size_t visible = (std::min)(total, kMultiFileLimit);
			const float rowH = kMultiFileRowH * s;
			const float rowGap = kMultiFileRowGap * s;
			auto* d2d = Ling::D2D::get();
			float rowTop = contentTop;
			for (size_t i = 0; i < visible; ++i)
			{
				const std::wstring& path = item.item.files[i];
				const D2D1_RECT_F slot = D2D1::RectF(contentLeft, rowTop,
					contentLeft + rowH, rowTop + rowH);
				// .lnk 按解析后的目标判断图标/缩略图；文件名仍取快捷方式自身的名字。
				const std::wstring target = ResolvedFileTarget(path);
				std::error_code ec;
				const bool isDir = std::filesystem::is_directory(target, ec);
				const bool isImage = LooksLikeImage(target);
				int iw = 0, ih = 0;
				ID2D1Bitmap* thumb = isImage ? ThumbnailFor(ctx, target, iw, ih) : nullptr;
				if (!thumb)
				{
					const std::wstring iconPng = Util::typeIconPng(target, isDir);
					if (!iconPng.empty()) thumb = ThumbnailFor(ctx, iconPng, iw, ih);
				}
				if (thumb && iw > 0 && ih > 0)
				{
					// 保持宽高比放在 44px 槽内；小图不放大，避免糊成一团。
					const float fit = (std::min)({ 1.f, rowH / static_cast<float>(iw),
						rowH / static_cast<float>(ih) });
					const float dw = static_cast<float>(iw) * fit;
					const float dh = static_cast<float>(ih) * fit;
					const D2D1_RECT_F dest = D2D1::RectF(
						slot.left + (rowH - dw) * 0.5f,
						slot.top + (rowH - dh) * 0.5f,
						slot.left + (rowH + dw) * 0.5f,
						slot.top + (rowH + dh) * 0.5f);
					Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> geo;
					Microsoft::WRL::ComPtr<ID2D1Layer> layer;
					const bool masked = d2d && d2d->d2dFactory
						&& SUCCEEDED(d2d->d2dFactory->CreateRoundedRectangleGeometry(
							D2D1::RoundedRect(dest, kThumbRadius * s, kThumbRadius * s),
							geo.GetAddressOf()))
						&& geo && SUCCEEDED(ctx->CreateLayer(nullptr, layer.GetAddressOf())) && layer;
					if (masked)
					{
						const D2D1_LAYER_PARAMETERS params = D2D1::LayerParameters(
							D2D1::InfiniteRect(), geo.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
						ctx->PushLayer(params, layer.Get());
						ctx->DrawBitmap(thumb, dest, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
						ctx->PopLayer();
					}
					else
					{
						ctx->DrawBitmap(thumb, dest, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
					}
				}
				else
				{
					DrawIconGlyph(ctx, isImage ? Icon::ImageBackground
						: (isDir ? Icon::Folder : Icon::Plugin),
						slot, mutedBrush.Get(), 20.f * s);
				}
				const std::wstring name = FileNameOf(path.c_str());
				const std::wstring display = name.empty() ? path : name;
				const float nameLeft = slot.right + kMultiFileTextGap * s;
				const float nameAvail = (std::max)(0.f, contentLeft + contentWidth - nameLeft);
				const std::wstring folderPath = isDir ? target : std::wstring{};
				const float titleW = (std::min)(nameAvail, MeasureTextWidth(display, bodyFormat_.Get()));
				const float metaW = folderPath.empty() ? 0.f
					: (std::min)(nameAvail, MeasureTextWidth(folderPath, metaFormat_.Get()));
				const D2D1_RECT_F nameRect = D2D1::RectF(
					nameLeft, rowTop, nameLeft + (std::max)(titleW, metaW), rowTop + rowH);
				// 只把缩略图和实际文字宽度作为单项命中区；行尾留白仍属于整卡。
				rowFileItemRects_.push_back(slot);
				rowFileItemOwners_.push_back(shownIndex);
				rowFileItemIndices_.push_back(static_cast<int>(i));
				if (nameRect.right > nameRect.left)
				{
					rowFileItemRects_.push_back(nameRect);
					rowFileItemOwners_.push_back(shownIndex);
					rowFileItemIndices_.push_back(static_cast<int>(i));
				}
				if (isDir)
				{
					// 文件夹两行：名称 + 路径。只展示路径，不遍历目录统计内部数量。
					const float line1H = 18.f * s;
					const float line2H = 15.f * s;
					const float textTop = rowTop + (rowH - (line1H + line2H)) * 0.5f;
					DrawTextInRect(ctx, display, bodyFormat_.Get(),
						D2D1::RectF(nameLeft, textTop, contentLeft + contentWidth, textTop + line1H),
						fgBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
						DWRITE_PARAGRAPH_ALIGNMENT_NEAR, false);
					DrawTextInRect(ctx, folderPath, metaFormat_.Get(),
						D2D1::RectF(nameLeft, textTop + line1H, contentLeft + contentWidth,
							textTop + line1H + line2H),
						mutedBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
						DWRITE_PARAGRAPH_ALIGNMENT_NEAR, false);
				}
				else
				{
					DrawTextInRect(ctx, display, bodyFormat_.Get(),
						D2D1::RectF(nameLeft, rowTop, contentLeft + contentWidth, rowTop + rowH),
						fgBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
						DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
				}
				// 卡内单项的选中框/复制闪烁都只框当前缩略图和文件名，不闪整张卡。
				const D2D1_RECT_F focus = D2D1::RectF(
					slot.left - 2.f * s, rowTop - 1.f * s,
					(std::max)(slot.right, nameRect.right) + 2.f * s, rowTop + rowH + 1.f * s);
				if (keyboardSelActive_ && sel_ == shownIndex && selItem_ == static_cast<int>(i))
				{
					if (auto itemRing = makeBrush((SettingTheme::accentGreen & 0xFFFFFF00u) | 0xFFu))
						ctx->DrawRoundedRectangle(
							D2D1::RoundedRect(focus, 6.f * s, 6.f * s), itemRing.Get(), 1.5f * s);
				}
				if (flashA > 0.01f && copiedItem_ == static_cast<int>(i))
				{
					const uint32_t rgba = (SettingTheme::accentGreen & 0xFFFFFF00u)
						| static_cast<uint32_t>(std::lround(flashA * 255.f));
					if (auto itemFlash = makeBrush(rgba))
						ctx->DrawRoundedRectangle(
							D2D1::RoundedRect(focus, 6.f * s, 6.f * s), itemFlash.Get(), 2.f * s);
				}
				rowTop += rowH + rowGap;
			}
			if (total > visible)
			{
				DrawTextInRect(ctx, L"+ " + FmtOne(L"clip.itemCount", std::to_wstring(total - visible)),
					metaFormat_.Get(),
					D2D1::RectF(contentLeft, rowTop, contentLeft + contentWidth,
						rowTop + kMultiFileMoreH * s),
					mutedBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
					DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
			}
		}
		else if (item.kind == L"image" || item.kind == L"screenshot" || item.kind == L"record")
		{
			const float contentH = (std::max)(24.f * s, itemH - kCardBaseH * s);
			int iw = 0, ih = 0;
			ID2D1Bitmap* bitmap = item.thumbPath.empty()
				? nullptr : ThumbnailFor(ctx, item.thumbPath, iw, ih);
			if (!bitmap)
				bitmap = ThumbnailFor(ctx, item.imagePath, iw, ih);
			if (bitmap && iw > 0 && ih > 0)
			{
				// 缩略图已按 220×200 缩过一次；这里再按卡片内容区夹一次，
				// 防止宽高未知 / 旧数据（内容区只有兜底高度）时图片画到卡片外面。
				const float maxW = (std::min)(contentWidth, kThumbW * s);
				const float maxH = (std::max)(24.f * s, (std::min)(contentH, kThumbH * s));
				const float scale = (std::min)({ 1.f,
					maxW / static_cast<float>(iw), maxH / static_cast<float>(ih) });
				const float dw = static_cast<float>(iw) * scale;
				const float dh = static_cast<float>(ih) * scale;
				const float x = contentLeft;
				const float y = contentTop;
				const D2D1_RECT_F dest = D2D1::RectF(x, y, x + dw, y + dh);
				// 预览图小圆角（kThumbRadius）：用圆角几何做图层蒙版裁掉四个直角（DrawBitmap 本身不支持圆角裁切）
				auto* d2d = Ling::D2D::get();
				Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> roundGeo;
				Microsoft::WRL::ComPtr<ID2D1Layer> roundLayer;
				const bool masked = d2d && d2d->d2dFactory
					&& SUCCEEDED(d2d->d2dFactory->CreateRoundedRectangleGeometry(
						D2D1::RoundedRect(dest, kThumbRadius * s, kThumbRadius * s), roundGeo.GetAddressOf()))
					&& roundGeo
					&& SUCCEEDED(ctx->CreateLayer(nullptr, roundLayer.GetAddressOf())) && roundLayer;
				// 不在缩略图后面额外铺底色：透明 PNG / 圆角截图的透明区应直接透出卡片底色，
				// 否则会被误看成给图片加了一块背景。图片本身不透明时自然覆盖卡片底色。
				if (masked)
				{
					const D2D1_LAYER_PARAMETERS params = D2D1::LayerParameters(
						D2D1::InfiniteRect(), roundGeo.Get(),
						D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
					ctx->PushLayer(params, roundLayer.Get());
					ctx->DrawBitmap(bitmap, dest, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
					ctx->PopLayer();
				}
				else
				{
					ctx->DrawBitmap(bitmap, dest, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
				}
			}
			else
			{
				DrawIconGlyph(ctx, Icon::ImageBackground,
					D2D1::RectF(contentLeft, contentTop, contentLeft + contentWidth,
						contentTop + contentH),
					mutedBrush.Get(), 20.f * s);
			}
			// 截图/图片只显示这一张图，不再画文件名（尺寸已经在日期后面）
		}
		else if (item.kind == L"files")
		{
			const std::wstring first = item.item.files.empty() ? std::wstring{} : item.item.files.front();
			const std::wstring name = FileNameOf(first.c_str());
			// 与贴屏的文件行同款：左边系统图标（36 槽 / 34 图标），右边文件名 + 目录
			const float slot = 36.f * s;
			const float iconSize = 34.f * s;
			const float slotTop = contentTop + (kFilesContentH * s - slot) * 0.5f;
			const std::wstring target = first.empty() ? first : ResolvedFileTarget(first);
			bool isDir = false;
			if (!target.empty())
			{
				std::error_code ec;
				isDir = std::filesystem::is_directory(target, ec);
			}
			// 文件夹第二行显示目标路径，不遍历目录；普通文件仍显示所在目录名。
			const std::wstring sub = isDir ? target : ParentNameOf(first.c_str());
			const std::wstring iconPng = target.empty() ? std::wstring{} : Util::typeIconPng(target, isDir);
			int iw = 0, ih = 0;
			ID2D1Bitmap* icon = iconPng.empty() ? nullptr : ThumbnailFor(ctx, iconPng, iw, ih);
			if (icon && iw > 0 && ih > 0)
			{
				const float inset = (slot - iconSize) * 0.5f;
				const D2D1_RECT_F iconRect = D2D1::RectF(contentLeft + inset, slotTop + inset,
					contentLeft + inset + iconSize, slotTop + inset + iconSize);
				ctx->DrawBitmap(icon, iconRect, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
			}
			else
			{
				DrawIconGlyph(ctx, isDir ? Icon::Folder : Icon::Plugin,
					D2D1::RectF(contentLeft, slotTop, contentLeft + slot, slotTop + slot),
					mutedBrush.Get(), 20.f * s);
			}
			const float textLeft = contentLeft + slot + 10.f * s;
			const float line1H = 18.f * s;
			const float line2H = 15.f * s;
			const float textTop = slotTop + (slot - (line1H + line2H)) * 0.5f;
			DrawTextInRect(ctx, name.empty() ? first : name, bodyFormat_.Get(),
				D2D1::RectF(textLeft, textTop, contentLeft + contentWidth, textTop + line1H),
				fgBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR, false);
			DrawTextInRect(ctx, sub, metaFormat_.Get(),
				D2D1::RectF(textLeft, textTop + line1H, contentLeft + contentWidth,
					textTop + line1H + line2H),
				mutedBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR, false);
		}
		else if (item.isColor)
		{
			// 与贴屏的色值卡同款：左侧 36 圆角色块。只有色块和卡片底对比度不足
			// （对比度 3:1，比如浅色主题下的白色 / 浅色）时才描边；足够时就不画边。
			// 右侧两行 —— 上面是复制进来时的格式，下面是另一种格式（HEX ↔ RGB）
			const float slot = 36.f * s;
			const float slotTop = contentTop + (kColorContentH * s - slot) * 0.5f;
			const D2D1_RECT_F swatch = D2D1::RectF(contentLeft, slotTop,
				contentLeft + slot, slotTop + slot);
			if (auto swatchBrush = makeBrush((item.colorRgb << 8) | 0xFFu))
				ctx->FillRoundedRectangle(
					D2D1::RoundedRect(swatch, 6.f * s, 6.f * s), swatchBrush.Get());
			if (ColorText::SwatchNeedsBorder(item.colorRgb, cardBg))
				if (auto edgeBrush = makeBrush(SettingTheme::ring))
					ctx->DrawRoundedRectangle(
						D2D1::RoundedRect(swatch, 6.f * s, 6.f * s), edgeBrush.Get(), 1.f);

			const std::wstring hex = ColorText::FormatHex(item.colorRgb);
			const std::wstring rgb = ColorText::FormatRgb(item.colorRgb);
			const std::wstring& topText = item.colorRgbFirst ? rgb : hex;
			const std::wstring& bottomText = item.colorRgbFirst ? hex : rgb;
			const float textLeft = contentLeft + slot + 8.f * s;
			const float line1H = 18.f * s;
			const float line2H = 15.f * s;
			const float textTop = slotTop + (slot - (line1H + line2H)) * 0.5f;
			// 命中 / 悬停只认文字本身：矩形按文字实测宽度收紧，右边空白不再触发
			const int topIndex = static_cast<int>(colorLineRects_.size());
			const int bottomIndex = topIndex + 1;
			// 宽度按文字实测值 +8px 余量：加粗后字宽会略涨，余量不够会被省略号裁掉
			const float topW = MeasureTextWidth(topText, bodyFormat_.Get()) + 8.f * s;
			const float bottomW = MeasureTextWidth(bottomText, metaFormat_.Get()) + 8.f * s;
			const D2D1_RECT_F topRect = D2D1::RectF(textLeft, textTop,
				textLeft + topW, textTop + line1H);
			const D2D1_RECT_F bottomRect = D2D1::RectF(textLeft, textTop + line1H,
				textLeft + bottomW, textTop + line1H + line2H);
			// 悬停在那行文字上：只把那行加粗；点过之后：那行文字平滑染绿再淡回原色
			const bool topBold = (hoverColorLine_ == topIndex);
			const bool bottomBold = (hoverColorLine_ == bottomIndex);
			const float lineFlash = (colorFlashLine_ == topIndex || colorFlashLine_ == bottomIndex)
				? ColorLineFlashFactor() : 0.f;
			ID2D1Brush* topInk = fgBrush.Get();
			ID2D1Brush* bottomInk = mutedBrush.Get();
			ComPtr<ID2D1SolidColorBrush> topFlashBrush, bottomFlashBrush;
			if (lineFlash > 0.01f)
			{
				// 通道必须用有符号整数算：uint32_t 相减会回绕，插值结果会变成黑 / 粉这类鬼颜色
				auto blendToGreen = [&](uint32_t base) -> uint32_t
				{
					const uint32_t to = SettingTheme::accentGreen;
					auto ch = [&](int shift) -> uint32_t
					{
						const int a = static_cast<int>((base >> shift) & 0xFFu);
						const int b = static_cast<int>((to >> shift) & 0xFFu);
						const int v = static_cast<int>(std::lround(static_cast<double>(a) + (b - a) * lineFlash));
						return static_cast<uint32_t>(std::clamp(v, 0, 255));
					};
					return (ch(24) << 24) | (ch(16) << 16) | (ch(8) << 8) | ch(0);
				};
				if (colorFlashLine_ == topIndex)
				{
					topFlashBrush = makeBrush(blendToGreen(fg));
					if (topFlashBrush) topInk = topFlashBrush.Get();
				}
				if (colorFlashLine_ == bottomIndex)
				{
					bottomFlashBrush = makeBrush(blendToGreen(muted));
					if (bottomFlashBrush) bottomInk = bottomFlashBrush.Get();
				}
			}
			DrawTextInRect(ctx, topText, bodyFormat_.Get(), topRect,
				topInk, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
				false, 0.f, topBold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL);
			DrawTextInRect(ctx, bottomText, metaFormat_.Get(), bottomRect,
				bottomInk, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
				false, 0.f, bottomBold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL);
			colorLineRects_.push_back(topRect);
			colorLineTexts_.push_back(topText);
			colorLineOwners_.push_back(shownIndex);
			colorLineRects_.push_back(bottomRect);
			colorLineTexts_.push_back(bottomText);
			colorLineOwners_.push_back(shownIndex);
		}
		else
		{
			if (!item.parts.empty())
			{
				// 图文卡仍是「左图右文」：左侧按原顺序竖排所有图片缩略图，
				// 右侧按原顺序竖排各段文字。每块各自记命中区，悬停 / 点击只针对这一块，
				// 卡片其余位置按整卡处理。
				auto* d2d = Ling::D2D::get();
				const float leftW = PartsImageColumnWidth(item);
				const float textLeft = contentLeft + (leftW > 0.f ? (leftW + kPartGap) * s : 0.f);
				const float textRight = contentLeft + contentWidth;

				// 左侧：缩略图列
				float imageY = contentTop;
				int imageNodes = 0;
				for (size_t i = 0; i < item.parts.size(); ++i)
				{
					const auto& part = item.parts[i];
					if (!part.image) continue;
					if (imageNodes++ > 0) imageY += kPartGap * s;
					const auto thumbSize = AttachedThumbSize(part.imageW, part.imageH);
					const float chipW = thumbSize.width * s;
					const float chipH = thumbSize.height * s;
					const D2D1_RECT_F chip = D2D1::RectF(contentLeft, imageY,
						contentLeft + chipW, imageY + chipH);
					int iw = 0, ih = 0;
					const bool firstImage = (part.imagePath == item.attachedImage);
					ID2D1Bitmap* thumb = (firstImage && !item.thumbPath.empty())
						? ThumbnailFor(ctx, item.thumbPath, iw, ih) : nullptr;
					if (!thumb) thumb = ThumbnailFor(ctx, part.imagePath, iw, ih);
					if (thumb)
					{
						Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> geo;
						Microsoft::WRL::ComPtr<ID2D1Layer> layer;
						const bool masked = d2d && d2d->d2dFactory
							&& SUCCEEDED(d2d->d2dFactory->CreateRoundedRectangleGeometry(
								D2D1::RoundedRect(chip, kThumbRadius * s, kThumbRadius * s),
								geo.GetAddressOf()))
							&& geo && SUCCEEDED(ctx->CreateLayer(nullptr, layer.GetAddressOf()))
							&& layer;
						if (masked)
						{
							const D2D1_LAYER_PARAMETERS params = D2D1::LayerParameters(
								D2D1::InfiniteRect(), geo.Get(),
								D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
							ctx->PushLayer(params, layer.Get());
							ctx->DrawBitmap(thumb, chip, 1.f,
								D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
							ctx->PopLayer();
						}
						else
						{
							ctx->DrawBitmap(thumb, chip, 1.f,
								D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
						}
					}
					else
					{
						DrawIconGlyph(ctx, Icon::ImageBackground, chip,
							mutedBrush.Get(), 18.f * s);
					}
					rowPartRects_.push_back(chip);
					rowPartOwners_.push_back(shownIndex);
					rowPartIndices_.push_back(static_cast<int>(i));
					imageY += chipH;
				}

				// 右侧：文字列（各段按原始顺序从上到下）
				float textY = contentTop;
				int textNodes = 0;
				for (size_t i = 0; i < item.parts.size(); ++i)
				{
					if (item.parts[i].image) continue;
					if (textNodes++ > 0) textY += kPartTextGap * s;
					const std::wstring preview = PreviewText(PartText(item, i));
					float partH = 0.f;
					if (item.measuredW == cardContentW_ && i < item.partH.size())
						partH = item.partH[i];
					else
					{
						float measuredPx = 0.f;
						MeasurePreviewLines(preview, &measuredPx, (textRight - textLeft) / s);
						partH = measuredPx / s;
					}
					if (partH <= 0.f) continue;
					const D2D1_RECT_F bodyRect = D2D1::RectF(textLeft, textY,
						textRight, textY + partH * s);
					DrawTextInRect(ctx, preview, bodyFormat_.Get(), bodyRect,
						fgBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
						DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true, kCardLineSpacing * s);
					rowPartRects_.push_back(bodyRect);
					rowPartOwners_.push_back(shownIndex);
					rowPartIndices_.push_back(static_cast<int>(i));
					textY += partH * s;
				}
			}
			else
			{
				// 纯文字卡：正文区按实测行高定高（不是 18×行数），上下留白才是同一个值
				const float textH = (k < rowTextH_.size() && rowTextH_[k] > 0.f)
					? rowTextH_[k] : 18.f;
				const std::wstring preview = PreviewText(item.body());
				const D2D1_RECT_F bodyRect = D2D1::RectF(contentLeft, contentTop,
					contentLeft + contentWidth, contentTop + textH * s);
				DrawTextInRect(ctx, preview, bodyFormat_.Get(), bodyRect,
					fgBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
					DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true, kCardLineSpacing * s);
			}
		}

		// 底部：类型标签 + 自定义标签（内容下面，与信封气泡一致）
		const float tagTop = itemTop + itemH - (kCardBottomPad + kCardTagH) * s;
		const float tagRight = card.right - kCardPadX * s;
		const float tagH = kCardTagH * s;
		// 最右边是「置顶」按钮（顶部图标），「+」在它左边；标签止于两者之前
		const float pinW = kCardTagH * s;
		const D2D1_RECT_F pinRect{ tagRight - pinW, tagTop, tagRight, tagTop + tagH };
		const float tagLimit = tagRight - (2.f * kCardTagH + 10.f) * s;
		float tagX = card.left + kCardPadX * s;
		auto drawTagChip = [&](const std::wstring& text)
		{
			if (text.empty()) return;
			const float chipW = MeasureTextWidth(text, tagFormat_.Get()) + 10.f * s;
			if (tagX + chipW > tagLimit) return;
			const D2D1_RECT_F chip = D2D1::RectF(tagX, tagTop, tagX + chipW, tagTop + tagH);
			const bool chipHovered = (hoverTagChip_ == static_cast<int>(rowTagRects_.size()));
			rowTagRects_.push_back(chip);
			rowTagOwners_.push_back(shownIndex);
			ID2D1Brush* chipBg = chipHovered ? chipHoverBrush.Get() : tagBgBrush.Get();
			if (chipBg)
				ctx->FillRoundedRectangle(
					D2D1::RoundedRect(chip, 4.f * s, 4.f * s), chipBg);
			DrawTextInRect(ctx, text, tagFormat_.Get(),
				D2D1::RectF(chip.left + 5.f * s, chip.top, chip.right - 4.f * s, chip.bottom),
				chipHovered ? fgBrush.Get() : mutedBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
				DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
			tagX += chipW + 5.f * s;
		};
		drawTagChip(item.typeTag);
		drawTagChip(item.typeTag2);
		for (const auto& tag : item.tags) drawTagChip(tag);

		// 标签右侧的「+」：常驻显示，点开标签编辑窗；再往右是最右边的「置顶」按钮
		const float plusX = (std::min)(tagX, pinRect.left - 5.f * s - kCardTagH * s);
		const D2D1_RECT_F plus = D2D1::RectF(plusX, tagTop, plusX + kCardTagH * s, tagTop + tagH);
		rowPlusRects_.push_back(plus);
		if (tagBgBrush)
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(plus, 4.f * s, 4.f * s),
				hoverTagPlus_ == shownIndex ? chipHoverBrush.Get() : tagBgBrush.Get());
		const float plusCx = (plus.left + plus.right) * 0.5f;
		const float plusCy = (plus.top + plus.bottom) * 0.5f;
		ID2D1Brush* plusInk = hoverTagPlus_ == shownIndex ? fgBrush.Get() : mutedBrush.Get();
		ctx->DrawLine(D2D1::Point2F(plusCx - 4.f * s, plusCy),
			D2D1::Point2F(plusCx + 4.f * s, plusCy), plusInk, 1.3f * s);
		ctx->DrawLine(D2D1::Point2F(plusCx, plusCy - 4.f * s),
			D2D1::Point2F(plusCx, plusCy + 4.f * s), plusInk, 1.3f * s);

		// 标签行最右边：置顶按钮。光标进入这张卡底部标签栏（或正好压在按钮上）才露出来，
		// 置顶之后也不常驻 —— 是否置顶看卡片外圈那圈绿边，图钉只在悬停时出现。
		rowPinRects_.push_back(pinRect);
		{
			const bool pinned = item.pinned;
			const bool pinHovered = hoverTagPin_ == shownIndex;
			const bool revealed = pinHovered || (hover_ == shownIndex && hoverTagBar_);
			// 悬停才显示（置顶后也不常驻，只靠卡片绿边表示状态）
			if (revealed)
			{
				ID2D1Brush* pinBg = nullptr;
				ComPtr<ID2D1SolidColorBrush> greenBg;
				if (pinned)
				{
					greenBg = makeBrush(SettingTheme::accentGreen);
					pinBg = greenBg.Get();
				}
				else
				{
					pinBg = pinHovered ? chipHoverBrush.Get() : tagBgBrush.Get();
				}
				if (pinBg)
					ctx->FillRoundedRectangle(
						D2D1::RoundedRect(pinRect, 4.f * s, 4.f * s), pinBg);
				if (pinned)
				{
					auto whiteInk = makeBrush(0xFFFFFFFFu);
					DrawIconGlyph(ctx, Icon::PinTop, pinRect,
						whiteInk ? whiteInk.Get() : fgBrush.Get(), 12.f * s);
				}
				else
				{
					DrawIconGlyph(ctx, Icon::PinTop, pinRect,
						pinHovered ? fgBrush.Get() : mutedBrush.Get(), 12.f * s);
				}
			}
		}
	}
		// 右下角：当前筛选/搜索下「共 N 条」——小胶囊压在列表上，滚动时也一直可见
		{
			// 有选中：共 XX / X 条；没选中：共 XX 条
			const std::wstring total = sel_ >= 0
				? FmtTwo(L"clip.currentCount", std::to_wstring(totalShown_),
					std::to_wstring(sel_ + 1))
				: FmtOne(L"clip.totalCount", std::to_wstring(totalShown_));
			if (!total.empty() && tagFormat_)
			{
				const float textW = MeasureTextWidth(total, tagFormat_.Get());
				const float pillH = 18.f * s;
				const float pillW = textW + 14.f * s;
				const D2D1_RECT_F pill = D2D1::RectF(
					listRect_.right - pillW - 4.f * s, listRect_.bottom - pillH - 4.f * s,
					listRect_.right - 4.f * s, listRect_.bottom - 4.f * s);
				if (tagBgBrush)
					ctx->FillRoundedRectangle(
						D2D1::RoundedRect(pill, 9.f * s, 9.f * s), tagBgBrush.Get());
				DrawTextInRect(ctx, total, tagFormat_.Get(), pill, mutedBrush.Get(),
					DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
			}
		}
	ctx->PopAxisAlignedClip();

	// 细滚动条
	const float viewport = listRect_.bottom - listRect_.top;
	const float totalH = ContentHeightLogical() * s;
	if (totalH > viewport + 1.f && viewport > 10.f && scrollBrush)
	{
		const float trackTop = listRect_.top;
		const float thumbH = (std::max)(24.f * s, viewport * viewport / totalH);
		const float maxScroll = totalH - viewport;
		const float t = maxScroll > 0.f ? std::clamp(scrollY_ / maxScroll, 0.f, 1.f) : 0.f;
		const float thumbTop = trackTop + t * (viewport - thumbH);
		scrollThumbRect_ = D2D1::RectF(W - 7.f * s, thumbTop, W - 3.f * s, thumbTop + thumbH);
		scrollTrackRect_ = D2D1::RectF(W - 10.f * s, trackTop, W - 2.f * s, listRect_.bottom);
		if (tagFilterOpen_)
		{
			// 筛选卡片开着时整块内容区被卡片盖住：滚动条不画、也不可拖
			scrollTrackRect_ = D2D1_RECT_F{};
			scrollThumbRect_ = D2D1_RECT_F{};
		}
		else
		{
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(scrollThumbRect_, 2.f * s, 2.f * s), scrollBrush.Get());
		}
	}

	// 空态 / 读不出来
	if (shown_.empty())
	{
		std::wstring message;
		auto* setting = Setting::get();
		const bool favoriteFilter = filter_ >= 0 && filter_ < static_cast<int>(categories_.size())
			&& categories_[static_cast<size_t>(filter_)].builtin == 8;
		if (items_.empty() && setting && setting->clipboardStoreUnreadable())
			message = Lang::get(L"setting.clipboardEncryptUnreadable");
		else if (favoriteFilter)
			message = Lang::get(L"clip.noFavorite");
		else if (items_.empty())
			message = Lang::get(L"setting.noClipboardHistory");
		else
			message = Lang::get(L"clip.noMatch");
		// 空态提示放在内容区 40% 高度处，水平居中。
		const float listH = listRect_.bottom - listRect_.top;
		const float centerY = listRect_.top + listH * 40.f / 100.f;
		const D2D1_RECT_F textRect = D2D1::RectF(
			listRect_.left + 20.f * s, centerY - 50.f * s,
			listRect_.right - 20.f * s, centerY + 50.f * s);
		DrawTextInRect(ctx, message, bodyFormat_.Get(), textRect, mutedBrush.Get(),
			DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
	}

	} // !settingsOpen_

	// —— 筛选：和分类设置页同一块区域、同一个 cardBrush、同一个 8px 圆角 ——
	if (tagFilterOpen_ && !settingsOpen_)
	{
		const D2D1_RECT_F card = filterCardRect_;
		if (cardBrush)
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(card, 8.f * s, 8.f * s), cardBrush.Get());
			// 没有任何自定义标签：卡片里给一句空态提示，别只留一块空卡
			if (tagFilterNames_.empty())
			{
				const float emptyPad = 12.f * s;
				DrawTextInRect(ctx, Lang::get(L"clip.noCustomTags"), chipFormat_.Get(),
					D2D1::RectF(card.left + emptyPad, card.top + emptyPad,
						card.right - emptyPad, card.bottom - emptyPad),
					mutedBrush.Get(), DWRITE_TEXT_ALIGNMENT_CENTER,
					DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
			}
			// 胶囊尺寸对齐「分类与标签」弹窗里的标签胶囊：高 20、左右 +12
			const float pad = 12.f * s;
			const float chipH = 20.f * s;
			const float gapX = 6.f * s;
			const float gapY = 6.f * s;
			tagFilterRects_.clear();
			tagFilterIndices_.clear();
			// 先排版全部标签（不裁剪）算出内容高，再按滚动偏移画可见的
			struct FilterChip { size_t index; D2D1_RECT_F rect; };
			std::vector<FilterChip> chips;
			{
				float x = card.left + pad;
				float rowTop = card.top + pad;
				for (size_t i = 0; i < tagFilterNames_.size(); ++i)
				{
					const std::wstring label = tagFilterNames_[i] + L"  "
						+ std::to_wstring(i < tagFilterCounts_.size() ? tagFilterCounts_[i] : 0);
					const float wChip = MeasureTextWidth(label, chipFormat_.Get()) + 12.f * s;
					if (x + wChip > card.right - pad && x > card.left + pad)
					{
						x = card.left + pad;
						rowTop += chipH + gapY;
					}
					chips.push_back({ i, D2D1::RectF(x, rowTop, x + wChip, rowTop + chipH) });
					x += wChip + gapX;
				}
				tagFilterContentH_ = chips.empty() ? 0.f
					: (chips.back().rect.bottom - (card.top + pad));
				const float innerH = (card.bottom - pad) - (card.top + pad);
				tagFilterScrollV_ = std::clamp(tagFilterScrollV_, 0.f,
					(std::max)(0.f, tagFilterContentH_ - innerH));
			}
			ctx->PushAxisAlignedClip(card, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
			for (const auto& fc : chips)
			{
				const D2D1_RECT_F chip = D2D1::RectF(fc.rect.left, fc.rect.top - tagFilterScrollV_,
					fc.rect.right, fc.rect.bottom - tagFilterScrollV_);
				if (chip.bottom < card.top + 1.f * s || chip.top > card.bottom - 1.f * s) continue;
				const size_t i = fc.index;
				const std::wstring label = tagFilterNames_[i] + L"  "
					+ std::to_wstring(i < tagFilterCounts_.size() ? tagFilterCounts_[i] : 0);
				// 样式/圆角与「分类与标签」弹窗里的标签胶囊一致；悬停用历史页标签色
				const bool hovered = static_cast<int>(tagFilterRects_.size()) == hoverTagFilterRow_;
				const bool active = (tagFilterTag_ == tagFilterNames_[i]);
				const D2D1_ROUNDED_RECT rounded = D2D1::RoundedRect(chip, 4.f * s, 4.f * s);
				auto hoverFill = makeBrush(dark ? SettingTheme::chart4 : SettingTheme::contentBorderHover);
				if (active && successBrush) ctx->FillRoundedRectangle(rounded, successBrush.Get());
				else if (hovered && hoverFill) ctx->FillRoundedRectangle(rounded, hoverFill.Get());
				else if (tagBgBrush) ctx->FillRoundedRectangle(rounded, tagBgBrush.Get());
				DrawTextInRect(ctx, label, chipFormat_.Get(), chip,
					(active || hovered) ? fgBrush.Get() : mutedBrush.Get(),
					DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
				tagFilterRects_.push_back(chip);
				tagFilterIndices_.push_back(static_cast<int>(i));
			}
			// 悬停的胶囊右上角浮一个红色小 ×：点它就是删标签（先弹确认）。
			// 样式与「分类设置」里自定义分类的删除角标一致：红圆底 + 白叉，压在右上角上。
			if (tagDeleteName_.empty() && hoverTagFilterRow_ >= 0
				&& hoverTagFilterRow_ < static_cast<int>(tagFilterRects_.size()))
			{
				const D2D1_RECT_F chip = tagFilterRects_[static_cast<size_t>(hoverTagFilterRow_)];
				const float badgeR = 7.f * s;
				const float bcx = chip.right - 5.f * s;
				const float bcy = chip.top + 5.f * s;
				if (dangerBrush)
					ctx->FillEllipse(
						D2D1::Ellipse(D2D1::Point2F(bcx, bcy), badgeR, badgeR),
						dangerBrush.Get());
				auto badgeInk = makeBrush(0xFFFFFFFFu);
				if (badgeInk)
				{
					ctx->DrawLine(D2D1::Point2F(bcx - 2.4f * s, bcy - 2.4f * s),
						D2D1::Point2F(bcx + 2.4f * s, bcy + 2.4f * s), badgeInk.Get(), 1.4f * s);
					ctx->DrawLine(D2D1::Point2F(bcx - 2.4f * s, bcy + 2.4f * s),
						D2D1::Point2F(bcx + 2.4f * s, bcy - 2.4f * s), badgeInk.Get(), 1.4f * s);
				}
			}
			ctx->PopAxisAlignedClip();

			// —— 删除确认：压在筛选卡中间，取消 / 删除两个按钮 ——
			if (!tagDeleteName_.empty())
			{
				auto dim = makeBrush(dark ? 0x00000066u : 0x00000026u);
				if (dim)
					ctx->FillRoundedRectangle(
						D2D1::RoundedRect(card, 8.f * s, 8.f * s), dim.Get());

				const float cw = (std::min)(286.f * s, (card.right - card.left) - 32.f * s);
				const float ch = 128.f * s;
				const float cx = (card.left + card.right) * 0.5f - cw * 0.5f;
				const float cy = (card.top + card.bottom) * 0.5f - ch * 0.5f;
				tagDeleteCardRect_ = D2D1::RectF(cx, cy, cx + cw, cy + ch);

				auto popBg = makeBrush(dark ? SettingTheme::canvas : SettingTheme::popover);
				if (popBg)
					ctx->FillRoundedRectangle(
						D2D1::RoundedRect(tagDeleteCardRect_, 10.f * s, 10.f * s), popBg.Get());
				if (borderBrush)
					ctx->DrawRoundedRectangle(
						D2D1::RoundedRect(tagDeleteCardRect_, 10.f * s, 10.f * s),
						borderBrush.Get(), 1.f);

				const float textPad = 16.f * s;
				DrawTextInRect(ctx, Lang::get(L"clip.tagDeleteTitle"), bodyFormat_.Get(),
					D2D1::RectF(cx + textPad, cy + 12.f * s, cx + cw - textPad, cy + 32.f * s),
					fgBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
					DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
				DrawTextInRect(ctx, FmtOne(L"clip.tagDeleteConfirm", tagDeleteName_),
					metaFormat_.Get(),
					D2D1::RectF(cx + textPad, cy + 36.f * s, cx + cw - textPad, cy + 82.f * s),
					mutedBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
					DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true);

				const float bw = 68.f * s;
				const float bh = 26.f * s;
				const float gap = 8.f * s;
				const float by = cy + ch - 12.f * s - bh;
				tagDeleteOkRect_ = D2D1::RectF(cx + cw - textPad - bw, by,
					cx + cw - textPad, by + bh);
				tagDeleteCancelRect_ = D2D1::RectF(tagDeleteOkRect_.left - gap - bw, by,
					tagDeleteOkRect_.left - gap, by + bh);
				if (tagBgBrush)
					ctx->FillRoundedRectangle(
						D2D1::RoundedRect(tagDeleteCancelRect_, 8.f * s, 8.f * s),
						hoverTagDeleteButton_ == 1 && chipHoverBrush
							? chipHoverBrush.Get() : tagBgBrush.Get());
				DrawTextInRect(ctx, Lang::get(L"clip.cancel"), chipFormat_.Get(),
					tagDeleteCancelRect_, fgBrush.Get(),
					DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
				auto dangerHover = makeBrush(0xDC2626FFu);
				if (dangerBrush)
					ctx->FillRoundedRectangle(
						D2D1::RoundedRect(tagDeleteOkRect_, 8.f * s, 8.f * s),
						hoverTagDeleteButton_ == 2 && dangerHover
							? dangerHover.Get() : dangerBrush.Get());
				auto whiteBadge = makeBrush(0xFFFFFFFFu);
				DrawTextInRect(ctx, Lang::get(L"setting.delete"), chipFormat_.Get(),
					tagDeleteOkRect_, whiteBadge ? whiteBadge.Get() : fgBrush.Get(),
					DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
			}
			else
			{
				tagDeleteCardRect_ = D2D1_RECT_F{};
				tagDeleteCancelRect_ = D2D1_RECT_F{};
				tagDeleteOkRect_ = D2D1_RECT_F{};
			}
	}
	// —— 压暗层：面板内的分类小弹窗 / 面板外的标签编辑窗开着时，面板整体退到背景 ——
	const bool popupOpen = modalKind_ != ModalKind::None
		&& modalCardRect_.right > modalCardRect_.left;
	if (popupOpen || TagEditorOpen())
	{
		auto dim = makeBrush(dark ? 0x00000073u : 0x00000033u);
		if (dim) // 压暗层跟着面板圆角走，不要画出面板外（不然四角会露直角）
			ctx->FillRoundedRectangle(D2D1::RoundedRect(
				D2D1::RectF(0.f, 0.f, W, H), kPanelRadius * s, kPanelRadius * s), dim.Get());
	}
	// —— 「新建分类 / 重命名」小弹窗（样式与晾衣架信封一致）——
	// 「分类与标签」已经搬到面板外的独立窗（ClipTagWindow），这里只画小号输入弹窗。
	if (popupOpen)
	{
		auto modalBg = makeBrush(dark ? SettingTheme::canvas : SettingTheme::popover);
		if (modalBg)
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(modalCardRect_, 10.f * s, 10.f * s), modalBg.Get());
		if (borderBrush)
			ctx->DrawRoundedRectangle(
				D2D1::RoundedRect(modalCardRect_, 10.f * s, 10.f * s), borderBrush.Get(), 1.f);

		// 重命名统一标题「修改分类」；新建时是「新建分类」
		const std::wstring modalTitle = (renameCategory_ >= 0
			&& renameCategory_ < static_cast<int>(categories_.size()))
			? Lang::get(L"clip.categoryEditTitle")
			: Lang::get(L"clip.categoryTitle");
		DrawTextInRect(ctx, modalTitle,
			bodyFormat_.Get(), modalTitleRect_, fgBrush.Get(),
			DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR, false);

		// 标题右侧的「显示标题」胶囊开关是真正的 Button（modalSwitchBtn_），这里只画标题。

		auto fieldBg = makeBrush(SearchBgColor());
		if (fieldBg)
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(modalFieldRect_, 8.f * s, 8.f * s), fieldBg.Get());

		// 输入框左侧的图标按钮：没选图标时显示禁止图标；不描边，悬停和「取消」按钮同一套颜色
		if (modalIconRect_.right > modalIconRect_.left)
		{
			auto iconBtnBg = makeBrush(SettingTheme::card);
			auto iconBtnHover = makeBrush(SettingTheme::dialogCancelHoverColor());
			const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(modalIconRect_, 8.f * s, 8.f * s);
			if (hoverModalIcon_ && iconBtnHover) ctx->FillRoundedRectangle(rr, iconBtnHover.Get());
			else if (iconBtnBg) ctx->FillRoundedRectangle(rr, iconBtnBg.Get());
			if (!modalIcon_.empty() && EmojiGlyphAvailable(modalIcon_))
				DrawEmojiGlyph(ctx, modalIcon_, modalIconRect_, fgBrush.Get(), 20.f * s, false);
			else
				DrawIconGlyph(ctx, Icon::Forbid, modalIconRect_, mutedBrush.Get(), 18.f * s);
		}

		// 图标选择层：禁止/无图标排第一个，后面按组列常用 emoji（滚轮滚动）
		if (modalEmojiOpen_ && modalEmojiPanelRect_.right > modalEmojiPanelRect_.left)
		{
			auto pickerBg = makeBrush(dark ? SettingTheme::border : SettingTheme::secondary);
			if (pickerBg)
				ctx->FillRoundedRectangle(
					D2D1::RoundedRect(modalEmojiPanelRect_, 8.f * s, 8.f * s), pickerBg.Get());
			ctx->PushAxisAlignedClip(modalEmojiPanelRect_, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
			for (const auto& header : modalEmojiHeaders_)
			{
				DrawTextInRect(ctx, header.second, metaFormat_.Get(),
					D2D1::RectF(header.first.left + 2.f * s, header.first.top,
						header.first.right, header.first.bottom),
					mutedBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
					DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
			}
			for (size_t i = 0; i < modalEmojiRects_.size(); ++i)
			{
				const auto& r = modalEmojiRects_[i];
				const std::wstring& emoji = modalEmojiTexts_[i];
				// 只画悬停背景：选中的图标不需要常驻底色（图标按钮里已经看得到当前选择）
				if (static_cast<int>(i) == hoverModalEmoji_ && chipHoverBrush)
					ctx->FillRoundedRectangle(
						D2D1::RoundedRect(r, 6.f * s, 6.f * s), chipHoverBrush.Get());
				if (emoji.empty())
					DrawIconGlyph(ctx, Icon::Forbid, r, mutedBrush.Get(), 22.f * s);
				else
					DrawEmojiGlyph(ctx, emoji, r, fgBrush.Get(), 22.f * s, false);
			}
			// 滚动条：内容超出可视区时画一条细滑块
			const float viewH = modalEmojiViewH_;
			if (modalEmojiContentH_ > viewH && scrollBrush)
			{
				const float maxScroll = modalEmojiContentH_ - viewH;
				const float thumbH = (std::max)(24.f * s,
					viewH * viewH / (modalEmojiContentH_ + 1.f));
				const float t = maxScroll > 0.f
					? std::clamp(modalEmojiScroll_ / maxScroll, 0.f, 1.f) : 0.f;
				const float thumbTop = modalEmojiPanelRect_.top + 4.f * s + t * (viewH - thumbH);
				const D2D1_RECT_F thumb(modalEmojiPanelRect_.right - 5.f * s, thumbTop,
					modalEmojiPanelRect_.right - 2.f * s, thumbTop + thumbH);
				ctx->FillRoundedRectangle(
					D2D1::RoundedRect(thumb, 1.5f * s, 1.5f * s), scrollBrush.Get());
			}
			ctx->PopAxisAlignedClip();
		}

		// 弹窗按钮与标签编辑窗 / 晾衣架插件同一套：取消 = 卡片底色，确定 = 主题主色，6px 圆角
		auto cancelBgBrush = makeBrush(SettingTheme::card);
		auto cancelHoverBrush = makeBrush(SettingTheme::dialogCancelHoverColor());
		auto primaryBrush = makeBrush(SettingTheme::primary);
		auto primaryHoverBrush = makeBrush(SettingTheme::lightenColor(SettingTheme::primary, 0.09f));
		auto primaryFgBrush = makeBrush(SettingTheme::primaryForeground);
		if (modalCancelRect_.right > modalCancelRect_.left)
		{
			if (cancelBgBrush)
				ctx->FillRoundedRectangle(
					D2D1::RoundedRect(modalCancelRect_, 6.f * s, 6.f * s),
					hoverModalButton_ == 1 && cancelHoverBrush
						? cancelHoverBrush.Get() : cancelBgBrush.Get());
			DrawTextInRect(ctx, Lang::get(L"clip.cancel"), chipFormat_.Get(), modalCancelRect_,
				fgBrush.Get(), DWRITE_TEXT_ALIGNMENT_CENTER,
				DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
		}
		if (modalSaveRect_.right > modalSaveRect_.left)
		{
			if (primaryBrush)
				ctx->FillRoundedRectangle(
					D2D1::RoundedRect(modalSaveRect_, 6.f * s, 6.f * s),
					hoverModalButton_ == 2 && primaryHoverBrush
						? primaryHoverBrush.Get() : primaryBrush.Get());
			DrawTextInRect(ctx, Lang::get(L"clip.create"),
				chipFormat_.Get(), modalSaveRect_,
				primaryFgBrush ? primaryFgBrush.Get() : fgBrush.Get(),
				DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
		}
	}
	// —— 删除分类确认：分类下还有条目时才出现（空分类直接删）——
	if (categoryDeleteIndex_ >= 0
		&& categoryDeleteIndex_ < static_cast<int>(categories_.size()))
	{
		auto dim = makeBrush(dark ? 0x00000073u : 0x00000033u);
		if (dim)
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(D2D1::RectF(0.f, 0.f, W, H), kPanelRadius * s,
					kPanelRadius * s), dim.Get());

		const float cardW = 300.f * s;
		const float cardH = 150.f * s;
		const float left = (W - cardW) * 0.5f;
		const float top = (H - cardH) * 0.5f;
		categoryDeleteCardRect_ = D2D1::RectF(left, top, left + cardW, top + cardH);

		auto cardBg = makeBrush(dark ? SettingTheme::canvas : SettingTheme::popover);
		if (cardBg)
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(categoryDeleteCardRect_, 10.f * s, 10.f * s), cardBg.Get());
		if (borderBrush)
			ctx->DrawRoundedRectangle(
				D2D1::RoundedRect(categoryDeleteCardRect_, 10.f * s, 10.f * s),
				borderBrush.Get(), 1.f);

		DrawTextInRect(ctx, Lang::get(L"clip.categoryDeleteTitle"), bodyFormat_.Get(),
			D2D1::RectF(left + 16.f * s, top + 14.f * s,
				left + cardW - 16.f * s, top + 36.f * s),
			fgBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
			DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
		DrawTextInRect(ctx, Lang::get(L"clip.categoryDeleteConfirm"), metaFormat_.Get(),
			D2D1::RectF(left + 16.f * s, top + 44.f * s,
				left + cardW - 16.f * s, top + 86.f * s),
			mutedBrush.Get(), DWRITE_TEXT_ALIGNMENT_LEADING,
			DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true);

		const float btnY = top + cardH - 44.f * s;
		categoryDeleteCancelRect_ = D2D1::RectF(left + cardW - 148.f * s, btnY,
			left + cardW - 84.f * s, btnY + 28.f * s);
		categoryDeleteOkRect_ = D2D1::RectF(left + cardW - 76.f * s, btnY,
			left + cardW - 16.f * s, btnY + 28.f * s);

		// 取消：卡片底 + 描边（悬停 dialogCancelHover）；删除：danger（悬停提亮）
		auto cancelHover = makeBrush(SettingTheme::dialogCancelHoverColor());
		if (cardBg)
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(categoryDeleteCancelRect_, 8.f * s, 8.f * s),
				hoverCategoryDeleteButton_ == 1 && cancelHover
					? cancelHover.Get() : cardBg.Get());
		if (borderBrush)
			ctx->DrawRoundedRectangle(
				D2D1::RoundedRect(categoryDeleteCancelRect_, 8.f * s, 8.f * s),
				borderBrush.Get(), 1.f);
		DrawTextInRect(ctx, Lang::get(L"clip.cancel"), chipFormat_.Get(),
			categoryDeleteCancelRect_, fgBrush.Get(),
			DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);

		auto dangerHover = makeBrush(SettingTheme::lightenColor(SettingTheme::destructive, 0.09f));
		if (dangerBrush)
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(categoryDeleteOkRect_, 8.f * s, 8.f * s),
				hoverCategoryDeleteButton_ == 2 && dangerHover
					? dangerHover.Get() : dangerBrush.Get());
		auto whiteDelete = makeBrush(0xFFFFFFFFu);
		DrawTextInRect(ctx, Lang::get(L"setting.delete"), chipFormat_.Get(),
			categoryDeleteOkRect_, whiteDelete ? whiteDelete.Get() : fgBrush.Get(),
			DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
	}
	if (paintStart) ClipPerf(L"paint.done cards=%d us=%lldus", paintedCards, ClipPerfNowUs() - paintStart);
	canvas_->finishPaint();
}
