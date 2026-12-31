#include "pch.h"
#include <include/Ling.h>
#include <wincodec.h>
#include <ole2.h>
#include <chrono>
#include <fstream>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <thread>
#include <unordered_set>
// 快速贴屏要读「资源管理器当前选中项」（Shell COM）与「前台窗口里拖选的文字」（UIA）
#include <servprov.h>
#include <shlguid.h>
#include <exdisp.h>
// 顺序有讲究：oleacc.h 必须在 UIAutomation*.h 之前，否则 ITextProvider 会重复定义
#include <oleacc.h>
#include <UIAutomationClient.h>
#include "Setting.h"
#include "ClipboardPaging.h"
#include "RunLog.h"
#include "Security/FowStore.h"
#include "Ocr/PluginPaths.h"
#include "Ocr/ClipboardOcr.h"
#include "BlacklistMatch.h"
#include "ConfigMerge.h"
#include "ClipboardCategory.h"
#include "TextInitials.h"
#include "Plugin/PluginHost.h"
#include "Util.h"
#include "Lang.h"
#include "Win/WinCap.h"
#include "Win/KeySimManager.h"
#include "Win/WinPin.h"
#include "Win/ClipPin.h"
#include "Win/WinClipboard.h"
#include "Win/WinQuickTranslate.h"
#include "Win/HotkeyHook.h"
#include "Win/HotkeyToast.h"
#include "Win/WinSetting.h"
#include "Win/WinImageEdit.h"
#include "App.h"
#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <cwctype>
#include <sddl.h>   // ConvertSidToStringSidW
// 剪贴板改用 SQLite 存储：用系统自带的 winsqlite3.dll（Win10 1709+ 随机提供），
// 不额外带 DLL，exe 仍是单文件。库文件 clipboard.db 与 local.json 同目录。
#include <winsqlite/winsqlite3.h>
#pragma comment(lib, "winsqlite3.lib")

namespace {
    std::unique_ptr<Setting> setting;
    // 全局热键表：id（配置键 = 设置页那一行）→ msgId（RegisterHotKey 的 id，也是 onHotKey 收到的值）。
    // 只有**真正绑定了动作**的行才在此处。
    struct HotkeyEntry { const wchar_t* id; UINT msgId; };
    const HotkeyEntry kHotkeys[] = {
        { L"capture",                100 },
        { L"capture_fullscreen",     101 },
        { L"capture_focused_window", 102 },
        { L"fullscreen_canvas",      103 },
        { L"record",                 104 },
        { L"toggle_pins",            105 },
        { L"restore_pin",            114 },
        { L"show_main",              106 },
        { L"open_screenshot_dir",    107 },
        { L"open_history",           108 },
        { L"capture_repeat",         109 },
        { L"capture_delay",          117 },
        { L"quick_pin",              110 },
        { L"rack_quick_hang",        111 },
        { L"rack_toggle",            112 },
        { L"make_collage",           113 },
        { L"open_clipboard",         115 },
        { L"quick_translate",        116 },
        { L"toggle_hotkeys",         118 },
        { L"feature_demo",           119 },
    };
    bool isGlobalHotkeyId(const std::wstring& id)
    {
        for (const auto& hk : kHotkeys) if (id == hk.id) return true;
        return false;
    }
    // 全局热键的内置默认键位：配置里没有这一项（从没设过）时用它
    const wchar_t* defaultShortcutOf(const std::wstring& type)
    {
        if (type == L"capture") return L"F1";
        if (type == L"record") return L"F2";
        if (type == L"fullscreen_canvas") return L"F3";
        if (type == L"open_clipboard") return L"Alt+V";
        // 快捷翻译浮层：与 Alt+V（剪切板）同一族，C = capture/translate（用户指定）
        if (type == L"quick_translate") return L"Alt+C";
        return L"";
    }
    constexpr UINT_PTR kHotkeyRetryTimerId{ 0x5A18 };
    // 自动恢复周期：只要还有没被 RegisterHotKey 接管的项，就按该间隔「补注册 + 重建钩子绑定」。
    // 不设重试次数上限：别的程序可能过一会儿才释放组合；顺带也让钩子绑定整体重建一次。
    constexpr UINT kHotkeyRetryMs{ 30000 };
    // 配置文件的默认内容。空文件、坏 JSON、缺键都拿它兜底，所以这里列出的每一项
    // 都是代码里会直接按名字取的（见 getLang / getAutoStart）。
    // 全局热键**不在这里**给默认值 —— 键位统一由 getShortcutKey 的内置默认表决定（defaultShortcutOf）
    constexpr std::wstring_view defaultConfig{ LR"""({"common":{"autoStart":true,"runAsAdmin":false,"language":"zh-CN","languageAuto":true,"updateCheckFreq":0}})""" };

    // System32 下的系统工具全路径（schtasks 等）。取不到时只给文件名，让系统按 PATH 找。
    std::wstring systemTool(const wchar_t* name)
    {
        wchar_t dir[MAX_PATH]{};
        const UINT n = GetSystemDirectoryW(dir, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return name;
        std::wstring p{ dir };
        if (!p.empty() && p.back() != L'\\') p.push_back(L'\\');
        p += name;
        return p;
    }

    // 静默跑一个程序（不弹控制台、不经过 cmd.exe），返回退出码；拉不起来返回 -1。
    // 为什么不拼 "cmd.exe /c ..."：cmd 会对命令行做第二次解析（引号、%、&、^ 都是它的元字符），
    // 它再把自己的理解拼给子进程 —— 我们精心转义过的引号会被它吃掉或改写。
    // 这里 exe 与参数分开传、lpApplicationName 显式给全路径：全程只有 CreateProcessW 一次解析，
    // 路径里的空格 / & / % 都可以原样放进去。
    int runHidden(const std::wstring& exePath, const std::wstring& args)
    {
        STARTUPINFOW si{ sizeof(si) };
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        std::wstring full = exePath + L" " + args;
        std::vector<wchar_t> buf(full.begin(), full.end());
        buf.push_back(0);
        if (!CreateProcessW(exePath.c_str(), buf.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            return -1;
        }
        // schtasks 正常在秒级返回；若确实卡住，也不要长时间阻塞 UI 线程
        const DWORD wait = WaitForSingleObject(pi.hProcess, 15000);
        DWORD code = 0;
        if (wait == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return wait == WAIT_OBJECT_0 ? static_cast<int>(code) : -2;
    }

    // 当前登录用户的 SID 字符串。计划任务的 Principal / LogonTrigger 都按 SID 绑用户，
    // 这样任务只在该用户登录时触发。取不到返回空串。
    std::wstring currentUserSid()
    {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
        DWORD size = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &size);
        std::vector<BYTE> buf(size);
        std::wstring sid;
        if (size != 0 && GetTokenInformation(token, TokenUser, buf.data(), size, &size)) {
            LPWSTR text = nullptr;
            if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &text)) {
                sid = text;
                LocalFree(text);
            }
        }
        CloseHandle(token);
        return sid;
    }

    std::wstring xmlEscape(const std::wstring& s)
    {
        std::wstring out;
        out.reserve(s.size() + 8);
        for (const wchar_t c : s) {
            switch (c) {
            case L'&': out += L"&amp;"; break;
            case L'<': out += L"&lt;"; break;
            case L'>': out += L"&gt;"; break;
            case L'"': out += L"&quot;"; break;
            case L'\'': out += L"&apos;"; break;
            default: out += c; break;
            }
        }
        return out;
    }

    // 注册「登录时以最高权限启动」的计划任务（同名任务会先被 /F 覆盖）。成功返回 true。
    //
    // 使用 XML 注册，而不是拼接 schtasks 的 /TR 命令行 —— 后者有两个已知问题：
    //   1) /TR 里要放的是一条「将来要执行的命令行」，路径带空格就得加引号；这层引号还要穿过
    //      cmd / CreateProcess / schtasks 三层解析，少转义一层就静默登记失败（"C:\Program Files"、
    //      带空格的中文目录全中招，开关看着是开的，重启后什么也没发生）。
    //      写进 <Command> 则完全不过命令行，空格 / & / % 原样保留。
    //   2) 命令行开关关不掉任务的两个默认设置，而它们正是「自启时灵时不灵」的根源：
    //        DisallowStartIfOnBatteries 默认开 —— 笔记本不插电时开机根本不启动；
    //        ExecutionTimeLimit 默认 PT72H —— 托盘常驻满三天被计划任务直接杀掉。
    bool registerLogonTask(const std::wstring& exePath, const std::wstring& schtasksExe)
    {
        const std::wstring sid = currentUserSid();
        if (sid.empty()) return false;

        std::wstring xml{ LR"XML(<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.2" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo>
    <Description>SnowAir 开机自启</Description>
    <URI>\SnowAir</URI>
  </RegistrationInfo>
  <Triggers>
    <LogonTrigger>
      <Enabled>true</Enabled>
      <UserId>@SID@</UserId>
    </LogonTrigger>
  </Triggers>
  <Principals>
    <Principal id="Author">
      <UserId>@SID@</UserId>
      <LogonType>InteractiveToken</LogonType>
      <RunLevel>HighestAvailable</RunLevel>
    </Principal>
  </Principals>
  <Settings>
    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>
    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>
    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>
    <AllowHardTerminate>true</AllowHardTerminate>
    <StartWhenAvailable>false</StartWhenAvailable>
    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>
    <IdleSettings>
      <StopOnIdleEnd>false</StopOnIdleEnd>
      <RestartOnIdle>false</RestartOnIdle>
    </IdleSettings>
    <AllowStartOnDemand>true</AllowStartOnDemand>
    <Enabled>true</Enabled>
    <Hidden>false</Hidden>
    <RunOnlyIfIdle>false</RunOnlyIfIdle>
    <WakeToRun>false</WakeToRun>
    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>
    <Priority>7</Priority>
  </Settings>
  <Actions Context="Author">
    <Exec>
      <Command>@EXE@</Command>
      <Arguments>--auto-start</Arguments>
    </Exec>
  </Actions>
</Task>
)XML" };
        const std::wstring esid = xmlEscape(sid);
        const std::wstring eexe = xmlEscape(exePath);
        for (size_t pos = xml.find(L"@SID@"); pos != std::wstring::npos; pos = xml.find(L"@SID@", pos + esid.size())) {
            xml.replace(pos, 5, esid);
        }
        if (const size_t pos = xml.find(L"@EXE@"); pos != std::wstring::npos) xml.replace(pos, 5, eexe);

        wchar_t tmpDir[MAX_PATH]{};
        if (GetTempPathW(MAX_PATH, tmpDir) == 0) return false;
        wchar_t tmpFile[MAX_PATH]{};
        if (GetTempFileNameW(tmpDir, L"snow", 0, tmpFile) == 0) return false;
        // schtasks /XML 只认 Unicode 文件：UTF-16LE + BOM
        HANDLE h = CreateFileW(tmpFile, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        const WORD bom = 0xFEFF;
        DWORD written = 0;
        const DWORD bytes = static_cast<DWORD>(xml.size() * sizeof(wchar_t));
        const bool ok = WriteFile(h, &bom, sizeof(bom), &written, nullptr) && written == sizeof(bom)
            && WriteFile(h, xml.data(), bytes, &written, nullptr) && written == bytes;
        CloseHandle(h);
        if (!ok) {
            DeleteFileW(tmpFile);
            return false;
        }
        const int rc = runHidden(schtasksExe,
            L"/Create /TN \"SnowAir\" /XML \"" + std::wstring(tmpFile) + L"\" /F");
        DeleteFileW(tmpFile);
        return rc == 0;
    }
}


// —— config.json 的读取与落盘 ——
namespace {
    // 旧配置的 features 可能不是对象；GetNamedObject 遇到错误类型会崩溃。
    JsonObject getFeaturesObjectOrNull(const JsonObject& root)
    {
        if (!root || !root.HasKey(L"features")) return JsonObject{ nullptr };
        if (root.GetNamedValue(L"features").ValueType() != JsonValueType::Object)
            return JsonObject{ nullptr };
        return root.GetNamedObject(L"features");
    }

    // 读配置文件。返回 false = 读不出来（被占用 / 没权限 / IO 错误），与「文件是空的」区分开。
    // 旧实现直接用 readFileText：读失败也返回空串，于是启动时会把读不到的配置当成空文件、
    // 立刻写回默认值 —— 一次临时的读取失败（杀软扫描、另一个实例正在保存）就会清空用户的
    // 全部设置，连带 OCR 档位与插件目录，表现成「OCR 说运行时未安装」「设置自己变回去了」。
    bool readConfigContent(const std::filesystem::path& path, std::wstring& out)
    {
        out.clear();
        std::ifstream in{ path, std::ios::binary };
        if (!in) return false;
        std::string bytes{ std::istreambuf_iterator<char>{ in }, std::istreambuf_iterator<char>{} };
        if (in.bad()) return false;
        out = Ling::Util::readTextFromBytes(bytes.data(), bytes.size());
        return true;
    }

    // 只有空白 / BOM：老版本写盘中断留下的空文件，按「首次运行」处理
    bool isBlankConfig(const std::wstring& s)
    {
        for (wchar_t c : s)
            if (c != L' ' && c != L'\t' && c != L'\r' && c != L'\n' && c != 0xFEFF) return false;
        return true;
    }

    // 启动读取配置时重试若干次：OneDrive 下载或杀毒软件扫描可能导致首次打开失败。
    // 若立即判定为读取失败，本次会话将进入只读状态，后续修改无法保存。
    bool readConfigContentRetry(const std::filesystem::path& path, std::wstring& out)
    {
        for (int attempt = 0; attempt < 10; ++attempt) {
            if (readConfigContent(path, out)) return true;
            Sleep(80);
        }
        return false;
    }

    bool isOwnProcessForeground()
    {
        HWND fg = GetForegroundWindow();
        if (!fg) return false;
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        return pid == GetCurrentProcessId();
    }

    // 原子写：先写同目录临时文件，成功后再整体替换目标。
    // 旧实现 CreateFile(CREATE_ALWAYS) 直接截断目标文件，写到一半崩溃 / 被杀就留下半截 JSON，
    // 下次启动解析失败 —— 用户看到的「配置文件读取错误」就是这么来的。
    bool writeConfigAtomic(const std::filesystem::path& dst, const std::wstring& text)
    {
        // 数据目录是「用到才建」的（见 initDataPath）：配置落到 %AppData%\SnowAir 时这里补建，
        // 免得便携模式之外的用户第一次保存因为目录不存在而写不进去。
        if (!dst.parent_path().empty()) {
            std::error_code ec;
            std::filesystem::create_directories(dst.parent_path(), ec);
        }
        // 临时文件名包含进程 ID 和序号，避免多实例或多线程写入时共用同一临时文件。
        // 固定名称在同步盘上可能导致创建失败：上一次的临时文件仍被同步引擎占用。
        static std::atomic<unsigned long long> tmpSeq{ 0 };
        const std::wstring tmp = dst.wstring() + L"." + std::to_wstring(GetCurrentProcessId())
            + L"." + std::to_wstring(++tmpSeq) + L".tmp";
        HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        const WORD bom = 0xFEFF;
        const DWORD bytes = static_cast<DWORD>(text.size() * sizeof(wchar_t));
        DWORD written = 0;
        bool ok = WriteFile(h, &bom, sizeof(bom), &written, nullptr) && written == sizeof(bom)
            && WriteFile(h, text.data(), bytes, &written, nullptr) && written == bytes
            && FlushFileBuffers(h);
        CloseHandle(h);
        if (!ok) {
            DeleteFileW(tmp.c_str());
            return false;
        }
        // 目标文件可能被 OneDrive、杀毒软件或另一实例短暂占用，替换失败时重试若干次
        for (int attempt = 0; attempt < 8; ++attempt) {
            if (MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
            const DWORD err = GetLastError();
            if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION
                && err != ERROR_LOCK_VIOLATION) break;
            Sleep(20);
        }
        DeleteFileW(tmp.c_str());
        return false;
    }

    std::filesystem::path siblingOf(const std::filesystem::path& p, const wchar_t* suffix)
    {
        return std::filesystem::path{ p.wstring() + suffix };
    }

    // 定义见本机数据（local.json）实现。剪贴板、历史与状态共用此递归锁，
    // 保证读-改-写串行执行。
    std::recursive_mutex& localDataMutex();
}


Setting::Setting(bool headless) :dataPath{ initDataPath() }, configPath{ initConfigPath() }, cachePath{ initCachePath() }
{
    headlessInit_ = headless;
    if (headlessInit_) configReadOnly = true;
    if (std::filesystem::exists(configPath)) {
        std::wstring content;
        if (!readConfigContentRetry(configPath, content)) {
            // 读不到 ≠ 空文件：原文件保持原样，本次先用内存里的默认值，绝不回写覆盖
            configReadOnly = true;
            configObj = JsonObject::Parse(defaultConfig);
            RunLog::warn(L"config: read failed, running with defaults (read-only)");
            if (headlessInit_) return;
            MessageBox(nullptr,
                L"config.json 读取失败（文件被占用或没有权限）。\n"
                L"本次使用默认设置，原文件已保留、不会被覆盖。\n\n"
                L"Could not read config.json. The file was left untouched.",
                L"SnowAir", MB_OK | MB_ICONWARNING);
            return;
        }
        if (isBlankConfig(content)) {
            // 真空文件（首次安装 / 上次写到一半）：补一份默认配置
            configObj = JsonObject::Parse(defaultConfig);
            if (!headlessInit_) save();
            return;
        }
        JsonObject obj{ nullptr };
        if (JsonObject::TryParse(content, obj)) {
            configObj = obj;
            // 记录已保存内容，供 save() 跳过无变化的写入（后续启动清理步骤也会调用 save()）
            lastSavedConfig = content;
            // 备份不是启动关键路径：放到 App 就绪后的延后维护里（见 startDeferredMaintenance），
            // 冷盘上读两份配置再原子写 .bak 的代价不再计入托盘出现时间。
            // 若 OneDrive 冲突副本比主文件新，采用较新版本，避免设置回退
            if (!headlessInit_) adoptNewerConflictCopy();
            return;
        }
        // 解析失败：先留存现场，再尝试上一份可用配置，都没有才回落默认值。
        // 旧实现只把内存换成默认值、坏文件原地不动：用户每启动一次丢一次设置。
        if (headlessInit_) {
            configReadOnly = true;
            configObj = JsonObject::Parse(defaultConfig);
            return;
        }
        preserveBrokenConfig();
        if (restoreFromBackup()) return;
        configObj = JsonObject::Parse(defaultConfig);
        RunLog::warn(L"config: parse failed, backed up to config.json.bad");
        MessageBox(nullptr,
            L"config.json 格式错误，已备份为 config.json.bad，本次使用默认设置。\n\n"
            L"config.json is malformed; a backup was kept as config.json.bad.",
            L"SnowAir", MB_OK | MB_ICONWARNING);
        return;
    }
    // 没有 config.json：真正的首次运行（或用户主动删掉想恢复默认），按默认值初始化。
    // 不从 .bak 复活：删文件是最直观的「恢复默认」，不能让它把旧设置又拉回来。
    configObj = JsonObject::Parse(defaultConfig);
}

// 启动读成功时留一份好的副本，供 restoreFromBackup 回退（只在启动时写，运行期不多写盘）
void Setting::backupConfigFile()
{
    if (configPath.empty()) return;
    std::wstring text;
    if (!readConfigContent(configPath, text)) return;
    // 若 .bak 内容与当前配置相同则跳过写入，减少同步盘上的无效上传与冲突
    std::wstring old;
    if (readConfigContent(siblingOf(configPath, L".bak"), old) && old == text) return;
    writeConfigAtomic(siblingOf(configPath, L".bak"), text);
}

// 同步盘在检测到同一文件被多台电脑修改时，会保留两份并将其中一份命名为
// config-电脑名.json 或 config (1).json。启动时若该副本比 config.json 新，则采用该副本
// 原配置已由 backupConfigFile() 保存到 .bak。
void Setting::adoptNewerConflictCopy()
{
    if (configPath.empty()) return;
    std::error_code ec;
    const auto mainTime = std::filesystem::last_write_time(configPath, ec);
    if (ec) return;

    std::filesystem::path best;
    std::filesystem::file_time_type bestTime{};
    for (const auto& entry : std::filesystem::directory_iterator(configPath.parent_path(), ec)) {
        if (ec) break;
        std::error_code fec;
        if (!entry.is_regular_file(fec)) continue;
        const auto path = entry.path();
        if (_wcsicmp(path.extension().c_str(), L".json") != 0) continue;
    const std::wstring name = path.filename().wstring();
        // 仅匹配同步盘或资源管理器生成的冲突副本命名，避免误用用户自建的 config-xxx.json
        const bool conflictName = name.rfind(L"config-", 0) == 0
            || name.rfind(L"config (", 0) == 0
            || name.rfind(L"config - ", 0) == 0;
        if (!conflictName) continue;
        const auto t = entry.last_write_time(fec);
        if (fec || t <= mainTime) continue;
        if (best.empty() || t > bestTime) { best = path; bestTime = t; }
    }
    if (best.empty()) return;

    std::wstring text;
    if (!readConfigContentRetry(best, text) || isBlankConfig(text)) return;
    JsonObject obj{ nullptr };
    if (!JsonObject::TryParse(text, obj)) return;
    // 仅接受包含 common 节的文件，避免将同目录其他 JSON 或不完整文件当作配置，导致设置被清空
    if (!obj.HasKey(L"common")) return;

    OutputDebugStringW((L"[SnowAir] adopted newer config conflict copy: " + best.wstring() + L"\n").c_str());
    // 采用冲突副本前先把当前配置留到 .bak（原构造函数里的备份已延后，这条路径按需补上）。
    backupConfigFile();
    configObj = obj;
    lastSavedConfig.clear();   // 清除已保存记录，确保采用的配置写回 config.json
    save();
}

// 解析失败后的兜底：用上一份可用配置重建主文件
bool Setting::restoreFromBackup()
{
    std::wstring text;
    if (!readConfigContent(siblingOf(configPath, L".bak"), text) || isBlankConfig(text)) return false;
    JsonObject obj{ nullptr };
    if (!JsonObject::TryParse(text, obj)) return false;
    configObj = obj;
    save();
    return true;
}

// 坏档留一份现场（覆盖上一份 .bad），方便用户/排查找回原内容
void Setting::preserveBrokenConfig()
{
    if (configPath.empty()) return;
    std::error_code ec;
    std::filesystem::copy_file(configPath, siblingOf(configPath, L".bad"),
        std::filesystem::copy_options::overwrite_existing, ec);
}



Setting::~Setting()
{

}

// —— 剪切板监听：记录文本与位图（剪切板历史数据的来源）——
namespace {
    HWND g_clipWnd{ nullptr };
    constexpr const wchar_t* kClipWndClass{ L"SnowAirClipboardWatch" };

    // CF_DIB → BGRA（只处理最常见的 BI_RGB 24/32 位，其余格式不记录）
    bool dibToBgra(HGLOBAL handle, int& outW, int& outH, std::vector<BYTE>& out)
    {
        if (!handle) return false;
        const auto* bi = static_cast<const BITMAPINFOHEADER*>(GlobalLock(handle));
        if (!bi) return false;
        bool ok = false;
        const int bpp = (int)bi->biBitCount;
        if (bi->biCompression == BI_RGB && (bpp == 24 || bpp == 32)
            && bi->biWidth > 0 && bi->biHeight != 0) {
            const int w = (int)bi->biWidth;
            const int h = std::abs((int)bi->biHeight);
            const bool topDown = bi->biHeight < 0;
            const size_t srcStride = ((size_t)w * bpp + 31) / 32 * 4;
            const BYTE* bits = reinterpret_cast<const BYTE*>(bi) + bi->biSize;
            out.assign((size_t)w * 4u * h, 0xFF);
            for (int y = 0; y < h; ++y) {
                const BYTE* src = bits + (size_t)(topDown ? y : h - 1 - y) * srcStride;
                BYTE* dst = out.data() + (size_t)y * w * 4;
                if (bpp == 32) {
                    for (int x = 0; x < w; ++x, src += 4, dst += 4) {
                        dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = 0xFF;
                    }
                }
                else {
                    for (int x = 0; x < w; ++x, src += 3, dst += 4) {
                        dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = 0xFF;
                    }
                }
            }
            outW = w;
            outH = h;
            ok = true;
        }
        GlobalUnlock(handle);
        return ok;
    }

    // WIC 解码任意受支持格式（PNG / JPEG / BMP / GIF…）的内存字节 → top-down BGRA。
    bool imageBytesToBgra(const void* data, SIZE_T size, int& outW, int& outH,
        std::vector<BYTE>& out)
    {
        if (!data || size == 0) return false;
        Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(factory.GetAddressOf())))) return false;
        Microsoft::WRL::ComPtr<IWICStream> stream;
        Microsoft::WRL::ComPtr<IWICBitmapDecoder> dec;
        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
        Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
        if (FAILED(factory->CreateStream(stream.GetAddressOf()))
            || FAILED(stream->InitializeFromMemory(
                const_cast<BYTE*>(static_cast<const BYTE*>(data)), (DWORD)size))
            || FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr,
                WICDecodeMetadataCacheOnDemand, dec.GetAddressOf()))
            || FAILED(dec->GetFrame(0, frame.GetAddressOf()))) return false;
        UINT w = 0, h = 0;
        if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0
            || FAILED(factory->CreateFormatConverter(conv.GetAddressOf()))
            || FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
            return false;
        out.resize((size_t)w * 4u * h);
        if (FAILED(conv->CopyPixels(nullptr, w * 4, (UINT)out.size(), out.data()))) {
            out.clear();
            return false;
        }
        outW = (int)w;
        outH = (int)h;
        return true;
    }

    // 剪切板里的 PNG（浏览器 / Electron / 本软件自己）→ BGRA
    bool pngToBgra(HGLOBAL handle, int& outW, int& outH, std::vector<BYTE>& out)
    {
        if (!handle) return false;
        void* data = GlobalLock(handle);
        if (!data) return false;
        const bool ok = imageBytesToBgra(data, GlobalSize(handle), outW, outH, out);
        GlobalUnlock(handle);
        return ok;
    }

    // CF_BITMAP（.NET / 部分办公软件）→ BGRA
    bool hbitmapToBgra(HBITMAP hbm, int& outW, int& outH, std::vector<BYTE>& out)
    {
        if (!hbm) return false;
        BITMAP bm{};
        if (!GetObjectW(hbm, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0) return false;
        const int w = (int)bm.bmWidth, h = (int)bm.bmHeight;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = h;   // 正数 = 自下而上
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        std::vector<BYTE> tmp((size_t)w * 4u * h);
        HDC hdc = GetDC(nullptr);
        if (!hdc) return false;
        const int got = GetDIBits(hdc, hbm, 0, (UINT)h, tmp.data(), &bmi, DIB_RGB_COLORS);
        ReleaseDC(nullptr, hdc);
        if (got <= 0) return false;
        out.assign(tmp.size(), 0xFF);
        for (int y = 0; y < h; ++y) {
            const BYTE* src = tmp.data() + (size_t)(h - 1 - y) * w * 4;
            BYTE* dst = out.data() + (size_t)y * w * 4;
            for (int x = 0; x < w; ++x, src += 4, dst += 4) {
                dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = 0xFF;
            }
        }
        outW = w;
        outH = h;
        return true;
    }

    DWORD g_lastClipSeq{ 0 };
    constexpr UINT_PTR kClipPollTimer{ 1 };
    constexpr UINT_PTR kClipDebounceTimer{ 2 };
    constexpr UINT_PTR kExplorerCopyTimer{ 3 };
    constexpr UINT kClipPollMs{ 1000 };
    // 剪贴板与输入法、设计软件共用：延迟读取，事件和轮询走同一条路径，
    // 不在通知或轮询里直接 OpenClipboard。
    constexpr UINT kClipDebounceMs{ 300 };
    // 资源管理器 Ctrl+C 兜底：先等它自己的复制命令走完，再确认剪贴板没有被更新。
    constexpr UINT kExplorerCopyDelayMs{ 120 };
    struct ExplorerCopyAttempt
    {
        bool pending{ false };
        DWORD clipboardSeq{ 0 };
        size_t unsupported{ 0 };
        std::vector<std::wstring> supported;
        std::wstring sourceApp;
    };
    ExplorerCopyAttempt g_explorerCopyAttempt;
    void onExplorerCopyAttempt(DWORD clipboardSeq);
    // 仅测试用：设置 SNOWAIR_CLIP_PROBE=1 时写 clip-probe 行，用于对比 UI 线程读取 / STA 线程读取的延迟。
    bool clipProbeEnabled()
    {
        static const bool on = [] {
            wchar_t buf[8]{};
            return GetEnvironmentVariableW(L"SNOWAIR_CLIP_PROBE", buf, 8) > 0;
        }();
        return on;
    }
    ULONGLONG g_clipProbeNotifyTick{ 0 };

    // OLE 数据对象：读取期间不长期独占系统剪贴板。
    bool oleGetData(IDataObject* obj, CLIPFORMAT format, DWORD tymed, STGMEDIUM& stm)
    {
        FORMATETC fe{ format, nullptr, DVASPECT_CONTENT, -1, tymed };
        return obj && SUCCEEDED(obj->GetData(&fe, &stm));
    }

    // 部分源只提供 IStream；转成 HGLOBAL 后复用现有解析逻辑。
    bool streamToHGlobal(IStream* stream, HGLOBAL& out)
    {
        if (!stream) return false;
        std::vector<BYTE> bytes;
        BYTE buf[64 * 1024];
        for (;;) {
            ULONG read = 0;
            const HRESULT hr = stream->Read(buf, sizeof(buf), &read);
            if (read > 0) bytes.insert(bytes.end(), buf, buf + read);
            if (FAILED(hr) || read == 0) break;
        }
        if (bytes.empty()) return false;
        HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
        if (!h) return false;
        if (void* p = GlobalLock(h)) {
            memcpy(p, bytes.data(), bytes.size());
            GlobalUnlock(h);
            out = h;
            return true;
        }
        GlobalFree(h);
        return false;
    }

    template <typename Fn>
    bool withHGlobal(IDataObject* obj, CLIPFORMAT format, Fn&& fn)
    {
        STGMEDIUM stm{};
        if (oleGetData(obj, format, TYMED_HGLOBAL, stm)) {
            const bool ok = fn(stm.hGlobal);
            ReleaseStgMedium(&stm);
            return ok;
        }
        STGMEDIUM streamStm{};
        if (!oleGetData(obj, format, TYMED_ISTREAM, streamStm)) return false;
        bool ok = false;
        if (HGLOBAL h = nullptr; streamToHGlobal(streamStm.pstm, h)) {
            ok = fn(h);
            GlobalFree(h);
        }
        ReleaseStgMedium(&streamStm);
        return ok;
    }

    bool startsWithNoCase(const std::string& s, const char* prefix)
    {
        const size_t n = strlen(prefix);
        if (s.size() < n) return false;
        for (size_t i = 0; i < n; ++i) {
            if (std::tolower(static_cast<unsigned char>(s[i]))
                != std::tolower(static_cast<unsigned char>(prefix[i]))) return false;
        }
        return true;
    }

    bool equalsNoCaseAt(const std::string& s, size_t pos, const char* lit)
    {
        const size_t n = strlen(lit);
        if (pos + n > s.size()) return false;
        for (size_t i = 0; i < n; ++i) {
            if (std::tolower(static_cast<unsigned char>(s[pos + i]))
                != std::tolower(static_cast<unsigned char>(lit[i]))) return false;
        }
        return true;
    }

    std::string htmlUnescape(const std::string& in)
    {
        std::string out;
        out.reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            if (in[i] != '&') { out.push_back(in[i]); continue; }
            const size_t semi = in.find(';', i + 1);
            if (semi == std::string::npos || semi - i > 8) { out.push_back(in[i]); continue; }
            const std::string ent = in.substr(i + 1, semi - i - 1);
            if (ent == "amp") out.push_back('&');
            else if (ent == "quot") out.push_back('"');
            else if (ent == "apos" || ent == "#39") out.push_back('\'');
            else if (ent == "lt") out.push_back('<');
            else if (ent == "gt") out.push_back('>');
            else if (ent == "#x2f" || ent == "#X2F" || ent == "#47") out.push_back('/');
            else out.append(in, i, semi - i + 1);
            i = semi;
        }
        return out;
    }

    std::string percentDecode(const std::string& in)
    {
        std::string out;
        out.reserve(in.size());
        const auto hex = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        for (size_t i = 0; i < in.size(); ++i) {
            if (in[i] == '%' && i + 2 < in.size()) {
                const int a = hex(in[i + 1]), b = hex(in[i + 2]);
                if (a >= 0 && b >= 0) {
                    out.push_back(static_cast<char>(a * 16 + b));
                    i += 2;
                    continue;
                }
            }
            out.push_back(in[i]);
        }
        return out;
    }

    std::wstring widenHtmlBytes(const std::string& s)
    {
        if (s.empty()) return {};
        UINT cp = CP_UTF8;
        DWORD flags = MB_ERR_INVALID_CHARS;
        int n = MultiByteToWideChar(cp, flags, s.data(), (int)s.size(), nullptr, 0);
        if (n <= 0) {
            cp = CP_ACP;
            flags = 0;
            n = MultiByteToWideChar(cp, flags, s.data(), (int)s.size(), nullptr, 0);
        }
        if (n <= 0) return {};
        std::wstring w((size_t)n, L'\0');
        MultiByteToWideChar(cp, flags, s.data(), (int)s.size(), w.data(), n);
        return w;
    }

    // HTML <img src="..."> 的本地文件路径（file:///C:/... 或直接盘符路径）。
    // http(s) 远程地址不访问网络，免得监听线程卡在网络上。
    bool htmlSrcToLocalPath(const std::string& raw, std::wstring& out)
    {
        std::string s = percentDecode(htmlUnescape(raw));
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
        if (s.empty()) return false;
        if (startsWithNoCase(s, "http:") || startsWithNoCase(s, "https:")
            || startsWithNoCase(s, "data:") || startsWithNoCase(s, "//")) return false;
        if (startsWithNoCase(s, "file:")) {
            s.erase(0, 5);
            if (s.rfind("//", 0) == 0) {
                s.erase(0, 2);
                if (startsWithNoCase(s, "localhost/")) s.erase(0, 9);
            }
            // file:///C:/... → C:/...；file:/C:/... → C:/...
            if (!s.empty() && s[0] == '/' && s.size() > 2
                && std::isalpha(static_cast<unsigned char>(s[1])) && s[2] == ':')
                s.erase(0, 1);
        }
        for (auto& c : s) if (c == '/') c = '\\';
        out = widenHtmlBytes(s);
        return !out.empty();
    }

    // 从剪贴板 HTML Format 里找真正的图片：WPS / Word / Excel 选中「文字 + 图片」复制时，
    // 位图格式常常只给整段选区的 EMF（把文字也画进去了），图片对象本身在 HTML 里以
    // 临时文件路径（WPS: %TEMP%\\ksohtml*\\wps*.png，Word: msohtmlclip*\\...）出现。
    // CF_HTML 片段起点：优先用头里的 StartFragment 偏移，否则退到 <body> 之后。
    size_t htmlFragmentStart(const std::string& html)
    {
        const size_t p = html.find("StartFragment:");
        if (p != std::string::npos) {
            size_t i = p + 14;
            size_t v = 0;
            bool any = false;
            while (i < html.size() && html[i] >= '0' && html[i] <= '9') {
                v = v * 10 + static_cast<size_t>(html[i] - '0');
                ++i;
                any = true;
            }
            if (any && v < html.size()) return v;
        }
        for (size_t i = 0; i + 5 < html.size(); ++i) {
            if (!equalsNoCaseAt(html, i, "<body")) continue;
            const size_t e = html.find('>', i + 5);
            if (e != std::string::npos) return e + 1;
        }
        return 0;
    }

    // 原始 HTML 片段里第一段可见内容是图片（true）还是文字（false）。
    // 只跳过标签 / 注释 / script、style 内容，忽略空白，遇到第一个非空白字符即可判断。
    bool htmlFirstVisibleIsImage(const std::string& html, size_t start, size_t imgPos, bool& imageFirst)
    {
        if (imgPos > html.size()) imgPos = html.size();
        size_t i = start < imgPos ? start : 0;
        while (i < imgPos) {
            const unsigned char c = static_cast<unsigned char>(html[i]);
            if (c == '<') {
                if (i + 4 <= html.size() && html.compare(i, 4, "<!--") == 0) {
                    const size_t e = html.find("-->", i + 4);
                    i = (e == std::string::npos) ? html.size() : e + 3;
                    continue;
                }
                const bool isStyle = equalsNoCaseAt(html, i + 1, "style");
                const bool skipBlock = isStyle || equalsNoCaseAt(html, i + 1, "script");
                const size_t e = html.find('>', i + 1);
                if (e == std::string::npos) break;
                i = e + 1;
                if (skipBlock) {
                    const char* closeTag = isStyle ? "</style" : "</script";
                    const size_t ce = html.find(closeTag, i);
                    if (ce == std::string::npos) break;
                    const size_t cgt = html.find('>', ce);
                    i = (cgt == std::string::npos) ? html.size() : cgt + 1;
                }
                continue;
            }
            if (!std::isspace(c)) {
                imageFirst = false;
                return true;
            }
            ++i;
        }
        imageFirst = true;
        return true;
    }

    bool readHtmlClipboardImage(IDataObject* obj, int& outW, int& outH,
        std::vector<BYTE>& out, bool* outImageFirst = nullptr)
    {
        static const UINT fmts[] = {
            RegisterClipboardFormatW(L"HTML Format"),
            RegisterClipboardFormatW(L"text/html") };
        for (const UINT fmt : fmts) {
            if (!fmt) continue;
            std::string html;
            if (!withHGlobal(obj, fmt, [&](HGLOBAL h) {
                    if (!h) return false;
                    const char* p = static_cast<const char*>(GlobalLock(h));
                    const SIZE_T n = p ? GlobalSize(h) : 0;
                    if (!p || n == 0) { if (p) GlobalUnlock(h); return false; }
                    html.assign(p, n);
                    GlobalUnlock(h);
                    return true;
                })) continue;

            size_t pos = 0;
            int bestW = 0, bestH = 0, scanned = 0;
            size_t bestPos = 0;
            std::vector<BYTE> best;
            while (scanned < 32) {
                const size_t lt = html.find('<', pos);
                if (lt == std::string::npos) break;
                if (!equalsNoCaseAt(html, lt, "<img")) { pos = lt + 1; continue; }
                if (lt + 4 >= html.size()
                    || !(std::isspace(static_cast<unsigned char>(html[lt + 4]))
                        || html[lt + 4] == '>')) { pos = lt + 1; continue; }
                size_t gt = html.find('>', lt + 4);
                if (gt == std::string::npos) gt = html.size();
                ++scanned;
                pos = gt + 1;
                const std::string tag = html.substr(lt, gt - lt + 1);
                // 只看 src 属性（data-src / srcset 这类不算）
                size_t srcPos = std::string::npos;
                for (size_t i = 0; i + 4 < tag.size(); ++i) {
                    if (!equalsNoCaseAt(tag, i, "src")) continue;
                    if (i > 0 && !std::isspace(static_cast<unsigned char>(tag[i - 1]))) continue;
                    size_t j = i + 3;
                    while (j < tag.size() && std::isspace(static_cast<unsigned char>(tag[j]))) ++j;
                    if (j >= tag.size() || tag[j] != '=') continue;
                    ++j;
                    while (j < tag.size() && std::isspace(static_cast<unsigned char>(tag[j]))) ++j;
                    if (j < tag.size() && (tag[j] == '"' || tag[j] == '\'')) ++j;
                    srcPos = j;
                    break;
                }
                if (srcPos == std::string::npos || srcPos >= tag.size()) continue;
                const char quote = (srcPos > 0 && (tag[srcPos - 1] == '"' || tag[srcPos - 1] == '\''))
                    ? tag[srcPos - 1] : 0;
                size_t endSrc = srcPos;
                while (endSrc < tag.size()) {
                    const char c = tag[endSrc];
                    if (quote) { if (c == quote) break; }
                    else if (std::isspace(static_cast<unsigned char>(c)) || c == '>' || c == '/')
                        break;
                    ++endSrc;
                }
                const std::string raw = tag.substr(srcPos, endSrc - srcPos);
                if (raw.empty()) continue;

                int tw = 0, th = 0;
                std::vector<BYTE> tp;
                bool ok = false;
                if (startsWithNoCase(raw, "data:image/")) {
                    const size_t comma = raw.find(',');
                    const std::string meta = raw.substr(0, comma == std::string::npos ? raw.size() : comma);
                    if (comma != std::string::npos && startsWithNoCase(meta, "data:image/")
                        && meta.find(";base64") != std::string::npos) {
                        const std::string b64 = raw.substr(comma + 1);
                        std::string bytes;
                        bytes.reserve(b64.size() * 3 / 4);
                        int acc = 0, bits = 0;
                        for (const char c : b64) {
                            int v = -1;
                            if (c >= 'A' && c <= 'Z') v = c - 'A';
                            else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
                            else if (c >= '0' && c <= '9') v = c - '0' + 52;
                            else if (c == '+') v = 62;
                            else if (c == '/') v = 63;
                            else if (c == '=') break;
                            else continue;
                            acc = (acc << 6) | v;
                            bits += 6;
                            if (bits >= 8) {
                                bits -= 8;
                                bytes.push_back(static_cast<char>((acc >> bits) & 0xFF));
                            }
                        }
                        ok = imageBytesToBgra(bytes.data(), bytes.size(), tw, th, tp);
                    }
                }
                else {
                    std::wstring path;
                    if (htmlSrcToLocalPath(raw, path)) {
                        std::error_code ec;
                        if (std::filesystem::exists(path, ec)) {
                            auto [iw, ih, px] = Util::loadImagePixels(path);
                            if (iw > 0 && ih > 0 && !px.empty()) {
                                tw = iw;
                                th = ih;
                                tp = std::move(px);
                                ok = true;
                            }
                        }
                    }
                }
                if (!ok || tw < 16 || th < 16) continue;
                if ((long long)tw * th > (long long)bestW * bestH) {
                    bestW = tw;
                    bestH = th;
                    best = std::move(tp);
                    bestPos = lt;
                }
            }
            if (bestW > 0) {
                if (outImageFirst) {
                    bool first = true;
                    htmlFirstVisibleIsImage(html, htmlFragmentStart(html), bestPos, first);
                    *outImageFirst = first;
                }
                outW = bestW;
                outH = bestH;
                out.swap(best);
                return true;
            }
        }
        return false;
    }

    // —— 富文本剪贴板（HTML Format）：按原始顺序拆成「文字 / 图片」块 ——
    // Office / 网页里一次复制经常是「文字+图片+文字」甚至多张图。以前只取最大的一张图
    // 和整段纯文字，再用一个 imageFirst 布尔猜先后，中间夹图的真实顺序就丢了。
    // 这里用同一个 HTML 片段按文档顺序解析，每张图各自保留，文字块也按位置切开。

    size_t htmlFragmentEnd(const std::string& html)
    {
        const size_t p = html.find("EndFragment:");
        if (p != std::string::npos) {
            size_t i = p + 12;
            size_t v = 0;
            bool any = false;
            while (i < html.size() && html[i] >= '0' && html[i] <= '9') {
                v = v * 10 + static_cast<size_t>(html[i] - '0');
                ++i;
                any = true;
            }
            if (any && v <= html.size()) return v;
        }
        return html.size();
    }

    bool htmlTagDelimiter(char c)
    {
        return c == '>' || c == '/' || std::isspace(static_cast<unsigned char>(c)) != 0;
    }

    // 标签内部可能带引号属性（alt="a>b"），不能只找第一个 '>'。
    size_t htmlTagEnd(const std::string& s, size_t lt, size_t limit)
    {
        char quote = 0;
        const size_t n = (std::min)(s.size(), limit);
        for (size_t i = lt + 1; i < n; ++i) {
            const char c = s[i];
            if (quote) {
                if (c == quote) quote = 0;
                continue;
            }
            if (c == '"' || c == '\'') { quote = c; continue; }
            if (c == '>') return i;
        }
        return n;
    }

    // 取标签名（小写）；closing=true 表示 </tag>。不是合法标签名返回空。
    std::string htmlTagName(const std::string& s, size_t lt, bool& closing)
    {
        closing = false;
        size_t i = lt + 1;
        if (i >= s.size()) return {};
        if (s[i] == '/') { closing = true; ++i; }
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        const size_t start = i;
        while (i < s.size()) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (!(std::isalnum(c) != 0 || c == '-' || c == ':' || c == '_')) break;
            ++i;
        }
        if (i == start) return {};
        std::string name = s.substr(start, i - start);
        for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return name;
    }

    bool htmlBlockTag(const std::string& name)
    {
        static const char* kBlocks[] = { "address", "article", "aside", "blockquote", "dd",
            "div", "dl", "dt", "fieldset", "figcaption", "figure", "footer", "form",
            "h1", "h2", "h3", "h4", "h5", "h6", "header", "hr", "li", "main", "nav",
            "ol", "p", "pre", "section", "table", "tbody", "td", "tfoot", "th", "thead",
            "tr", "ul" };
        for (const char* tag : kBlocks) if (name == tag) return true;
        return false;
    }

    void htmlAppendUtf8Codepoint(std::string& out, unsigned cp)
    {
        if (cp == 0) return;
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        }
        else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
        else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
        else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    // HTML 文字节点：把常见命名实体 / 十进制 / 十六进制实体还原成 UTF-8，其余字节原样保留。
    std::string htmlDecodeEntities(const std::string& in)
    {
        std::string out;
        out.reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            if (in[i] != '&') { out.push_back(in[i]); continue; }
            const size_t semi = in.find(';', i + 1);
            if (semi == std::string::npos || semi - i > 12) { out.push_back('&'); continue; }
            const std::string ent = in.substr(i + 1, semi - i - 1);
            if (ent.empty()) { out.push_back('&'); continue; }
            if (ent[0] == '#') {
                unsigned cp = 0;
                bool ok = ent.size() > 1;
                if (ok && (ent[1] == 'x' || ent[1] == 'X')) {
                    ok = ent.size() > 2;
                    for (size_t k = 2; k < ent.size() && ok; ++k) {
                        const char c = ent[k];
                        int v = -1;
                        if (c >= '0' && c <= '9') v = c - '0';
                        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
                        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
                        if (v < 0 || cp > 0x10FFFF) { ok = false; break; }
                        cp = cp * 16 + static_cast<unsigned>(v);
                    }
                }
                else {
                    for (size_t k = 1; k < ent.size() && ok; ++k) {
                        const char c = ent[k];
                        if (c < '0' || c > '9') { ok = false; break; }
                        cp = cp * 10 + static_cast<unsigned>(c - '0');
                        if (cp > 0x10FFFF) ok = false;
                    }
                }
                if (ok) {
                    if (cp == 160) cp = ' ';
                    htmlAppendUtf8Codepoint(out, cp);
                    i = semi;
                    continue;
                }
            }
            else {
                static const struct { const char* name; unsigned cp; } kEnts[] = {
                    { "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' },
                    { "apos", '\'' }, { "nbsp", ' ' }, { "ldquo", 0x201C },
                    { "rdquo", 0x201D }, { "lsquo", 0x2018 }, { "rsquo", 0x2019 },
                    { "hellip", 0x2026 }, { "mdash", 0x2014 }, { "ndash", 0x2013 },
                    { "middot", 0x00B7 }, { "copy", 0x00A9 }, { "reg", 0x00AE },
                    { "trade", 0x2122 }, { "times", 0x00D7 }, { "divide", 0x00F7 } };
                bool mapped = false;
                for (const auto& e : kEnts) {
                    if (ent == e.name) {
                        htmlAppendUtf8Codepoint(out, e.cp);
                        mapped = true;
                        break;
                    }
                }
                if (mapped) { i = semi; continue; }
            }
            // 不认识的实体原样保留
            out.append(in, i, semi - i + 1);
            i = semi;
        }
        return out;
    }

    std::wstring htmlDecodeToWide(const std::string& in)
    {
        return widenHtmlBytes(htmlDecodeEntities(in));
    }

    std::string htmlAttrValue(const std::string& tag, const char* attrName)
    {
        const size_t n = strlen(attrName);
        if (n == 0 || tag.size() <= n) return {};
        for (size_t i = 1; i + n < tag.size(); ++i) {
            if (!equalsNoCaseAt(tag, i, attrName)) continue;
            if (!htmlTagDelimiter(tag[i - 1])) continue;
            size_t j = i + n;
            while (j < tag.size() && std::isspace(static_cast<unsigned char>(tag[j]))) ++j;
            if (j >= tag.size() || tag[j] != '=') continue;
            ++j;
            while (j < tag.size() && std::isspace(static_cast<unsigned char>(tag[j]))) ++j;
            char quote = 0;
            if (j < tag.size() && (tag[j] == '"' || tag[j] == '\'')) quote = tag[j++];
            const size_t start = j;
            while (j < tag.size()) {
                const char c = tag[j];
                if (quote) { if (c == quote) break; }
                else if (htmlTagDelimiter(c)) break;
                ++j;
            }
            return tag.substr(start, j - start);
        }
        return {};
    }

    // 单个 <img src="...">：data:image/*;base64 解码，或读取本地临时图片文件。
    // 远程 http(s) 地址不访问网络（避免监听线程卡住）。
    bool htmlImageRawToBgra(const std::string& raw, int& outW, int& outH,
        std::vector<BYTE>& out)
    {
        if (raw.empty()) return false;
        if (startsWithNoCase(raw, "data:image/")) {
            const size_t comma = raw.find(',');
            const std::string meta = raw.substr(0, comma == std::string::npos ? raw.size() : comma);
            if (comma == std::string::npos || meta.find(";base64") == std::string::npos)
                return false;
            const std::string b64 = raw.substr(comma + 1);
            std::string bytes;
            bytes.reserve(b64.size() * 3 / 4);
            int acc = 0, bits = 0;
            for (const char c : b64) {
                int v = -1;
                if (c >= 'A' && c <= 'Z') v = c - 'A';
                else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
                else if (c >= '0' && c <= '9') v = c - '0' + 52;
                else if (c == '+') v = 62;
                else if (c == '/') v = 63;
                else if (c == '=') break;
                else continue;
                acc = (acc << 6) | v;
                bits += 6;
                if (bits >= 8) {
                    bits -= 8;
                    bytes.push_back(static_cast<char>((acc >> bits) & 0xFF));
                }
            }
            return imageBytesToBgra(bytes.data(), bytes.size(), outW, outH, out);
        }
        std::wstring path;
        if (!htmlSrcToLocalPath(raw, path)) return false;
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) return false;
        auto [iw, ih, px] = Util::loadImagePixels(path);
        if (iw <= 0 || ih <= 0 || px.empty()) return false;
        outW = iw;
        outH = ih;
        out = std::move(px);
        return true;
    }

    // 按文档顺序解析 HTML 片段，输出文字 / 图片块（图片仍带像素，交给 Setting 落盘）。
    // 纯文字块不是从 CF_UNICODETEXT 切出来的：HTML 里文字节点夹在标签之间，
    // 只有这里按遇见顺序收集，才能准确知道「图片前面 / 后面分别是哪段文字」。
    std::vector<Setting::ClipboardPartInput> parseHtmlClipboardParts(const std::string& html)
    {
        std::vector<Setting::ClipboardPartInput> parts;
        size_t start = htmlFragmentStart(html);
        size_t limit = htmlFragmentEnd(html);
        if (start > html.size()) start = 0;
        if (limit < start || limit > html.size()) limit = html.size();

        auto trimText = [](std::wstring& t) {
            // 去掉每行行尾空格，把 3 个以上连续换行压成最多两个。
            std::wstring out;
            out.reserve(t.size());
            int newlines = 0;
            for (wchar_t ch : t) {
                if (ch == L'\n') {
                    while (!out.empty() && (out.back() == L' ' || out.back() == L'\t')) out.pop_back();
                    if (out.empty()) continue;
                    if (newlines < 2) out.push_back(ch);
                    ++newlines;
                }
                else {
                    out.push_back(ch);
                    newlines = 0;
                }
            }
            const size_t first = out.find_first_not_of(L" \n\t");
            if (first == std::wstring::npos) { t.clear(); return; }
            size_t last = out.find_last_not_of(L" \n\t");
            t = out.substr(first, last - first + 1);
        };

        std::wstring textBuf;
        auto flushText = [&]() {
            trimText(textBuf);
            if (!textBuf.empty()) {
                Setting::ClipboardPartInput p;
                p.image = false;
                p.text = std::move(textBuf);
                parts.push_back(std::move(p));
            }
            textBuf.clear();
        };
        auto lineBreak = [&]() {
            while (!textBuf.empty() && (textBuf.back() == L' ' || textBuf.back() == L'\t'))
                textBuf.pop_back();
            if (!textBuf.empty() && textBuf.back() != L'\n') textBuf.push_back(L'\n');
        };

        size_t i = start;
        while (i < limit) {
            if (html[i] != '<') {
                size_t lt = html.find('<', i);
                if (lt == std::string::npos || lt > limit) lt = limit;
                const std::wstring w = htmlDecodeToWide(html.substr(i, lt - i));
                for (wchar_t ch : w) {
                    if (ch == L'\r') continue;
                    if (ch == L'\n' || ch == L'\t' || ch == L' ' || ch == 0x00A0) {
                        if (!textBuf.empty() && textBuf.back() != L' ' && textBuf.back() != L'\n')
                            textBuf.push_back(L' ');
                    }
                    else {
                        textBuf.push_back(ch);
                    }
                }
                i = lt;
                continue;
            }
            // 注释 / <!DOCTYPE> / <![CDATA[> / <?xml ...?>
            if (i + 3 < limit && html.compare(i, 4, "<!--") == 0) {
                const size_t ce = html.find("-->", i + 4);
                i = (ce == std::string::npos || ce + 3 > limit) ? limit : ce + 3;
                continue;
            }
            if (i + 1 < limit && (html[i + 1] == '!' || html[i + 1] == '?')) {
                const size_t te = html.find('>', i + 2);
                i = (te == std::string::npos || te + 1 > limit) ? limit : te + 1;
                continue;
            }
            bool closing = false;
            const std::string name = htmlTagName(html, i, closing);
            const size_t gt = htmlTagEnd(html, i, limit);
            const size_t after = (gt < limit) ? gt + 1 : limit;
            if (name.empty()) { i = (after > i) ? after : i + 1; continue; }

            if (!closing && (name == "style" || name == "script" || name == "title"
                || name == "xml" || name == "head")) {
                const std::string closeTag = "</" + name;
                const size_t ce = html.find(closeTag, after);
                if (ce == std::string::npos || ce >= limit) { i = limit; break; }
                const size_t cgt = html.find('>', ce + closeTag.size());
                i = (cgt == std::string::npos || cgt + 1 > limit) ? limit : cgt + 1;
                continue;
            }
            if (name == "img") {
                if (!closing) {
                    const std::string tag = html.substr(i, (gt < limit ? gt + 1 : limit) - i);
                    const std::string raw = htmlAttrValue(tag, "src");
                    int iw = 0, ih = 0;
                    std::vector<BYTE> px;
                    if (!raw.empty() && htmlImageRawToBgra(raw, iw, ih, px)
                        && iw >= 16 && ih >= 16 && parts.size() < 64) {
                        flushText();
                        Setting::ClipboardPartInput p;
                        p.image = true;
                        p.width = iw;
                        p.height = ih;
                        p.pixels = std::move(px);
                        parts.push_back(std::move(p));
                    }
                }
                i = after;
                continue;
            }
            if (name == "br" || name == "hr") {
                lineBreak();
                i = after;
                continue;
            }
            if (htmlBlockTag(name)) lineBreak();
            i = after;
        }
        flushText();
        return parts;
    }

    // 读取 HTML 里的全部图片（按原始顺序，文字块也保留）。返回值表示是否至少有一张图。
    bool readHtmlClipboardRich(IDataObject* obj, std::vector<Setting::ClipboardPartInput>& outParts,
        int& outW, int& outH, std::vector<BYTE>& outPixels, bool* outImageFirst)
    {
        static const UINT fmts[] = {
            RegisterClipboardFormatW(L"HTML Format"),
            RegisterClipboardFormatW(L"text/html") };
        for (const UINT fmt : fmts) {
            if (!fmt) continue;
            std::string html;
            if (!withHGlobal(obj, fmt, [&](HGLOBAL h) {
                    if (!h) return false;
                    const char* p = static_cast<const char*>(GlobalLock(h));
                    const SIZE_T n = p ? GlobalSize(h) : 0;
                    if (!p || n == 0) { if (p) GlobalUnlock(h); return false; }
                    html.assign(p, n);
                    GlobalUnlock(h);
                    return true;
                })) continue;

            auto parts = parseHtmlClipboardParts(html);
            int largest = -1;
            long long largestArea = 0;
            for (int k = 0; k < static_cast<int>(parts.size()); ++k) {
                if (!parts[static_cast<size_t>(k)].image) continue;
                const long long area = static_cast<long long>(parts[static_cast<size_t>(k)].width)
                    * parts[static_cast<size_t>(k)].height;
                if (area > largestArea) { largestArea = area; largest = k; }
            }
            if (largest < 0) continue;

            const auto& primary = parts[static_cast<size_t>(largest)];
            outW = primary.width;
            outH = primary.height;
            outPixels = primary.pixels;   // 兼容旧调用：主图另给一份像素
            if (outImageFirst) *outImageFirst = parts.front().image;
            outParts = std::move(parts);
            return true;
        }
        return false;
    }

    // HENHMETAFILE → BGRA（白底）。Word / WPS 复制图文时位图常常只有 EMF。
    bool enhMetaFileToBgra(HENHMETAFILE hemf, int& outW, int& outH, std::vector<BYTE>& out)
    {
        if (!hemf) return false;
        ENHMETAHEADER hdr{};
        if (GetEnhMetaFileHeader(hemf, sizeof(hdr), &hdr) == 0) return false;
        int w = hdr.rclBounds.right - hdr.rclBounds.left;
        int h = hdr.rclBounds.bottom - hdr.rclBounds.top;
        if (w <= 0 || h <= 0) {
            // rclFrame 单位是 0.01mm：按 96 DPI 折算像素
            w = MulDiv(hdr.rclFrame.right - hdr.rclFrame.left, 96, 2540);
            h = MulDiv(hdr.rclFrame.bottom - hdr.rclFrame.top, 96, 2540);
        }
        if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;

        HDC screen = GetDC(nullptr);
        if (!screen) return false;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;   // 负 = 自上而下
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP dib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HDC mem = dib ? CreateCompatibleDC(screen) : nullptr;
        if (!dib || !mem || !bits) {
            if (mem) DeleteDC(mem);
            if (dib) DeleteObject(dib);
            ReleaseDC(nullptr, screen);
            return false;
        }
        HGDIOBJ old = SelectObject(mem, dib);
        const RECT rc{ 0, 0, w, h };
        HBRUSH white = CreateSolidBrush(RGB(255, 255, 255));
        FillRect(mem, &rc, white);
        DeleteObject(white);
        const BOOL played = PlayEnhMetaFile(mem, hemf, &rc);
        GdiFlush();
        SelectObject(mem, old);
        if (played) {
            out.assign(static_cast<const BYTE*>(bits),
                static_cast<const BYTE*>(bits) + (size_t)w * 4u * h);
            for (size_t i = 3; i < out.size(); i += 4) out[i] = 0xFF;
            outW = w;
            outH = h;
        }
        DeleteObject(dib);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        return played != 0;
    }

    bool emfBitsToBgra(const void* data, SIZE_T size, int& outW, int& outH,
        std::vector<BYTE>& out)
    {
        if (!data || size < sizeof(ENHMETAHEADER) || size > 0xFFFFFFFFull) return false;
        HENHMETAFILE hemf = SetEnhMetaFileBits((UINT)size, static_cast<const BYTE*>(data));
        if (!hemf) return false;
        const bool ok = enhMetaFileToBgra(hemf, outW, outH, out);
        DeleteEnhMetaFile(hemf);
        return ok;
    }

    bool readMetafileClipboardImage(IDataObject* obj, int& outW, int& outH,
        std::vector<BYTE>& out)
    {
        // 首选 TYMED_ENHMF：直接拿到 HENHMETAFILE
        {
            STGMEDIUM stm{};
            if (oleGetData(obj, CF_ENHMETAFILE, TYMED_ENHMF, stm)) {
                const bool ok = stm.hEnhMetaFile
                    && enhMetaFileToBgra(stm.hEnhMetaFile, outW, outH, out);
                ReleaseStgMedium(&stm);
                if (ok) return true;
            }
        }
        // 有些数据对象把 EMF 放在 HGLOBAL / IStream 里（EMF 字节序列）
        return withHGlobal(obj, CF_ENHMETAFILE, [&](HGLOBAL h) {
            if (!h) return false;
            void* p = GlobalLock(h);
            if (!p) return false;
            const bool ok = emfBitsToBgra(p, GlobalSize(h), outW, outH, out);
            GlobalUnlock(h);
            return ok;
        });
    }

    // 厂商自定义图片格式兜底：WPS 的 Kingsoft Image Data = 20 字节头 + JPEG
    bool readVendorClipboardImage(IDataObject* obj, int& outW, int& outH,
        std::vector<BYTE>& out)
    {
        static const UINT cfKingsoft = RegisterClipboardFormatW(L"Kingsoft Image Data");
        if (!cfKingsoft) return false;
        return withHGlobal(obj, cfKingsoft, [&](HGLOBAL h) {
            if (!h) return false;
            const BYTE* p = static_cast<const BYTE*>(GlobalLock(h));
            if (!p) return false;
            const SIZE_T n = GlobalSize(h);
            bool ok = false;
            for (SIZE_T i = 0; !ok && i + 3 < n; ++i) {
                if ((p[i] == 0xFF && p[i + 1] == 0xD8 && p[i + 2] == 0xFF)
                    || (p[i] == 0x89 && p[i + 1] == 'P' && p[i + 2] == 'N' && p[i + 3] == 'G'))
                    ok = imageBytesToBgra(p + i, n - i, outW, outH, out);
            }
            GlobalUnlock(h);
            return ok;
        });
    }

    struct ClipboardSnapshot
    {
        std::vector<std::wstring> files;
        std::wstring text;
        std::vector<BYTE> pixels;
        int width{ 0 }, height{ 0 };
        bool hasFiles{ false }, hasText{ false }, hasImage{ false };
        bool imageFirst{ true };   // 原始 HTML 里图片在文字前（无 HTML 时按图片在前）
        // HTML 里按真实顺序解析出的文字 / 图片块（仅当其中有图片时非空）。
        std::vector<Setting::ClipboardPartInput> parts;
    };

    // 一次复制里可能混着磁盘文件和「此电脑」这类 Shell 命名空间项。后者无法作为
    // 普通 CF_HDROP 写回，入库前统一剔除；调用方据返回结果决定是否提示。
    std::vector<std::wstring> supportedClipboardFiles(const std::vector<std::wstring>& files)
    {
        std::vector<std::wstring> out;
        out.reserve(files.size());
        for (const auto& path : files) {
            if (Util::isSupportedClipboardFile(path)) out.push_back(path);
        }
        return out;
    }

    // 通过 OLE 数据对象读取，避免在读取期间独占系统剪贴板。
    bool readClipboardOle(ClipboardSnapshot& out)
    {
        Microsoft::WRL::ComPtr<IDataObject> obj;
        if (FAILED(OleGetClipboard(obj.GetAddressOf())) || !obj) return false;

        out.hasFiles = withHGlobal(obj.Get(), CF_HDROP, [&](HGLOBAL h) {
            HDROP drop = static_cast<HDROP>(h);
            const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                if (len == 0) continue;
                std::wstring path(len, L'\0');
                if (DragQueryFileW(drop, i, path.data(), len + 1) == 0) continue;
                out.files.push_back(std::move(path));
            }
            return !out.files.empty();
        });

        if (!out.hasFiles) {
            out.hasText = withHGlobal(obj.Get(), CF_UNICODETEXT, [&](HGLOBAL h) {
                if (const auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
                    out.text = p;
                    GlobalUnlock(h);
                }
                return !out.text.empty();
            });
            if (!out.hasText) {
                out.hasText = withHGlobal(obj.Get(), CF_TEXT, [&](HGLOBAL h) {
                    if (const auto* p = static_cast<const char*>(GlobalLock(h))) {
                        const int len = MultiByteToWideChar(CP_ACP, 0, p, -1, nullptr, 0);
                        if (len > 1) {
                            out.text.resize((size_t)len - 1);
                            MultiByteToWideChar(CP_ACP, 0, p, -1, out.text.data(), len);
                        }
                        GlobalUnlock(h);
                    }
                    return !out.text.empty();
                });
            }
        }

        // 图片**不因为同时有文字就不读**：Office / 网页 / 聊天工具复制一段内容时常常同时放
        // 文字和位图，以前这里一看到文字就跳过图片，历史里能粘字却粘不出图。
        // 读不到对应的剪贴板格式会立刻返回 false，纯文字复制不会为此多付代价。
        if (!out.hasFiles) {
            static const UINT pngFmt = RegisterClipboardFormatW(L"PNG");
            // 富文本（WPS / Word / Excel）选中文字 + 图片复制时，位图格式往往只给整段选区的
            // EMF（文字也画在里面），真正的图片对象在 HTML Format 引用的本地临时文件里。
            // 有文字时先取 HTML 里的图，缩略图/「只复制图片」拿到的才是图片本身，不夹正文。
            if (!out.hasImage && out.hasText)
                out.hasImage = readHtmlClipboardRich(obj.Get(), out.parts, out.width, out.height,
                    out.pixels, &out.imageFirst);
            if (!out.hasImage && pngFmt)
                out.hasImage = withHGlobal(obj.Get(), pngFmt,
                    [&](HGLOBAL h) { return pngToBgra(h, out.width, out.height, out.pixels); });
            if (!out.hasImage)
                out.hasImage = withHGlobal(obj.Get(), CF_DIBV5,
                    [&](HGLOBAL h) { return dibToBgra(h, out.width, out.height, out.pixels); });
            if (!out.hasImage)
                out.hasImage = withHGlobal(obj.Get(), CF_DIB,
                    [&](HGLOBAL h) { return dibToBgra(h, out.width, out.height, out.pixels); });
            if (!out.hasImage) {
                STGMEDIUM stm{};
                if (oleGetData(obj.Get(), CF_BITMAP, TYMED_GDI, stm)) {
                    out.hasImage = hbitmapToBgra(stm.hBitmap, out.width, out.height, out.pixels);
                    ReleaseStgMedium(&stm);
                }
            }
            if (!out.hasImage)
                out.hasImage = readHtmlClipboardImage(obj.Get(), out.width, out.height, out.pixels,
                    &out.imageFirst);
            if (!out.hasImage)
                out.hasImage = readMetafileClipboardImage(obj.Get(), out.width, out.height, out.pixels);
            if (!out.hasImage)
                out.hasImage = readVendorClipboardImage(obj.Get(), out.width, out.height, out.pixels);
        }

        return out.hasFiles || out.hasText || out.hasImage;
    }

    // 采集流程：WM_CLIPBOARDUPDATE -> 300ms 去抖 -> 固定 STA 工作线程 OLE 读取/解码
    // -> 序号校验 -> 回 UI 线程写历史。OLE 与剪贴板数据对象只在工作线程使用，
    // 剪贴板所有者（浏览器/微信/办公软件）暂时不响应时只阻塞工作线程，不阻塞 UI。
    // 来源窗口身份要在「通知到达的那一刻」就取好：拖延 300ms 再问 GetClipboardOwner，
    // 窗口可能已销毁/前台已切换，黑名单就会认错来源。前台窗口和剪贴板所有者都收：
    // 前台是复制动作发生的地方，所有者则在后台窗口写剪贴板（浏览器 / 办公软件）时补位。
    struct ClipboardSource {
        std::vector<Util::WindowIdentity> windows;
        std::wstring imagePath;   // 来源进程 exe（首个有身份的窗口，取应用图标用）
    };
    ClipboardSource g_clipSource;
    bool g_clipSourceTaken{ false };   // 已按本次剪贴板变化取过来源（空也算取过）

    void takeClipboardSourceSnapshot()
    {
        g_clipSource.windows.clear();
        g_clipSource.imagePath.clear();
        g_clipSourceTaken = true;
        // 本程序自己写剪贴板（复制图片/文件到剪贴板）：不是用户从别的软件复制，
        // 不能因为当时前台恰好是黑名单里的软件就把这次写入也吞掉。
        if (HWND owner = GetClipboardOwner()) {
            DWORD ownerPid = 0;
            GetWindowThreadProcessId(owner, &ownerPid);
            if (ownerPid == GetCurrentProcessId()) return;
        }
        auto add = [](HWND hwnd) {
            if (!hwnd) return;
            Util::WindowIdentity info = Util::windowIdentity(hwnd);
            if (info.title.empty() && info.process.empty()) return;
            if (g_clipSource.imagePath.empty() && !info.imagePath.empty())
                g_clipSource.imagePath = info.imagePath;
            for (const auto& w : g_clipSource.windows) {
                if (_wcsicmp(w.title.c_str(), info.title.c_str()) == 0
                    && _wcsicmp(w.process.c_str(), info.process.c_str()) == 0) return;
            }
            g_clipSource.windows.push_back(std::move(info));
        };
        add(GetForegroundWindow());
        add(GetClipboardOwner());
    }

    struct ClipboardReadRequest {
        DWORD seq{ 0 };
        ClipboardSource source;
        ULONGLONG notifyTick{ 0 };
        ULONGLONG submitTick{ 0 };
    };
    struct ClipboardReadResult {
        DWORD seq{ 0 };
        ClipboardSnapshot snap;
        ClipboardSource source;
        bool read{ false };
        ULONGLONG notifyTick{ 0 };
        ULONGLONG submitTick{ 0 };
        ULONGLONG readStartTick{ 0 };
        ULONGLONG readEndTick{ 0 };
    };

    // 单槽任务邮箱：工作线程正忙时只保留最新一次请求，旧的被覆盖，避免积压后补录旧剪贴板。
    std::mutex g_clipWorkerMutex;
    std::condition_variable g_clipWorkerCv;
    std::thread g_clipWorkerThread;
    ClipboardReadRequest g_clipWorkerRequest;
    bool g_clipWorkerHasRequest{ false };
    bool g_clipWorkerStop{ false };
    DWORD g_clipRequestedSeq{ 0 };   // 仅 UI 线程读写：已交给工作线程/等待入库的序号

    void applyClipboardCapture(ClipboardReadResult result)
    {
        auto* s = Setting::get();
        if (!s || !g_clipWnd) return;
        if (result.seq != g_clipRequestedSeq) return;   // 已有更新的请求，旧结果作废
        const ULONGLONG tApplyStart = GetTickCount64();
        // 读取期间内容又变了：本次快照作废，交给下一次通知。
        if (GetClipboardSequenceNumber() != result.seq) return;
        g_lastClipSeq = result.seq;
        if (!result.read) return;

        ClipboardSnapshot& snap = result.snap;
        ClipboardSource& source = result.source;
        // 本软件自己刚放到剪贴板上的图（完成截图 / 长截图 / 贴图复制等）：这类图已经跟着
        // 落盘文件进了历史，不能再在剪贴板历史里重复记一条。这里按像素指纹认，
        // 不只看序列号 —— 第三方程序（输入法 / 剪贴板工具）重写剪贴板会让序列号变化。
        if (snap.hasImage && !snap.hasFiles && !snap.hasText
            && s->isOwnClipboardImage(snap.width, snap.height, snap.pixels))
            return;

        // 来源窗口在剪切板黑名单里：这次复制不写入历史。
        // 标题和任务管理器里的进程名任一命中都算：标题会随内容变化，进程名是稳定的。
        const bool blocked = std::any_of(source.windows.begin(), source.windows.end(),
            [s](const Util::WindowIdentity& w) {
                return s->isWindowBlacklisted(w.title, w.process, w.description);
            });
        if (blocked) return;

        if (snap.hasFiles) {
            const auto supported = supportedClipboardFiles(snap.files);
            if (supported.empty()) {
                // 整次复制都是不支持的虚拟项：不写历史，只弹一次错误提示。
                if (clipProbeEnabled()) {
                    RunLog::info(wfmt(L"clip-probe: seq=%lu kind=files-unsupported count=%llu",
                        (unsigned long)result.seq, (unsigned long long)snap.files.size()));
                }
                HotkeyToast::notifyText(Lang::get(L"clip.unsupportedFileType"), false);
                return;
            }
            if (supported.size() != snap.files.size()) {
                // 混合复制：静默丢弃不支持项，其余照常写入历史，不打扰用户。
                if (clipProbeEnabled()) {
                    RunLog::info(wfmt(L"clip-probe: seq=%lu kind=files kept=%llu skipped=%llu",
                        (unsigned long)result.seq, (unsigned long long)supported.size(),
                        (unsigned long long)(snap.files.size() - supported.size())));
                }
            }
            s->addClipboardFiles(supported, source.imagePath);
        }
        // 文字与图片同时存在（Office 表格、网页、聊天工具常见）：合成**一条**记录，
        // 卡片上带缩略图 —— 点缩略图复制图、点正文复制文字、点卡片其余部分两者一起复制。
        // 太小的位图（1×1、图标装饰）不参与合成，免得纯文本复制的历史里塞满碎图。
        else if (snap.hasText && snap.hasImage
            && snap.width >= 16 && snap.height >= 16
            && !s->isOwnClipboardImage(snap.width, snap.height, snap.pixels)) {
            // HTML 已经按真实顺序拆好「文字 / 图片」块；旧格式（只有位图 + 纯文字、
            // 没有可用 HTML）仍按 imageFirst 退化成两块。
            std::vector<Setting::ClipboardPartInput> parts = std::move(snap.parts);
            if (parts.empty()) {
                Setting::ClipboardPartInput img;
                img.image = true;
                img.width = snap.width;
                img.height = snap.height;
                img.pixels = std::move(snap.pixels);
                Setting::ClipboardPartInput txt;
                txt.text = snap.text;
                if (snap.imageFirst) { parts.push_back(std::move(img)); parts.push_back(std::move(txt)); }
                else { parts.push_back(std::move(txt)); parts.push_back(std::move(img)); }
            }
            s->addClipboardRich(snap.text, parts, source.imagePath);
        }
        else {
            if (snap.hasText) s->addClipboardText(snap.text, true, source.imagePath);
            const bool ownImage = snap.hasImage && s->isOwnClipboardImage(snap.width, snap.height, snap.pixels);
            if (snap.hasImage && !ownImage && snap.width >= 16 && snap.height >= 16)
                s->addClipboardImage(snap.width, snap.height, snap.pixels, source.imagePath);
        }
        // 新内容已写入历史（同内容会挪到最前）：通知开着的剪切板浮层即时重载列表。
        // 面板自己的复制 / 改标签 / 置顶 / 删除也会写库，但界面已经局部更新过，不在这里通知。
        s->clipboardContentAdded();
        const ULONGLONG tApplyEnd = GetTickCount64();
        if (clipProbeEnabled()) {
            const wchar_t* kind = snap.hasFiles ? L"files"
                : (snap.hasText && snap.hasImage ? L"rich" : (snap.hasImage ? L"image" : L"text"));
            RunLog::info(wfmt(L"clip-probe: path=sta seq=%lu kind=%s textLen=%llu imageW=%d imageH=%d "
                L"notifyToSubmitMs=%llu queueWaitMs=%llu readMs=%llu handoffMs=%llu writeMs=%llu totalMs=%llu",
                (unsigned long)result.seq, kind,
                (unsigned long long)snap.text.size(), snap.width, snap.height,
                (unsigned long long)(result.submitTick - result.notifyTick),
                (unsigned long long)(result.readStartTick - result.submitTick),
                (unsigned long long)(result.readEndTick - result.readStartTick),
                (unsigned long long)(tApplyStart - result.readEndTick),
                (unsigned long long)(tApplyEnd - tApplyStart),
                (unsigned long long)(tApplyEnd - result.notifyTick)));
        }
    }

    void clipboardOleWorkerLoop()
    {
        const HRESULT oleHr = OleInitialize(nullptr);
        if (FAILED(oleHr)) {
            RunLog::warn(wfmt(L"clipboard: STA worker OleInitialize failed hr=0x%08X",
                static_cast<unsigned int>(oleHr)));
        }
        for (;;) {
            ClipboardReadRequest req;
            {
                std::unique_lock<std::mutex> lock(g_clipWorkerMutex);
                g_clipWorkerCv.wait(lock, [] {
                    return g_clipWorkerStop || g_clipWorkerHasRequest;
                });
                if (g_clipWorkerStop) break;
                req = std::move(g_clipWorkerRequest);
                g_clipWorkerHasRequest = false;
            }
            ClipboardReadResult result;
            result.seq = req.seq;
            result.source = std::move(req.source);
            result.notifyTick = req.notifyTick;
            result.submitTick = req.submitTick;
            result.readStartTick = GetTickCount64();
            if (SUCCEEDED(oleHr)) result.read = readClipboardOle(result.snap);
            result.readEndTick = GetTickCount64();
            // 只有纯数据回 UI；OLE 接口/数据对象不跨线程释放，全部在进入循环前已释放。
            if (auto* app = Ling::App::get())
                app->dq.TryEnqueue([r = std::move(result)]() mutable {
                    applyClipboardCapture(std::move(r));
                });
        }
        if (SUCCEEDED(oleHr)) OleUninitialize();
    }

    void startClipboardOleWorker()
    {
        if (g_clipWorkerThread.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(g_clipWorkerMutex);
            g_clipWorkerStop = false;
            g_clipWorkerHasRequest = false;
            g_clipWorkerRequest = ClipboardReadRequest{};
        }
        g_clipRequestedSeq = 0;
        g_clipSourceTaken = false;
        g_clipWorkerThread = std::thread(clipboardOleWorkerLoop);
    }

    void stopClipboardOleWorker()
    {
        {
            std::lock_guard<std::mutex> lock(g_clipWorkerMutex);
            g_clipWorkerStop = true;
            g_clipWorkerHasRequest = false;
            g_clipWorkerRequest = ClipboardReadRequest{};
        }
        g_clipWorkerCv.notify_all();
        if (g_clipWorkerThread.joinable()) g_clipWorkerThread.join();
        g_clipRequestedSeq = 0;
        g_clipSourceTaken = false;
    }

    // 300ms 去抖结束：只把序号和已经取好的来源快照交给 STA 工作线程，然后立即返回。
    void requestClipboardCapture()
    {
        auto* s = Setting::get();
        if (!s || !g_clipWnd || !g_clipWorkerThread.joinable()) return;
        const DWORD seq = GetClipboardSequenceNumber();
        if (seq == 0 || seq == g_lastClipSeq || seq == g_clipRequestedSeq) return;
		if (!g_clipSourceTaken) takeClipboardSourceSnapshot();   // 轮询路径的后备处理
        ClipboardReadRequest req;
        req.seq = seq;
        req.source = std::move(g_clipSource);
        req.notifyTick = g_clipProbeNotifyTick;
        req.submitTick = GetTickCount64();
        g_clipSourceTaken = false;
        g_clipRequestedSeq = seq;
        {
            std::lock_guard<std::mutex> lock(g_clipWorkerMutex);
            g_clipWorkerRequest = std::move(req);
            g_clipWorkerHasRequest = true;
        }
        g_clipWorkerCv.notify_one();
    }

    // 资源管理器选区含不受支持的 Shell 项时，它自己的复制命令不会更新剪贴板。
    // 已观察到的候选选区在这里收尾：系统若已经写入（序号变了）就交给正常剪贴板捕获；
    // 否则只复制/记录支持项，全部不支持时只弹提示。
    void applyExplorerCopyAttempt()
    {
        auto* s = Setting::get();
        if (!s) return;
        if (GetClipboardSequenceNumber() != g_explorerCopyAttempt.clipboardSeq) return;
        if (g_explorerCopyAttempt.unsupported == 0) return;
        if (g_explorerCopyAttempt.supported.empty()) {
            RunLog::info(wfmt(L"clipboard: explorer selection all unsupported (%llu item(s))",
                (unsigned long long)g_explorerCopyAttempt.unsupported));
            HotkeyToast::notifyText(Lang::get(L"clip.unsupportedFileType"), false);
            return;
        }
        std::vector<std::wstring> files = std::move(g_explorerCopyAttempt.supported);
        if (!Util::addFilesToClipboard(files)) {
            RunLog::warn(L"clipboard: explorer selection fallback could not write clipboard");
            return;
        }
        s->addClipboardFiles(files, g_explorerCopyAttempt.sourceApp);
        s->clipboardContentAdded();
        RunLog::info(wfmt(L"clipboard: explorer selection kept=%llu skipped=%llu",
            (unsigned long long)files.size(),
            (unsigned long long)g_explorerCopyAttempt.unsupported));
        g_explorerCopyAttempt.sourceApp.clear();
    }

    LRESULT CALLBACK clipboardWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_CLIPBOARDUPDATE) {
            if (clipProbeEnabled()) g_clipProbeNotifyTick = GetTickCount64();
            // 先把来源窗口定下来（此刻前台/所有者还是复制它的那个软件），再延迟读取。
            takeClipboardSourceSnapshot();
            SetTimer(hwnd, kClipDebounceTimer, kClipDebounceMs, nullptr);
            return 0;
        }
        if (msg == WM_TIMER && wp == kClipDebounceTimer) {
            KillTimer(hwnd, kClipDebounceTimer);
            requestClipboardCapture();
            return 0;
        }
        if (msg == WM_TIMER && wp == kClipPollTimer) {
            // 轮询只发现变化，读取仍走延迟路径。
            const DWORD currentSeq = GetClipboardSequenceNumber();
            if (currentSeq != g_lastClipSeq && currentSeq != g_clipRequestedSeq) {
                if (clipProbeEnabled()) g_clipProbeNotifyTick = GetTickCount64();
                takeClipboardSourceSnapshot();
                SetTimer(hwnd, kClipDebounceTimer, kClipDebounceMs, nullptr);
            }
            return 0;
        }
        if (msg == WM_TIMER && wp == kExplorerCopyTimer) {
            KillTimer(hwnd, kExplorerCopyTimer);
            if (g_explorerCopyAttempt.pending) {
                g_explorerCopyAttempt.pending = false;
                applyExplorerCopyAttempt();
            }
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void installClipboardWatch()
    {
        if (g_clipWnd) return;
        WNDCLASSEXW wc{ sizeof(WNDCLASSEXW) };
        wc.lpfnWndProc = clipboardWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kClipWndClass;
        if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;
        // 普通隐藏窗（不显示）：只有顶层窗才稳定收到 WM_CLIPBOARDUPDATE
        g_clipWnd = CreateWindowExW(0, kClipWndClass, L"", WS_OVERLAPPED,
            0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
        if (g_clipWnd) {
            AddClipboardFormatListener(g_clipWnd);
            // 兜底轮询（1s）：WM_CLIPBOARDUPDATE 偶发收不到时也能接住
            SetTimer(g_clipWnd, kClipPollTimer, kClipPollMs, nullptr);
            // 启动时不读当前剪贴板，只记序列号
            g_lastClipSeq = GetClipboardSequenceNumber();
            startClipboardOleWorker();
        }
    }

    void uninstallClipboardWatch()
    {
        if (g_clipWnd) {
            KillTimer(g_clipWnd, kClipPollTimer);
            KillTimer(g_clipWnd, kClipDebounceTimer);
            KillTimer(g_clipWnd, kExplorerCopyTimer);
            RemoveClipboardFormatListener(g_clipWnd);
            DestroyWindow(g_clipWnd);
            g_clipWnd = nullptr;
            UnregisterClassW(kClipWndClass, GetModuleHandleW(nullptr));
        }
        g_explorerCopyAttempt.pending = false;
        g_explorerCopyAttempt.supported.clear();
        g_explorerCopyAttempt.sourceApp.clear();
        stopClipboardOleWorker();
    }
}

namespace {
    struct DeferredMaintenanceState
    {
        std::atomic<bool> active{ false };
        bool timerPending{ false };
        size_t index{ 0 };
        ULONGLONG startedTick{ 0 };
    };
    DeferredMaintenanceState g_deferredMaint;
}

void Setting::init()
{
    RunLog::info(L"settings: init begin");
    const ULONGLONG initTick = GetTickCount64();
    ULONGLONG lastTick = initTick;
    auto step = [&lastTick](const wchar_t* name) {
        const ULONGLONG now = GetTickCount64();
        RunLog::info(wfmt(L"settings: %s (+%llu ms)", name,
            (unsigned long long)(now - lastTick)));
        lastTick = now;
    };

    auto ptr = new Setting();
    setting.reset(ptr);
    step(L"construct");
    {
        std::error_code ec;
        const auto cfgSize = std::filesystem::file_size(ptr->configPath, ec);
        RunLog::info(wfmt(L"settings: config=%s (%llu bytes) data=%s",
            ptr->configPath.wstring().c_str(),
            ec ? 0ull : (unsigned long long)cfgSize,
            ptr->dataPath.wstring().c_str()));
        RunLog::info(wfmt(L"settings: clipboardEncrypt=%d historyRetention=%d clipboardRetention=%d",
            ptr->getClipboardEncrypt() ? 1 : 0,
            ptr->getHistoryRetentionDays(), ptr->getClipboardRetentionDays()));
    }
    step(L"header");
    // 旧配置的顶层节可能不是对象；进入业务代码前统一归一化。
    setting->normalizeConfigSections();
    step(L"normalize");
    // 「记住浮窗尺寸」关闭时不该留下尺寸记录：清掉旧版关闭开关时没清理的残留。
    if (!setting->getRememberFloatSize() && setting->forgetFloatSizeKeys())
        setting->save();
    step(L"float-size");
    // 缓存目录允许用户自定义（文件输出 → 保存路径 → 缓存文件路径），没设置就用默认。
    setting->cachePath = setting->resolveCachePath();
    step(L"cache-path");
    // 将旧版本分散在 config.json、clipboard.json、history.json、state.json 中的本机数据
    // 迁移到 local.json。此后本机数据只写入 local.json，用户设置只写入 config.json。
    // 托盘的自启接管/热键读取都依赖 local.json 状态，这一步保留在核心初始化里。
    setting->migrateLocalDataToFile();
    step(L"migrate-local");
    // 独立存储开关开着、但 local.fow 还不存在（刚打开 / 上次迁移失败 / 换机后拿回配置）：
    // 启动时补一次迁移。放在缓存目录迁移之前，后面读剪切板就直接走 .fow。
    {
        std::error_code ec;
        if (setting->getClipboardEncrypt()
            && !std::filesystem::exists(setting->getClipboardStorePath(), ec))
        {
            std::wstring error;
            if (!setting->moveClipboardStore(true, error))
                OutputDebugStringW((L"[SnowAir] clipboard encrypt migration failed: " + error + L"\n").c_str());
        }
    }
    step(L"encrypt-migrate");
    // 旧缓存目录搬迁、孤儿缩略图清理、过期历史/剪贴板清理、去重、旧配置键清理、配置备份
    // 都不影响托盘/热键/剪贴板监听就绪，移到 App 就绪后的事件循环分步执行
    // （见 startDeferredMaintenance）——冷盘上它们往往占掉启动耗时的大头。
    installClipboardWatch();
    step(L"clipboard-watch");
    RunLog::info(wfmt(L"settings: init done (+%llu ms)",
        (unsigned long long)(GetTickCount64() - initTick)));
}

void Setting::scheduleDeferredMaintenance(DWORD delayMs)
{
    if (!g_deferredMaint.active.load(std::memory_order_acquire)) return;
    if (g_deferredMaint.timerPending) return;
    g_deferredMaint.timerPending = true;
    SetTimer(nullptr, 0, delayMs, +[](HWND, UINT, UINT_PTR id, DWORD) {
        KillTimer(nullptr, id);
        g_deferredMaint.timerPending = false;
        Setting::runDeferredMaintenanceStep();
    });
}

void Setting::startDeferredMaintenance()
{
    if (!setting) return;
    if (g_deferredMaint.active.exchange(true, std::memory_order_acq_rel)) return;
    g_deferredMaint.index = 0;
    g_deferredMaint.startedTick = GetTickCount64();
    RunLog::info(L"settings: deferred maintenance scheduled");
    scheduleDeferredMaintenance(1500);
}

void Setting::stopDeferredMaintenance()
{
    g_deferredMaint.active.store(false, std::memory_order_release);
}

void Setting::runDeferredMaintenanceStep()
{
    if (!g_deferredMaint.active.load(std::memory_order_acquire)) return;
    auto* st = Setting::get();
    if (!st) {
        g_deferredMaint.active.store(false, std::memory_order_release);
        return;
    }
    // 用户已经在截图/录屏/长截图/演示会话里时先让路：维护任务不抢首次操作的 UI 线程。
    if (WinCap::get()) {
        scheduleDeferredMaintenance(800);
        return;
    }
    struct Step { const wchar_t* name; void (Setting::*fn)(); };
    static const Step steps[]{
        { L"config-backup", &Setting::backupConfigFile },
        { L"cache-dirs", &Setting::migrateCacheDirs },
        { L"orphan-thumbs", &Setting::pruneOrphanThumbCache },
        { L"expired-history", &Setting::pruneExpiredHistory },
        { L"purge-ai-settings", &Setting::purgeRemovedAiSettings },
        { L"purge-legacy-keys", &Setting::purgeLegacyShortcutKeys },
        { L"dedupe-clipboard", &Setting::dedupeClipboardItems },
        { L"expired-clipboard", &Setting::pruneExpiredClipboard },
    };
    constexpr size_t kStepCount = sizeof(steps) / sizeof(steps[0]);
    const Step& step = steps[g_deferredMaint.index++];
    const ULONGLONG stepTick = GetTickCount64();
    try {
        (st->*(step.fn))();
        RunLog::info(wfmt(L"settings: deferred %s (+%llu ms)", step.name,
            (unsigned long long)(GetTickCount64() - stepTick)));
    }
    catch (const winrt::hresult_error& e) {
        RunLog::warn(wfmt(L"settings: deferred %s failed hr=0x%08X", step.name,
            (unsigned)e.code()));
    }
    catch (const std::exception&) {
        RunLog::warn(std::wstring(L"settings: deferred ") + step.name + L" failed");
    }
    catch (...) {
        RunLog::warn(std::wstring(L"settings: deferred ") + step.name + L" failed");
    }
    if (g_deferredMaint.index >= kStepCount) {
        g_deferredMaint.active.store(false, std::memory_order_release);
        RunLog::info(wfmt(L"settings: deferred maintenance done (+%llu ms)",
            (unsigned long long)(GetTickCount64() - g_deferredMaint.startedTick)));
    } else {
        scheduleDeferredMaintenance(40);
    }
}

void Setting::dispose()
{
    // 先停掉图片自动识别后台线程，避免它在数据库关闭后还来写 searchTags。
    ClipboardOcr::instance().dispose();
    HotkeyHook::setCopyAttemptObserver({});
    uninstallClipboardWatch();
    if (setting) setting->cancelCaptureDelay();   // 退出后不再迟弹区域截图
    if (setting) setting->closeClipboardDb();   // checkout WAL，退出后只剩单个 clipboard.db
    setting.reset();
}

void Setting::initMinimal()
{
    if (setting) return;
    setting.reset(new Setting(true));
}

void Setting::disposeMinimal()
{
    setting.reset();
}

Setting* Setting::get()
{
    return setting.get();
}

std::filesystem::path Setting::getDataPath()
{
    return dataPath; //复制一份路径对象，不允许就地修改
}

// 「关于」页导出：把内存中的当前配置（含本次运行改过、还没落盘的值）写到用户选的文件
bool Setting::exportConfigTo(const std::filesystem::path& path)
{
    if (path.empty()) return false;
    return writeConfigAtomic(path, std::wstring{ configObj.Stringify() });
}

// 「关于」页导入：选中的文件必须是可解析的配置对象。
// 覆盖配置文件后把本次运行切成只读，否则内存里的旧配置会在下一次 save() 时把刚导入的内容冲掉。
bool Setting::importConfigFrom(const std::filesystem::path& path)
{
    if (path.empty() || configPath.empty()) return false;
    std::wstring text;
    if (!readConfigContent(path, text) || isBlankConfig(text)) return false;
    JsonObject parsed{ nullptr };
    if (!JsonObject::TryParse(text, parsed)) return false;
    backupConfigFile();
    if (!writeConfigAtomic(configPath, text)) return false;
    configReadOnly = true;
    return true;
}

std::wstring Setting::getPluginDir()
{
    auto common = configObj.GetNamedObject(L"common", nullptr);
    if (!common) return L"";
    return std::wstring{ common.GetNamedString(L"pluginDir", L"") };
}

void Setting::setPluginDir(const std::wstring& dir)
{
    auto common = configObj.GetNamedObject(L"common", nullptr);
    if (!common) {
        common = JsonObject();
        configObj.SetNamedValue(L"common", common);
    }
    common.SetNamedValue(L"pluginDir", JsonValue::CreateStringValue(dir));
    save();
}

const JsonObject Setting::getConfigObj()
{
    return configObj;
}

void Setting::setShortcutKey(const std::wstring& type, const std::vector<std::wstring>& keys)
{
    std::wstring str;
    for (size_t i = 0; i < keys.size(); i++)
    {
        str += L"+" + keys[i];
    }
    str.erase(0,1);
    // 配置里还没有 shortcutKey 对象时（首次设置热键）要先建出来：GetNamedObject 的单参
    // 重载在缺键时会抛 hresult_error，异常会穿透 DispatcherQueue 回调导致进程被杀。
    auto shortcutKey = configObj.GetNamedObject(L"shortcutKey", nullptr);
    if (!shortcutKey) {
        shortcutKey = JsonObject();
        configObj.SetNamedValue(L"shortcutKey", shortcutKey);
    }
    shortcutKey.SetNamedValue(type, JsonValue::CreateStringValue(str));
    save();
    // 改的是哪一行就整体重注册 —— 现在设置页里已实现的行全都真注册了
    if (isGlobalHotkeyId(type)) applyHotkeys();
}

std::wstring Setting::getShortcutKey(const std::wstring& type)
{
    // 一律使用带默认值的重载：启动时 ensureDefaults 已补齐，此处只是避免运行期
    // 意外（配置被外部改动、问了个没配过的 type）变成一次崩溃
    auto obj = configObj.GetNamedObject(L"shortcutKey", nullptr);
    // 配置里"有这一行"就以它为准 —— 包括用户按 Backspace/Delete 清空后写进去的空串，
    // 空串 = 不绑定。只有从来没写过的行才回落到内置默认键位，
    // 否则"清空 capture"会被误当成"没配过"，又变回 F1，清空就永远清不掉。
    if (obj && obj.HasKey(type)
        && obj.GetNamedValue(type).ValueType() == JsonValueType::String) {
        return std::wstring{ obj.GetNamedString(type, L"") };
    }
    return defaultShortcutOf(type);
}

std::vector<std::wstring> Setting::getGlobalShortcutKeys()
{
    std::vector<std::wstring> out;
    for (const auto& hk : kHotkeys) {
        auto chord = getShortcutKey(hk.id);
        if (!chord.empty()) out.push_back(std::move(chord));
    }
    return out;
}

// 「全局热键」页的恢复默认：清空整个 shortcutKey 对象。
// 清空后 getShortcutKey 会逐条回落到内置默认表（capture=F1 / record=F2 / fullscreen_canvas=F3 /
// open_clipboard=Alt+V / quick_translate=Alt+C，其余默认不绑）。保留空对象而不是删掉这个键 —— setShortcutKey 取它时不做"缺键"兜底。
void Setting::restoreShortcutKeyDefaults()
{
    configObj.SetNamedValue(L"shortcutKey", JsonObject{});
    save();
    applyHotkeys();
}

// 没有任何键位覆盖项 = 仍是出厂键位。单行清空（Backspace/Delete）也会写进配置对象，
// 所以只要对象非空就说明用户改过，此时「恢复默认」才可点。
bool Setting::shortcutKeyAtDefaults()
{
    auto obj = configObj.GetNamedObject(L"shortcutKey", nullptr);
    return !obj || obj.Size() == 0;
}

// 全局热键「重复截图」的上次选区（屏幕坐标）保存在 local.json 的 state.lastCaptureRect。
// 该状态与具体电脑相关，不写入同步盘上的 config。
bool Setting::getLastCaptureRect(int& x, int& y, int& w, int& h)
{
    std::wstring v;
    auto data = loadLocalData();
    if (data.HasKey(L"state") && data.GetNamedValue(L"state").ValueType() == JsonValueType::Object) {
        auto state = data.GetNamedObject(L"state");
        if (state.HasKey(L"lastCaptureRect")
            && state.GetNamedValue(L"lastCaptureRect").ValueType() == JsonValueType::String)
            v = state.GetNamedString(L"lastCaptureRect", L"").c_str();
    }
    if (v.empty()) return false;
    int a[4]{ 0, 0, 0, 0 };
    size_t idx = 0, pos = 0;
    while (idx < 4) {
        const size_t comma = v.find(L',', pos);
        const std::wstring part = v.substr(pos, comma == std::wstring::npos ? std::wstring::npos : comma - pos);
        try { a[idx] = std::stoi(part); } catch (...) { return false; }
        ++idx;
        if (comma == std::wstring::npos) break;
        pos = comma + 1;
    }
    if (idx != 4) return false;
    x = a[0]; y = a[1]; w = a[2]; h = a[3];
    return w > 0 && h > 0;
}

void Setting::setLastCaptureRect(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    lastCaptureTick_ = GetTickCount64();
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    auto data = loadLocalData();
    JsonObject state{ nullptr };
    if (data.HasKey(L"state") && data.GetNamedValue(L"state").ValueType() == JsonValueType::Object)
        state = data.GetNamedObject(L"state");
    if (!state) {
        state = JsonObject{};
        data.SetNamedValue(L"state", state);
    }
    state.SetNamedValue(L"lastCaptureRect", JsonValue::CreateStringValue(wfmt(L"%d,%d,%d,%d", x, y, w, h)));
    saveLocalData(data);
}

// 旧版本写入的 AI 相关配置：AI 对话（模型 / 新建会话 / 对话 API 配置）、AI 视觉 OCR
// （视觉理解模型 / HTML、Markdown 提示词）、AI 翻译（翻译提示词 / 领域 / 自定义 API）。
// 这些功能已整体移除，启动时从 config.json 中删除 —— 既不留无效键，也不让用户填过的
// API Key 等敏感项长期留在磁盘上。仅在确实删除到内容时才回写文件。
void Setting::purgeRemovedAiSettings()
{
    static const wchar_t* const kRemovedFeatKeys[] = {
        // AI 对话
        L"chatModel", L"chatNewSessionOnOpen", L"chatNewSessionOnClose", L"chatApiConfigs",
        // AI 视觉 OCR
        L"htmlVisionModel", L"ocrHtmlPrompt", L"ocrMarkdownPrompt",
        // AI 翻译
        L"translatePrompt", L"translateEnabledModels",
        L"translateApiProvider", L"translateApiUrl", L"translateApiKey", L"translateApiModel",
        L"translateApiAppId", L"translateApiSecret", L"translateApiName",
        L"translateDomain", L"translateDomainCustom",
    };
    bool changed = false;
    if (configObj.HasKey(L"features")) {
        auto features = getFeaturesObjectOrNull(configObj);
        if (features) {
            for (auto* key : kRemovedFeatKeys) {
                if (features.HasKey(key)) {
                    features.Remove(key);
                    changed = true;
                }
            }
        }
    }
    // 旧「AI 对话」历史（toolPin/chat）：快捷翻译改用独立键 quickTranslate/history，
    // 旧会话不再展示，直接清掉。
    auto toolRoot = configObj.GetNamedObject(L"toolPin", nullptr);
    if (toolRoot && toolRoot.HasKey(L"chat")) {
        toolRoot.Remove(L"chat");
        changed = true;
    }
    if (changed) save();
}

// 本工程前身写入 shortcutKey 的历史键位只有一条 `cap`（区域截图，
// 默认 Ctrl+Alt+A）。现用 id 为 capture（见 kHotkeys），`cap` 不在表内、永不会被注册，
// 启动时删除，避免残留随 config.json 长期留存。
void Setting::purgeLegacyShortcutKeys()
{
    static const wchar_t* const kLegacyIds[] = { L"cap" };
    auto obj = configObj.GetNamedObject(L"shortcutKey", nullptr);
    if (!obj) return;
    bool changed = false;
    for (auto* id : kLegacyIds) {
        if (obj.HasKey(id)) {
            obj.Remove(id);
            changed = true;
        }
    }
    if (changed) save();
}

void Setting::setAutoStart(bool autoStart)
{
    std::wstring runKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    // 无论开关与否，先移除两种自启方式，避免残留旧的注册表项/计划任务。
    {
        HKEY hKey;
        if (RegOpenKeyEx(HKEY_CURRENT_USER, runKey.data(), 0, KEY_WRITE, &hKey) == ERROR_SUCCESS) {
            RegDeleteValue(hKey, L"SnowAir");
            RegCloseKey(hKey);
        }
    }
    const std::wstring schtasks = systemTool(L"schtasks.exe");
    runHidden(schtasks, L"/Delete /TN \"SnowAir\" /F");

    std::wstring selfPath;   // 当前 exe 路径：登记后记进配置，供启动时判断是否需要接管
    if (autoStart) {
        wchar_t buffer[MAX_PATH];
        GetModuleFileName(nullptr, buffer, MAX_PATH);
        auto curPath = std::filesystem::path(buffer);
        selfPath = curPath.wstring();
        std::wstring commandLine = wfmt(L"\"%s\" --auto-start", curPath.wstring().c_str());

        if (getRunAsAdmin() && !Util::isBuiltinAdminAccount()) {
            // 需要静默提权（普通管理员账户 + UAC 过滤）：用计划任务（最高权限）在登录时启动。
            // 计划任务由登录触发器启动，可在「任务计划程序」中查看或删除。
            registerLogonTask(selfPath, schtasks);
        }
        else {
            // 普通自启，或内置 Administrator 账户（天然提权，无需计划任务）：写当前用户 Run 键，
            // 这样会出现在「任务管理器 → 启动」里。
            HKEY hKey;
            if (RegOpenKeyEx(HKEY_CURRENT_USER, runKey.data(), 0, KEY_WRITE, &hKey) == ERROR_SUCCESS) {
                RegSetValueEx(hKey, L"SnowAir", 0, REG_SZ, (const BYTE*)commandLine.data(), (DWORD)((commandLine.size() + 1) * sizeof(wchar_t)));
                RegCloseKey(hKey);
            }
        }
    }
    auto common = configObj.GetNamedObject(L"common", nullptr);
    if (!common) {
        common = JsonObject();
        configObj.SetNamedValue(L"common", common);
    }
    common.SetNamedValue(L"autoStart", JsonValue::CreateBooleanValue(autoStart));
    // 自启登记指向哪个 exe 属于本机状态，写入 local.json
    setLocalStateString(L"autoStartExe", autoStart ? selfPath : L"");
    save();
}

bool Setting::getAutoStart()
{
    auto common = configObj.GetNamedObject(L"common", nullptr);
    // 出厂默认开启开机自启；老配置里没这一项时也按开启处理
    return common && common.GetNamedBoolean(L"autoStart", true);
}

// 启动时调用：开了自启就确保登记项指向当前这个 exe。软件的配置落在 %AppData%（除非 exe 同目录
// 放了便携 config.json），所以"换目录/重装/升级"后，旧的自启项（Run 项或计划任务）仍可能指着
// 老 exe —— 老 exe 要么已被删、要么是旧版本。这里按当前 exe 重登记一次，把旧项接管过来。
// 只在配置里记下的 exe 与当前不一致时动作，正常情况下零开销。
void Setting::takeOverAutoStart()
{
    if (!getAutoStart()) return;
    wchar_t buffer[MAX_PATH]{};
    if (!GetModuleFileName(nullptr, buffer, MAX_PATH)) return;
    const std::wstring cur{ buffer };
    const std::wstring recorded = getLocalStateString(L"autoStartExe");
    if (!recorded.empty() && _wcsicmp(recorded.c_str(), cur.c_str()) == 0) return;
    if (!recorded.empty() && _wcsicmp(recorded.c_str(), cur.c_str()) == 0) return;
    setAutoStart(true);
}

bool Setting::getRunAsAdmin()
{
    // 内置 Administrator 账户天然就是管理员（不受 UAC 过滤），恒视为开启。
    if (Util::isBuiltinAdminAccount()) return true;
    auto common = configObj.GetNamedObject(L"common", nullptr);
    return common && common.GetNamedBoolean(L"runAsAdmin", false);
}

void Setting::setRunAsAdmin(bool on)
{
    // 内置 Administrator 账户天然提权，开关关不掉：直接忽略（UI 侧点关闭也只会弹通知）。
    if (Util::isBuiltinAdminAccount()) return;
    auto common = configObj.GetNamedObject(L"common", nullptr);
    if (!common) {
        common = JsonObject();
        configObj.SetNamedValue(L"common", common);
    }
    common.SetNamedValue(L"runAsAdmin", JsonValue::CreateBooleanValue(on));
    save();
    // 关机自启若处于开启状态，按新的权限方式重新注册。
    if (getAutoStart()) setAutoStart(true);
}

namespace {
    // %AppData%\SnowAir：只算路径、不建目录（见 initDataPath 的注释）。
    std::filesystem::path roamingSnowAirDataPath()
    {
        PWSTR pathTmp = nullptr;
        auto hr = SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &pathTmp);
        if (FAILED(hr) || !pathTmp) {
            if (pathTmp) CoTaskMemFree(pathTmp);
            _ASSERT_EXPR(FALSE, L"get roaming path，error");
            return {};
        }
        std::filesystem::path dataPath{ pathTmp };
        CoTaskMemFree(pathTmp);
        dataPath.append("SnowAir");
        return dataPath;
    }

    // 配置文件的真实位置：exe 同目录有 config.json 就用便携模式，否则用 %AppData%\SnowAir。
    std::filesystem::path configPathForData(const std::filesystem::path& dataPath)
    {
        wchar_t buffer[MAX_PATH]{};
        GetModuleFileNameW(nullptr, buffer, MAX_PATH);
        auto path = std::filesystem::path{ buffer }.parent_path().append(L"config.json");
        if (std::filesystem::exists(path)) return path;
        if (dataPath.empty()) return {};
        auto fallback = dataPath;
        return fallback.append(L"config.json");
    }
}

std::filesystem::path Setting::initDataPath()
{
    // 这里**只算路径、不建目录**：配置可以放在 exe 旁（便携模式），插件目录也可能被指到
    // 别处，此时用户根本没用到 %AppData%\SnowAir 里的东西，启动就凭空建一个空文件夹只是
    // 留下垃圾。谁真要往里写（配置、剪贴板历史、缩略图缓存、插件），谁自己按需创建。
    return roamingSnowAirDataPath();
}

std::filesystem::path Setting::initConfigPath()
{
    // 先看 exe 同目录；只有那份文件本来就存在时才认它 —— 不存在就不要在程序目录里新建，
    // 装在 Program Files 下时那儿通常没有写权限，况且默认位置该是 appdata
    return configPathForData(dataPath);
}

bool Setting::resetConfigFile(std::wstring* backupPath)
{
    if (backupPath) backupPath->clear();
    const auto data = roamingSnowAirDataPath();
    if (data.empty()) return false;
    const auto path = configPathForData(data);
    if (path.empty()) return false;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return true;   // 本来就没有配置：等同已重置

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t suffix[40]{};
    swprintf_s(suffix, L".reset-bak-%04d%02d%02d-%02d%02d%02d",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    const std::wstring backup = path.wstring() + suffix;
    // 同目录 rename：原子，且不复制大文件；目标已存在（同一秒内重复执行）时覆盖
    if (!MoveFileExW(path.c_str(), backup.c_str(),
            MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING)) {
        return false;
    }
    // 便携模式（exe 同目录本来有 config.json）：移走后要留一个空文件占位。
    // 否则下一次 configPathForData 会找不到 exe 旁的配置，回落到 %AppData%，等于
    // 「重置了便携配置却读到另一份旧配置」。空文件按首次运行处理，会重新写默认值。
    if (configPathForData(data) != path) {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    if (backupPath) *backupPath = backup;
    return true;
}

std::filesystem::path Setting::initCachePath()
{
    // 缓存（缩略图/封面、剪贴板图片）不属于配置，放本机 LocalAppData：
    // Roaming 在域环境/漫游配置下会被同步，几百 MB 的图片没必要跟着走。
    PWSTR local = nullptr;
    std::filesystem::path dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
        dir = local;
        CoTaskMemFree(local);
    }
    if (dir.empty()) dir = dataPath;   // 极端兜底：拿不到 LocalAppData 就退回原来的根
    dir.append(L"SnowAir");
    dir.append(L"Cache");
    return dir;
}

std::filesystem::path Setting::getCacheRoot()
{
    std::error_code ec;
    if (!std::filesystem::exists(cachePath, ec)) std::filesystem::create_directories(cachePath, ec);
    return cachePath;
}

std::filesystem::path Setting::resolveCachePath()
{
    auto custom = getCacheDir();
    if (custom.empty()) return initCachePath();
    std::filesystem::path p{ custom };
    if (p.is_relative()) p = dataPath / p;
    return p.lexically_normal();
}

std::wstring Setting::getCacheDir() { return featStr(L"cacheDir", L""); }

std::filesystem::path Setting::getDefaultCacheRoot() { return initCachePath(); }

namespace {
void rewriteJsonPaths(const std::filesystem::path& file,
    const std::vector<std::pair<std::wstring, std::wstring>>& pairs);
}

bool Setting::setCacheDir(const std::wstring& dir)
{
    std::wstring v = dir;
    const auto first = v.find_first_not_of(L" \t\r\n");
    const auto last = v.find_last_not_of(L" \t\r\n");
    v = (first == std::wstring::npos) ? L"" : v.substr(first, last - first + 1);

    const auto def = initCachePath();
    std::filesystem::path target;
    std::wstring stored;
    if (v.empty() || _wcsicmp(v.c_str(), def.c_str()) == 0) {
        target = def;
        stored.clear();
    }
    else {
        target = std::filesystem::path{ v };
        if (target.is_relative()) target = dataPath / target;
        target = target.lexically_normal();
        // 自定义时选的是"放在哪"，实际缓存根统一收在 <所选目录>\SnowAir\Cache，
        // 避免目标位置直接出现一个泛泛的 Cache 目录，分不清是哪个软件的。
        if (!(_wcsicmp(target.filename().c_str(), L"Cache") == 0 &&
              _wcsicmp(target.parent_path().filename().c_str(), L"SnowAir") == 0)) {
            if (_wcsicmp(target.filename().c_str(), L"SnowAir") == 0)
                target /= L"Cache";
            else {
                target /= L"SnowAir";
                target /= L"Cache";
            }
        }
        stored = target.wstring();
    }
    if (_wcsicmp(target.wstring().c_str(), cachePath.wstring().c_str()) == 0) return true;

    const auto oldRoot = cachePath;
    // 不允许把新目录放到旧缓存目录里面，否则复制会递归自己
    {
        const std::wstring oldPrefix = oldRoot.wstring() + L"\\";
        const std::wstring newPath = target.wstring();
        if (newPath.size() > oldPrefix.size() &&
            _wcsnicmp(newPath.c_str(), oldPrefix.c_str(), oldPrefix.size()) == 0)
            return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(target, ec);
    if (ec && !std::filesystem::is_directory(target, ec)) return false;

    // 先复制旧缓存到新目录（保留 Images / Misc 以及旧版扁平目录的结构），
    // 成功后再改写 local.json / 晾衣架 JSON 里的绝对路径，最后才删旧目录。
    static const wchar_t* kSubdirs[] = {
        L"Images", L"Misc", L"Thumb", L"Clipboard", L"PinHistory", L"RackQuick", L"IconCache"
    };
    bool copied = true;
    auto copyDir = [&](auto&& self, const std::filesystem::path& from,
                       const std::filesystem::path& to) -> bool {
        std::error_code ce;
        std::filesystem::create_directories(to, ce);
        if (ce) return false;
        for (const auto& entry : std::filesystem::directory_iterator(from, ce)) {
            if (ce) return false;
            const auto dest = to / entry.path().filename();
            if (entry.is_directory(ce)) {
                if (!self(self, entry.path(), dest)) return false;
            } else if (entry.is_regular_file(ce)) {
                std::error_code fe;
                std::filesystem::copy_file(entry.path(), dest,
                    std::filesystem::copy_options::overwrite_existing, fe);
                if (fe) return false;
            }
        }
        return true;
    };
    for (const wchar_t* rel : kSubdirs) {
        const auto from = oldRoot / rel;
        std::error_code se;
        if (!std::filesystem::is_directory(from, se)) continue;
        if (!copyDir(copyDir, from, target / rel)) { copied = false; break; }
    }
    if (!copied) return false;

    const std::vector<std::pair<std::wstring, std::wstring>> pairs{
        { oldRoot.wstring(), target.wstring() },
    };
    rewriteJsonPaths(getLocalDataPath(), pairs);
    const auto rackData = PluginPaths::root() / L"rack" / L"data";
    rewriteJsonPaths(rackData / L"rack.json", pairs);
    rewriteJsonPaths(rackData / L"rack_items.json", pairs);

    for (const wchar_t* rel : kSubdirs) {
        std::error_code re;
        std::filesystem::remove_all(oldRoot / rel, re);
    }
    {
        std::error_code re;
        if (std::filesystem::is_directory(oldRoot, re) &&
            std::filesystem::is_empty(oldRoot, re))
            std::filesystem::remove(oldRoot, re);
        // 默认缓存根是 ...\SnowAir\Cache；Cache 搬空后，SnowAir 这一层也空了就一起删掉，
        // 避免 LocalAppData 下留一个空壳。只处理名字确实是 SnowAir 的父目录，不碰用户自定义目录。
        const auto parent = oldRoot.parent_path();
        re.clear();
        if (_wcsicmp(parent.filename().c_str(), L"SnowAir") == 0 &&
            std::filesystem::is_directory(parent, re) &&
            std::filesystem::is_empty(parent, re))
            std::filesystem::remove(parent, re);
    }

    setFeatStr(L"cacheDir", stored);
    cachePath = target;
    return true;
}

namespace {
std::string toUtf8(const std::wstring& w)
{
    if (w.empty()) return {};
    const int need = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string s((size_t)need, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), need, nullptr, nullptr);
    return s;
}

// 把插件 JSON 数据里的旧绝对路径前缀换成新位置（原样替换，不解析 JSON）：
// rack_items.json 里存的是 hung 卡片的 path，路径搬了不改就会变死卡。
void rewriteJsonPaths(const std::filesystem::path& file,
    const std::vector<std::pair<std::wstring, std::wstring>>& pairs)
{
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return;
    std::ifstream in(file, std::ios::binary);
    if (!in) return;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    if (text.empty()) return;

    bool changed = false;
    auto replaceAll = [&](const std::string& from, const std::string& to) {
        if (from.empty() || from == to) return;
        size_t pos = 0;
        while ((pos = text.find(from, pos)) != std::string::npos) {
            text.replace(pos, from.size(), to);
            pos += to.size();
            changed = true;
        }
    };
    for (const auto& [oldW, newW] : pairs) {
        if (oldW.empty()) continue;
        const std::string oldU = toUtf8(oldW);
        const std::string newU = toUtf8(newW);
        if (oldU.empty()) continue;
        std::string oldEsc, newEsc;
        for (char c : oldU) { if (c == '\\') oldEsc += "\\\\"; else oldEsc += c; }
        for (char c : newU) { if (c == '\\') newEsc += "\\\\"; else newEsc += c; }
        replaceAll(oldEsc, newEsc);
        replaceAll(oldU, newU);
    }
    if (!changed) return;

    auto bak = file; bak += L".cache-move.bak";
    if (!std::filesystem::exists(bak, ec))
        std::filesystem::copy_file(file, bak, std::filesystem::copy_options::overwrite_existing, ec);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    if (out) out.write(text.data(), (std::streamsize)text.size());
}
}

void Setting::migrateCacheDirs()
{
    // 一次性的旧缓存目录搬迁：完成过一次就不再每次启动都 stat 十个旧目录、读整份 local.json。
    // 标记只表示“旧目录已清理/已搬迁”；若用户回退旧版又生成了旧目录，标记失效问题留待
    // 升级路径处理（当前版本不会创建这些旧目录）。
    const auto migratedMarker = dataPath / L"cache-layout.v3";
    {
        std::error_code markerEc;
        if (std::filesystem::is_regular_file(migratedMarker, markerEc)) return;
    }
    auto writeMigratedMarker = [&]() {
        std::error_code markerEc;
        std::ofstream marker(migratedMarker, std::ios::binary | std::ios::trunc);
        if (marker) marker << "v3\n";
    };

    const auto newThumb = getHistoryThumbDir();
    const auto newClip = getClipboardDir();
    const auto newPin = getPinHistoryDir();
    const auto newRackQuick = getRackQuickDir();
    const auto newIcon = getIconCacheDir();
    const auto oldThumb = dataPath / L"ThumbCache";
    const auto oldClip = dataPath / L"Clipboard";
    const auto oldPin = dataPath / L"PinHistory";
    const auto oldRackQuick = dataPath / L"RackQuick";
    const auto oldIcon = dataPath / L"IconCache";
    // 0.1.27 早期版本已经把缓存放到 Cache 根下，但还没分组；这次一并收进 Images / Misc。
    const auto flatThumb = getCacheRoot() / L"Thumb";
    const auto flatClip = getCacheRoot() / L"Clipboard";
    const auto flatPin = getCacheRoot() / L"PinHistory";
    const auto flatRackQuick = getCacheRoot() / L"RackQuick";
    const auto flatIcon = getCacheRoot() / L"IconCache";

    std::error_code ec;
    auto isDir = [&](const std::filesystem::path& p) {
        std::error_code e;
        return std::filesystem::is_directory(p, e);
    };
    const bool hasOldThumb = isDir(oldThumb) || isDir(flatThumb);
    const bool hasOldClip = isDir(oldClip) || isDir(flatClip);
    const bool hasOldPin = isDir(oldPin) || isDir(flatPin);
    const bool hasOldRackQuick = isDir(oldRackQuick) || isDir(flatRackQuick);
    const bool hasOldIcon = isDir(oldIcon) || isDir(flatIcon);
    if (!hasOldThumb && !hasOldClip && !hasOldPin && !hasOldRackQuick && !hasOldIcon) {
        writeMigratedMarker();
        return;
    }

    // 先确认 local.json 能读：损坏/被占用时暂不搬，否则文件搬走了、索引里的旧路径还在，
    // 反而全变失效。读不出来就保持原样，下次启动再试。
    const auto local = getLocalDataPath();
    std::error_code le;
    const bool localHasContent =
        std::filesystem::exists(local, le) && std::filesystem::file_size(local, le) > 0;
    auto data = loadLocalData();
    if (localHasContent && !data) return;

    std::map<std::wstring, std::wstring> moved;   // lower(旧路径) -> 新路径
    auto moveDir = [&](const std::filesystem::path& from, const std::filesystem::path& to) {
        std::error_code e;
        if (!std::filesystem::is_directory(from, e)) return;
        std::filesystem::create_directories(to, e);
        for (const auto& entry : std::filesystem::directory_iterator(from, e)) {
            if (e || !entry.is_regular_file(e)) continue;
            const auto target = to / entry.path().filename();
            std::error_code te;
            if (std::filesystem::exists(target, te)) {
                std::filesystem::remove(entry.path(), te);   // 新位置已有同名文件：旧的是重复
            } else {
                std::filesystem::rename(entry.path(), target, te);
                if (te) {
                    te.clear();
                    std::filesystem::copy_file(entry.path(), target,
                        std::filesystem::copy_options::overwrite_existing, te);
                    if (te) continue;
                    std::filesystem::remove(entry.path(), te);
                }
            }
            std::wstring key = entry.path().wstring();
            for (auto& c : key) c = (wchar_t)towlower(c);
            moved[key] = target.wstring();
        }
        std::error_code re;
        if (std::filesystem::is_empty(from, re)) std::filesystem::remove(from, re);
    };
    moveDir(oldThumb, newThumb);
    moveDir(oldClip, newClip);
    moveDir(oldPin, newPin);
    moveDir(oldRackQuick, newRackQuick);
    moveDir(oldIcon, newIcon);
    moveDir(flatThumb, newThumb);
    moveDir(flatClip, newClip);
    moveDir(flatPin, newPin);
    moveDir(flatRackQuick, newRackQuick);
    moveDir(flatIcon, newIcon);
    if (moved.empty()) {
        writeMigratedMarker();
        return;
    }

    // 路径要改写，先留一份 local.json 备份
    if (localHasContent) {
        auto bak = local; bak += L".cache-move.bak";
        if (!std::filesystem::exists(bak, ec))
            std::filesystem::copy_file(local, bak, std::filesystem::copy_options::overwrite_existing, ec);
    }

    bool changed = false;
    auto mapOne = [&](std::wstring& p) {
        if (p.empty()) return;
        std::wstring key = p;
        for (auto& c : key) c = (wchar_t)towlower(c);
        auto it = moved.find(key);
        if (it == moved.end()) return;
        p = it->second;
        changed = true;
    };

    // 剪贴板条目：filePath 与 files[]。开关打开时剪贴板在 local.fow 里，
    // 必须走统一的读写入口；不能改 data —— 后面的 saveLocalData(data) 会用这份旧快照覆盖。
    if (getClipboardEncrypt()) {
        auto clipItems = getClipboardItems();
        bool clipChanged = false;
        auto remapOne = [&](std::wstring& p) {
            if (p.empty()) return;
            std::wstring key = p;
            for (auto& c : key) c = (wchar_t)towlower(c);
            auto hit = moved.find(key);
            if (hit == moved.end()) return;
            p = hit->second;
            clipChanged = true;
        };
        for (auto& it : clipItems) {
            remapOne(it.filePath);
            for (auto& f : it.files) remapOne(f);
        }
        if (clipChanged) writeClipboardItems(clipItems);
    }
    else if (data.HasKey(L"clipboard") && data.GetNamedValue(L"clipboard").ValueType() == JsonValueType::Object) {
        auto store = data.GetNamedObject(L"clipboard");
        if (store.HasKey(L"items") && store.GetNamedValue(L"items").ValueType() == JsonValueType::Array) {
            auto arr = store.GetNamedArray(L"items");
            for (UINT32 i = 0; i < arr.Size(); ++i) {
                if (arr.GetAt(i).ValueType() != JsonValueType::Object) continue;
                auto o = arr.GetAt(i).GetObjectW();
                bool itemChanged = false;
                if (o.HasKey(L"filePath") && o.GetNamedValue(L"filePath").ValueType() == JsonValueType::String) {
                    std::wstring p = o.GetNamedString(L"filePath", L"").c_str();
                    mapOne(p);
                    if (!p.empty()) {
                        o.SetNamedValue(L"filePath", JsonValue::CreateStringValue(p));
                        itemChanged = true;
                    }
                }
                if (o.HasKey(L"files") && o.GetNamedValue(L"files").ValueType() == JsonValueType::Array) {
                    auto files = o.GetNamedArray(L"files");
                    for (UINT32 j = 0; j < files.Size(); ++j) {
                        if (files.GetAt(j).ValueType() != JsonValueType::String) continue;
                        std::wstring p = files.GetAt(j).GetString().c_str();
                        mapOne(p);
                        if (!p.empty()) {
                            files.SetAt(j, JsonValue::CreateStringValue(p));
                            itemChanged = true;
                        }
                    }
                    o.SetNamedValue(L"files", files);
                }
                if (itemChanged) arr.SetAt(i, o);
            }
            store.SetNamedValue(L"items", arr);
        }
        data.SetNamedValue(L"clipboard", store);
    }

    // 历史条目 / 标签：贴图历史可能引用剪贴板图片
    if (data.HasKey(L"history") && data.GetNamedValue(L"history").ValueType() == JsonValueType::Object) {
        auto store = data.GetNamedObject(L"history");
        if (store.HasKey(L"items") && store.GetNamedValue(L"items").ValueType() == JsonValueType::Array) {
            auto arr = store.GetNamedArray(L"items");
            for (UINT32 i = 0; i < arr.Size(); ++i) {
                if (arr.GetAt(i).ValueType() != JsonValueType::Object) continue;
                auto o = arr.GetAt(i).GetObjectW();
                if (o.HasKey(L"filePath") && o.GetNamedValue(L"filePath").ValueType() == JsonValueType::String) {
                    std::wstring p = o.GetNamedString(L"filePath", L"").c_str();
                    mapOne(p);
                    if (!p.empty()) {
                        o.SetNamedValue(L"filePath", JsonValue::CreateStringValue(p));
                        arr.SetAt(i, o);
                    }
                }
            }
            store.SetNamedValue(L"items", arr);
        }
        if (store.HasKey(L"tags") && store.GetNamedValue(L"tags").ValueType() == JsonValueType::Array) {
            auto arr = store.GetNamedArray(L"tags");
            for (UINT32 i = 0; i < arr.Size(); ++i) {
                if (arr.GetAt(i).ValueType() != JsonValueType::Object) continue;
                auto o = arr.GetAt(i).GetObjectW();
                if (o.HasKey(L"path") && o.GetNamedValue(L"path").ValueType() == JsonValueType::String) {
                    std::wstring p = o.GetNamedString(L"path", L"").c_str();
                    mapOne(p);
                    if (!p.empty()) {
                        o.SetNamedValue(L"path", JsonValue::CreateStringValue(p));
                        arr.SetAt(i, o);
                    }
                }
            }
            store.SetNamedValue(L"tags", arr);
        }
        data.SetNamedValue(L"history", store);
    }

    if (changed) saveLocalData(data);

    // 晾衣架自己的数据：rack_items.json 里的 hung 卡片路径
    const std::vector<std::pair<std::wstring, std::wstring>> pairs{
        { oldClip.wstring(), newClip.wstring() },
        { oldThumb.wstring(), newThumb.wstring() },
        { oldPin.wstring(), newPin.wstring() },
        { oldRackQuick.wstring(), newRackQuick.wstring() },
        { oldIcon.wstring(), newIcon.wstring() },
        { flatClip.wstring(), newClip.wstring() },
        { flatThumb.wstring(), newThumb.wstring() },
        { flatPin.wstring(), newPin.wstring() },
        { flatRackQuick.wstring(), newRackQuick.wstring() },
        { flatIcon.wstring(), newIcon.wstring() },
    };
    const auto rackData = PluginPaths::root() / L"rack" / L"data";
    rewriteJsonPaths(rackData / L"rack.json", pairs);
    rewriteJsonPaths(rackData / L"rack_items.json", pairs);
    writeMigratedMarker();
}

void Setting::save()
{
    // 这次启动没读出配置：只读运行，避免默认值把用户的原文件冲掉
    if (configReadOnly) return;
    // 设置项会从多个线程改（下载回调、剪贴板监听、热键线程），串行化落盘，
    // 免得两处同时写临时文件/替换目标。原子性本身由 writeConfigAtomic 保证。
    static std::mutex saveMutex;
    std::wstring str{ configObj.Stringify() };
    bool failed = false;
    {
        std::lock_guard<std::mutex> lock(saveMutex);
        // 内容未变化时不重复写入。设置页与启动清理中存在大量值未变的保存调用，
        // 在同步盘上会造成不必要的上传。
        if (str == lastSavedConfig) return;

        // config.json 可能已被其他电脑修改。写入前先读取磁盘内容，将本进程相对
        // lastSavedConfig 的改动合并到最新配置，避免直接覆盖对方修改并触发 OneDrive 冲突副本。
        std::error_code ec;
        const bool exists = std::filesystem::exists(configPath, ec);
        if (exists) {
            std::wstring disk;
            if (!readConfigContent(configPath, disk)) {
                // 读取失败时暂不写入，避免覆盖未知内容；下次保存时重试
                failed = true;
            }
            else if (disk != lastSavedConfig) {
                JsonObject diskObj{ nullptr };
                if (JsonObject::TryParse(disk, diskObj)) {
                    JsonObject baseObj{ nullptr };
                    if (!lastSavedConfig.empty()) JsonObject::TryParse(lastSavedConfig, baseObj);
                    if (!baseObj) baseObj = JsonObject{};
                    ConfigMerge::MergeObjects(diskObj, baseObj, configObj);
                    configObj = diskObj;   // 合并结果同时更新内存中的配置
                    str = std::wstring{ configObj.Stringify() };
                    if (str == disk) {     // 合并结果与磁盘一致，无需重复写入
                        lastSavedConfig = disk;
                        return;
                    }
                }
                else {
                    // 磁盘文件损坏（例如同步中断导致内容不完整）：先备份到 .bad，再写入当前配置
                    std::error_code cec;
                    std::filesystem::copy_file(configPath, siblingOf(configPath, L".bad"),
                        std::filesystem::copy_options::overwrite_existing, cec);
                }
            }
        }

        if (!failed) {
            if (writeConfigAtomic(configPath, str)) {
                lastSavedConfig = str;
                return;
            }
            failed = true;
        }
    }
    // 写入失败时需提示用户，避免误认为已保存。后台运行时不弹窗，
    // 仅在前台操作时提示一次。
    // 提示框必须在 saveMutex 之外：MessageBox 会处理消息，可能重入 save()。
    if (failed && !configSaveWarned) {
        configSaveWarned = true;
        RunLog::error(L"config: save failed (file may be locked or read-only)");
        if (isOwnProcessForeground()) {
            MessageBox(nullptr,
                L"配置未能写入 config.json（可能被 OneDrive / 杀毒软件临时占用）。\n"
                L"本次修改可能没有保存，稍后再改任意设置会重新尝试。\n\n"
                L"Could not write config.json (it may be temporarily locked by OneDrive or antivirus).",
                L"SnowAir", MB_OK | MB_ICONWARNING);
        }
    }
}

bool Setting::getLangAuto()
{
    auto common = configObj.GetNamedObject(L"common", nullptr);
    if (!common) return false;
    auto v = common.GetNamedValue(L"languageAuto", nullptr);
    return v && v.ValueType() == JsonValueType::Boolean && v.GetBoolean();
}

void Setting::setLangAuto(bool on)
{
    auto common = configObj.GetNamedObject(L"common", nullptr);
    if (!common) {
        common = JsonObject();
        configObj.SetNamedValue(L"common", common);
    }
    common.SetNamedValue(L"languageAuto", JsonValue::CreateBooleanValue(on));
    save();
}

std::wstring Setting::getLang()
{
    if (getLangAuto()) return Lang::systemLangCode();
    auto common = configObj.GetNamedObject(L"common", nullptr);
    if (!common) return L"zh-CN";
    return std::wstring{ common.GetNamedString(L"language", L"zh-CN") };
}

void Setting::setLang(const std::wstring& langCode)
{
    auto common = setting->configObj.GetNamedObject(L"common", nullptr);
    if (!common) {
        common = JsonObject();
        setting->configObj.SetNamedValue(L"common", common);
    }
    common.SetNamedValue(L"language", JsonValue::CreateStringValue(langCode));
    setting->save();
	Lang::get()->initLang(langCode);
}

JsonObject Setting::getToolObj(const std::wstring& tool)
{
    // 用带默认值的重载：这两层在旧配置文件里都不存在，直接 GetNamedObject 会抛异常，
    // 值被手工改成非对象时它也一样返回默认值，不会炸
    auto root = configObj.GetNamedObject(L"toolPin", nullptr);
    if (!root) {
        root = JsonObject();
        configObj.SetNamedValue(L"toolPin", root);
    }
    if (root.HasKey(tool) && root.GetNamedValue(tool).ValueType() != JsonValueType::Object)
        root.SetNamedValue(tool, JsonObject{});
    auto obj = root.GetNamedObject(tool, nullptr);
    if (!obj) {
        obj = JsonObject();
        root.SetNamedValue(tool, obj);
    }
    return obj;
}

bool Setting::getToolFlag(const std::wstring& tool, const std::wstring& key, bool def)
{
    auto obj = getToolObj(tool);
    if (!obj.HasKey(key) || obj.GetNamedValue(key).ValueType() != JsonValueType::Boolean) return def;
    return obj.GetNamedValue(key).GetBoolean();
}

void Setting::setToolFlag(const std::wstring& tool, const std::wstring& key, bool val)
{
    getToolObj(tool).SetNamedValue(key, JsonValue::CreateBooleanValue(val));
    save();
}

float Setting::getToolNum(const std::wstring& tool, const std::wstring& key, float def)
{
    auto obj = getToolObj(tool);
    if (!obj.HasKey(key) || obj.GetNamedValue(key).ValueType() != JsonValueType::Number) return def;
    return static_cast<float>(obj.GetNamedValue(key).GetNumber());
}

void Setting::setToolNum(const std::wstring& tool, const std::wstring& key, float val)
{
    getToolObj(tool).SetNamedValue(key, JsonValue::CreateNumberValue(val));
    save();
}

UINT32 Setting::getToolUInt(const std::wstring& tool, const std::wstring& key, UINT32 def)
{
    auto obj = getToolObj(tool);
    if (!obj.HasKey(key) || obj.GetNamedValue(key).ValueType() != JsonValueType::Number) return def;
    return static_cast<UINT32>(obj.GetNamedValue(key).GetNumber());
}

void Setting::setToolUInt(const std::wstring& tool, const std::wstring& key, UINT32 val)
{
    getToolObj(tool).SetNamedValue(key, JsonValue::CreateNumberValue(static_cast<double>(val)));
    save();
}

std::wstring Setting::getToolStr(const std::wstring& tool, const std::wstring& key, const std::wstring& def)
{
    auto obj = getToolObj(tool);
    if (!obj.HasKey(key) || obj.GetNamedValue(key).ValueType() != JsonValueType::String) return def;
    return std::wstring{ obj.GetNamedValue(key).GetString().c_str() };
}

void Setting::setToolStr(const std::wstring& tool, const std::wstring& key, const std::wstring& val)
{
    getToolObj(tool).SetNamedValue(key, JsonValue::CreateStringValue(val));
    save();
}

void Setting::removeToolKey(const std::wstring& tool, const std::wstring& key)
{
    // 只删已存在的键，不额外创建 toolPin/<tool> 这类空对象
    auto root = configObj.GetNamedObject(L"toolPin", nullptr);
    if (!root) return;
    auto obj = root.GetNamedObject(tool, nullptr);
    if (!obj || !obj.HasKey(key)) return;
    obj.Remove(key);
    save();
}

long long Setting::getUpdateCheckDay()
{
    return getLocalStateInt(L"updateCheckDay", 0);
}

void Setting::setUpdateCheckDay(long long day)
{
    setLocalStateInt(L"updateCheckDay", day);
}

int Setting::getUpdateCheckFreq()
{
    auto common = configObj.GetNamedObject(L"common", nullptr);
    if (!common) return 0;
    const int v = static_cast<int>(common.GetNamedNumber(L"updateCheckFreq", 0));
    return std::clamp(v, 0, 3);
}

void Setting::setUpdateCheckFreq(int v)
{
    auto common = configObj.GetNamedObject(L"common", nullptr);
    if (!common) {
        common = JsonObject();
        configObj.SetNamedValue(L"common", common);
    }
    common.SetNamedValue(L"updateCheckFreq",
        JsonValue::CreateNumberValue(static_cast<double>(std::clamp(v, 0, 3))));
    save();
}

void Setting::normalizeConfigSections()
{
    if (!configObj) configObj = JsonObject{};
    // 顶层节按对象读取；类型异常时统一修正，避免 GetNamedObject 崩溃。
    for (const wchar_t* key : { L"common", L"features", L"toolPin", L"shortcutKey" }) {
        if (configObj.HasKey(key)
            && configObj.GetNamedValue(key).ValueType() != JsonValueType::Object) {
            configObj.SetNamedValue(key, JsonObject{});
        }
    }
    auto ensureType = [](JsonObject& obj, const wchar_t* key, JsonValueType type) {
        if (obj.HasKey(key) && obj.GetNamedValue(key).ValueType() != type) obj.Remove(key);
    };
    if (auto common = configObj.GetNamedObject(L"common", nullptr)) {
        ensureType(common, L"autoStart", JsonValueType::Boolean);
        ensureType(common, L"runAsAdmin", JsonValueType::Boolean);
        ensureType(common, L"language", JsonValueType::String);
        ensureType(common, L"pluginDir", JsonValueType::String);
        ensureType(common, L"autoStartExe", JsonValueType::String);
        ensureType(common, L"updateCheckFreq", JsonValueType::Number);
        ensureType(common, L"updateCheckDay", JsonValueType::Number);
    }
    if (auto features = configObj.GetNamedObject(L"features", nullptr)) {
        ensureType(features, L"lastCaptureRect", JsonValueType::String);
        ensureType(features, L"trayIconStyle", JsonValueType::Number);
        ensureType(features, L"trayIconStyle2", JsonValueType::Number);
        ensureType(features, L"trayCustomColor", JsonValueType::Number);
        ensureType(features, L"pinBorderColor", JsonValueType::Number);
        ensureType(features, L"mouseHighlightColor", JsonValueType::Number);
    }
}

JsonObject Setting::featuresObj()
{
	if (!configObj) configObj = JsonObject{};
	auto features = getFeaturesObjectOrNull(configObj);
	if (!features) {
		configObj.SetNamedValue(L"features", JsonObject{});
		return configObj.GetNamedObject(L"features");
	}
	return features;
}

bool Setting::featBool(const wchar_t* key, bool def)
{
	auto f = featuresObj();
	if (!f.HasKey(key) || f.GetNamedValue(key).ValueType() != JsonValueType::Boolean) return def;
	return f.GetNamedValue(key).GetBoolean();
}
void Setting::setFeatBool(const wchar_t* key, bool v)
{
	featuresObj().SetNamedValue(key, JsonValue::CreateBooleanValue(v));
	save();
}
int Setting::featInt(const wchar_t* key, int def)
{
	auto f = featuresObj();
	if (!f.HasKey(key) || f.GetNamedValue(key).ValueType() != JsonValueType::Number) return def;
	return static_cast<int>(f.GetNamedValue(key).GetNumber());
}
void Setting::setFeatInt(const wchar_t* key, int v)
{
	featuresObj().SetNamedValue(key, JsonValue::CreateNumberValue(v));
	save();
}
std::wstring Setting::featStr(const wchar_t* key, const wchar_t* def)
{
	auto f = featuresObj();
	if (!f.HasKey(key) || f.GetNamedValue(key).ValueType() != JsonValueType::String) return def;
	return std::wstring{ f.GetNamedValue(key).GetString().c_str() };
}
void Setting::setFeatStr(const wchar_t* key, const std::wstring& v)
{
	featuresObj().SetNamedValue(key, JsonValue::CreateStringValue(v));
	save();
}
JsonArray Setting::featArray(const wchar_t* key)
{
	auto f = featuresObj();
	if (!f.HasKey(key) || f.GetNamedValue(key).ValueType() != JsonValueType::Array)
		return JsonArray{};
	return f.GetNamedArray(key);
}
void Setting::setFeatArray(const wchar_t* key, const JsonArray& arr)
{
	featuresObj().SetNamedValue(key, arr);
	save();
}

int Setting::getOcrEngine() { return featInt(L"ocrEngine", 0); }
void Setting::setOcrEngine(int v) { setFeatInt(L"ocrEngine", v); }
int Setting::getOcrPackVariant() { return std::clamp(featInt(L"ocrPackVariant", 1), 0, 1); }
void Setting::setOcrPackVariant(int v) { setFeatInt(L"ocrPackVariant", std::clamp(v, 0, 1)); }
int Setting::getOcrResultMode() { return featInt(L"ocrResultMode", 0); }
void Setting::setOcrResultMode(int v) { setFeatInt(L"ocrResultMode", std::clamp(v, 0, 1)); }
bool Setting::getOcrAutoCopyResult() { return featBool(L"ocrAutoCopyResult", true); }
void Setting::setOcrAutoCopyResult(bool on) { setFeatBool(L"ocrAutoCopyResult", on); }
bool Setting::getMcpEnabled() { return featBool(L"mcpEnabled", true); }
void Setting::setMcpEnabled(bool on) { setFeatBool(L"mcpEnabled", on); }
bool Setting::getPinCopyOcrText() { return featBool(L"pinCopyOcrText", false); }
void Setting::setPinCopyOcrText(bool on) { setFeatBool(L"pinCopyOcrText", on); }
std::wstring Setting::getTranslateProvider() { return featStr(L"translateProvider", L"youdao"); }
void Setting::setTranslateProvider(const std::wstring& v) { setFeatStr(L"translateProvider", v); }
std::wstring Setting::getTranslateSourceLang() { return featStr(L"translateSourceLang", L"auto"); }
void Setting::setTranslateSourceLang(const std::wstring& v) { setFeatStr(L"translateSourceLang", v); }
// 默认目标语言为英语（即默认中译英）
std::wstring Setting::getTranslateTargetLang() { return featStr(L"translateTargetLang", L"en"); }
void Setting::setTranslateTargetLang(const std::wstring& v) { setFeatStr(L"translateTargetLang", v); }
// 截图翻译的目标语言单独保存：未选择时自动判断方向，不沿用快捷翻译的目标语言。
// 截图翻译的目标语言只属于当前这一次截图：不进配置、不落盘。每次开始新截图时由 WinCap::initNow
// 重置为 auto；用户在本次截图内选了具体语言后一直沿用到会话结束。
static std::wstring g_sessionCapTranslateTargetLang = L"auto";
std::wstring Setting::getCapTranslateTargetLang() { return g_sessionCapTranslateTargetLang; }
void Setting::setCapTranslateTargetLang(const std::wstring& v)
{
	g_sessionCapTranslateTargetLang = v.empty() ? L"auto" : v;
}
bool Setting::getTranslateDictMode() { return featBool(L"translateDictMode", false); }
bool Setting::getTranslateCopyImage() { return featBool(L"translateCopyImage", false); }
void Setting::setTranslateCopyImage(bool on) { setFeatBool(L"translateCopyImage", on); }
bool Setting::getQuickTranslateNewSession() { return featBool(L"quickTranslateNewSession", false); }
void Setting::setQuickTranslateNewSession(bool on) { setFeatBool(L"quickTranslateNewSession", on); }
// 微软翻译语气（仅微软在线翻译用）：standard 标准 / informal 非正式 / formal 正式
std::wstring Setting::getTranslateMsTone() { return featStr(L"translateMsTone", L"standard"); }
void Setting::setTranslateMsTone(const std::wstring& v) { setFeatStr(L"translateMsTone", v); }
void Setting::setTranslateDictMode(bool on) { setFeatBool(L"translateDictMode", on); }
bool Setting::getFeatureTips() { return featBool(L"featureTips", true); }
void Setting::setFeatureTips(bool on) { setFeatBool(L"featureTips", on); }
bool Setting::getHotkeyTip() { return featBool(L"hotkeyTip", false); }
void Setting::setHotkeyTip(bool on) { setFeatBool(L"hotkeyTip", on); }
bool Setting::getCaptureGuideLines() { return featBool(L"captureGuideLines", false); }
void Setting::setCaptureGuideLines(bool on) { setFeatBool(L"captureGuideLines", on); }
int Setting::getKeySimulationMode()
{
	const int v = featInt(L"keySimulationMode", -1);
	if (v >= kKeySimGlobal && v <= kKeySimOff) return v;
	// 旧配置兼容：旧布尔 true 等价于「场景开启」；false/缺失等价于关闭。
	return featBool(L"keySimulation", false) ? kKeySimScene : kKeySimOff;
}
void Setting::setKeySimulationMode(int mode)
{
	const int v = std::clamp(mode, kKeySimGlobal, kKeySimOff);
	setFeatInt(L"keySimulationMode", v);
	auto f = featuresObj();
	if (f.HasKey(L"keySimulation")) {
		f.Remove(L"keySimulation");
		save();
	}
	KeySimManager::get().onModeChanged();
}

bool Setting::getFindWindowElements() { return featBool(L"findWindowElements", true); }
void Setting::setFindWindowElements(bool on) { setFeatBool(L"findWindowElements", on); }
int Setting::getTrayClickAction() { return featInt(L"trayClickAction", 0); }
void Setting::setTrayClickAction(int v) { setFeatInt(L"trayClickAction", v); }
int Setting::getPinWheelAction()
{
	// 老配置只有布尔 pinZoomAtCursor（true = 光标中心缩放，false = 对向边缘缩放）。
	// 改成三档后以 pinWheelAction 为准；读不到时才按老布尔映射，保留老用户原来的手感。
	const int v = featInt(L"pinWheelAction", -1);
	if (v >= 0 && v <= 2) return v;
	return featBool(L"pinZoomAtCursor", true) ? 0 : 1;
}
void Setting::setPinWheelAction(int v)
{
	v = std::clamp(v, 0, 2);
	auto f = featuresObj();
	f.SetNamedValue(L"pinWheelAction", JsonValue::CreateNumberValue(v));
	// 老版本只认这个布尔：顺手同步一份，降级回去时至少不会整档丢失
	//（透明度档在老版本里没有对应行为，按「光标中心缩放」处理）。
	f.SetNamedValue(L"pinZoomAtCursor", JsonValue::CreateBooleanValue(v != 1));
	save();
}
int Setting::getCaptureToolbarAlign() { return featInt(L"captureToolbarAlign", 0); }
void Setting::setCaptureToolbarAlign(int v) { setFeatInt(L"captureToolbarAlign", v < 0 ? 0 : (v > 2 ? 2 : v)); }
int Setting::getToolbarSize() { return featInt(L"toolbarSize", 1); }
void Setting::setToolbarSize(int v)
{
    setFeatInt(L"toolbarSize", v < 0 ? 0 : (v > 2 ? 2 : v));
    for (auto& listener : toolbarSizeListeners) {
        if (listener) listener();
    }
}

void Setting::addToolbarSizeListener(std::function<void()> listener)
{
    if (listener) toolbarSizeListeners.push_back(std::move(listener));
}
bool Setting::getSilentCapture() { return featBool(L"silentCapture", true); }
void Setting::setSilentCapture(bool on) { setFeatBool(L"silentCapture", on); }
bool Setting::getFeatureDemoEnabled() { return featBool(L"featureDemoEnabled", false); }
void Setting::setFeatureDemoEnabled(bool on)
{
	setFeatBool(L"featureDemoEnabled", on);
	applyHotkeys();
}
int Setting::getCaptureDelaySeconds()
{
	return std::clamp(featInt(L"captureDelaySeconds", kCaptureDelayDefaultSeconds),
		kCaptureDelayMinSeconds, kCaptureDelayMaxSeconds);
}
void Setting::setCaptureDelaySeconds(int seconds)
{
	setFeatInt(L"captureDelaySeconds",
		std::clamp(seconds, kCaptureDelayMinSeconds, kCaptureDelayMaxSeconds));
}
bool Setting::getPauseHotkeysFullscreen() { return featBool(L"pauseHotkeysFullscreen", false); }
void Setting::setPauseHotkeysFullscreen(bool on) { setFeatBool(L"pauseHotkeysFullscreen", on); }
void Setting::setHotkeysSuppressed(bool on)
{
    if (hotkeysSuppressed_ == on) return;
    hotkeysSuppressed_ = on;
    if (!on) hotkeysFullscreenOverride_ = false;   // 离开全屏：临时绕过自动失效
    // 不再整体摘掉热键：「开关热键」始终保留，才能在全屏停用热键时用快捷键临时打开。
    applyHotkeys();
}
bool Setting::getPinAutoOcr() { return featBool(L"pinAutoOcr", false); }
void Setting::setPinAutoOcr(bool on) { setFeatBool(L"pinAutoOcr", on); }
bool Setting::getPinAutoFit() { return featBool(L"pinAutoFit", true); }
void Setting::setPinAutoFit(bool on) { setFeatBool(L"pinAutoFit", on); }
int Setting::getPinDoubleClickAction() { return featInt(L"pinDoubleClickAction", 0); }
void Setting::setPinDoubleClickAction(int v) { setFeatInt(L"pinDoubleClickAction", v); }
int Setting::getPinOpacity() { return featInt(L"pinOpacity", 100); }
void Setting::setPinOpacity(int v) { setFeatInt(L"pinOpacity", v); }
int Setting::getDemoDefaultTool() { return featInt(L"demoDefaultTool", 0); }
void Setting::setDemoDefaultTool(int v) { setFeatInt(L"demoDefaultTool", v); }
int Setting::getDemoEdgeBehavior() { return featInt(L"demoEdgeBehavior", 0); }
void Setting::setDemoEdgeBehavior(int v) { setFeatInt(L"demoEdgeBehavior", v); }
int Setting::getToolDefaultWidth()
{
	return std::clamp(featInt(L"toolDefaultWidth", 4), 1, 10);
}
void Setting::setToolDefaultWidth(int v)
{
	setFeatInt(L"toolDefaultWidth", std::clamp(v, 1, 10));
}
// —— 初始属性 ——
namespace {
	JsonObject toolDesignRoot(JsonObject& features)
	{
		if (!features.HasKey(L"toolDesign")
			|| features.GetNamedValue(L"toolDesign").ValueType() != JsonValueType::Object)
			features.SetNamedValue(L"toolDesign", JsonObject{});
		return features.GetNamedObject(L"toolDesign");
	}
}
bool Setting::hasToolDesign(const std::wstring& toolId)
{
	if (toolId.empty()) return false;
	auto features = featuresObj();
	if (!features.HasKey(L"toolDesign")
		|| features.GetNamedValue(L"toolDesign").ValueType() != JsonValueType::Object)
		return false;
	auto design = features.GetNamedObject(L"toolDesign");
	if (!design.HasKey(toolId)) return false;
	return design.GetNamedValue(toolId).ValueType() == JsonValueType::Object;
}
int Setting::getToolDesignInt(const std::wstring& toolId, const std::wstring& key, int def)
{
	if (toolId.empty()) return def;
	auto features = featuresObj();
	if (!features.HasKey(L"toolDesign")
		|| features.GetNamedValue(L"toolDesign").ValueType() != JsonValueType::Object)
		return def;
	auto design = features.GetNamedObject(L"toolDesign");
	if (!design.HasKey(toolId)) return def;
	auto one = design.GetNamedObject(toolId, nullptr);
	if (!one || !one.HasKey(key)) return def;
	return (int)one.GetNamedNumber(key, (double)def);
}
void Setting::setToolDesignInt(const std::wstring& toolId, const std::wstring& key, int value)
{
	if (toolId.empty() || key.empty()) return;
	auto features = featuresObj();
	auto design = toolDesignRoot(features);
	JsonObject one = design.HasKey(toolId) ? design.GetNamedObject(toolId, JsonObject{}) : JsonObject{};
	one.SetNamedValue(key, JsonValue::CreateNumberValue((double)value));
	design.SetNamedValue(toolId, one);
	features.SetNamedValue(L"toolDesign", design);
	features.SetNamedValue(L"toolDesignUsed", JsonValue::CreateBooleanValue(true));
	save();
}
std::wstring Setting::getToolDesignStr(const std::wstring& toolId, const std::wstring& key, const std::wstring& def)
{
	if (toolId.empty() || key.empty()) return def;
	auto features = featuresObj();
	if (!features.HasKey(L"toolDesign")
		|| features.GetNamedValue(L"toolDesign").ValueType() != JsonValueType::Object)
		return def;
	auto design = features.GetNamedObject(L"toolDesign");
	if (!design.HasKey(toolId)) return def;
	auto one = design.GetNamedObject(toolId, nullptr);
	if (!one || !one.HasKey(key)) return def;
	auto v = one.GetNamedValue(key);
	if (v.ValueType() != JsonValueType::String) return def;
	return std::wstring{ one.GetNamedString(key, def.c_str()) };
}
void Setting::setToolDesignStr(const std::wstring& toolId, const std::wstring& key, const std::wstring& value)
{
	if (toolId.empty() || key.empty()) return;
	auto features = featuresObj();
	auto design = toolDesignRoot(features);
	JsonObject one = design.HasKey(toolId) ? design.GetNamedObject(toolId, JsonObject{}) : JsonObject{};
	one.SetNamedValue(key, JsonValue::CreateStringValue(value));
	design.SetNamedValue(toolId, one);
	features.SetNamedValue(L"toolDesign", design);
	features.SetNamedValue(L"toolDesignUsed", JsonValue::CreateBooleanValue(true));
	save();
}
bool Setting::hasAnyToolDesign()
{
	return featBool(L"toolDesignUsed", false);
}
void Setting::clearToolDesign()
{
	auto features = featuresObj();
	if (features.HasKey(L"toolDesign")) features.Remove(L"toolDesign");
	features.SetNamedValue(L"toolDesignUsed", JsonValue::CreateBooleanValue(false));
	save();
}
bool Setting::getRememberToolStyle() { return featBool(L"rememberToolStyle", false); }
void Setting::setRememberToolStyle(bool on) { setFeatBool(L"rememberToolStyle", on); }
// 「初始颜色」：默认值与截图属性栏色板首色（ToolSub::colors[0]）保持一致。
// 存成 Number：0xFF272CFF 这类值超出 int 正数范围，按 double 存/取才不会丢位。
UINT32 Setting::getToolInitColor()
{
	auto f = featuresObj();
	if (!f.HasKey(L"toolInitColor")
		|| f.GetNamedValue(L"toolInitColor").ValueType() != JsonValueType::Number)
		return 0xFF272CFFu;
	return static_cast<UINT32>(f.GetNamedValue(L"toolInitColor").GetNumber());
}
void Setting::setToolInitColor(UINT32 rgba)
{
	featuresObj().SetNamedValue(L"toolInitColor", JsonValue::CreateNumberValue(static_cast<double>(rgba)));
	save();
}
bool Setting::getToolColorLink() { return featBool(L"toolColorLink", false); }
void Setting::setToolColorLink(bool on) { setFeatBool(L"toolColorLink", on); }
namespace {
	JsonObject toolLastRoot(JsonObject& features)
	{
		if (!features.HasKey(L"toolLast")
			|| features.GetNamedValue(L"toolLast").ValueType() != JsonValueType::Object)
			features.SetNamedValue(L"toolLast", JsonObject{});
		return features.GetNamedObject(L"toolLast");
	}
}
int Setting::getToolLastInt(const std::wstring& toolId, const std::wstring& key, int def)
{
	if (toolId.empty() || key.empty()) return def;
	auto features = featuresObj();
	if (!features.HasKey(L"toolLast")
		|| features.GetNamedValue(L"toolLast").ValueType() != JsonValueType::Object)
		return def;
	auto last = features.GetNamedObject(L"toolLast");
	if (!last.HasKey(toolId)) return def;
	auto one = last.GetNamedObject(toolId, nullptr);
	if (!one || !one.HasKey(key)) return def;
	return (int)one.GetNamedNumber(key, (double)def);
}
void Setting::setToolLastInt(const std::wstring& toolId, const std::wstring& key, int value)
{
	if (toolId.empty() || key.empty()) return;
	auto features = featuresObj();
	auto last = toolLastRoot(features);
	JsonObject one = last.HasKey(toolId) ? last.GetNamedObject(toolId, JsonObject{}) : JsonObject{};
	one.SetNamedValue(key, JsonValue::CreateNumberValue((double)value));
	last.SetNamedValue(toolId, one);
	features.SetNamedValue(L"toolLast", last);
	save();
}
// 悬停预览：历史记录 / 剪切板卡片停悬时弹出大图或文字卡（默认关闭）
bool Setting::getHoverPreview() { return featBool(L"hoverPreview", false); }
void Setting::setHoverPreview(bool on) { setFeatBool(L"hoverPreview", on); }
// 记住浮窗尺寸：拖过快捷翻译 / 剪切板的边角后，下次呼出沿用上次的尺寸。
// 关闭即遗忘：尺寸只在开关打开期间有效，关掉时（以及下次重新打开时）清掉旧记录，
// 再次呼出浮窗回到默认尺寸，需要重新调整。
bool Setting::getRememberFloatSize() { return featBool(L"rememberFloatSize", false); }
void Setting::setRememberFloatSize(bool on)
{
	const bool wasOn = getRememberFloatSize();
	if (!on || !wasOn) forgetFloatSizeKeys();
	setFeatBool(L"rememberFloatSize", on);
}
bool Setting::forgetFloatSizeKeys()
{
	auto f = featuresObj();
	bool hadSaved = false;
	for (const wchar_t* key : { L"clipboardPanelW", L"clipboardPanelH", L"quickTranslateW", L"quickTranslateH" })
	{
		if (!f.HasKey(key)) continue;
		f.Remove(key);
		hadSaved = true;
	}
	return hadSaved;
}
int Setting::getClipboardFloatPosition() { return std::clamp(featInt(L"clipboardFloatPosition", 0), 0, 4); }
void Setting::setClipboardFloatPosition(int v) { setFeatInt(L"clipboardFloatPosition", std::clamp(v, 0, 4)); }
int Setting::getClipboardFloatPageSize()
{
	const int v = featInt(L"clipboardFloatPageSize", ClipboardPaging::kDefaultPageSize);
	if (v < 0 || v > ClipboardPaging::kMaxPageSize) return ClipboardPaging::kUnlimitedPageSize;
	return (std::max)(v, ClipboardPaging::kMinPageSize);
}
void Setting::setClipboardFloatPageSize(int v)
{
	if (v < 0 || v > ClipboardPaging::kMaxPageSize) v = ClipboardPaging::kUnlimitedPageSize;
	else v = (std::max)(v, ClipboardPaging::kMinPageSize);
	setFeatInt(L"clipboardFloatPageSize", v);
}
int Setting::getClipboardPanelW() { return getRememberFloatSize() ? featInt(L"clipboardPanelW", 0) : 0; }
int Setting::getClipboardPanelH() { return getRememberFloatSize() ? featInt(L"clipboardPanelH", 0) : 0; }
void Setting::setClipboardPanelSize(int w, int h)
{
	if (!getRememberFloatSize()) return;
	if (w > 0) setFeatInt(L"clipboardPanelW", w);
	if (h > 0) setFeatInt(L"clipboardPanelH", h);
}
int Setting::getQuickTranslateW() { return getRememberFloatSize() ? featInt(L"quickTranslateW", 0) : 0; }
int Setting::getQuickTranslateH() { return getRememberFloatSize() ? featInt(L"quickTranslateH", 0) : 0; }
void Setting::setQuickTranslateSize(int w, int h)
{
	if (!getRememberFloatSize()) return;
	if (w > 0) setFeatInt(L"quickTranslateW", w);
	if (h > 0) setFeatInt(L"quickTranslateH", h);
}
// 剪切板浮层「窗口固定」：用户按下来就一直记着，下次呼出还是固定状态
bool Setting::getClipboardPinned() { return featBool(L"clipboardPinned", false); }
void Setting::setClipboardPinned(bool on) { setFeatBool(L"clipboardPinned", on); }
// 快捷翻译浮层「窗口固定」：与剪切板同一套语义，独立记忆
bool Setting::getQuickTranslatePinned() { return featBool(L"quickTranslatePinned", false); }
void Setting::setQuickTranslatePinned(bool on) { setFeatBool(L"quickTranslatePinned", on); }
bool Setting::getRackFlag(const wchar_t* key, bool def) { return featBool(key, def); }
void Setting::setRackFlag(const wchar_t* key, bool on) { setFeatBool(key, on); }
int Setting::getRackInt(const wchar_t* key, int def) { return featInt(key, def); }
void Setting::setRackInt(const wchar_t* key, int value) { setFeatInt(key, value); }
int Setting::getLastArrowHead() { return featInt(L"lastArrowHead", 0); }
void Setting::setLastArrowHead(int v) { setFeatInt(L"lastArrowHead", v); }
bool Setting::getAutoSaveAfterCapture() { return featBool(L"autoSaveAfterCapture", false); }
void Setting::setAutoSaveAfterCapture(bool on) { setFeatBool(L"autoSaveAfterCapture", on); }
bool Setting::getSaveWindowName() { return featBool(L"saveWindowName", false); }
void Setting::setSaveWindowName(bool on) { setFeatBool(L"saveWindowName", on); }
int Setting::getClipboardOutputMode()
{
	return std::clamp(featInt(L"clipboardOutputMode", 0), 0, 3);
}
void Setting::setClipboardOutputMode(int v) { setFeatInt(L"clipboardOutputMode", std::clamp(v, 0, 3)); }
std::wstring Setting::getSaveFormat() { return featStr(L"saveFormat", L"PNG (*.png)"); }
void Setting::setSaveFormat(const std::wstring& v) { setFeatStr(L"saveFormat", v); }
int Setting::getCaptureFinishAction()
{
	// 老配置只有布尔 copyAsFile：true = 以文件复制，false = 复制图片。
	// 迁移成多档时保持它们原来的行为，之后就以 captureFinishAction 为准。
	const int v = featInt(L"captureFinishAction", -1);
	if (v >= 0 && v <= 3) return v;
	return featBool(L"copyAsFile", false) ? 1 : 0;
}
void Setting::setCaptureFinishAction(int v) { setFeatInt(L"captureFinishAction", v < 0 ? 0 : (v > 3 ? 3 : v)); }
bool Setting::getCancelConfirmDialog() { return featBool(L"cancelConfirmDialog", false); }
void Setting::setCancelConfirmDialog(bool on) { setFeatBool(L"cancelConfirmDialog", on); }

void Setting::restoreFunctionScreenshotDefaults()
{
	setAutoStart(true);
	setRunAsAdmin(false);
	setFindWindowElements(true);
	setCancelConfirmDialog(false);
	setAutoSaveAfterCapture(false);
	setCaptureFinishAction(0);
	setSaveFormat(L"PNG (*.png)");
	setManualSaveFormat(L"");
	setAutoSaveFormat(L"");
	setVideoRecordFormat(L"");
	setTrayClickAction(0);
	setDemoDefaultTool(0);
	setDemoEdgeBehavior(0);
	setPinWheelAction(0);
	setPinAutoOcr(false);
	setPinAutoFit(true);
	setPinDoubleClickAction(0);
	setPinOpacity(100);
}

// 「功能设置」各子页的「恢复默认」：把该子页的每一项写回出厂值。
// 视频录制：编码/画质/帧率/GIF/声音/录制附加项，外加高亮圆颜色（删覆盖项 → 回落默认品牌绿）
void Setting::restoreFunctionRecordDefaults()
{
	setVideoQuality(4);
	setVideoFps(0);
	setGifQuality(1);
	setGifFps(1);
	setGifFormat(0);
	setRecordMic(0);
	setVideoEncoder(0);
	setEncodeSpeed(1);
	setHwAccel(true);
	setSoftwareEncoderThreads(0);
	setHideToolbarInRecord(true);
	setKeyOverlayPos(kKeyOverlayNone);
	setSelFollowMouse(false);
	setRecordDefaultPierce(false);
	setMouseTrailEffect(kMouseTrailNone);
	setMouseClickEffect(kMouseClickNone);
	featuresObj().Remove(L"mouseHighlightColor");
	featuresObj().Remove(L"mouseHighlight");   // 旧版布尔开关一并清掉
	save();
}

// 快捷浮窗：剪切板、浮窗尺寸与悬停预览相关的行为开关 / 保留策略。
// 「剪切板加密」不在恢复默认范围内：它涉及 local.json ↔ local.fow 的数据迁移，
// 只能在用户确认后由开关本身切换，不能被「恢复默认」静默改写。
void Setting::restoreFunctionQuickFloatDefaults()
{
	setRememberFloatSize(false);
	setClipboardFloatPosition(0);
	setClipboardFloatPageSize(ClipboardPaging::kDefaultPageSize);
	setClipboardRetentionDays(-1);
	setClipboardOutputMode(0);
	setHoverPreview(false);
	PluginHost::instance().onSettingChanged(L"hoverPreview");
}

// 文件输出：文件名模板、目录、历史保留天数与「停用历史记录」都回到出厂值
void Setting::restoreFunctionOutputDefaults()
{
	setManualSaveFormat(L"");
	setAutoSaveFormat(L"");
	setScreenshotDir(L"");
	setVideoRecordFormat(L"");
	setRecordDir(L"");
	setHistoryRetentionDays(-1);
	setDisableCaptureHistory(false);
}

// 文本识别：回到默认的离线 PP-OCRv6 标准（未安装时运行时会自动回落轻量/系统 OCR）
void Setting::restoreFunctionOcrDefaults()
{
	setOcrEngine(0);
	setOcrPackVariant(1);
	setOcrResultMode(0);
	setOcrAutoCopyResult(true);
	setPinCopyOcrText(false);
}

// 翻译：回到默认在线服务与「非」字典模式；语种不在本子页里，不动
void Setting::restoreFunctionTranslateDefaults()
{
	setTranslateProvider(L"youdao");
	setTranslateDictMode(false);
	setTranslateMsTone(L"standard");
	setQuickTranslateNewSession(false);
	setMcpEnabled(true);
}

// 其他功能：功能提示开、快捷键提示关、记忆工具样式关、静默截图开、
// 全屏参考线关、图片自动识别开、以图片复制关、保存窗口名关
void Setting::restoreFunctionOtherDefaults()
{
	setFeatureTips(true);
	setHotkeyTip(false);
	setRememberToolStyle(false);
	setSilentCapture(true);
	setCaptureToolbarAlign(0);
	setPauseHotkeysFullscreen(false);
	setCaptureGuideLines(false);
	setClipboardAutoOcr(true);
	setTranslateCopyImage(false);
	setSaveWindowName(false);
	setKeySimulationMode(kKeySimOff);
	setFeatureDemoEnabled(false);
}

// —— 与上面的 restore* 成对：判断该子页是否**仍是出厂值**（供「恢复默认」按钮置灰）——
// 判据统一取"restore* 会不会真的改动什么"：每项都与 restore 写回的值比一遍。改默认值时两处一起改。
bool Setting::functionScreenshotAtDefaults()
{
	// 内置 Administrator 账户的「以管理员身份运行」恒为开且无法关闭，故不参与判定；
	// 否则该子页永远不会被判为默认状态，「恢复默认」按钮将始终可用
	const bool runAsAdminDefault = Util::isBuiltinAdminAccount() || !getRunAsAdmin();
	return getAutoStart() && runAsAdminDefault
		&& getFindWindowElements() && !getCancelConfirmDialog() && !getAutoSaveAfterCapture()
		&& getCaptureFinishAction() == 0 && getSaveFormat() == L"PNG (*.png)"
		&& getManualSaveFormat().empty() && getAutoSaveFormat().empty()
		&& getVideoRecordFormat().empty() && getTrayClickAction() == 0
		&& getDemoDefaultTool() == 0 && getDemoEdgeBehavior() == 0
		&& getPinWheelAction() == 0 && !getPinAutoOcr() && getPinAutoFit()
		&& getPinDoubleClickAction() == 0 && getPinOpacity() == 100;
}

bool Setting::functionRecordAtDefaults()
{
	return getVideoQuality() == 4 && getVideoFps() == 0 && getGifQuality() == 1
		&& getGifFps() == 1 && getGifFormat() == 0 && getRecordMic() == 0
		&& getVideoEncoder() == 0 && getEncodeSpeed() == 1 && getHwAccel()
		&& getSoftwareEncoderThreads() == 0
		&& getHideToolbarInRecord() && getKeyOverlayPos() == kKeyOverlayNone && !getSelFollowMouse()
		&& !getRecordDefaultPierce()
		&& getMouseTrailEffect() == kMouseTrailNone
		&& getMouseClickEffect() == kMouseClickNone
		&& getMouseHighlightColor() == 0x0FDC78FF;
}

bool Setting::functionQuickFloatAtDefaults()
{
	return !getRememberFloatSize() && getClipboardRetentionDays() == -1
		&& getClipboardFloatPosition() == 0
		&& getClipboardFloatPageSize() == ClipboardPaging::kDefaultPageSize
		&& getClipboardOutputMode() == 0 && !getHoverPreview();
}

bool Setting::functionOutputAtDefaults()
{
	return getManualSaveFormat().empty() && getAutoSaveFormat().empty()
		&& getScreenshotDir().empty()
		&& getVideoRecordFormat().empty() && getRecordDir().empty()
		&& getHistoryRetentionDays() == -1 && !getDisableCaptureHistory();
}

bool Setting::functionOcrAtDefaults()
{
	return getOcrEngine() == 0 && getOcrPackVariant() == 1
		&& getOcrResultMode() == 0 && getOcrAutoCopyResult() && !getPinCopyOcrText();
}

bool Setting::functionTranslateAtDefaults()
{
	return getTranslateProvider() == L"youdao" && !getTranslateDictMode()
		&& getTranslateMsTone() == L"standard" && !getQuickTranslateNewSession()
		&& getMcpEnabled();
}

bool Setting::functionOtherAtDefaults()
{
	return getFeatureTips() && !getHotkeyTip()
		&& !getRememberToolStyle() && !getCaptureGuideLines()
		&& getSilentCapture() && getCaptureToolbarAlign() == 0
		&& !getPauseHotkeysFullscreen() && getClipboardAutoOcr()
		&& !getTranslateCopyImage() && !getSaveWindowName()
		&& getKeySimulationMode() == kKeySimOff
		&& !getFeatureDemoEnabled();
}

int Setting::getVideoQuality() { return featInt(L"videoQuality", 4); }
void Setting::setVideoQuality(int v) { setFeatInt(L"videoQuality", v); }
int Setting::getVideoFps() { return featInt(L"videoFps", 0); }
void Setting::setVideoFps(int v) { setFeatInt(L"videoFps", v); }
int Setting::getGifQuality() { return featInt(L"gifQuality", 1); }
void Setting::setGifQuality(int v) { setFeatInt(L"gifQuality", v); }
int Setting::getGifFps() { return featInt(L"gifFps", 1); }
void Setting::setGifFps(int v) { setFeatInt(L"gifFps", v); }
int Setting::getGifFormat() { return featInt(L"gifFormat", 0); }
void Setting::setGifFormat(int v) { setFeatInt(L"gifFormat", v); }
int Setting::getRecordMic() { return featInt(L"recordMic", 0); }
void Setting::setRecordMic(int v) { setFeatInt(L"recordMic", v); }
int Setting::getVideoEncoder() { return featInt(L"videoEncoder", 0); }
void Setting::setVideoEncoder(int v) { setFeatInt(L"videoEncoder", v); }
int Setting::getEncodeSpeed() { return featInt(L"encodeSpeed", 1); }
void Setting::setEncodeSpeed(int v) { setFeatInt(L"encodeSpeed", v); }
bool Setting::getHwAccel()
{
	// 默认启用硬件编码（AMD AMF / NVENC）。微软软件编码器（Microsoft H.264 Encoder MFT）
	// 在质量模式下会省略擦除旧内容所需的残差，快速拖动窗口时产生整屏残影；
	// 硬件编码器使用恒定 QP 可避免这一问题。
	// 旧配置（包括此前显式关闭硬件编码的配置）一次性迁移为启用，之后仍可在设置中关闭。
	if (!featBool(L"recHwAccelDefault", false))
	{
		setFeatBool(L"recHwAccelDefault", true);
		setFeatBool(L"hwAccel", true);
	}
	return featBool(L"hwAccel", true);
}
void Setting::setHwAccel(bool on) { setFeatBool(L"hwAccel", on); }
int Setting::getSoftwareEncoderThreads()
{
	const int v = featInt(L"softwareEncoderThreads", 0);
	return v >= 1 && v <= kMaxSoftwareEncoderThreads ? v : 0;
}
void Setting::setSoftwareEncoderThreads(int v)
{
	setFeatInt(L"softwareEncoderThreads",
		v >= 1 && v <= kMaxSoftwareEncoderThreads ? v : 0);
}
bool Setting::getHideToolbarInRecord() { return featBool(L"hideToolbarInRecord", true); }
void Setting::setHideToolbarInRecord(bool on) { setFeatBool(L"hideToolbarInRecord", on); }
int Setting::getKeyOverlayPos()
{
	const int v = featInt(L"keyOverlayPos", -1);
	if (v == kKeyOverlayLeft || v == kKeyOverlayRight
		|| v == kKeyOverlayNone || v == kKeyOverlayCenter) return v;
	// 老配置只有布尔 showKeystrokes（开/关）：开过就按「视窗左侧」显示，没开过就是关闭
	return featBool(L"showKeystrokes", false) ? kKeyOverlayLeft : kKeyOverlayNone;
}
void Setting::setKeyOverlayPos(int pos)
{
	setFeatInt(L"keyOverlayPos", std::clamp(pos, kKeyOverlayLeft, kKeyOverlayCenter));
}
bool Setting::getSelFollowMouse() { return featBool(L"selFollowMouse", false); }
void Setting::setSelFollowMouse(bool on) { setFeatBool(L"selFollowMouse", on); }
bool Setting::getRecordDefaultPierce() { return featBool(L"recordDefaultPierce", false); }
void Setting::setRecordDefaultPierce(bool on) { setFeatBool(L"recordDefaultPierce", on); }
int Setting::getMouseTrailEffect()
{
	auto f = featuresObj();
	if (f.HasKey(L"mouseTrailEffect")
		&& f.GetNamedValue(L"mouseTrailEffect").ValueType() == JsonValueType::Number) {
		const int v = static_cast<int>(f.GetNamedValue(L"mouseTrailEffect").GetNumber());
		if (v < kMouseTrailHighlight || v > kMouseTrailMagnifier) return kMouseTrailNone;
		return v;
	}
	// 旧配置只有布尔 mouseHighlight（开 = 高亮提醒，关 = 无）
	return featBool(L"mouseHighlight", false) ? kMouseTrailHighlight : kMouseTrailNone;
}
void Setting::setMouseTrailEffect(int effect)
{
	const int v = (effect < kMouseTrailHighlight || effect > kMouseTrailMagnifier)
		? kMouseTrailNone : effect;
	setFeatInt(L"mouseTrailEffect", v);
	// 新键已经落盘，旧布尔开关不再需要（避免以后读不到新键时又按旧值回退）
	if (featuresObj().HasKey(L"mouseHighlight")) {
		featuresObj().Remove(L"mouseHighlight");
		save();
	}
}
bool Setting::getMouseHighlight() { return getMouseTrailEffect() == kMouseTrailHighlight; }
void Setting::setMouseHighlight(bool on)
{
	setMouseTrailEffect(on ? kMouseTrailHighlight : kMouseTrailNone);
}
int Setting::getMouseClickEffect()
{
	const int v = featInt(L"mouseClickEffect", kMouseClickNone);
	// 2 是旧版的「无」，3 是新增的「光标波纹组合」；未知值一律按「无」
	if (v < kMouseClickRipple || v > kMouseClickCombo) return kMouseClickNone;
	return v;
}
void Setting::setMouseClickEffect(int effect)
{
	const int v = (effect < kMouseClickRipple || effect > kMouseClickCombo)
		? kMouseClickNone : effect;
	setFeatInt(L"mouseClickEffect", v);
}
UINT32 Setting::getMouseHighlightColor()
{
	auto f = featuresObj();
	if (!f.HasKey(L"mouseHighlightColor")
		|| f.GetNamedValue(L"mouseHighlightColor").ValueType() != JsonValueType::Number)
		return 0x0FDC78FF;   // 默认品牌绿
	return static_cast<UINT32>(f.GetNamedValue(L"mouseHighlightColor").GetNumber());
}
void Setting::setMouseHighlightColor(UINT32 rgba)
{
	featuresObj().SetNamedValue(L"mouseHighlightColor", JsonValue::CreateNumberValue(static_cast<double>(rgba)));
	save();
}

std::wstring Setting::defaultManualSaveFormat() { return L"SnowAir_{{YYYY-MM-DD_HH-mm-ss}}"; }
std::wstring Setting::defaultAutoSaveFormat() { return L"SnowAir_auto_{{YYYY-MM-DD_HH-mm-ss}}"; }
std::wstring Setting::defaultVideoRecordFormat() { return L"SnowAir_Video_{{YYYY-MM-DD_HH-mm-ss}}"; }
// 格式本身刻意不提供 get/set：焦点窗口截图的名字固定，只由「保存窗口名」开关决定用不用。
std::wstring Setting::focusedWindowSaveFormat() { return L"焦点窗口_{{YYYY-MM-DD_HH-mm-ss}}"; }

std::wstring Setting::getManualSaveFormat() { return featStr(L"manualSaveFormat", L""); }
void Setting::setManualSaveFormat(const std::wstring& v) { setFeatStr(L"manualSaveFormat", v); }
std::wstring Setting::getAutoSaveFormat() { return featStr(L"autoSaveFormat", L""); }
void Setting::setAutoSaveFormat(const std::wstring& v) { setFeatStr(L"autoSaveFormat", v); }
std::wstring Setting::getVideoRecordFormat() { return featStr(L"videoRecordFormat", L""); }
void Setting::setVideoRecordFormat(const std::wstring& v) { setFeatStr(L"videoRecordFormat", v); }

std::wstring Setting::getScreenshotDir() { return featStr(L"screenshotDir", L""); }
void Setting::setScreenshotDir(const std::wstring& v) { setFeatStr(L"screenshotDir", v); }
std::wstring Setting::getRecordDir() { return featStr(L"recordDir", L""); }
void Setting::setRecordDir(const std::wstring& v) { setFeatStr(L"recordDir", v); }

int Setting::getHistoryRetentionDays() { return featInt(L"historyRetentionDays", -1); }
void Setting::setHistoryRetentionDays(int days)
{
	// UI 里输入 0 = 取消，不会把 0 写进来；万一有调用方写 0，按永久保留兜底 ——
	// 否则 pruneExpiredHistory 会把「保留 0 天」解释成清空全部历史。
	// 超过自定义上限（3333 天）也按永久保留。
	if (days <= 0 || days > 3333) days = -1;
	setFeatInt(L"historyRetentionDays", days);
}
int Setting::getClipboardRetentionDays() { return featInt(L"clipboardRetentionDays", -1); }
void Setting::setClipboardRetentionDays(int days)
{
	// 与文件保留天数同一口径：0 / 超过 3333 天 = 永久保留，1-3333 天可自定义。
	if (days <= 0 || days > 3333) days = -1;
	setFeatInt(L"clipboardRetentionDays", days);
	pruneExpiredClipboard();
}
bool Setting::getClipboardAutoOcr() { return featBool(L"clipboardAutoOcr", true); }
void Setting::setClipboardAutoOcr(bool on) { setFeatBool(L"clipboardAutoOcr", on); }
int Setting::getCaptureTrailDepth()
{
    // 0 = 无；1-3333 = 自定义保留数量；-1 = 不限制。
    // 1 与 0 一样没有可回溯的历史，但保留用户输入值，避免自定义框里填 1 被读回 0。
    return featInt(L"captureTrailDepth", 0);
}
void Setting::setCaptureTrailDepth(int depth)
{
    // 超过最大值按「不限制」；其它非法值（<-1）兜底为 0（无）。
    if (depth > 3333) depth = -1;
    else if (depth < -1) depth = 0;
    setFeatInt(L"captureTrailDepth", depth);
}
bool Setting::getDisableCaptureHistory() { return featBool(L"disableCaptureHistory", false); }
void Setting::setDisableCaptureHistory(bool on) { setFeatBool(L"disableCaptureHistory", on); }
int Setting::getAppTheme() { return featInt(L"appTheme", 0); }
void Setting::setAppTheme(int v) { setFeatInt(L"appTheme", v); }

// 全局热键。RegisterHotKey 是"先注册先独占"的语义，挡不住别的程序用低级键盘钩子抢键，
// 所以这里的策略是：
//   1) 每条仍先正常 RegisterHotKey，无论成功与否都保留它作为钩子不可用时的备用通道；
//   2) 所有生效的全局热键一律交给低级键盘钩子接管 —— 钩子先于系统热键分发拿到按键，
//      并且会定期、以及前台切换后重装自己，把本钩子排回链头，抢在别的程序之前；
//   3) 没被 RegisterHotKey 接管的项再起一个低频重试，等对方释放组合后补上系统注册。
namespace {
    // 组合键里是否带 Win；带 Win 的返回它的主键 vk（没有主键时返回 0）
    UINT chordWinMainKey(const std::wstring& chord)
    {
        std::wstring lower = chord;
        std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
        bool hasWin = false;
        UINT key = 0;
        for (auto& part : Ling::Util::splitStr(lower, L'+')) {
            if (part == L"win" || part == L"lwin" || part == L"rwin") hasWin = true;
            else if (!part.empty()) key = Ling::Util::strToKey(part);
        }
        return hasWin ? key : 0;
    }

    // PrintScreen 不能走 RegisterHotKey：Windows 11 上对 VK_SNAPSHOT 的注册可能返回成功，
    // 但按键会被系统截图入口优先处理，窗口收不到 WM_HOTKEY。始终交给低级键盘钩子，
    // 它能在系统处理该键之前拿到 VK_SNAPSHOT 并消费掉。
    bool chordUsesPrintScreen(const std::wstring& chord)
    {
        std::wstring lower = chord;
        std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
        for (auto& part : Ling::Util::splitStr(lower, L'+'))
            if (!part.empty() && Ling::Util::strToKey(part) == VK_SNAPSHOT) return true;
        return false;
    }

}

void Setting::applyHotkeys()
{
    auto* lingApp = Ling::App::get();
    if (!lingApp) return;
    // 已让给同机的完整版：一个全局热键都不注册（否则同一按键会触发两遍动作）
    if (hotkeysYielded_) return;
    // 先全部注销，再按当前配置重注册（配置改过、或让位后恢复都要走这一遍）
    for (const auto& hk : kHotkeys) lingApp->unRegHotKey(hk.msgId);
    hotkeyFallbackIds_.clear();
    reinstallHotkeys(false);
}

void Setting::retryFailedHotkeys()
{
    if (hotkeysYielded_) {
        stopHotkeyRetry();
        return;
    }
    reinstallHotkeys(true);
}

// 构建并安装当前生效的全部全局热键。retryOnly=false 总是重建；true 只对上次注册失败的项
// 补一次 RegisterHotKey（已成功注册的保持不动），钩子绑定始终整体重建。
void Setting::reinstallHotkeys(bool retryOnly)
{
    auto* lingApp = Ling::App::get();
    if (!lingApp) return;

    std::vector<HotkeyHook::Binding> hookBindings;
    std::vector<UINT> winHotkeyKeys;
    const bool featureDemoOn = FeatureDemo::isEnabled();
    for (const auto& hk : kHotkeys) {
        if (wcscmp(hk.id, L"feature_demo") == 0 && !featureDemoOn) continue;
        const std::wstring chord = getShortcutKey(hk.id);
        if (chord.empty()) continue;
        const bool othersOff = hotkeysMuted_ || (hotkeysSuppressed_ && !hotkeysFullscreenOverride_);
        if (othersOff && wcscmp(hk.id, L"toggle_hotkeys") != 0) continue;

        // 带 Win 的组合整条交给钩子：RegisterHotKey 吞不掉 Win 键本身（松手会弹开始菜单），
        // 只吞抬起又会留下"Win 一直按着"的残留状态。钩子里按延迟 Win 的方式处理（见 HotkeyHook）。
        // PrintScreen 在 Win11 上 RegisterHotKey 会“成功但不触发”，同样只走钩子。
        const UINT winKey = chordWinMainKey(chord);
        if (winKey) winHotkeyKeys.push_back(winKey);
        if (retryOnly) {
            // 重试只补上次没抢到的组合；已成功注册的保持不动（钩子绑定照旧整体重建）。
            if (!winKey && !chordUsesPrintScreen(chord) && hotkeyFallbackIds_.count(hk.msgId)
                && lingApp->regHotKey(chord, hk.msgId))
                hotkeyFallbackIds_.erase(hk.msgId);
        }
        else {
            bool registered = false;
            if (!winKey && !chordUsesPrintScreen(chord)) registered = lingApp->regHotKey(chord, hk.msgId);
            if (!registered) hotkeyFallbackIds_.insert(hk.msgId);
        }
        // 注册成功的也要挂到钩子上：别的程序后装的低级钩子会把按键先吞掉，系统根本收不到
        // WM_HOTKEY；只有我们的钩子也在链头时才能把这一枪抢回来。
        const std::wstring id{ hk.id };
        hookBindings.push_back({ chord, [id]() {
            if (auto* self = get()) self->runHotkeyAction(id);
        } });
    }

    HotkeyHook::setWinDeferred(!winHotkeyKeys.empty());
    HotkeyHook::setBindings(std::move(hookBindings));
    HotkeyHook::setCopyAttemptObserver([](DWORD clipboardSeq) {
        onExplorerCopyAttempt(clipboardSeq);
    });
    // 只有没被 RegisterHotKey 接管的项才需要定时重试注册。
    if (!hotkeyFallbackIds_.empty()) startHotkeyRetry();
    else stopHotkeyRetry();
}

// —— 快速贴屏：优先贴「当前上下文」，没有上下文时贴剪贴板 ——
//   ① 资源管理器里单击选中的文件 / 文件夹 / 图片 / 视频（不需要先复制）
//   ② 前台窗口里拖选的一段文字（UIA 选区，不需要先复制）
//   ③ 否则贴当前剪贴板内容（文字 / 图片 / 文件）
namespace {
    unsigned clipboardHash(const std::vector<BYTE>& data);

    /* 快速贴屏上绳开关 + 插件在场时，快速贴屏整体交给晾衣架接管。
       图片仍走插件原有的 on_quick_hang；文字和文件走新的可选导出。 */
    bool rackQuickHangEnabled()
    {
        auto* s = Setting::get();
        return s && s->getRackFlag(L"rack.quick_pin_hang", false) &&
               PluginHost::instance().loaded();
    }

    bool quickPinIsImagePath(const std::wstring& path)
    {
        const auto dot = path.find_last_of(L'.');
        if (dot == std::wstring::npos) return false;
        std::wstring e = path.substr(dot + 1);
        for (auto& c : e) c = (wchar_t)towlower(c);
        return e == L"png" || e == L"jpg" || e == L"jpeg" || e == L"webp"
            || e == L"bmp" || e == L"gif" || e == L"avif" || e == L"jxl";
    }

    // 图片贴屏的落点（多屏关键）：
    //   1) 默认落在「光标所在显示器」的工作区中央，而不是 SPI_GETWORKAREA（永远是主屏）。
    //      ClipPin::pinImageAt / WinClipboard::pinAnimatedFile 早就是这套落点，这里以前漏了。
    //   2) 如果这张图就是刚截完的那张（剪贴板来源 + 5 秒内 + 尺寸对得上），直接贴回选区原位，
    //      满足「在哪儿截图就在哪儿显示贴图」。
    // 所有坐标都是物理像素；副屏在左/上时 work.left/top 可以是负数，不能拿 0 当下界。
    void quickPinImage(int w, int h, std::vector<BYTE>& px,
                       const std::wstring& sourcePath = L"",
                       bool fromClipboard = false)
    {
        if (w <= 0 || h <= 0 || px.empty()) return;
        auto* s = Setting::get();
        if (s && s->getRackFlag(L"rack.quick_pin_hang", false)) {
            std::wstring hangPath = sourcePath;
            if (hangPath.empty()) {
                auto dir = s->getRackQuickDir();
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                hangPath = (dir / wfmt(L"quick-%llu.png", GetTickCount64())).wstring();
                if (!Util::saveToFile(hangPath, w, h, px.data())) hangPath.clear();
            }
            if (!hangPath.empty() && PluginHost::instance().loaded()) {
                // "上绳" means the image goes to the rack, not also to a
                // separate pin window on the desktop.
                PluginHost::instance().hangQuickPin(hangPath);
                return;
            }
        }

        // 默认工作区 = 光标所在显示器（与贴屏/历史页单图同一套口径）
        RECT work{};
        POINT cur{};
        GetCursorPos(&cur);
        MONITORINFO mi{ .cbSize = sizeof(MONITORINFO) };
        if (GetMonitorInfoW(MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST), &mi))
            work = mi.rcWork;
        else
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);

        int posX = 0, posY = 0;
        bool atSelection = false;
        if (fromClipboard && s && s->getLastCaptureTick() != 0
            && GetTickCount64() - s->getLastCaptureTick() <= 5000) {
            int lx = 0, ly = 0, lw = 0, lh = 0;
            if (s->getLastCaptureRect(lx, ly, lw, lh)) {
                RECT sel{ lx, ly, lx + lw, ly + lh };
                MONITORINFO smi{ .cbSize = sizeof(MONITORINFO) };
                if (GetMonitorInfoW(MonitorFromRect(&sel, MONITOR_DEFAULTTONEAREST), &smi)) {
                    work = smi.rcWork;
                    // 导出可能带阴影/圆角，尺寸会差几个像素：允许少量误差，按中心对齐。
                    const int dw = w - lw, dh = h - lh;
                    const bool sameSize = std::abs(dw) <= 96 && std::abs(dh) <= 96;
                    const bool insideMonitor = sel.left >= smi.rcMonitor.left
                        && sel.top >= smi.rcMonitor.top
                        && sel.right <= smi.rcMonitor.right
                        && sel.bottom <= smi.rcMonitor.bottom;
                    if (sameSize && insideMonitor) {
                        posX = lx - dw / 2;
                        posY = ly - dh / 2;
                        atSelection = true;
                    }
                }
            }
        }
        const int areaW = (int)work.right - (int)work.left;
        const int areaH = (int)work.bottom - (int)work.top;
        if (!atSelection) {
            posX = (int)work.left + (std::max)(0, (areaW - w) / 2);
            posY = (int)work.top + (std::max)(0, (areaH - h) / 2);
        }
        // 夹回该显示器工作区；副屏负坐标也合法
        const int maxX = (std::max)((int)work.left, (int)work.right - w);
        const int maxY = (std::max)((int)work.top, (int)work.bottom - h);
        posX = std::clamp(posX, (int)work.left, maxX);
        posY = std::clamp(posY, (int)work.top, maxY);

        // 剪贴板图片：监听端已经把它落到了 Clipboard 缓存。能找到就引用那份，不另存贴图历史副本
        std::wstring historyPath = sourcePath;
        if (s && historyPath.empty()) {
            const unsigned hash = clipboardHash(px);
            for (const auto& c : s->getClipboardItems()) {
                if (c.type == L"image" && c.hash == hash && c.width == w && c.height == h
                    && !c.filePath.empty()) {
                    historyPath = c.filePath;
                    break;
                }
            }
        }
        WinPin::initFromData(posX, posY, w, h, px, historyPath);
    }

    // 贴一组文件：单张图片按图片贴图，其余（文件夹 / 视频 / 其它文件）贴成文件贴屏
    void quickPinPaths(const std::vector<std::wstring>& paths, bool fromClipboard = false)
    {
        if (paths.empty()) return;
        if (paths.size() == 1 && quickPinIsImagePath(paths.front())) {
            auto [w, h, px] = Util::loadImagePixels(paths.front());
            if (w > 0 && h > 0 && !px.empty()) {
                quickPinImage(w, h, px, paths.front(), fromClipboard);
                return;
            }
        }
        if (rackQuickHangEnabled() &&
            PluginHost::instance().hangQuickPinPaths(paths)) {
            return;
        }
        ClipPin::showFiles(paths);
    }

    struct ExplorerSelection
    {
        std::vector<std::wstring> files;
        size_t unsupported{ 0 };   // 桌面顶层无法作为普通文件写回的 Shell 命名空间项
    };

    // 压缩包内、搜索结果里的虚拟项也拿不到 SIGDN_FILESYSPATH，但它们通常仍能被
    // 资源管理器正常复制；只把桌面顶层的「此电脑 / 控制面板 / 回收站」等算作不支持，
    // 避免 Ctrl+C 兜底误伤那些仍能正常复制的虚拟视图。
    bool isDesktopNamespaceItem(IShellItem* item)
    {
        if (!item) return false;
        static const std::wstring desktopParsing = [] {
            PIDLIST_ABSOLUTE pidl = nullptr;
            if (FAILED(SHGetFolderLocation(nullptr, CSIDL_DESKTOP, nullptr, 0, &pidl)) || !pidl)
                return std::wstring{};
            PWSTR name = nullptr;
            std::wstring out;
            if (SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_DESKTOPABSOLUTEPARSING, &name)) && name)
            {
                out = name;
                CoTaskMemFree(name);
            }
            CoTaskMemFree(pidl);
            return out;
        }();
        if (desktopParsing.empty()) return false;

        Microsoft::WRL::ComPtr<IShellItem> parent;
        if (FAILED(item->GetParent(parent.GetAddressOf())) || !parent) return false;
        PWSTR name = nullptr;
        std::wstring parentParsing;
        if (SUCCEEDED(parent->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &name)) && name)
        {
            parentParsing = name;
            CoTaskMemFree(name);
        }
        return !parentParsing.empty()
            && _wcsicmp(desktopParsing.c_str(), parentParsing.c_str()) == 0;
    }

    // 从某个 shell 文件夹视图里取出选中项。unsupported 只统计桌面顶层的不支持项；
    // 普通路径不在这里逐项解析快捷方式，只有确认存在不支持项后才做支持名单过滤，
    // 避免普通 Ctrl+C 和快速贴屏为每个 .lnk 都走一次 Shell 解析。
    void appendSelectionPaths(IFolderView* folderView, std::vector<std::wstring>& out,
        size_t* unsupported = nullptr)
    {
        if (!folderView) return;
        Microsoft::WRL::ComPtr<IShellItemArray> items;
        if (FAILED(folderView->Items(SVGIO_SELECTION,
            IID_PPV_ARGS(items.GetAddressOf()))) || !items) return;
        DWORD n = 0;
        items->GetCount(&n);
        for (DWORD k = 0; k < n; ++k) {
            Microsoft::WRL::ComPtr<IShellItem> item;
            if (FAILED(items->GetItemAt(k, item.GetAddressOf())) || !item) continue;
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                out.emplace_back(path);
                CoTaskMemFree(path);
            }
            else if (unsupported && isDesktopNamespaceItem(item.Get())) {
                ++*unsupported;
            }
        }
    }

    // 桌面图标选区：桌面不是前台资源管理器窗口，按 SWC_DESKTOP 单独找桌面 shell 视图
    ExplorerSelection desktopSelectionInfo()
    {
        ExplorerSelection out;
        Microsoft::WRL::ComPtr<IShellWindows> windows;
        if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
            IID_PPV_ARGS(windows.GetAddressOf()))) || !windows) return out;
        VARIANT loc{};
        loc.vt = VT_I4;
        loc.lVal = CSIDL_DESKTOP;
        VARIANT root{};
        root.vt = VT_EMPTY;
        long shellHwnd = 0;
        Microsoft::WRL::ComPtr<IDispatch> disp;
        if (FAILED(windows->FindWindowSW(&loc, &root, SWC_DESKTOP, &shellHwnd,
            SWFO_NEEDDISPATCH, disp.GetAddressOf())) || !disp) return out;
        Microsoft::WRL::ComPtr<IServiceProvider> provider;
        if (FAILED(disp.As(&provider)) || !provider) return out;
        Microsoft::WRL::ComPtr<IShellBrowser> browser;
        if (FAILED(provider->QueryService(SID_STopLevelBrowser,
            IID_PPV_ARGS(browser.GetAddressOf()))) || !browser) return out;
        Microsoft::WRL::ComPtr<IShellView> view;
        if (FAILED(browser->QueryActiveShellView(view.GetAddressOf())) || !view) return out;
        Microsoft::WRL::ComPtr<IFolderView> folderView;
        if (FAILED(view.As(&folderView)) || !folderView) return out;
        appendSelectionPaths(folderView.Get(), out.files, &out.unsupported);
        return out;
    }

    // 资源管理器 / 桌面当前选中的项目
    ExplorerSelection explorerSelectionInfo()
    {
        ExplorerSelection out;
        HWND fg = GetForegroundWindow();
        if (!fg) return out;
        wchar_t cls[64]{};
        if (!GetClassNameW(fg, cls, 64)) return out;
        // 桌面（壁纸 / 图标）也算一次「选中文件」的来源
        if (_wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0
            || _wcsicmp(cls, L"SysListView32") == 0)
            return desktopSelectionInfo();
        if (_wcsicmp(cls, L"CabinetWClass") != 0 && _wcsicmp(cls, L"ExploreWClass") != 0)
            return out;

        Microsoft::WRL::ComPtr<IShellWindows> windows;
        if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
            IID_PPV_ARGS(windows.GetAddressOf()))) || !windows) return out;
        long count = 0;
        windows->get_Count(&count);
        const HWND target = GetAncestor(fg, GA_ROOT);
        for (long i = 0; i < count; ++i) {
            VARIANT index{};
            index.vt = VT_I4;
            index.lVal = i;
            Microsoft::WRL::ComPtr<IDispatch> disp;
            if (FAILED(windows->Item(index, disp.GetAddressOf())) || !disp) continue;
            Microsoft::WRL::ComPtr<IServiceProvider> provider;
            if (FAILED(disp.As(&provider)) || !provider) continue;
            Microsoft::WRL::ComPtr<IShellBrowser> browser;
            if (FAILED(provider->QueryService(SID_STopLevelBrowser,
                IID_PPV_ARGS(browser.GetAddressOf()))) || !browser) continue;
            // 只认前台那一个浏览窗口：多开资源管理器时不能贴错窗口的选中项。
            // 两边都归一到顶层窗再比，兼容不同系统版本里浏览器窗口挂在不同层级的情况。
            Microsoft::WRL::ComPtr<IOleWindow> oleWindow;
            HWND viewHwnd{};
            if (FAILED(browser.As(&oleWindow)) || !oleWindow
                || FAILED(oleWindow->GetWindow(&viewHwnd)) || !viewHwnd)
                continue;
            if (GetAncestor(viewHwnd, GA_ROOT) != target) continue;
            Microsoft::WRL::ComPtr<IShellView> view;
            if (FAILED(browser->QueryActiveShellView(view.GetAddressOf())) || !view) continue;
            Microsoft::WRL::ComPtr<IFolderView> folderView;
            if (FAILED(view.As(&folderView)) || !folderView) continue;
            appendSelectionPaths(folderView.Get(), out.files, &out.unsupported);
            break;
        }
        return out;
    }

    // Ctrl+C 按下时先记住选区；资源管理器自己的复制命令随后若无更新，就由这里兜底。
    void onExplorerCopyAttempt(DWORD clipboardSeq)
    {
        auto* s = Setting::get();
        if (!s || !g_clipWnd) return;
        ExplorerSelection selection = explorerSelectionInfo();
        if (selection.unsupported == 0) return;
        const HWND fg = GetForegroundWindow();
        if (!fg) return;
        const Util::WindowIdentity source = Util::windowIdentity(fg);
        if (s->isWindowBlacklisted(source.title, source.process, source.description)) return;
        g_explorerCopyAttempt.pending = true;
        g_explorerCopyAttempt.clipboardSeq = clipboardSeq;
        g_explorerCopyAttempt.unsupported = selection.unsupported;
        g_explorerCopyAttempt.supported = supportedClipboardFiles(selection.files);
        g_explorerCopyAttempt.sourceApp = source.imagePath;
        // 新的复制按键覆盖上一次等待；窗口销毁时也会清理。
        KillTimer(g_clipWnd, kExplorerCopyTimer);
        SetTimer(g_clipWnd, kExplorerCopyTimer, kExplorerCopyDelayMs, nullptr);
    }

    // 前台窗口里拖选的文字：UIA TextPattern 的当前选区（不改动剪贴板）。
    // hasTextPattern 用来区分「没选中」和「这个程序不提供 UIA 选区」：前者不该再补 Ctrl+C，
    // 否则编辑器会把当前整行复制进来（快捷翻译浮层的选区兜底依赖这一点）。
    struct ForegroundSelection
    {
        bool hasTextPattern{ false };
        std::wstring text;
    };

    ForegroundSelection probeForegroundSelection()
    {
        ForegroundSelection out;
        HWND fg = GetForegroundWindow();
        if (!fg) return out;
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        if (pid == 0 || pid == GetCurrentProcessId()) return out;   // 自己的窗口不算
        Microsoft::WRL::ComPtr<IUIAutomation> automation;
        if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(automation.GetAddressOf()))) || !automation) return out;
        // 个别程序的 UIA 提供者响应很慢：为跨进程调用设置上限，避免阻塞热键回调
        Microsoft::WRL::ComPtr<IUIAutomation2> automation2;
        if (SUCCEEDED(automation.As(&automation2)) && automation2) {
            automation2->put_ConnectionTimeout(200);
            automation2->put_TransactionTimeout(400);
        }

        // 从某个元素上读 TextPattern 选区；不支持就返回空
        auto selectionOf = [&out](IUIAutomationElement* element) -> std::wstring {
            if (!element) return {};
            Microsoft::WRL::ComPtr<IUnknown> patternUnknown;
            if (FAILED(element->GetCurrentPattern(UIA_TextPatternId,
                patternUnknown.GetAddressOf())) || !patternUnknown) return {};
            out.hasTextPattern = true;   // 拿得到 Pattern：之后的空选区就是"真没选"
            Microsoft::WRL::ComPtr<IUIAutomationTextPattern> pattern;
            if (FAILED(patternUnknown.As(&pattern)) || !pattern) return {};
            Microsoft::WRL::ComPtr<IUIAutomationTextRangeArray> ranges;
            if (FAILED(pattern->GetSelection(ranges.GetAddressOf())) || !ranges) return {};
            int n = 0;
            ranges->get_Length(&n);
            std::wstring text;
            for (int i = 0; i < n; ++i) {
                Microsoft::WRL::ComPtr<IUIAutomationTextRange> range;
                if (FAILED(ranges->GetElement(i, range.GetAddressOf())) || !range) continue;
                BSTR part = nullptr;
                if (SUCCEEDED(range->GetText(-1, &part)) && part) {
                    text += part;
                    SysFreeString(part);
                }
            }
            return text;
        };

        std::wstring text;
        // 先看焦点元素：文本控件 / 浏览器文档通常把 TextPattern 挂在焦点元素上
        Microsoft::WRL::ComPtr<IUIAutomationElement> focused;
        if (SUCCEEDED(automation->GetFocusedElement(focused.GetAddressOf())) && focused) {
            int elPid = 0;
            if (SUCCEEDED(focused->get_CurrentProcessId(&elPid)) && elPid == pid)
                text = selectionOf(focused.Get());
        }
        // 焦点元素不提供 TextPattern（比如焦点在整窗上）时退回窗口元素
        if (text.empty()) {
            Microsoft::WRL::ComPtr<IUIAutomationElement> windowElement;
            if (SUCCEEDED(automation->ElementFromHandle(fg, windowElement.GetAddressOf())) && windowElement)
                text = selectionOf(windowElement.Get());
        }
        while (!text.empty() && iswspace(text.front())) text.erase(text.begin());
        while (!text.empty() && iswspace(text.back())) text.pop_back();
        out.text = std::move(text);
        return out;
    }

    std::wstring foregroundSelectedText()
    {
        return probeForegroundSelection().text;
    }

    // 当前剪贴板内容（只读，不写历史索引）
    struct QuickPinPayload {
        std::wstring text;
        std::vector<std::wstring> files;
        int w{ 0 }, h{ 0 };
        std::vector<BYTE> pixels;
    };

    QuickPinPayload readClipboardForPin()
    {
        QuickPinPayload out;
        bool opened = false;
        for (int attempt = 0; attempt < 10 && !opened; ++attempt) {
            if (OpenClipboard(g_clipWnd)) opened = true;
            else Sleep(5);
        }
        if (!opened) return out;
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
        }
        else if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
            if (const auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
                out.text = p;
                GlobalUnlock(h);
            }
        }
        else if (HANDLE ha = GetClipboardData(CF_TEXT)) {
            if (const auto* p = static_cast<const char*>(GlobalLock(ha))) {
                const int len = MultiByteToWideChar(CP_ACP, 0, p, -1, nullptr, 0);
                if (len > 1) {
                    std::wstring w((size_t)len - 1, L'\0');
                    MultiByteToWideChar(CP_ACP, 0, p, -1, w.data(), len);
                    out.text = std::move(w);
                }
                GlobalUnlock(ha);
            }
        }
        else {
            // 优先级与监听端一致：PNG → DIBV5/DIB → CF_BITMAP
            static const UINT pngFmt = RegisterClipboardFormatW(L"PNG");
            bool ok = false;
            if (HANDLE hp = GetClipboardData(pngFmt))
                ok = pngToBgra(hp, out.w, out.h, out.pixels);
            if (!ok) {
                HANDLE hb = GetClipboardData(CF_DIBV5);
                if (!hb) hb = GetClipboardData(CF_DIB);
                if (hb) ok = dibToBgra(hb, out.w, out.h, out.pixels);
            }
            if (!ok) {
                if (HBITMAP hbm = (HBITMAP)GetClipboardData(CF_BITMAP))
                    ok = hbitmapToBgra(hbm, out.w, out.h, out.pixels);
            }
            if (!ok) out.pixels.clear();
        }
        CloseClipboard();
        return out;
    }

    void quickPinFromContext()
    {
        // ① 资源管理器选中项（单击选中，不需要复制）
        auto files = explorerSelectionInfo().files;
        if (!files.empty()) { quickPinPaths(files); return; }
        // ② 前台窗口里拖选的文字
        const std::wstring selected = foregroundSelectedText();
        if (!selected.empty()) {
            if (rackQuickHangEnabled() &&
                PluginHost::instance().hangQuickPinText(selected)) {
                return;
            }
            ClipPin::showText(selected);
            return;
        }
        // ③ 默认：剪贴板内容
        auto payload = readClipboardForPin();
        if (!payload.files.empty()) { quickPinPaths(payload.files, true); return; }
        if (!payload.text.empty()) {
            if (rackQuickHangEnabled() &&
                PluginHost::instance().hangQuickPinText(payload.text)) {
                return;
            }
            ClipPin::showText(payload.text);
            return;
        }
        if (payload.w > 0 && payload.h > 0) quickPinImage(payload.w, payload.h, payload.pixels, L"", true);
    }
}

// 前台窗口里拖选的文字（UIA TextPattern，不碰剪贴板）。
// hasTextPattern 回传前台元素是否支持 TextPattern：false = 读不到，而不是"没选区"。
std::wstring Setting::getForegroundSelectedText(bool* hasTextPattern)
{
    const auto probe = probeForegroundSelection();
    if (hasTextPattern) *hasTextPattern = probe.hasTextPattern;
    return probe.text;
}

// 一条全局热键要执行的动作。id 取自 kHotkeys。
void Setting::runHotkeyAction(const std::wstring& id)
{
    RunLog::info(L"hotkey: " + id);
    // 功能演示热键是主录制自己的控制键，不能交给当前截图/录屏会话的系统按键。
    if (id == L"feature_demo") { FeatureDemo::onDemoHotkey(); return; }
    // 热键开关：不关浮层、不交给会话系统按键，永远只管切换其他全局热键的启停。
    if (id == L"toggle_hotkeys") {
        if (FeatureDemo::isBusy()) FeatureDemo::onToggleHotkeysBlocked();
        else toggleHotkeysMuted();
        return;
    }
    // 除「打开剪切板」本身外，任何动作都先收起剪切板浮层：
    // 否则截图 / 录屏会把浮层一起拍进去，设置窗也会被浮层压住。
    // 但用户点了「窗口固定」时，剪切板是独立面板：其它热键照常执行，不关它。
    if (id != L"open_clipboard") WinClipboard::closeIfOpenUnlessPinned();
    // 快捷翻译浮层同理：别的动作触发时先收掉，固定时不收。
    if (id != L"quick_translate") WinQuickTranslate::closeIfOpenUnlessPinned();
    // 会话开着时，这条热键的键位若是会话里的「系统按键」，先交给会话执行。
    // 例：截图热键 F1 + 系统按键「贴图」F1 —— 第二次 F1 应该贴图；否则热键被 RegisterHotKey
    // 吃掉，窗口收不到按键，init() 又因为会话已开直接返回，表现就是"设了没用"。
    if (auto* cap = WinCap::get()) {
        const std::wstring chord = getShortcutKey(id);
        if (cap->commandFromChord(chord)) return;
        // 「屏幕录制」这条全局热键只负责**打开录屏功能**（进入录屏会话），不兼任
        // 「开始/暂停录制」。后者是「系统按键」里的 cmd_record_toggle，默认也是 F2，
        // 但用户改过键位后必须按新的生效 —— 两者语义不同，不能在这里按 id 兜底转派。
    }
    // 功能演示模式由热键启动的截图（含长截图）/录屏/演示画布只算“模拟会话”：
    // 标记随会话对象走，贴图、快捷浮窗、图片编辑器等独立功能始终真实执行。
    const bool simSession = FeatureDemo::isSimulating();
    if (id == L"capture") { WinCap::init(WinCap::StartMode::Normal, simSession); return; }
    if (id == L"capture_repeat") { if (auto* app = App::get()) app->captureLastRegionSilent(simSession); return; }
    if (id == L"capture_delay") { startCaptureDelay(simSession); return; }
    if (id == L"capture_fullscreen") { if (auto* app = App::get()) app->captureFullScreenSilent(simSession); return; }
    if (id == L"capture_focused_window") { if (auto* app = App::get()) app->captureFocusedWindowSilent(simSession); return; }
    if (id == L"fullscreen_canvas") { WinCap::beginDemoCanvas(simSession); return; }
    if (id == L"record") { WinCap::beginRecordPick(simSession); return; }
    if (id == L"show_main") { WinSetting::toggle(); return; }
    if (id == L"open_clipboard") { WinClipboard::toggle(); return; }
    if (id == L"quick_translate") { WinQuickTranslate::toggle(); return; }
    if (id == L"make_collage") { WinImageEdit::init(); return; }
    if (id == L"quick_pin") {
        // 截图会话开着且已经有选区：贴当前选区（位置就是选区的屏幕位置）。
        // 否则才去读资源管理器/前台选区/剪贴板，按光标所在显示器落点。
        if (auto* cap = WinCap::get(); cap && cap->canPinSelection()) { cap->startPin(); return; }
        quickPinFromContext();
        return;
    }
    if (id == L"rack_quick_hang") { PluginHost::instance().quickHang(); return; }
    if (id == L"rack_toggle") { PluginHost::instance().toggleRack(); return; }
    if (id == L"toggle_pins") { WinPin::toggleAllHidden(); return; }
    if (id == L"restore_pin") { WinPin::restoreLastClosed(); return; }
    if (id == L"open_history") { if (!getDisableCaptureHistory()) WinSetting::togglePage(5); return; }
    if (id == L"open_screenshot_dir") {
        const auto dir = Util::outputDir();
        if (!dir.empty()) {
            // outputDir 只解析路径不建目录：热键打开前补建一次
            std::error_code ec;
            if (!std::filesystem::exists(dir, ec)) std::filesystem::create_directories(dir, ec);
            ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        return;
    }
}

// 设置页开始录制热键前调用：临时注销全部系统热键、摘掉低级钩子，让按键能正常落到设置窗口。
void Setting::suspendShortcutKeys()
{
    if (auto* lingApp = Ling::App::get())
        for (const auto& hk : kHotkeys) lingApp->unRegHotKey(hk.msgId);
    HotkeyHook::uninstall();
    stopHotkeyRetry();
}

// 录制结束（保存或取消）后调用：按配置重新注册全部全局热键
void Setting::resumeShortcutKeys()
{
    applyHotkeys();
}

void Setting::toggleHotkeysMuted()
{
    // 当前热键是否真的可用（开关没停用，且不在没被绕过的全屏停用状态）。
    const bool enabled = !hotkeysMuted_ && (!hotkeysSuppressed_ || hotkeysFullscreenOverride_);
    const bool nextEnabled = !enabled;
    hotkeysMuted_ = !nextEnabled;
    // 在「全屏停用热键」生效时手动打开 → 临时绕过全屏停用；离开全屏后自动失效。
    hotkeysFullscreenOverride_ = nextEnabled && hotkeysSuppressed_;
    applyHotkeys();   // 停用时只注册本开关热键；恢复时重新注册全部
    HotkeyToast::notify(hotkeysMuted_);
}

// 全局热键归谁：完整版与 Lite 版可以并存，但同一时刻只许一套热键生效。
// 交出时把已注册的全部注销（含兜底钩子），取回时按配置重新注册。
void Setting::setHotkeysYielded(bool yielded)
{
    if (hotkeysYielded_ == yielded) return;
    hotkeysYielded_ = yielded;
    if (yielded) suspendShortcutKeys();
    else applyHotkeys();
}

void Setting::startHotkeyRetry()
{
    if (hotkeyRetryTimer) return;
    // hwnd 传 NULL 的定时器：回调在装它的线程（UI 线程）的消息泵里跑，不需要窗口
    hotkeyRetryTimer = SetTimer(nullptr, kHotkeyRetryTimerId, kHotkeyRetryMs, &Setting::onHotkeyRetry);
}

void Setting::stopHotkeyRetry()
{
    if (!hotkeyRetryTimer) return;
    KillTimer(nullptr, hotkeyRetryTimer);
    hotkeyRetryTimer = 0;
}

void Setting::startCaptureDelay(bool simulated)
{
    // 已有一次等待时忽略重复触发，避免连按/长按排队多个截图或不断重置倒计时
    if (captureDelayTimer) return;
    captureDelaySimulated_ = simulated;
    const UINT delayMs = static_cast<UINT>(getCaptureDelaySeconds()) * 1000u;
    // 无窗口定时器由系统分配实际 ID，回调按 SetTimer 的返回值识别；失败时保持不等待
    captureDelayTimer = SetTimer(nullptr, 0, delayMs, &Setting::onCaptureDelay);
}

void Setting::cancelCaptureDelay()
{
    if (!captureDelayTimer) return;
    KillTimer(nullptr, captureDelayTimer);
    captureDelayTimer = 0;
    captureDelaySimulated_ = false;
}

void CALLBACK Setting::onCaptureDelay(HWND, UINT, UINT_PTR id, DWORD)
{
    auto* self = get();
    if (!self) {
        KillTimer(nullptr, id);
        return;
    }
    if (id != self->captureDelayTimer) {
        KillTimer(nullptr, id);
        return;
    }
    KillTimer(nullptr, id);
    // 先清等待状态再进截图，避免 WinCap::init() 期间的重入仍被当成等待中
    self->captureDelayTimer = 0;
    // 功能演示可能在倒计时期间结束或取消：到期时按当前状态重新确认，避免演示结束后仍按模拟会话出图
    const bool simSession = self->captureDelaySimulated_ && FeatureDemo::isBusy();
    self->captureDelaySimulated_ = false;
    WinCap::init(WinCap::StartMode::Normal, simSession);
}

void CALLBACK Setting::onHotkeyRetry(HWND, UINT, UINT_PTR id, DWORD)
{
    auto* self = get();
    if (!self) return;
    // hWnd 传 NULL 的线程定时器会**忽略 nIDEvent 并另发一个 id**（见 startHotkeyRetry），
    // 所以这里只能和 SetTimer 的返回值比；拿 kHotkeyRetryTimerId 比永远不相等 → 重试从不执行。
    if (id != self->hotkeyRetryTimer) return;
    // 不设重试次数上限：短时被其他程序占用、随后又释放的组合，要能自动补上系统注册。
    // 只要还有没被 RegisterHotKey 接管的项，就每 30 秒重试一次，每次同时：
    //   ① 再抢一次 RegisterHotKey —— 对方放开了就补上系统注册（钩子绑定仍保留，钩子才是主力路径）；
    //   ② 重建钩子绑定 —— 顺带恢复被系统摘除或重建失败的钩子（钩子线程本身也会定时重装）。
    self->retryFailedHotkeys();
}

void Setting::initShortcutKeys()
{
    auto* lingApp = Ling::App::get();
    // 先挂派发，再注册：热键一注册就能命中回调，不留"注册好了但还没人接"的缝
    lingApp->onHotKey.add([this](UINT msg) {
        for (const auto& hk : kHotkeys) {
            if (msg == hk.msgId) {
                // 备用路径（钩子不可用、由 RegisterHotKey 分发）同样吞掉主键：
                // Ctrl+Shift+X / Alt+Shift+X 松手时系统会误切输入法。
                // 趁修饰键还按着补一个掩码键（必须在动作之前，截图窗口创建较耗时）。
                HotkeyHook::maskLangToggle();
                runHotkeyAction(hk.id);
                return;
            }
        }
    });
    // 已经有一个实例在托盘里时，再运行一次 exe：打开设置中心，而不是直接进截图模式。
    // （"打开就只挂托盘待命"这条规则的延伸：重新打开 = 把软件的窗口调出来）
    lingApp->onSecondInstance.add([]() {
        // 与托盘左键一致：延后到调度队列，避免设置窗刚关闭时和 onDestroy 的 reset 抢跑
        if (auto* app = Ling::App::get(); app && app->dq.TryEnqueue([]() { WinSetting::init(); }))
            return;
        WinSetting::init();
    });
    applyHotkeys();
}

// ================ 贴图边框外观 ================
bool Setting::getPinBorderDefaultEnabled() { return featBool(L"pinBorderDefaultEnabled", true); }
void Setting::setPinBorderDefaultEnabled(bool on) { setFeatBool(L"pinBorderDefaultEnabled", on); }
int Setting::getPinBorderWidth() { return featInt(L"pinBorderWidth", 2); }
void Setting::setPinBorderWidth(int v) { setFeatInt(L"pinBorderWidth", v); }
int Setting::getPinBorderRadius() { return featInt(L"pinBorderRadius", 6); }
void Setting::setPinBorderRadius(int v) { setFeatInt(L"pinBorderRadius", v); }
UINT32 Setting::getPinBorderColor()
{
    auto f = featuresObj();
    if (!f.HasKey(L"pinBorderColor")
        || f.GetNamedValue(L"pinBorderColor").ValueType() != JsonValueType::Number)
        return 0x34C759FF; // 默认主题绿
    return static_cast<UINT32>(f.GetNamedValue(L"pinBorderColor").GetNumber());
}
void Setting::setPinBorderColor(UINT32 argb)
{
    featuresObj().SetNamedValue(L"pinBorderColor", JsonValue::CreateNumberValue(static_cast<double>(argb)));
    save();
}

// ================ 托盘图标 ================
bool Setting::getTrayEnabled() { return featBool(L"trayEnabled", true); }
void Setting::setTrayEnabled(bool on) { setFeatBool(L"trayEnabled", on); }
int Setting::getTrayIconStyle()
{
    // 用新键 trayIconStyle2 存 4 档（0 跟随系统 / 1 主题 / 2 自定义颜色 / 3 自定义图标）。
    // 不能就地复用旧键：旧的 5 档里 暗色=2、亮色=3 与新方案的 2/3 撞号，会互相污染。
    auto f = featuresObj();
    if (f.HasKey(L"trayIconStyle2")
        && f.GetNamedValue(L"trayIconStyle2").ValueType() == JsonValueType::Number) {
        const int v = static_cast<int>(f.GetNamedValue(L"trayIconStyle2").GetNumber());
        return (v < 0 || v > 3) ? 1 : v;
    }
    // 首次读取：从旧键一次性迁移（旧：0 跟随系统 / 1 主题 / 2 暗色 / 3 亮色 / 4 自定义）
    int old = 1;
    if (f.HasKey(L"trayIconStyle")
        && f.GetNamedValue(L"trayIconStyle").ValueType() == JsonValueType::Number)
        old = static_cast<int>(f.GetNamedValue(L"trayIconStyle").GetNumber());
    int nv = 1;
    if (old == 4) nv = 3;                   // 旧「自定义」→ 自定义图标
    else if (old == 2 || old == 3) nv = 1;  // 旧 暗色/亮色 → 主题
    else nv = (old == 0) ? 0 : 1;           // 0 跟随系统 / 其余默认主题
    setFeatInt(L"trayIconStyle2", nv);      // 迁移结果落到新键，之后只读新键
    return nv;
}
void Setting::setTrayIconStyle(int v)
{
    setFeatInt(L"trayIconStyle2", std::max(0, std::min(3, v)));
}
UINT32 Setting::getTrayCustomColor()
{
    auto f = featuresObj();
    if (!f.HasKey(L"trayCustomColor")
        || f.GetNamedValue(L"trayCustomColor").ValueType() != JsonValueType::Number)
        return 0x34C759FF; // 默认主题绿
    return static_cast<UINT32>(f.GetNamedValue(L"trayCustomColor").GetNumber());
}
void Setting::setTrayCustomColor(UINT32 rgba)
{
    featuresObj().SetNamedValue(L"trayCustomColor", JsonValue::CreateNumberValue(static_cast<double>(rgba)));
    save();
}
std::wstring Setting::getTrayCustomIconPath() { return featStr(L"trayCustomIconPath", L""); }
void Setting::setTrayCustomIconPath(const std::wstring& path) { setFeatStr(L"trayCustomIconPath", path); }

// ================ 新增：浮动截图按钮 ================
bool Setting::getFloatingCaptureButtonShow() { return featBool(L"floatingCaptureButtonShow", true); }
void Setting::setFloatingCaptureButtonShow(bool on) { setFeatBool(L"floatingCaptureButtonShow", on); }
int Setting::getFloatingCaptureButtonClick() { return featInt(L"floatingCaptureButtonClick", 0); }
void Setting::setFloatingCaptureButtonClick(int v) { setFeatInt(L"floatingCaptureButtonClick", v); }
int Setting::getFloatingLongPressMs() { return featInt(L"floatingLongPressMs", 500); }
void Setting::setFloatingLongPressMs(int ms) { setFeatInt(L"floatingLongPressMs", ms); }

// ================ 新增：窗口黑名单 ================
std::vector<std::wstring> Setting::getWindowBlacklist()
{
    std::vector<std::wstring> list;
    for (auto const& v : featArray(L"windowBlacklist")) {
        if (v.ValueType() == JsonValueType::String)
            list.push_back(v.GetString().c_str());
    }
    return list;
}
void Setting::setWindowBlacklist(const std::vector<std::wstring>& titles)
{
    JsonArray arr;
    for (auto& t : titles) arr.Append(JsonValue::CreateStringValue(t));
    setFeatArray(L"windowBlacklist", arr);
}

// 标题、进程名（任务管理器里的名字）、程序文件说明任一命中都算。
// 有些软件（AI 对话、编辑器）的窗口标题会随当前内容/模式实时变，
// 只按标题匹配会漏；进程名是稳定的，文件说明则兜住「开始菜单显示名 ≠ 进程名」的情况。
bool Setting::isWindowBlacklisted(const std::wstring& windowTitle, const std::wstring& processName,
    const std::wstring& fileDescription)
{
    if (windowTitle.empty() && processName.empty() && fileDescription.empty()) return false;
    for (auto& entry : getWindowBlacklist()) {
        if (BlacklistMatch::matches(entry, windowTitle, processName, fileDescription)) return true;
    }
    return false;
}

// ================ 本机数据：local.json ================
// 程序的数据文件：
//   config.json  = 用户设置（可能位于 OneDrive 或便携目录）
//   local.json   = 本机状态（截图/录屏历史、上次选区等）
//   clipboard.db = 剪贴板历史（明文，SQLite）；开启加密时改存 local.fow
// 本机数据包含仅对本机有效的绝对路径和剪贴板内容，不随设置同步；
// 写入仅发生在本地磁盘，不会在 OneDrive 上产生同步冲突。
namespace {
std::recursive_mutex& localDataMutex()
{
    static std::recursive_mutex m;
    return m;
}

std::vector<std::wstring> splitLocalKey(const std::wstring& key)
{
    std::vector<std::wstring> parts;
    size_t start = 0;
    for (;;) {
        const size_t dot = key.find(L'.', start);
        const std::wstring part = key.substr(start, dot == std::wstring::npos ? std::wstring::npos : dot - start);
        if (!part.empty()) parts.push_back(part);
        if (dot == std::wstring::npos) break;
        start = dot + 1;
    }
    return parts;
}
}

std::filesystem::path Setting::getLocalDataPath()
{
    auto dir = dataPath;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) std::filesystem::create_directories(dir, ec);
    dir.append(L"local.json");
    return dir;
}

namespace {
    // 「修改时间 + 大小」戳，用来判断读取缓存是否还新鲜。
    // 返回 0 = 取不到（文件不存在 / 没权限），此时不走缓存。
    unsigned long long fileStamp(const std::filesystem::path& file)
    {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &fad)) return 0;
        const unsigned long long ticks =
            (static_cast<unsigned long long>(fad.ftLastWriteTime.dwHighDateTime) << 32)
            | fad.ftLastWriteTime.dwLowDateTime;
        const unsigned long long size =
            (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        return (ticks * 1315423911ull) ^ size;
    }
}

// local.json 的读取缓存：按「修改时间 + 大小」判断是否过期，本进程写盘后同步更新，
// 避免历史页 / 剪贴板浮层一次刷新反复解析整份文件。
JsonObject Setting::loadLocalData()
{
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    const auto path = getLocalDataPath();
    const unsigned long long stamp = fileStamp(path);
    if (localDataCacheValid_ && stamp != 0 && localDataCacheStamp_ == stamp)
        return localDataCache_;

    std::wstring text;
    if (!readConfigContent(path, text) || isBlankConfig(text))
    {
        // 读不出来（被占用 / 没权限）不能写缓存：下次调用还要再试一次。
        return JsonObject{};
    }
    JsonObject obj{ nullptr };
    if (JsonObject::TryParse(text, obj))
    {
        localDataCache_ = obj;
        localDataCacheStamp_ = stamp;
        localDataCacheValid_ = stamp != 0;
        return obj;
    }
    // 文件损坏：备份为 .bad，本次按空数据读取；后续写入会重建文件
    std::error_code ec;
    std::filesystem::copy_file(path, siblingOf(path, L".bad"),
        std::filesystem::copy_options::overwrite_existing, ec);
    localDataCache_ = JsonObject{ nullptr };
    localDataCacheStamp_ = stamp;
    localDataCacheValid_ = stamp != 0;
    return JsonObject{};
}

bool Setting::saveLocalData(const JsonObject& data)
{
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    const auto path = getLocalDataPath();
    if (!writeConfigAtomic(path, std::wstring{ data.Stringify() }))
    {
        // 写失败：内存里可能已经被改过（读-改-写），缓存不能留这份未落盘的结果
        localDataCache_ = JsonObject{ nullptr };
        localDataCacheStamp_ = 0;
        localDataCacheValid_ = false;
        return false;
    }
    localDataCache_ = data;
    localDataCacheStamp_ = fileStamp(path);
    localDataCacheValid_ = localDataCacheStamp_ != 0;
    return true;
}

std::wstring Setting::getLocalStateString(const wchar_t* key)
{
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    auto data = loadLocalData();
    if (!data.HasKey(L"state") || data.GetNamedValue(L"state").ValueType() != JsonValueType::Object)
        return {};
    auto state = data.GetNamedObject(L"state");
    if (!state.HasKey(key) || state.GetNamedValue(key).ValueType() != JsonValueType::String)
        return {};
    return std::wstring{ state.GetNamedString(key, L"") };
}

void Setting::setLocalStateString(const wchar_t* key, const std::wstring& value)
{
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    auto data = loadLocalData();
    JsonObject state{ nullptr };
    if (data.HasKey(L"state") && data.GetNamedValue(L"state").ValueType() == JsonValueType::Object)
        state = data.GetNamedObject(L"state");
    if (!state) state = JsonObject{};
    state.SetNamedValue(key, JsonValue::CreateStringValue(value));
    data.SetNamedValue(L"state", state);
    saveLocalData(data);
}

long long Setting::getLocalStateInt(const wchar_t* key, long long def)
{
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    auto data = loadLocalData();
    if (!data.HasKey(L"state") || data.GetNamedValue(L"state").ValueType() != JsonValueType::Object)
        return def;
    auto state = data.GetNamedObject(L"state");
    if (!state.HasKey(key) || state.GetNamedValue(key).ValueType() != JsonValueType::Number)
        return def;
    return static_cast<long long>(state.GetNamedValue(key).GetNumber());
}

void Setting::setLocalStateInt(const wchar_t* key, long long value)
{
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    auto data = loadLocalData();
    JsonObject state{ nullptr };
    if (data.HasKey(L"state") && data.GetNamedValue(L"state").ValueType() == JsonValueType::Object)
        state = data.GetNamedObject(L"state");
    if (!state) state = JsonObject{};
    state.SetNamedValue(key, JsonValue::CreateNumberValue(static_cast<double>(value)));
    data.SetNamedValue(L"state", state);
    saveLocalData(data);
}

std::wstring Setting::getLocalDataText(const std::wstring& key)
{
    const auto parts = splitLocalKey(key);
    if (parts.empty()) return {};
    JsonObject cur = loadLocalData();
    for (size_t i = 0; i < parts.size(); ++i) {
        if (!cur || !cur.HasKey(parts[i])) return {};
        const JsonValue value = cur.GetNamedValue(parts[i]);
        if (i + 1 == parts.size())
            return value.ValueType() == JsonValueType::Object ? std::wstring{ value.Stringify() } : std::wstring{};
        if (value.ValueType() != JsonValueType::Object) return {};
        cur = value.GetObjectW();
    }
    return {};
}

bool Setting::setLocalDataText(const std::wstring& key, const std::wstring& json)
{
    const auto parts = splitLocalKey(key);
    if (parts.empty()) return false;
    JsonObject value{ nullptr };
    if (!JsonObject::TryParse(json, value) || !value) return false;
    // 插件启动时可能重复保存同一份数据，内容没变就不写盘。
    if (getLocalDataText(key) == std::wstring{ value.Stringify() }) return true;

    JsonObject data = loadLocalData();
    if (!data) data = JsonObject();
    JsonObject cur = data;
    for (size_t i = 0; i + 1 < parts.size(); ++i) {
        if (cur.HasKey(parts[i]) && cur.GetNamedValue(parts[i]).ValueType() == JsonValueType::Object) {
            cur = cur.GetNamedValue(parts[i]).GetObjectW();
            continue;
        }
        JsonObject next;
        cur.SetNamedValue(parts[i], next);
        cur = next;
    }
    cur.SetNamedValue(parts.back(), value);
    return saveLocalData(data);
}

// 将旧版本分散的本机数据迁移到 local.json：
//   - 旧版本拆分出的 clipboard.json / history.json / state.json
//   - 更早版本直接写在 config.json 的 features.clipboard / features.history / features.lastCaptureRect
// 按节补齐：local.json 里已有且合法的节不覆盖，缺的节才从旧文件/旧配置导入，
// 所以「新版本先跑过一次、之后才放入旧配置」也能把数据带过来。迁移成功也不删除旧文件与
// config 旧键，回退旧版本时仍能读到。
void Setting::migrateLocalDataToFile()
{
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());

    // 读现有 local.json（可能还没有）。已经写进去的节就是本机权威数据，之后只补缺的节：
    // 不能因为 local.json 里已经有 state（新版本先跑过一次就会写 state）就整个跳过，
    // 否则用户随后放进来的旧配置里的剪贴板/历史永远不会被导入。
    // 复用 loadLocalData() 的「mtime + 大小」缓存：后面的 migrateCacheDirs / takeOverAutoStart
    // 还会读同一份文件，避免每次启动把几百 KB 的 local.json 重复解析多遍。
    auto data = loadLocalData();

    bool changed = false;
    auto takeLegacyFile = [&](const wchar_t* name, const wchar_t* section) {
        if (data.HasKey(section)) return;
        std::wstring text;
        if (!readConfigContent(dataPath / name, text) || isBlankConfig(text)) return;
        JsonObject obj{ nullptr };
        if (!JsonObject::TryParse(text, obj)) return;   // 解析失败则保留原文件，不参与迁移
        data.SetNamedValue(section, obj);
        changed = true;
    };
    takeLegacyFile(L"clipboard.json", L"clipboard");
    takeLegacyFile(L"history.json", L"history");
    takeLegacyFile(L"state.json", L"state");

    auto features = getFeaturesObjectOrNull(configObj);
    if (features) {
        if (!data.HasKey(L"clipboard") && features.HasKey(L"clipboard")
            && features.GetNamedValue(L"clipboard").ValueType() == JsonValueType::Object) {
            data.SetNamedValue(L"clipboard", features.GetNamedValue(L"clipboard").GetObject());
            changed = true;
        }
        if (!data.HasKey(L"history") && features.HasKey(L"history")
            && features.GetNamedValue(L"history").ValueType() == JsonValueType::Object) {
            data.SetNamedValue(L"history", features.GetNamedValue(L"history").GetObject());
            changed = true;
        }
        // 上次选区：local.json 的 state 可能已被自动启动/更新检查写过，只补缺的
        // lastCaptureRect。这里必须是真正的空对象，空句柄直接 SetNamedValue 会闪退。
        if (features.HasKey(L"lastCaptureRect")
            && features.GetNamedValue(L"lastCaptureRect").ValueType() == JsonValueType::String) {
            JsonObject state;
            if (data.HasKey(L"state") && data.GetNamedValue(L"state").ValueType() == JsonValueType::Object)
                state = data.GetNamedObject(L"state");
            if (!state.HasKey(L"lastCaptureRect")) {
                state.SetNamedValue(L"lastCaptureRect",
                    JsonValue::CreateStringValue(features.GetNamedString(L"lastCaptureRect", L"")));
                data.SetNamedValue(L"state", state);
                changed = true;
            }
        }
    }

    if (changed) saveLocalData(data);

    // 旧文件与 config 旧字段都保留：新版本以 local.json 为准，回退旧版本时仍能读到。
}

void Setting::purgeNonUserConfig()
{
    // 保留为兼容入口：旧版本可能仍读取这些字段，新版本只把 local.json 当权威数据源，
    // 不再从 config.json 删除历史字段。后续确认旧版本完全退场后再启用清理。
}

JsonObject Setting::loadHistoryStore()
{
    auto data = loadLocalData();
    if (data.HasKey(L"history") && data.GetNamedValue(L"history").ValueType() == JsonValueType::Object)
        return data.GetNamedObject(L"history");
    return JsonObject{};
}

bool Setting::saveHistoryStore(const JsonObject& store)
{
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    auto data = loadLocalData();
    data.SetNamedValue(L"history", store);
    return saveLocalData(data);
}

std::filesystem::path Setting::getHistoryThumbDir()
{
    // 只存小图（含录屏封面），不是历史副本；和历史/剪贴板图片一起放在 Cache 下
    auto dir = getCacheRoot();
    dir.append(L"Images");
    dir.append(L"Thumb");
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) std::filesystem::create_directories(dir, ec);
    return dir;
}

namespace {
// 历史页缩略图的最长边：卡片显示尺寸在 200% 缩放下约 400 px，512 足够清晰；
// 单张只有几十~两百 KB，慢盘上读 9/18 张也不再是瓶颈。
constexpr int kHistoryThumbMax = 512;

// BGRA → 小图（面积平均）：只给网格用，不需要高质量重采样。
std::vector<BYTE> downscaleBgra(const BYTE* src, int sw, int sh, int maxDim, int& ow, int& oh)
{
    ow = oh = 0;
    if (!src || sw <= 0 || sh <= 0 || maxDim <= 0) return {};
    const int longSide = (std::max)(sw, sh);
    const double k = (longSide > maxDim) ? (double)maxDim / longSide : 1.0;
    ow = (std::max)(1, (int)std::lround(sw * k));
    oh = (std::max)(1, (int)std::lround(sh * k));
    std::vector<BYTE> out((size_t)ow * (size_t)oh * 4);
    for (int y = 0; y < oh; ++y) {
        const int sy0 = (int)((long long)y * sh / oh);
        const int sy1 = (std::max)(sy0 + 1, (int)((long long)(y + 1) * sh / oh));
        for (int x = 0; x < ow; ++x) {
            const int sx0 = (int)((long long)x * sw / ow);
            const int sx1 = (std::max)(sx0 + 1, (int)((long long)(x + 1) * sw / ow));
            unsigned long long b = 0, g = 0, r = 0, a = 0;
            unsigned n = 0;
            for (int sy = sy0; sy < sy1; ++sy) {
                const BYTE* p = src + ((size_t)sy * (size_t)sw + (size_t)sx0) * 4;
                for (int sx = sx0; sx < sx1; ++sx, p += 4) {
                    b += p[0]; g += p[1]; r += p[2]; a += p[3]; ++n;
                }
            }
            BYTE* d = out.data() + ((size_t)y * (size_t)ow + (size_t)x) * 4;
            d[0] = (BYTE)(b / n); d[1] = (BYTE)(g / n);
            d[2] = (BYTE)(r / n); d[3] = (BYTE)(a / n);
        }
    }
    return out;
}
}

void Setting::writeHistoryThumb(const std::wstring& id, int w, int h, const BYTE* bgra,
	bool premultipliedAlpha)
{
    if (id.empty() || !bgra || w <= 0 || h <= 0) return;
    int tw = 0, th = 0;
    auto thumbPixels = downscaleBgra(bgra, w, h, kHistoryThumbMax, tw, th);
    if (thumbPixels.empty()) return;
    Util::saveToFile((getHistoryThumbDir() / (id + L".png")).wstring(), tw, th,
        thumbPixels.data(), 0, premultipliedAlpha);
}

std::wstring Setting::ensureHistoryThumb(const std::wstring& id, const std::wstring& srcPath)
{
    if (id.empty() || srcPath.empty() || id == srcPath) return {};
    auto path = getHistoryThumbDir() / (id + L".png");
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) return path.wstring();
    // 老条目：补生成一次。只在历史页首次显示时走到这里，之后都是小图。
    auto [w, h, px] = Util::loadImagePixels(srcPath);
    if (w <= 0 || h <= 0 || px.size() < (size_t)w * (size_t)h * 4) return {};
    int tw = 0, th = 0;
    auto thumbPixels = downscaleBgra(px.data(), w, h, kHistoryThumbMax, tw, th);
    if (thumbPixels.empty() || !Util::saveToFile(path.wstring(), tw, th, thumbPixels.data())) return {};
    return path.wstring();
}

static JsonObject historyItemToJson(const Setting::HistoryItem& it)
{
    JsonObject o;
    o.SetNamedValue(L"id", JsonValue::CreateStringValue(it.id));
    o.SetNamedValue(L"filePath", JsonValue::CreateStringValue(it.filePath));
    o.SetNamedValue(L"source", JsonValue::CreateStringValue(it.source));
    o.SetNamedValue(L"width", JsonValue::CreateNumberValue(it.width));
    o.SetNamedValue(L"height", JsonValue::CreateNumberValue(it.height));
    if (it.hasPinPosition) {
        o.SetNamedValue(L"pinX", JsonValue::CreateNumberValue(it.pinX));
        o.SetNamedValue(L"pinY", JsonValue::CreateNumberValue(it.pinY));
    }
    if (it.durationSec > 0) o.SetNamedValue(L"dur", JsonValue::CreateNumberValue(it.durationSec));
    o.SetNamedValue(L"createdAt", JsonValue::CreateNumberValue(static_cast<double>(it.createdAt)));
    if (!it.searchTags.empty()) {
        JsonArray tags;
        for (const auto& t : it.searchTags) tags.Append(JsonValue::CreateStringValue(t));
        o.SetNamedValue(L"searchTags", tags);
    }
    if (!it.ocrText.empty())
        o.SetNamedValue(L"ocrText", JsonValue::CreateStringValue(it.ocrText));
    return o;
}
static Setting::HistoryItem historyItemFromJson(const JsonObject& o)
{
    Setting::HistoryItem it;
    it.id = o.GetNamedString(L"id", L"").c_str();
    it.filePath = o.GetNamedString(L"filePath", L"").c_str();
    it.source = o.GetNamedString(L"source", L"capture").c_str();
    it.width = static_cast<int>(o.GetNamedNumber(L"width", 0));
    it.height = static_cast<int>(o.GetNamedNumber(L"height", 0));
    if (o.HasKey(L"pinX") && o.HasKey(L"pinY")) {
        it.pinX = static_cast<int>(o.GetNamedNumber(L"pinX", 0));
        it.pinY = static_cast<int>(o.GetNamedNumber(L"pinY", 0));
        it.hasPinPosition = true;
    }
    it.durationSec = static_cast<int>(o.GetNamedNumber(L"dur", 0));
    it.createdAt = static_cast<long long>(o.GetNamedNumber(L"createdAt", 0));
    if (o.HasKey(L"searchTags") && o.GetNamedValue(L"searchTags").ValueType() == JsonValueType::Array) {
        for (const auto& t : o.GetNamedArray(L"searchTags")) {
            if (t.ValueType() == JsonValueType::String) {
                std::wstring s = t.GetString().c_str();
                if (!s.empty()) it.searchTags.push_back(std::move(s));
            }
        }
    }
    it.ocrText = o.GetNamedString(L"ocrText", L"").c_str();
    return it;
}

std::vector<Setting::HistoryItem> Setting::getHistoryItems()
{
    auto store = loadHistoryStore();
    JsonArray arr{};
    if (store.HasKey(L"items") && store.GetNamedValue(L"items").ValueType() == JsonValueType::Array)
        arr = store.GetNamedArray(L"items");
    std::vector<HistoryItem> list;
    for (auto const& v : arr) {
        if (v.ValueType() != JsonValueType::Object) continue;
        auto it = historyItemFromJson(v.GetObjectW());
        // 文件被用户在资源管理器里删掉/移走后不再显示（索引保留，盘符恢复后还能回来）
        std::error_code ec;
        if (it.filePath.empty() || !std::filesystem::exists(it.filePath, ec)) continue;
        list.push_back(it);
    }
    // 按创建时间倒序 (新的在前)
    std::sort(list.begin(), list.end(), [](const HistoryItem& a, const HistoryItem& b) {
        return a.createdAt > b.createdAt;
    });
    return list;
}

namespace {
    bool historyExtMatch(const std::wstring& path, std::initializer_list<const wchar_t*> exts)
    {
        const auto dot = path.find_last_of(L'.');
        if (dot == std::wstring::npos) return false;
        std::wstring e = path.substr(dot + 1);
        for (auto& c : e) c = (wchar_t)towlower(c);
        for (auto x : exts) if (e == x) return true;
        return false;
    }
    std::wstring historyPathKey(const std::wstring& path)
    {
        std::wstring k = path;
        for (auto& c : k) c = (wchar_t)towlower(c);
        return k;
    }
    long long historyFileTimeMs(const std::filesystem::path& p)
    {
        std::error_code ec;
        const auto ft = std::filesystem::last_write_time(p, ec);
        if (ec) return 0;
        const auto sys = std::chrono::time_point_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now() + (ft - std::filesystem::file_time_type::clock::now()));
        return (long long)sys.time_since_epoch().count();
    }
}

// 历史页用：索引 + 扫描「截图文件路径 / 录屏文件路径」里已有的媒体文件。
// 这些文件没走过登记流程（如旧版本、手动拷进来的）也照样显示，保证“可见即所得”。
// ================ 历史收藏 ================
namespace {
std::wstring favoriteKeyForItem(const Setting::HistoryItem& it)
{
    if (it.source == L"clipboard") return L"clipboard:" + it.id;
    if (!it.filePath.empty()) return L"file:" + historyPathKey(it.filePath);
    return L"history:" + it.id;
}
std::wstring favoriteKeyForPath(const std::wstring& path)
{
    return L"file:" + historyPathKey(path);
}
std::vector<std::wstring> favoriteKeysFromStore(const JsonObject& store)
{
    std::vector<std::wstring> keys;
    if (!store.HasKey(L"favorites") || store.GetNamedValue(L"favorites").ValueType() != JsonValueType::Array)
        return keys;
    const auto arr = store.GetNamedArray(L"favorites");
    for (uint32_t i = 0; i < arr.Size(); ++i) {
        const auto v = arr.GetAt(i);
        if (v.ValueType() == JsonValueType::String) keys.emplace_back(v.GetString().c_str());
    }
    return keys;
}
bool favoriteKeysContain(const std::vector<std::wstring>& keys, const std::wstring& key)
{
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}
}

void Setting::ensureFavoriteCache()
{
    // 以 local.json 的「修改时间 + 大小」为戳：MCP 子进程等跨进程写入后才能及时看到变化
    const unsigned long long stamp = fileStamp(getLocalDataPath());
    if (favoriteCacheLoaded_ && stamp != 0 && stamp == favoriteCacheStamp_) return;
    favoriteCache_ = favoriteKeysFromStore(loadHistoryStore());
    favoriteCacheStamp_ = stamp;
    favoriteCacheLoaded_ = true;
}

bool Setting::isFavoriteItem(const HistoryItem& item)
{
    ensureFavoriteCache();
    return favoriteKeysContain(favoriteCache_, favoriteKeyForItem(item));
}

void Setting::setItemFavorite(const HistoryItem& item, bool on)
{
    ensureFavoriteCache();
    const auto key = favoriteKeyForItem(item);
    favoriteCache_.erase(std::remove(favoriteCache_.begin(), favoriteCache_.end(), key), favoriteCache_.end());
    if (on) favoriteCache_.push_back(key);
    auto store = loadHistoryStore();
    JsonArray arr;
    for (const auto& k : favoriteCache_) arr.Append(JsonValue::CreateStringValue(k.c_str()));
    store.SetNamedValue(L"favorites", arr);
    saveHistoryStore(store);
    favoriteCacheStamp_ = fileStamp(getLocalDataPath());
}

// ================ 历史置顶（剪切板面板把任意卡片固定到顶部） ================
namespace {
std::vector<std::wstring> pinnedKeysFromStore(const JsonObject& store)
{
    std::vector<std::wstring> keys;
    if (!store.HasKey(L"pinned") || store.GetNamedValue(L"pinned").ValueType() != JsonValueType::Array)
        return keys;
    const auto arr = store.GetNamedArray(L"pinned");
    for (uint32_t i = 0; i < arr.Size(); ++i) {
        const auto v = arr.GetAt(i);
        if (v.ValueType() == JsonValueType::String) keys.emplace_back(v.GetString().c_str());
    }
    return keys;
}
} // namespace

void Setting::ensurePinnedCache()
{
    const unsigned long long stamp = fileStamp(getLocalDataPath());
    if (pinnedCacheLoaded_ && stamp != 0 && stamp == pinnedCacheStamp_) return;
    pinnedCache_ = pinnedKeysFromStore(loadHistoryStore());
    pinnedCacheStamp_ = stamp;
    pinnedCacheLoaded_ = true;
}

bool Setting::isHistoryItemPinned(const HistoryItem& item)
{
    ensurePinnedCache();
    return favoriteKeysContain(pinnedCache_, favoriteKeyForItem(item));
}

void Setting::setHistoryItemPinned(const HistoryItem& item, bool on)
{
    ensurePinnedCache();
    const auto key = favoriteKeyForItem(item);
    pinnedCache_.erase(std::remove(pinnedCache_.begin(), pinnedCache_.end(), key), pinnedCache_.end());
    if (on) pinnedCache_.push_back(key);
    auto store = loadHistoryStore();
    JsonArray arr;
    for (const auto& k : pinnedCache_) arr.Append(JsonValue::CreateStringValue(k.c_str()));
    store.SetNamedValue(L"pinned", arr);
    saveHistoryStore(store);
    pinnedCacheStamp_ = fileStamp(getLocalDataPath());
}

bool Setting::isOwnHistoryFile(const std::wstring& filePath)
{
    if (filePath.empty()) return false;
    std::wstring name = std::filesystem::path(filePath).filename().wstring();
    for (auto& c : name) c = (wchar_t)towlower(c);
    auto prefixOf = [](std::wstring fmt) {
        if (fmt.empty()) return std::wstring{};
        const auto brace = fmt.find(L"{{");
        std::wstring p = brace == std::wstring::npos ? fmt : fmt.substr(0, brace);
        if (const auto slash = p.find_last_of(L"/\\"); slash != std::wstring::npos)
            p = p.substr(slash + 1);
        for (auto& c : p) c = (wchar_t)towlower(c);
        return p;
    };
    std::wstring manualFmt = getManualSaveFormat();
    if (manualFmt.empty()) manualFmt = defaultManualSaveFormat();
    std::wstring autoFmt = getAutoSaveFormat();
    if (autoFmt.empty()) autoFmt = defaultAutoSaveFormat();
    std::wstring recFmt = getVideoRecordFormat();
    if (recFmt.empty()) recFmt = defaultVideoRecordFormat();
    auto startsWith = [&](const std::wstring& p) {
        return !p.empty() && name.size() >= p.size() && name.compare(0, p.size(), p) == 0;
    };
    return startsWith(prefixOf(manualFmt)) || startsWith(prefixOf(autoFmt)) || startsWith(prefixOf(recFmt));
}

namespace { bool isUnderDir(const std::wstring& file, const std::filesystem::path& dir); }

std::vector<Setting::HistoryItem> Setting::getHistoryItemsForUi(bool forceRescan)
{
    const auto nowTick = GetTickCount64();
    if (!forceRescan && !historyUiCacheDirty_ && nowTick - historyUiCacheAt_ < 1500)
        return historyUiCache_;

    auto list = getHistoryItems();
    std::set<std::wstring> seen;
    for (const auto& it : list) seen.insert(historyPathKey(it.filePath));

    // 历史页 = 索引 + 目录扫描（可见即所得）：删记录不等于删文件，
    // 文件还在目录里就照常显示，不再用隐藏列表把它压掉。
    auto scanDir = [&](const std::filesystem::path& dir) {
        std::error_code ec;
        if (dir.empty() || !std::filesystem::is_directory(dir, ec)) return;
        // 缓存目录（缩略图 / 剪贴板原图 / 贴图历史等）不是用户截图：不能当历史文件扫描进来。
        // 用户把截图目录和缓存目录设成父子关系时（例如 截图目录 E:\Temp\SnowAir、
        // 缓存目录 E:\Temp\SnowAir\Cache），递归扫描截图目录会扫到 512px 历史缩略图，
        // 于是同一张截图在剪贴板/历史里出现两张：原图 + 缓存缩略图。
        const auto cacheRoot = cachePath.lexically_normal();
        const auto scanRoot = dir.lexically_normal();
        std::vector<std::filesystem::path> skipDirs;
        if (cacheRoot == scanRoot) {
            // 极端情况：缓存与截图共用同一目录。只跳过明确的缓存子目录，不能跳过整个目录。
            skipDirs = { scanRoot / L"Images", scanRoot / L"Misc", scanRoot / L"CaptureTrail",
                scanRoot / L"Thumb", scanRoot / L"Clipboard", scanRoot / L"PinHistory",
                scanRoot / L"RackQuick", scanRoot / L"IconCache" };
        }
        else if (!cacheRoot.empty() && isUnderDir(cacheRoot.wstring(), scanRoot)) {
            skipDirs.push_back(cacheRoot);
        }
        auto isSkippedCache = [&](const std::filesystem::path& path) {
            if (skipDirs.empty()) return false;
            const auto np = path.lexically_normal();
            const std::wstring ws = np.wstring();
            for (const auto& skip : skipDirs) {
                const std::wstring ds = skip.lexically_normal().wstring();
                if (ws.size() == ds.size() && _wcsicmp(ws.c_str(), ds.c_str()) == 0) return true;
                if (ws.size() > ds.size()
                    && _wcsicmp(ws.substr(0, ds.size()).c_str(), ds.c_str()) == 0
                    && (ws[ds.size()] == L'\\' || ws[ds.size()] == L'/')) return true;
            }
            return false;
        };
        for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code fec;
            if (it->is_directory(fec)) {
                if (isSkippedCache(it->path())) it.disable_recursion_pending();
                continue;
            }
            if (!it->is_regular_file(fec)) continue;
            const auto path = it->path();
            if (isSkippedCache(path)) continue;
            const std::wstring ws = path.wstring();
            const bool video = historyExtMatch(ws, { L"mp4", L"gif", L"apng" });
            const bool image = historyExtMatch(ws, { L"png", L"jpg", L"jpeg", L"webp", L"bmp", L"avif", L"jxl" });
            if (!video && !image) continue;
            const auto pathKey = historyPathKey(ws);
            if (!seen.insert(pathKey).second) continue;
            HistoryItem item;
            item.id = ws;              // 目录里已有的文件没有索引 id，直接用路径
            item.filePath = ws;
            item.source = video ? L"record" : L"capture";
            item.createdAt = historyFileTimeMs(path);
            list.push_back(std::move(item));
        }
    };
    scanDir(Util::outputDir());
    if (const auto rec = getRecordDir(); !rec.empty()) scanDir(std::filesystem::path{ rec });

    // 文件名带「自动保存文件名格式」固定前缀的截图 → 标成自动保存。
    // 兼容旧版本：那时取消退出存下来的文件被登记成了 capture，现在按文件名纠正。
    std::wstring autoFmt = getAutoSaveFormat();
    if (autoFmt.empty()) autoFmt = Setting::defaultAutoSaveFormat();
    const auto brace = autoFmt.find(L"{{");
    std::wstring autoPrefix = brace == std::wstring::npos ? autoFmt : autoFmt.substr(0, brace);
    if (const auto slash = autoPrefix.find_last_of(L"/\\"); slash != std::wstring::npos)
        autoPrefix = autoPrefix.substr(slash + 1);
    const auto prefixKey = historyPathKey(autoPrefix);
    if (!prefixKey.empty()) {
        for (auto& it : list) {
            if (it.source != L"capture") continue;
            const auto name = historyPathKey(std::filesystem::path(it.filePath).filename().wstring());
            if (name.size() >= prefixKey.size() && name.compare(0, prefixKey.size(), prefixKey) == 0)
                it.source = L"autosave";
        }
    }

    std::sort(list.begin(), list.end(), [](const HistoryItem& a, const HistoryItem& b) {
        return a.createdAt > b.createdAt;
    });
    historyUiCache_ = list;
    historyUiCacheAt_ = nowTick;
    historyUiCacheDirty_ = false;
    return list;
}

// ================ 历史自定义标签（按文件路径） ================
namespace {
    JsonArray historyTagsArr(JsonObject& store)
    {
        if (store.HasKey(L"tags") && store.GetNamedValue(L"tags").ValueType() == JsonValueType::Array)
            return store.GetNamedArray(L"tags");
        return JsonArray{};
    }
}

std::vector<std::wstring> Setting::getHistoryTags(const std::wstring& filePath)
{
    std::vector<std::wstring> out;
    if (filePath.empty()) return out;
    auto store = loadHistoryStore();
    const auto key = historyPathKey(filePath);
    const auto all = historyTagsArr(store);
    if (!all) return out;
    for (auto const& v : all) {
        if (v.ValueType() != JsonValueType::Object) continue;
        auto o = v.GetObjectW();
        if (historyPathKey(o.GetNamedString(L"path", L"").c_str()) != key) continue;
        if (o.HasKey(L"tags") && o.GetNamedValue(L"tags").ValueType() == JsonValueType::Array) {
            for (auto const& t : o.GetNamedArray(L"tags")) {
                if (t.ValueType() != JsonValueType::String) continue;
                std::wstring s = t.GetString().c_str();
                if (!s.empty()) out.push_back(std::move(s));
            }
        }
        break;
    }
    return out;
}

std::vector<std::vector<std::wstring>> Setting::getHistoryTagsForPaths(
    const std::vector<std::wstring>& paths)
{
    std::vector<std::vector<std::wstring>> out(paths.size());
    if (paths.empty()) return out;
    auto store = loadHistoryStore();
    const auto all = historyTagsArr(store);
    if (!all) return out;
    // 先把整份标签表按路径 key 归一化一次，之后每条记录只查 map。
    std::map<std::wstring, std::vector<std::wstring>> byKey;
    for (auto const& v : all) {
        if (v.ValueType() != JsonValueType::Object) continue;
        auto o = v.GetObjectW();
        const std::wstring key = historyPathKey(o.GetNamedString(L"path", L"").c_str());
        if (key.empty()) continue;
        if (!o.HasKey(L"tags") ||
            o.GetNamedValue(L"tags").ValueType() != JsonValueType::Array) {
            continue;
        }
        auto& tags = byKey[key];
        for (auto const& t : o.GetNamedArray(L"tags")) {
            if (t.ValueType() != JsonValueType::String) continue;
            std::wstring s = t.GetString().c_str();
            if (!s.empty()) tags.push_back(std::move(s));
        }
    }
    for (size_t i = 0; i < paths.size(); ++i) {
        if (paths[i].empty()) continue;
        auto found = byKey.find(historyPathKey(paths[i]));
        if (found != byKey.end()) out[i] = found->second;
    }
    return out;
}

void Setting::setHistoryTags(const std::wstring& filePath, const std::vector<std::wstring>& tags)
{
    if (filePath.empty()) return;
    auto store = loadHistoryStore();
    const auto key = historyPathKey(filePath);

    JsonArray arr;
    const auto old = historyTagsArr(store);
    if (old) {
        for (auto const& v : old) {
            if (v.ValueType() != JsonValueType::Object) continue;
            auto o = v.GetObjectW();
            if (historyPathKey(o.GetNamedString(L"path", L"").c_str()) == key) continue;   // 旧记录丢弃，稍后按新值重建
            arr.Append(v);
        }
    }
    if (!tags.empty()) {
        JsonObject o;
        o.SetNamedValue(L"path", JsonValue::CreateStringValue(filePath));
        JsonArray ts;
        for (auto& t : tags) ts.Append(JsonValue::CreateStringValue(t));
        o.SetNamedValue(L"tags", ts);
        arr.Append(o);
    }
    store.SetNamedValue(L"tags", arr);
    saveHistoryStore(store);
    historyUiCacheDirty_ = true;
}

void Setting::addHistorySearchTags(const std::wstring& filePath, const std::vector<std::wstring>& tags,
    const std::wstring& ocrText)
{
    if (filePath.empty() || (tags.empty() && ocrText.empty())) return;
    auto store = loadHistoryStore();
    if (!store.HasKey(L"items") || store.GetNamedValue(L"items").ValueType() != JsonValueType::Array)
        return;
    auto arr = store.GetNamedArray(L"items");
    const auto key = historyPathKey(filePath);
    const bool invoice = std::find(tags.begin(), tags.end(), L"发票") != tags.end();
    for (UINT32 i = 0; i < arr.Size(); ++i) {
        if (arr.GetAt(i).ValueType() != JsonValueType::Object) continue;
        auto o = arr.GetAt(i).GetObjectW();
        if (historyPathKey(o.GetNamedString(L"filePath", L"").c_str()) != key) continue;
        JsonArray ts;
        if (o.HasKey(L"searchTags") && o.GetNamedValue(L"searchTags").ValueType() == JsonValueType::Array) {
            for (const auto& v : o.GetNamedArray(L"searchTags")) {
                if (v.ValueType() != JsonValueType::String) continue;
                const std::wstring s = v.GetString().c_str();
                if (invoice && s == L"二维码") continue;
                ts.Append(v);
            }
        }
        for (const auto& t : tags) {
            if (t.empty()) continue;
            if (invoice && t == L"二维码") continue;
            bool exists = false;
            for (const auto& v : ts) {
                if (v.ValueType() == JsonValueType::String && v.GetString().c_str() == t) {
                    exists = true;
                    break;
                }
            }
            if (!exists) ts.Append(JsonValue::CreateStringValue(t));
        }
        o.SetNamedValue(L"searchTags", ts);
        if (!ocrText.empty()) o.SetNamedValue(L"ocrText", JsonValue::CreateStringValue(ocrText));
        arr.SetAt(i, o);
        store.SetNamedValue(L"items", arr);
        saveHistoryStore(store);
        historyUiCacheDirty_ = true;
        return;
    }
}

std::vector<std::wstring> Setting::getAllHistoryTags()
{
    std::set<std::wstring> uniq;
    auto store = loadHistoryStore();
    const auto all = historyTagsArr(store);
    if (!all) return {};
    for (auto const& v : all) {
        if (v.ValueType() != JsonValueType::Object) continue;
        auto o = v.GetObjectW();
        const std::wstring path = o.GetNamedString(L"path", L"").c_str();
        std::error_code ec;
        if (path.empty() || !std::filesystem::exists(path, ec)) continue;
        if (!o.HasKey(L"tags") || o.GetNamedValue(L"tags").ValueType() != JsonValueType::Array) continue;
        for (auto const& t : o.GetNamedArray(L"tags")) {
            if (t.ValueType() != JsonValueType::String) continue;
            std::wstring s = t.GetString().c_str();
            if (!s.empty()) uniq.insert(std::move(s));
        }
    }
    std::vector<std::wstring> out(uniq.begin(), uniq.end());
    return out;
}

// 登记一条已落盘的历史文件（截图 / 长图 / 静默截图 / 录屏）：
// 历史只记真实路径，不再复制一份图像。返回条目 id。
namespace { std::vector<std::wstring> detectImageSearchTags(int w, int h, const BYTE* bgra); }
std::wstring Setting::addHistoryFile(const std::wstring& filePath, int width, int height,
    const std::wstring& source, const std::vector<BYTE>* bgra, bool premultipliedAlpha)
{
    if (filePath.empty()) return L"";
    std::error_code ec;
    if (!std::filesystem::exists(filePath, ec)) return L"";
    historyUiCacheDirty_ = true;

    static UINT64 seq = 0;
    const auto now = std::chrono::system_clock::now();
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();

    HistoryItem it;
    it.id = wfmt(L"h%lld-%d", (long long)nowMs, (int)++seq);
    it.filePath = filePath;
    it.source = source.empty() ? L"capture" : source;
    it.width = width;
    it.height = height;
    it.createdAt = (long long)nowMs;
    // 截图里如果有二维码，先记隐藏搜索词；后续 OCR 识别出发票时会把它移除。
    if (bgra && width > 0 && height > 0 && bgra->size() >= (size_t)width * (size_t)height * 4)
        it.searchTags = detectImageSearchTags(width, height, bgra->data());

    // 落盘时手里已经有像素：顺手生成网格用小图，历史页就不必每次整读原图
    if (bgra && width > 0 && height > 0 && bgra->size() >= (size_t)width * (size_t)height * 4)
        writeHistoryThumb(it.id, width, height, bgra->data(), premultipliedAlpha);

    JsonArray arr;
    arr.Append(historyItemToJson(it));   // 新的排在前面（与 getHistoryItems 的排序一致）
    for (auto& old : getHistoryItems()) {
        if (old.filePath == filePath) continue;   // 同一文件只留一条
        arr.Append(historyItemToJson(old));
    }

    auto store = loadHistoryStore();
    store.SetNamedValue(L"items", arr);
    saveHistoryStore(store);
    // 截图/长图等新落盘的图片：入「图片自动识别」后台队列（只打隐藏搜索标签）。
    if (getClipboardAutoOcr())
        ClipboardOcr::instance().enqueue(it.id, filePath, false, true);
    // 有新文件落盘时顺带清理一次过期历史：程序常驻托盘时不会重启，
    // 只靠启动/改设置那两次会漏掉"跨天"的过期文件。
    pruneExpiredHistory();
    PluginHost::instance().onCapture(filePath);
    return it.id;
}

std::wstring Setting::addHistoryMedia(const std::wstring& mediaPath, int width, int height,
    const std::wstring& source, int durationSec, const std::vector<BYTE>& coverBgra)
{
    if (mediaPath.empty()) return L"";
    historyUiCacheDirty_ = true;
    HistoryItem it;
    static UINT64 seq = 0;
    const auto now = std::chrono::system_clock::now();
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    it.id = wfmt(L"h%lld-%d", (long long)nowMs, (int)++seq);
    it.source = source.empty() ? L"record" : source;
    it.width = width;
    it.height = height;
    it.durationSec = durationSec > 0 ? durationSec : 0;
    it.createdAt = (long long)nowMs;
    it.filePath = mediaPath;          // 原视频路径：不复制，历史只记引用

    // 封面只是给网格用的缩略图，写进缓存目录；视频本体不复制
    if (!coverBgra.empty() && width > 0 && height > 0
        && (size_t)width * (size_t)height * 4 <= coverBgra.size()) {
        auto dir = getHistoryThumbDir();
        Util::saveToFile((dir / (it.id + L".png")).wstring(), width, height,
            const_cast<BYTE*>(coverBgra.data()));
    }

    JsonArray arr;
    arr.Append(historyItemToJson(it));   // 新的排在前面（与 getHistoryItems 的排序一致）
    for (auto& old : getHistoryItems()) {
        if (old.filePath == mediaPath) continue;   // 同一文件只留一条
        arr.Append(historyItemToJson(old));
    }

    auto store = loadHistoryStore();
    store.SetNamedValue(L"items", arr);
    saveHistoryStore(store);
    return it.id;
}

// 贴图缓存只用于没有源文件的截图贴图；引用源文件的贴图记录不能删源图。
namespace {
bool isPinHistoryFile(const std::wstring& path)
{
    auto* s = Setting::get();
    if (!s || path.empty()) return false;
    return std::filesystem::path(path).parent_path() == s->getPinHistoryDir();
}
}

// 贴图历史：有源文件时只引用、不复制；没有源文件（截图直接贴图等）时，
// 只在 PinHistory 里存一份按内容去重的缓存，反复贴同一张图不会重复存。
// 同一文件重复贴图只更新贴图记录；原来的截图/录屏记录保持不动。
std::wstring Setting::addPinHistory(const std::wstring& sourcePath, int width, int height,
    const std::vector<BYTE>& bgra)
{
    if (width <= 0 || height <= 0) return L"";
    std::wstring filePath = sourcePath;
    std::error_code ec;
    if (filePath.empty() || !std::filesystem::exists(filePath, ec)) {
        if (bgra.size() < (size_t)width * 4u * (size_t)height) return L"";
        const auto dir = getPinHistoryDir();
        std::filesystem::create_directories(dir, ec);
        const unsigned hash = clipboardHash(bgra);
        filePath = (dir / wfmt(L"pin-%08x-%dx%d.png", hash, width, height)).wstring();
        if (!std::filesystem::exists(filePath, ec)) {
            std::vector<BYTE> copy = bgra;
            if (!Util::saveToFile(filePath, width, height, copy.data())) return L"";
        }
    }
    historyUiCacheDirty_ = true;

    static UINT64 seq = 0;
    const auto now = std::chrono::system_clock::now();
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();

    auto oldItems = getHistoryItems();
    HistoryItem it;
    // 同一张图反复贴：沿用旧记录的 id，历史条目的身份保持稳定（恢复热键按 id 判断
    // 这张图是不是已经在桌面上）。createdAt 仍刷新，所以它仍算“新的一条”。
    for (auto& old : oldItems) {
        if (old.filePath == filePath && old.source == L"pin") {
            it.id = old.id;
            it.searchTags = old.searchTags;
            break;
        }
    }
    if (it.id.empty()) it.id = wfmt(L"p%lld-%d", (long long)nowMs, (int)++seq);
    it.filePath = filePath;
    it.source = L"pin";
    it.width = width;
    it.height = height;
    it.createdAt = (long long)nowMs;

    JsonArray arr;
    arr.Append(historyItemToJson(it));
    for (auto& old : oldItems) {
        // 同一张图只留一条贴图记录；其它分类的记录（截图/录屏等）原样保留
        if (old.filePath == filePath && old.source == L"pin") continue;
        arr.Append(historyItemToJson(old));
    }
    auto store = loadHistoryStore();
    store.SetNamedValue(L"items", arr);
    saveHistoryStore(store);
    if (getClipboardAutoOcr()) {
        bool done = false;
        for (const auto& t : it.searchTags) {
            if (t == kClipboardOcrMarker) { done = true; break; }
        }
        if (!done) ClipboardOcr::instance().enqueue(it.id, filePath, false, true);
    }
    return it.id;
}

void Setting::setPinHistoryPosition(const std::wstring& id, int x, int y)
{
    if (id.empty()) return;
    auto store = loadHistoryStore();
    if (!store.HasKey(L"items") || store.GetNamedValue(L"items").ValueType() != JsonValueType::Array)
        return;
    JsonArray out;
    bool changed = false;
    for (const auto& v : store.GetNamedArray(L"items")) {
        if (v.ValueType() != JsonValueType::Object) {
            out.Append(v);
            continue;
        }
        auto o = v.GetObjectW();
        if (std::wstring{ o.GetNamedString(L"id", L"") } == id
            && std::wstring{ o.GetNamedString(L"source", L"") } == L"pin") {
            const bool same = o.HasKey(L"pinX") && o.HasKey(L"pinY")
                && static_cast<int>(o.GetNamedNumber(L"pinX", 0)) == x
                && static_cast<int>(o.GetNamedNumber(L"pinY", 0)) == y;
            if (same) return;
            o.SetNamedValue(L"pinX", JsonValue::CreateNumberValue(x));
            o.SetNamedValue(L"pinY", JsonValue::CreateNumberValue(y));
            changed = true;
        }
        out.Append(o);
    }
    if (!changed) return;
    store.SetNamedValue(L"items", out);
    saveHistoryStore(store);
    historyUiCacheDirty_ = true;
}

bool Setting::getPinHistoryPosition(const std::wstring& id, int& x, int& y)
{
    if (id.empty()) return false;
    for (const auto& it : getHistoryItems()) {
        if (it.id != id || it.source != L"pin" || !it.hasPinPosition) continue;
        x = it.pinX;
        y = it.pinY;
        return true;
    }
    return false;
}

void Setting::clearPinHistory()
{
    historyUiCacheDirty_ = true;
    const auto favoriteKeys = favoriteKeysFromStore(loadHistoryStore());
    JsonArray arr;
    for (auto& it : getHistoryItems()) {
        if (it.source != L"pin") { arr.Append(historyItemToJson(it)); continue; }
        if (favoriteKeysContain(favoriteKeys, favoriteKeyForItem(it))) { arr.Append(historyItemToJson(it)); continue; }
        // 只删 PinHistory 缓存；引用截图/剪贴板等源文件的记录只删记录，不动原图
        std::error_code ec;
        if (isPinHistoryFile(it.filePath))
            std::filesystem::remove(it.filePath, ec);
    }
    auto store = loadHistoryStore();
    store.SetNamedValue(L"items", arr);
    saveHistoryStore(store);
}

namespace {
bool isUnderDir(const std::wstring& file, const std::filesystem::path& dir)
{
    const std::wstring d = dir.lexically_normal().wstring();
    if (file.size() <= d.size()) return false;
    if (_wcsicmp(file.substr(0, d.size()).c_str(), d.c_str()) != 0) return false;
    const wchar_t sep = file[d.size()];
    return sep == L'\\' || sep == L'/';
}

// 只有明确的缓存目录才永久删除；截图/录屏等用户文件仍一律进回收站。
bool isCachePath(const std::wstring& path)
{
    auto* s = Setting::get();
    if (!s || path.empty()) return false;
    const std::wstring file = std::filesystem::path(path).lexically_normal().wstring();
    const auto data = s->getDataPath();
    return isUnderDir(file, s->getClipboardDir()) ||
           isUnderDir(file, s->getHistoryThumbDir()) ||
           isUnderDir(file, s->getPinHistoryDir()) ||
           isUnderDir(file, s->getRackQuickDir()) ||
           isUnderDir(file, s->getIconCacheDir()) ||
           isUnderDir(file, s->getCacheRoot() / L"Clipboard") ||
           isUnderDir(file, s->getCacheRoot() / L"Thumb") ||
           isUnderDir(file, s->getCacheRoot() / L"RackQuick") ||
           isUnderDir(file, s->getCacheRoot() / L"IconCache") ||
           isUnderDir(file, s->getCacheRoot() / L"CaptureTrail") ||
           isUnderDir(file, data / L"Clipboard") || isUnderDir(file, data / L"ThumbCache") ||
           isUnderDir(file, data / L"RackQuick") || isUnderDir(file, data / L"IconCache") ||
           isPinHistoryFile(file);
}

void deleteHistoryFile(const std::wstring& path)
{
    if (isCachePath(path)) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    } else {
        Util::moveToRecycleBin(path);
    }
}

// 删除一条剪切板记录自有/缓存的图片文件与历史缩略图。
// imagePath 与 parts 里可能指向同一张首图，去重后只删一次。
void removeClipboardOwnedFiles(const Setting::ClipboardItem& it)
{
    std::error_code ec;
    auto removePath = [&](const std::wstring& path) {
        if (!path.empty()) std::filesystem::remove(path, ec);
    };
    if (it.type == L"image" && !it.filePath.empty()) {
        removePath(it.filePath);
    } else if (it.type == L"files") {
        for (const auto& f : it.files)
            if (isCachePath(f)) removePath(f);
    }
    removePath(it.imagePath);
    for (const auto& p : it.parts)
        if (p.image && !p.imagePath.empty() && p.imagePath != it.imagePath)
            removePath(p.imagePath);
    if (auto* s = Setting::get())
        removePath((s->getHistoryThumbDir() / (it.id + L".png")).wstring());
}
} // namespace

void Setting::pruneExpiredHistory()
{
    int days = getHistoryRetentionDays();
    if (days < 0) return; // -1 代表永久保留
    // 当前 ms 时间戳
    auto now = std::chrono::system_clock::now();
    auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    long long cutoff = nowMs - static_cast<long long>(days) * 24LL * 3600LL * 1000LL;

    historyUiCacheDirty_ = true;
    auto historyStore = loadHistoryStore();
    const auto favoriteKeys = favoriteKeysFromStore(historyStore);
    const auto pinnedKeys = pinnedKeysFromStore(historyStore);
    auto list = getHistoryItems();
    std::vector<HistoryItem> keep;
    for (auto& it : list) {
        // 收藏 / 置顶项永不按天数清理
        if (it.createdAt >= cutoff || favoriteKeysContain(favoriteKeys, favoriteKeyForItem(it))
            || favoriteKeysContain(pinnedKeys, favoriteKeyForItem(it))) {
            keep.push_back(it);
            continue;
        }
        // 贴图记录：只删 PinHistory 缓存；引用截图/剪贴板等源文件的记录不动原图
        if (it.source == L"pin") {
            std::error_code ec;
            if (isPinHistoryFile(it.filePath))
                std::filesystem::remove(it.filePath, ec);
            continue;
        }
        std::error_code ec;
        if (!it.filePath.empty()) deleteHistoryFile(it.filePath);
        std::filesystem::remove(getHistoryThumbDir() / (it.id + L".png"), ec);
    }
    // 没登记进索引、但确实由本软件保存的文件（清空过历史、换过索引等）也按天数清掉。
    // 只认本软件的文件名前缀，避免误删用户自己放进目录的文件。
    auto pruneOwnedDir = [&](const std::filesystem::path& dir) {
        std::error_code ec;
        if (dir.empty() || !std::filesystem::is_directory(dir, ec)) return;
        for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code fec;
            if (!it->is_regular_file(fec)) continue;
            const std::wstring path = it->path().wstring();
            if (!historyExtMatch(path, { L"png", L"jpg", L"jpeg", L"webp", L"bmp", L"avif", L"jxl",
                                         L"mp4", L"gif", L"apng" })) continue;
            if (!isOwnHistoryFile(path)) continue;
            if (favoriteKeysContain(favoriteKeys, favoriteKeyForPath(path))) continue;
            if (favoriteKeysContain(pinnedKeys, favoriteKeyForPath(path))) continue;
            if (historyFileTimeMs(it->path()) >= cutoff) continue;
            deleteHistoryFile(path);
        }
    };
    pruneOwnedDir(Util::outputDir());
    if (const auto rec = getRecordDir(); !rec.empty())
        pruneOwnedDir(std::filesystem::path{ rec });

    // 写回
    JsonArray arr;
    for (auto& it : keep) arr.Append(historyItemToJson(it));
    auto store = loadHistoryStore();
    store.SetNamedValue(L"items", arr);
    saveHistoryStore(store);
}

// 剪切板记录按保留天数清理：默认 -1 永久保留；收藏项永不清理。
// 只删本软件缓存目录里的图片/文件，不碰用户自己的文件。
void Setting::pruneExpiredClipboard()
{
    const int days = getClipboardRetentionDays();
    if (days < 0) return;
    if (clipboardStoreUnreadable()) return;

    const auto now = std::chrono::system_clock::now();
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()).count();
    const long long cutoff = nowMs - static_cast<long long>(days) * 24LL * 3600LL * 1000LL;
    lastClipboardPruneMs_ = nowMs;

    // 未加密的 SQLite 模式先用索引做一次「有没有过期行」的轻量检查：
    // 没有过期行就直接返回，不再把整份剪切板历史读出来逐条扫描、拷贝。
    if (!getClipboardEncrypt()) {
        if (clipboardDb_ || openClipboardDb(nullptr)) {
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(static_cast<sqlite3*>(clipboardDb_),
                    "SELECT 1 FROM items WHERE createdAt < ?1 LIMIT 1;", -1, &st, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(st, 1, static_cast<sqlite3_int64>(cutoff));
                const bool any = sqlite3_step(st) == SQLITE_ROW;
                sqlite3_finalize(st);
                if (!any) return;
            }
        }
    }

    const auto favoriteKeys = favoriteKeysFromStore(loadHistoryStore());

    auto items = getClipboardItems();
    if (items.empty()) return;
    std::vector<ClipboardItem> keep;
    keep.reserve(items.size());
    bool changed = false;
    for (auto& it : items) {
        if (it.createdAt >= cutoff || favoriteKeysContain(favoriteKeys, L"clipboard:" + it.id)) {
            keep.push_back(std::move(it));
            continue;
        }
        changed = true;
        std::error_code ec;
        if (it.type == L"image" && !it.filePath.empty()) {
            std::filesystem::remove(it.filePath, ec);
        } else if (it.type == L"files") {
            for (const auto& f : it.files)
                if (isCachePath(f)) std::filesystem::remove(f, ec);
        }
        std::filesystem::remove(getHistoryThumbDir() / (it.id + L".png"), ec);
    }
    if (changed) writeClipboardItems(keep);
}

void Setting::pruneExpiredClipboardIfDue()
{
    if (getClipboardRetentionDays() < 0) return;
    if (clipboardStoreUnreadable()) return;
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    constexpr long long kMinIntervalMs = 60LL * 60LL * 1000LL;   // 同一会话里最多每小时扫一次
    if (lastClipboardPruneMs_ != 0 && nowMs - lastClipboardPruneMs_ < kMinIntervalMs) return;
    pruneExpiredClipboard();
}

void Setting::pruneOrphanThumbCache()
{
    // 剪切板数据读不出来时 getClipboardItems() 返回空，会把所有剪贴板缩略图/预览当孤儿删掉；
    // 这份数据可能以后还能救（换回原账户/原机器），先不清理。
    if (clipboardStoreUnreadable()) return;

    auto dir = getHistoryThumbDir();
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return;

    // 历史条目（截图/录屏/贴图）与剪贴板条目都可能带 <id>.png 小图；
    // 用 set 比对，避免 O(缩略图 × 条目) 的线性查找。
    std::set<std::wstring> keep;
    for (const auto& it : getHistoryItems()) keep.insert(it.id + L".png");
    // SQLite 模式只取 id（不把几万条正文读进内存）；加密模式仍走整份列表
    std::set<std::wstring> clipIds;
    if (!getClipboardEncrypt() && clipboardDbAllIds(clipIds)) {
        for (const auto& id : clipIds) keep.insert(id + L".png");
    } else {
        for (const auto& c : getClipboardItems()) {
            keep.insert(c.id + L".png");
            clipIds.insert(c.id);
        }
    }

    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec || !entry.is_regular_file(ec)) continue;
        if (_wcsicmp(entry.path().extension().c_str(), L".png") != 0) continue;
        const std::wstring name = entry.path().filename().wstring();
        if (keep.find(name) != keep.end()) continue;
        std::error_code removeEc;
        std::filesystem::remove(entry.path(), removeEc);
    }

    // 剪贴板缓存（原图 / SVG 预览）：文件名以条目 id 开头，如 <id>.png、<id>.svg3.png。
    // 清空/删除条目后可能留下孤儿文件，这里一并按"还有没有条目引用"清掉。
    auto clipDir = getClipboardDir();
    if (!std::filesystem::is_directory(clipDir, ec)) return;
    if (clipIds.empty() && (getClipboardEncrypt() || clipboardDb_ == nullptr)) {
        // 加密模式或 SQLite 库不可用时，按空集合清理会误删全部缓存，直接跳过。
        return;
    }
    for (const auto& entry : std::filesystem::directory_iterator(clipDir, ec)) {
        if (ec || !entry.is_regular_file(ec)) continue;
        const std::wstring name = entry.path().filename().wstring();
        const size_t dot = name.find(L'.');
        if (dot == std::wstring::npos) continue;
        const std::wstring id = name.substr(0, dot);
        if (clipIds.find(id) != clipIds.end()) continue;
        std::error_code removeEc;
        std::filesystem::remove(entry.path(), removeEc);
    }
}

void Setting::removeHistoryItem(const std::wstring& id, bool deleteFile)
{
    historyUiCacheDirty_ = true;
    auto list = getHistoryItems();
    std::vector<HistoryItem> keep;
    bool found = false;
    HistoryItem removed;
    std::wstring deletedPath;   // 真正从盘上删掉的路径（联动清剪贴板引用用）
    for (auto& it : list) {
        if (it.id == id) {
            found = true;
            removed = it;
            // 历史即真实文件：deleteFile=true 时删条目就删文件（缓存直接删，用户文件走回收站）。
            // 贴图记录：只删 PinHistory 缓存，不动截图/剪贴板等源文件。
            std::error_code ec;
            if (deleteFile && !it.filePath.empty()) {
                if (it.source == L"pin") {
                    if (isPinHistoryFile(it.filePath)) {
                        std::filesystem::remove(it.filePath, ec);
                        deletedPath = it.filePath;
                    }
                }
                else {
                    deleteHistoryFile(it.filePath);
                    deletedPath = it.filePath;
                }
            }
            std::filesystem::remove(getHistoryThumbDir() / (it.id + L".png"), ec);
        } else {
            keep.push_back(it);
        }
    }
    // 目录扫描出来的条目没有索引 id（id 就是文件路径）：deleteFile=true 时直接删文件
    if (!found && deleteFile) {
        std::error_code ec;
        if (std::filesystem::exists(id, ec)) {
            deleteHistoryFile(id);
            deletedPath = id;
        }
    }
    // 只删记录：文件原地保留，目录扫描会继续把它显示出来（删记录 != 删文件）
    JsonArray arr;
    for (auto& it : keep) arr.Append(historyItemToJson(it));
    auto store = loadHistoryStore();
    store.SetNamedValue(L"items", arr);
    saveHistoryStore(store);

    // 手动删除后，条目不再存在；收藏 key 一并清掉，避免以后同 id/路径再次出现时被误判为收藏。
    if (found) {
        setItemFavorite(removed, false);
    } else {
        HistoryItem scanned;
        scanned.id = id;
        scanned.filePath = id;
        scanned.source = L"capture";
        setItemFavorite(scanned, false);
    }

    // 文件已经删掉：引用同一路径的剪贴板记录同步裁掉，避免留下指向不存在文件的死行。
    // 批量清空（clearAllHistory / pruneExpiredHistory）不逐条走这里，由分页读取时的
    // 死行清理兜底，避免一次删几百条时反复扫库。
    if (!deletedPath.empty())
        removeClipboardReferencesToPath(deletedPath);
}

void Setting::clearAllHistory(int sourceTab)
{
    historyUiCacheDirty_ = true;
    auto clearStore = loadHistoryStore();
    const auto favoriteKeys = favoriteKeysFromStore(clearStore);
    const auto pinnedKeys = pinnedKeysFromStore(clearStore);
    // 只清「本软件登记过」的历史文件：索引条目的 id 是 h<时间>-<序号>，
    // 目录扫描出来的外部文件 id 就是路径本身，这类文件不删除、也不影响登记表。
    auto list = getHistoryItemsForUi(true);
    for (auto& it : list) {
        if (favoriteKeysContain(favoriteKeys, favoriteKeyForItem(it))) continue;   // 收藏项清空时也保留
        if (favoriteKeysContain(pinnedKeys, favoriteKeyForItem(it))) continue;     // 置顶项同样保留
        if (it.id == it.filePath) continue;   // 目录里用户自己放的文件，跳过
        if (it.source == L"pin") continue;    // 贴图记录只记引用；由 clearPinHistory 单独清
        const bool isRecord = (it.source == L"record");
        if (sourceTab == 1 && isRecord) continue;   // 只清截图
        if (sourceTab == 2 && !isRecord) continue;  // 只清录屏
        std::error_code ec;
        if (!it.filePath.empty()) deleteHistoryFile(it.filePath);
        std::filesystem::remove(getHistoryThumbDir() / (it.id + L".png"), ec);
    }
    // 索引里保留没被清掉的分类（贴图记录始终保留，清「全部」时由调用方另调 clearPinHistory）
    JsonArray arr;
    for (auto& it : getHistoryItems()) {
        if (it.source == L"pin") {
            arr.Append(historyItemToJson(it));
            continue;
        }
        if (favoriteKeysContain(favoriteKeys, favoriteKeyForItem(it))) {
            arr.Append(historyItemToJson(it));
            continue;
        }
        if (favoriteKeysContain(pinnedKeys, favoriteKeyForItem(it))) {
            arr.Append(historyItemToJson(it));
            continue;
        }
        const bool isRecord = (it.source == L"record");
        if ((sourceTab == 1 && isRecord) || (sourceTab == 2 && !isRecord))
            arr.Append(historyItemToJson(it));
    }
    auto store = loadHistoryStore();
    store.SetNamedValue(L"items", arr);
    saveHistoryStore(store);
}

// 「其他」：目录扫描出来的条目（id 就是文件路径）是用户自己放进来的文件。
// 这里只清这些文件（走回收站），软件登记过的截图/录屏不动。
void Setting::clearOtherFiles()
{
    historyUiCacheDirty_ = true;
    const auto favoriteKeys = favoriteKeysFromStore(loadHistoryStore());
    auto list = getHistoryItemsForUi(true);
    for (auto& it : list) {
        if (it.id != it.filePath) continue;
        if (favoriteKeysContain(favoriteKeys, favoriteKeyForItem(it))) continue;
        deleteHistoryFile(it.filePath);
    }
    historyUiCacheDirty_ = true;
}

// ================= 剪切板历史 =================
// 剪贴板历史独立存放（明文 clipboard.db / 加密 local.fow），不写入 config.json：
//  - 每次复制都会重写配置，在同步盘上会持续产生冲突；
//  - 剪贴板内容属敏感数据，不应随配置同步至云端；
//  - 本机剪贴板历史对其他电脑没有意义。
// 不限条数：文本直接进索引，图片与缩略图落盘到缓存目录的 Clipboard / Images（默认 %LocalAppData%\SnowAir\Cache）。
namespace {
    unsigned clipboardHash(const std::vector<BYTE>& data)
    {
        unsigned h = 2166136261u;
        for (BYTE b : data) { h ^= b; h *= 16777619u; }
        return h;
    }

    std::wstring lowerPathKey(const std::wstring& s)
    {
        std::wstring out = s;
        for (auto& c : out) c = static_cast<wchar_t>(towlower(c));
        return out;
    }

    // 同一页里成百上千个图片条目都在同一个缓存目录：不要逐个 exists/stat，
    // 只枚举一次目录、把文件名放进集合里查。纯图片页的首屏由此少几百次文件系统调用。
    struct ClipboardFileCheckCache
    {
        std::unordered_map<std::wstring, std::unordered_set<std::wstring>> dirs;
        std::unordered_set<std::wstring> failedDirs;

        bool exists(const std::wstring& path)
        {
            if (path.empty()) return false;
            std::error_code ec;
            const std::filesystem::path p(path);
            const auto parent = p.parent_path();
            // 盘符根目录（如 D:\）没有文件名，parent 又指向自身；不能拿空文件名到目录里查。
            // 这类合法路径直接交给文件系统判断，否则复制驱动器后会被当成死行删掉。
            if (parent.empty() || p.filename().empty()) return std::filesystem::exists(p, ec);
            const std::wstring key = lowerPathKey(parent.lexically_normal().wstring());
            auto found = dirs.find(key);
            if (found == dirs.end()) {
                if (failedDirs.count(key)) return false;
                std::unordered_set<std::wstring> names;
                std::filesystem::directory_iterator dit(parent, ec);
                if (ec) {
                    failedDirs.insert(key);
                    return std::filesystem::exists(p, ec);
                }
                bool failed = false;
                for (const auto end = std::filesystem::directory_iterator{}; dit != end; ) {
                    std::error_code fec;
                    // 剪贴板文件列表既可能是文件，也可能是文件夹；两者都是有效条目。
                    // 只收普通文件会把单文件夹记录当死行，在分页刷新时直接删掉。
                    const bool regular = dit->is_regular_file(fec);
                    const bool directory = !regular && dit->is_directory(fec);
                    if (regular || directory)
                        names.insert(lowerPathKey(dit->path().filename().wstring()));
                    dit.increment(ec);
                    if (ec) { failed = true; break; }
                }
                if (failed) {
                    failedDirs.insert(key);
                    return std::filesystem::exists(p, ec);
                }
                found = dirs.emplace(key, std::move(names)).first;
            }
            return found->second.count(lowerPathKey(p.filename().wstring())) != 0;
        }
    };

    // —— 图文卡内容块（按原始顺序）的 JSON / SQLite 文本表示 ——
    // JSON 数组：[{"i":0,"t":"文字"},{"i":1,"p":"C:\\...\\id.png","w":800,"h":600}]。
    // 只在新图文卡上非空；老数据的 imagePath/imageFirst 仍由上层合成两块。
    JsonArray clipboardPartsToJsonArray(const std::vector<Setting::ClipboardPart>& parts)
    {
        JsonArray arr;
        for (const auto& p : parts) {
            JsonObject o;
            o.SetNamedValue(L"i", JsonValue::CreateNumberValue(p.image ? 1 : 0));
            if (p.image) {
                o.SetNamedValue(L"p", JsonValue::CreateStringValue(p.imagePath));
                o.SetNamedValue(L"w", JsonValue::CreateNumberValue((double)p.imageW));
                o.SetNamedValue(L"h", JsonValue::CreateNumberValue((double)p.imageH));
            }
            else {
                o.SetNamedValue(L"t", JsonValue::CreateStringValue(p.text));
            }
            arr.Append(o);
        }
        return arr;
    }

    std::vector<Setting::ClipboardPart> clipboardPartsFromJsonArray(const JsonArray& arr)
    {
        std::vector<Setting::ClipboardPart> out;
        if (!arr) return out;
        for (auto const& v : arr) {
            if (v.ValueType() != JsonValueType::Object) continue;
            auto o = v.GetObjectW();
            Setting::ClipboardPart p;
            p.image = o.GetNamedNumber(L"i", 0) != 0;
            if (p.image) {
                p.imagePath = o.GetNamedString(L"p", L"").c_str();
                p.imageW = (int)o.GetNamedNumber(L"w", 0);
                p.imageH = (int)o.GetNamedNumber(L"h", 0);
                if (p.imagePath.empty()) continue;
            }
            else {
                p.text = o.GetNamedString(L"t", L"").c_str();
                if (p.text.empty()) continue;
            }
            out.push_back(std::move(p));
        }
        return out;
    }

    std::wstring clipboardPartsToDbText(const std::vector<Setting::ClipboardPart>& parts)
    {
        if (parts.empty()) return {};
        JsonObject root;
        root.SetNamedValue(L"p", clipboardPartsToJsonArray(parts));
        return std::wstring{ root.Stringify() };
    }

    std::vector<Setting::ClipboardPart> clipboardPartsFromDbText(const std::wstring& text)
    {
        if (text.empty()) return {};
        JsonObject root{ nullptr };
        if (!JsonObject::TryParse(text, root) || !root) return {};
        if (!root.HasKey(L"p") || root.GetNamedValue(L"p").ValueType() != JsonValueType::Array)
            return {};
        return clipboardPartsFromJsonArray(root.GetNamedArray(L"p"));
    }

    bool clipboardPartsEqual(const std::vector<Setting::ClipboardPart>& a,
        const std::vector<Setting::ClipboardPart>& b)
    {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            if (a[i].image != b[i].image || a[i].text != b[i].text
                || a[i].imagePath != b[i].imagePath || a[i].imageW != b[i].imageW
                || a[i].imageH != b[i].imageH) return false;
        }
        return true;
    }

    // 图片/文件路径失效、空文本就不显示（JSON 与 SQLite 两条读取路径共用同一判定）
    bool clipboardItemUsable(const Setting::ClipboardItem& it,
        ClipboardFileCheckCache* fileCache = nullptr)
    {
        if (it.type == L"image") {
            std::error_code ec;
            const bool exists = fileCache ? fileCache->exists(it.filePath)
                : std::filesystem::exists(it.filePath, ec);
            if (it.filePath.empty() || !exists) return false;
        }
        else if (it.type == L"files") {
            if (it.files.empty()) return false;
            bool anyExists = false;
            for (const auto& f : it.files) {
                std::error_code ec;
                const bool exists = fileCache ? fileCache->exists(f)
                    : std::filesystem::exists(f, ec);
                if (exists) { anyExists = true; break; }
            }
            if (!anyExists) return false;
        }
        else if (it.type == L"text" && it.text.empty()) {
            return false;
        }
        return true;
    }

    std::vector<Setting::ClipboardItem> clipboardItemsFromArray(const JsonArray& arr)
    {
        std::vector<Setting::ClipboardItem> out;
        if (!arr) return out;
        for (auto const& v : arr) {
            if (v.ValueType() != JsonValueType::Object) continue;
            auto o = v.GetObjectW();
            Setting::ClipboardItem it;
            it.id = o.GetNamedString(L"id", L"").c_str();
            it.type = o.GetNamedString(L"type", L"text").c_str();
            it.text = o.GetNamedString(L"text", L"").c_str();
            it.filePath = o.GetNamedString(L"filePath", L"").c_str();
            it.sourceApp = o.GetNamedString(L"sourceApp", L"").c_str();
            it.pinned = o.GetNamedBoolean(L"pinned", false);
            it.width = (int)o.GetNamedNumber(L"width", 0);
            it.height = (int)o.GetNamedNumber(L"height", 0);
            it.createdAt = (long long)o.GetNamedNumber(L"createdAt", 0);
            it.hash = (unsigned)o.GetNamedNumber(L"hash", 0);
            if (o.HasKey(L"tags") && o.GetNamedValue(L"tags").ValueType() == JsonValueType::Array) {
                for (auto const& t : o.GetNamedArray(L"tags")) {
                    if (t.ValueType() == JsonValueType::String) {
                        std::wstring s = t.GetString().c_str();
                        if (!s.empty()) it.tags.push_back(std::move(s));
                    }
                }
            }
            if (o.HasKey(L"files") && o.GetNamedValue(L"files").ValueType() == JsonValueType::Array) {
                for (auto const& f : o.GetNamedArray(L"files")) {
                    if (f.ValueType() == JsonValueType::String) {
                        std::wstring s = f.GetString().c_str();
                        if (!s.empty()) it.files.push_back(std::move(s));
                    }
                }
            }
            if (o.HasKey(L"searchTags") && o.GetNamedValue(L"searchTags").ValueType() == JsonValueType::Array) {
                for (auto const& t : o.GetNamedArray(L"searchTags")) {
                    if (t.ValueType() == JsonValueType::String) {
                        std::wstring s = t.GetString().c_str();
                        if (!s.empty()) it.searchTags.push_back(std::move(s));
                    }
                }
            }
            it.ocrText = o.GetNamedString(L"ocrText", L"").c_str();
            it.imagePath = o.GetNamedString(L"imagePath", L"").c_str();
            it.imageW = (int)o.GetNamedNumber(L"imageW", 0);
            it.imageH = (int)o.GetNamedNumber(L"imageH", 0);
            it.imageFirst = o.GetNamedBoolean(L"imageFirst", true);
            if (o.HasKey(L"parts") && o.GetNamedValue(L"parts").ValueType() == JsonValueType::Array)
                it.parts = clipboardPartsFromJsonArray(o.GetNamedArray(L"parts"));
            if (!clipboardItemUsable(it)) continue;
            out.push_back(std::move(it));
        }
        return out;
    }

}

// ============================================================================
// 剪贴板 SQLite 存储（未开启「剪贴板加密」时使用）：一条记录一行，复制只 INSERT/UPDATE 一行；
// 浮层 / 历史页 / 信封按页查询（ClipboardQuery），不再整份加载。
// 加密开关打开时仍走 local.fow（隐私优先），两条路径互斥。
// ============================================================================

namespace {
    // 归一化正文（定义在文件后面；SQLite 这边补文本指纹时要用）
    std::wstring normalizedClipboardText(const std::wstring& text);

    constexpr const char* kClipboardDbSchema =
        "CREATE TABLE IF NOT EXISTS items("
        " id TEXT PRIMARY KEY NOT NULL,"
        " type TEXT NOT NULL DEFAULT 'text',"
        " text TEXT,"
        " filePath TEXT,"
        " width INTEGER NOT NULL DEFAULT 0,"
        " height INTEGER NOT NULL DEFAULT 0,"
        " createdAt INTEGER NOT NULL DEFAULT 0,"
        " hash INTEGER NOT NULL DEFAULT 0,"
        " tags TEXT,"
        " files TEXT,"
        // 文字内容的细分类型（0 纯文字 / 1 色值 / 2 链接，见 Util::clipboardTextKind）：
        // 「色值 / 链接」分类直接按它过滤，不用把整库正文读进内存逐条解析
        " textKind INTEGER NOT NULL DEFAULT 0,"
        // 来源进程 exe 完整路径（卡片上显示来源应用图标用；老数据为空）
        " sourceApp TEXT,"
        // 置顶：1 = 固定在列表最上面
        " pinned INTEGER NOT NULL DEFAULT 0,"
        // 显示分类（text / image / files，见 clipboardKindOf）：图片文件（type=files 但全是图片）
        // 也记为 image，让「图片」分类和界面显示用同一套口径
        " kind TEXT NOT NULL DEFAULT '',"
        // 只参与搜索、不在卡片上显示的隐藏关键词（二维码图片等）：标签行/标签筛选面板不读它
        " searchTags TEXT,"
        // 隐藏 OCR 全文：只在搜索时做包含匹配，不在卡片/标签面板显示
        " ocrText TEXT,"
        // 文字条目附带的一张图（同一次复制里既有文字又有位图）：卡片显示缩略图
        " imagePath TEXT,"
        " imageW INTEGER NOT NULL DEFAULT 0,"
        " imageH INTEGER NOT NULL DEFAULT 0,"
        " imageFirst INTEGER NOT NULL DEFAULT 1,"
        // 图文卡按原始顺序排列的内容块（JSON）；空 = 老的单图 / 纯文字条目
        " parts TEXT);"
        "CREATE INDEX IF NOT EXISTS idx_clip_created ON items(createdAt);"
        "CREATE TABLE IF NOT EXISTS meta(k TEXT PRIMARY KEY NOT NULL, v TEXT);";

    std::wstring dbWide(const void* text)
    {
        if (!text) return {};
        const auto* s = static_cast<const wchar_t*>(text);
        return std::wstring{ s };
    }

    std::wstring dbLastError(sqlite3* db)
    {
        return db ? dbWide(sqlite3_errmsg16(db)) : L"db is null";
    }

    bool dbExec(sqlite3* db, const char* sql, std::wstring* error)
    {
        if (!db) return false;
        char* message = nullptr;
        const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &message);
        if (rc == SQLITE_OK) return true;
        if (error) *error = message ? dbWide(message) : dbLastError(db);
        if (message) sqlite3_free(message);
        return false;
    }

    // tags / files 用 '\n' 拼成一列（路径与标签里不会有换行）
    std::wstring dbJoinLines(const std::vector<std::wstring>& values)
    {
        std::wstring out;
        for (const auto& v : values) {
            if (v.empty()) continue;
            if (!out.empty()) out.push_back(L'\n');
            out += v;
        }
        return out;
    }

    std::vector<std::wstring> dbSplitLines(const std::wstring& text)
    {
        std::vector<std::wstring> out;
        size_t start = 0;
        while (start <= text.size()) {
            const size_t pos = text.find(L'\n', start);
            const size_t end = pos == std::wstring::npos ? text.size() : pos;
            if (end > start) out.push_back(text.substr(start, end - start));
            if (pos == std::wstring::npos) break;
            start = pos + 1;
        }
        return out;
    }

    // 剪贴板条目的显示分类（与 WinClipboard::MakeClipboardEntry 的 e.kind 对齐）：
    //   type=image → image
    //   type=files 且 files 里每个都是图片（含 GIF / WebP 动图）→ image
    //   type=files 其它 → files
    //   type=text → text
    // 落库为 kind 列，分类查询直接按它过滤，避免 DB 的 type 与界面 kind 两套口径。
    std::wstring clipboardKindOf(const Setting::ClipboardItem& it)
    {
        if (it.type == L"image") return L"image";
        if (it.type == L"text") return L"text";
        if (it.type == L"files") {
            if (it.files.empty()) return L"files";
            for (const auto& path : it.files) {
                if (!Util::isImagePath(path)) return L"files";
            }
            return L"image";
        }
        return it.type;
    }

    // 图片里能扫到二维码 → 隐藏搜索词（二维码 / QR）。只跑 quick + qrOnly 一遍，
    // 复制普通图片时也尽量少花时间；动画图只取首帧，且首帧通常不是码，直接跳过。
    std::vector<std::wstring> detectImageSearchTags(int w, int h, const BYTE* bgra)
    {
        std::vector<std::wstring> tags;
        if (w < 32 || h < 32 || !bgra) return tags;
        const auto hits = Util::readCodes(w, h, bgra, false, true);
        if (!hits.empty()) {
            tags.push_back(L"二维码");
        }
        return tags;
    }

    std::vector<std::wstring> detectImageSearchTags(const std::wstring& path)
    {
        if (!Util::isImagePath(path) || Util::isAnimatedImage(path)) return {};
        auto [w, h, pixels] = Util::loadImagePixels(path);
        if (w <= 0 || h <= 0 || pixels.empty()) return {};
        return detectImageSearchTags(w, h, pixels.data());
    }

    // 新复制的一张图片：入后台自动识别队列（不扫历史；已有 OCR 标记的不重复跑）。
    void enqueueClipboardAutoOcr(const Setting::ClipboardItem& item)
    {
        if (!Setting::get() || !Setting::get()->getClipboardAutoOcr()) return;
        for (const auto& t : item.searchTags)
            if (t == kClipboardOcrMarker) return;
        std::wstring path;
        if (item.type == L"image")
            path = item.filePath;
        else if (item.type == L"text" && !item.imagePath.empty())
            path = item.imagePath;   // 文字卡附带的那张图：同样过一遍 OCR，图里的字也能搜到
        else if (item.type == L"files" && item.files.size() == 1
            && Util::isImagePath(item.files.front()))
            path = item.files.front();
        if (path.empty()) return;
        const bool hasQr = std::find(item.searchTags.begin(), item.searchTags.end(), L"二维码")
            != item.searchTags.end();
        ClipboardOcr::instance().enqueue(item.id, path, hasQr);
    }

    // 隐藏搜索标签只增不减：重复复制同一张图时，二维码/OCR 标签不能被新一次复制的空结果覆盖。
    void mergeSearchTags(std::vector<std::wstring>& dst, const std::vector<std::wstring>& src)
    {
        for (const auto& t : src) {
            if (t.empty()) continue;
            if (std::find(dst.begin(), dst.end(), t) == dst.end()) dst.push_back(t);
        }
    }

    // 文本内容指纹（FNV-1a 32）：去重时先比指纹，命中再比全文
    unsigned dbTextHashOf(const std::wstring& text)
    {
        unsigned hash = 2166136261u;
        for (wchar_t c : text) {
            hash ^= static_cast<unsigned>(c);
            hash *= 16777619u;
        }
        return hash;
    }

    bool dbItemEquals(const Setting::ClipboardItem& a, const Setting::ClipboardItem& b)
    {
        if (a.id != b.id || a.type != b.type || a.createdAt != b.createdAt ||
            a.width != b.width || a.height != b.height || a.hash != b.hash ||
            a.filePath != b.filePath || a.files != b.files || a.tags != b.tags ||
            a.ocrText != b.ocrText || a.text.size() != b.text.size() ||
            a.imagePath != b.imagePath || a.imageW != b.imageW || a.imageH != b.imageH ||
            a.imageFirst != b.imageFirst || !clipboardPartsEqual(a.parts, b.parts)
            || a.sourceApp != b.sourceApp ||
            a.pinned != b.pinned || a.searchTags != b.searchTags)
            return false;
        return a.text.empty() ||
               std::memcmp(a.text.data(), b.text.data(), a.text.size() * sizeof(wchar_t)) == 0;
    }

    constexpr int kColId = 0, kColType = 1, kColText = 2, kColPath = 3, kColWidth = 4,
                  kColHeight = 5, kColCreated = 6, kColHash = 7, kColTags = 8, kColFiles = 9,
                  kColSourceApp = 10, kColPinned = 11, kColSearchTags = 12, kColOcrText = 13,
                  kColImagePath = 14, kColImageW = 15, kColImageH = 16, kColImageFirst = 17,
                  kColParts = 18;

    void dbReadItem(sqlite3_stmt* st, Setting::ClipboardItem& it)
    {
        it.id = dbWide(sqlite3_column_text16(st, kColId));
        it.type = dbWide(sqlite3_column_text16(st, kColType));
        it.text = dbWide(sqlite3_column_text16(st, kColText));
        it.filePath = dbWide(sqlite3_column_text16(st, kColPath));
        it.width = sqlite3_column_int(st, kColWidth);
        it.height = sqlite3_column_int(st, kColHeight);
        it.createdAt = sqlite3_column_int64(st, kColCreated);
        it.hash = static_cast<unsigned>(sqlite3_column_int64(st, kColHash));
        it.tags = dbSplitLines(dbWide(sqlite3_column_text16(st, kColTags)));
        it.files = dbSplitLines(dbWide(sqlite3_column_text16(st, kColFiles)));
        it.sourceApp = dbWide(sqlite3_column_text16(st, kColSourceApp));
        it.pinned = sqlite3_column_int(st, kColPinned) != 0;
        it.searchTags = dbSplitLines(dbWide(sqlite3_column_text16(st, kColSearchTags)));
        it.ocrText = dbWide(sqlite3_column_text16(st, kColOcrText));
        it.imagePath = dbWide(sqlite3_column_text16(st, kColImagePath));
        it.imageW = sqlite3_column_int(st, kColImageW);
        it.imageH = sqlite3_column_int(st, kColImageH);
        it.imageFirst = sqlite3_column_int(st, kColImageFirst) != 0;
        it.parts = clipboardPartsFromDbText(dbWide(sqlite3_column_text16(st, kColParts)));
    }

    void dbBindItem(sqlite3_stmt* st, const Setting::ClipboardItem& it)
    {
        const std::wstring tags = dbJoinLines(it.tags);
        const std::wstring files = dbJoinLines(it.files);
        const auto bindText = [&](int index, const std::wstring& value) {
            sqlite3_bind_text16(st, index, value.c_str(),
                static_cast<int>(value.size() * sizeof(wchar_t)), SQLITE_TRANSIENT);
        };
        bindText(1, it.id);
        bindText(2, it.type);
        bindText(3, it.text);
        bindText(4, it.filePath);
        sqlite3_bind_int(st, 5, it.width);
        sqlite3_bind_int(st, 6, it.height);
        sqlite3_bind_int64(st, 7, it.createdAt);
        sqlite3_bind_int64(st, 8, static_cast<sqlite3_int64>(it.hash));
        bindText(9, tags);
        bindText(10, files);
        bindText(12, it.sourceApp);
        sqlite3_bind_int(st, 13, it.pinned ? 1 : 0);
        // 写入时就把「显示分类」算好落库：图片文件（type=files 但全是图片）也记 image，
        // 「图片」分类直接按 kind 过滤，不再和界面两套标准
        bindText(14, clipboardKindOf(it));
        // 隐藏搜索关键词（二维码等）
        bindText(15, dbJoinLines(it.searchTags));
        // 隐藏 OCR 全文
        bindText(16, it.ocrText);
        // 写入时就把「纯文字 / 色值 / 链接」算好落库，「色值 / 链接」分类直接走 SQL 过滤
        const int textKind = it.type == L"text"
            ? static_cast<int>(Util::clipboardTextKind(it.text)) : 0;
        sqlite3_bind_int(st, 11, textKind);
        // 文字条目附带的那张图（同一次复制里既有文字又有位图）
        bindText(17, it.imagePath);
        sqlite3_bind_int(st, 18, it.imageW);
        sqlite3_bind_int(st, 19, it.imageH);
        sqlite3_bind_int(st, 20, it.imageFirst ? 1 : 0);
        bindText(21, clipboardPartsToDbText(it.parts));
    }

    // 旧库补 textKind 列并回填一次：分类是否命中「色值 / 链接」由这一列决定。
    // meta 里记一个标记，之后不再扫全表。
    void dbBackfillTextKind(sqlite3* db)
    {
        if (!db) return;
        dbExec(db, "ALTER TABLE items ADD COLUMN textKind INTEGER NOT NULL DEFAULT 0;", nullptr);
        // 老库补来源应用列（只存 exe 路径；老条目保持空）
        dbExec(db, "ALTER TABLE items ADD COLUMN sourceApp TEXT;", nullptr);
        dbExec(db, "ALTER TABLE items ADD COLUMN pinned INTEGER NOT NULL DEFAULT 0;", nullptr);
        // 老库补「文字条目附带的图」三列（同一次复制里的文字 + 位图合成一张卡）
        dbExec(db, "ALTER TABLE items ADD COLUMN imagePath TEXT;", nullptr);
        dbExec(db, "ALTER TABLE items ADD COLUMN imageW INTEGER NOT NULL DEFAULT 0;", nullptr);
        dbExec(db, "ALTER TABLE items ADD COLUMN imageH INTEGER NOT NULL DEFAULT 0;", nullptr);
        dbExec(db, "ALTER TABLE items ADD COLUMN imageFirst INTEGER NOT NULL DEFAULT 1;", nullptr);
        dbExec(db, "ALTER TABLE items ADD COLUMN parts TEXT;", nullptr);
        sqlite3_stmt* check = nullptr;
        bool done = false;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM meta WHERE k='textkind1' LIMIT 1;", -1,
                &check, nullptr) == SQLITE_OK) {
            done = sqlite3_step(check) == SQLITE_ROW;
            sqlite3_finalize(check);
        }
        if (done) return;

        sqlite3_stmt* sel = nullptr;
        sqlite3_stmt* upd = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT id,text FROM items WHERE type='text';", -1,
                &sel, nullptr) != SQLITE_OK)
            return;
        if (sqlite3_prepare_v2(db, "UPDATE items SET textKind=?1 WHERE id=?2;", -1,
                &upd, nullptr) != SQLITE_OK) {
            sqlite3_finalize(sel);
            return;
        }
        dbExec(db, "BEGIN IMMEDIATE;", nullptr);
        while (sqlite3_step(sel) == SQLITE_ROW) {
            const std::wstring id = dbWide(sqlite3_column_text16(sel, 0));
            const std::wstring text = dbWide(sqlite3_column_text16(sel, 1));
            const int kind = static_cast<int>(Util::clipboardTextKind(text));
            if (id.empty() || kind <= 0) continue;   // 纯文字保持默认 0
            sqlite3_reset(upd);
            sqlite3_clear_bindings(upd);
            sqlite3_bind_int(upd, 1, kind);
            sqlite3_bind_text16(upd, 2, id.c_str(),
                static_cast<int>(id.size() * sizeof(wchar_t)), SQLITE_TRANSIENT);
            sqlite3_step(upd);
        }
        sqlite3_finalize(sel);
        sqlite3_finalize(upd);
        dbExec(db, "COMMIT;", nullptr);
        dbExec(db, "INSERT OR REPLACE INTO meta(k,v) VALUES('textkind1','1');", nullptr);
    }
}

    // 旧库补 kind 列并回填一次：剪贴板分类（图片 / 文件）按这一列过滤。
    // 和 WinClipboard 的显示分类一致：单张 / 多张图片文件都算「图片」（动图同样）。
    void dbBackfillClipboardKind(sqlite3* db)
    {
        if (!db) return;
        dbExec(db, "ALTER TABLE items ADD COLUMN kind TEXT NOT NULL DEFAULT '';", nullptr);
        sqlite3_stmt* check = nullptr;
        bool done = false;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM meta WHERE k='kind1' LIMIT 1;", -1,
                &check, nullptr) == SQLITE_OK) {
            done = sqlite3_step(check) == SQLITE_ROW;
            sqlite3_finalize(check);
        }
        if (done) return;

        // 先按 type 快速回填；files 再逐行按扩展名判断（全是图片 → image）。
        dbExec(db, "UPDATE items SET kind='text' WHERE type='text';", nullptr);
        dbExec(db, "UPDATE items SET kind='image' WHERE type='image';", nullptr);
        dbExec(db, "UPDATE items SET kind='files' WHERE type='files';", nullptr);

        sqlite3_stmt* sel = nullptr;
        sqlite3_stmt* upd = nullptr;
        const bool prepared =
            sqlite3_prepare_v2(db, "SELECT id,files FROM items WHERE type='files';", -1,
                &sel, nullptr) == SQLITE_OK &&
            sqlite3_prepare_v2(db, "UPDATE items SET kind=?1 WHERE id=?2;", -1,
                &upd, nullptr) == SQLITE_OK;
        if (prepared) {
            dbExec(db, "BEGIN IMMEDIATE;", nullptr);
            while (sqlite3_step(sel) == SQLITE_ROW) {
                const std::wstring id = dbWide(sqlite3_column_text16(sel, 0));
                const auto files = dbSplitLines(dbWide(sqlite3_column_text16(sel, 1)));
                if (id.empty() || files.empty()) continue;
                bool allImages = true;
                for (const auto& path : files) {
                    if (!Util::isImagePath(path)) { allImages = false; break; }
                }
                if (!allImages) continue;
                sqlite3_reset(upd);
                sqlite3_clear_bindings(upd);
                sqlite3_bind_text16(upd, 1, L"image", -1, SQLITE_STATIC);
                sqlite3_bind_text16(upd, 2, id.c_str(),
                    static_cast<int>(id.size() * sizeof(wchar_t)), SQLITE_TRANSIENT);
                sqlite3_step(upd);
            }
            sqlite3_finalize(sel);
            sqlite3_finalize(upd);
            dbExec(db, "COMMIT;", nullptr);
            dbExec(db, "INSERT OR REPLACE INTO meta(k,v) VALUES('kind1','1');", nullptr);
        }
        else {
            if (sel) sqlite3_finalize(sel);
            if (upd) sqlite3_finalize(upd);
        }
    }

std::filesystem::path Setting::getClipboardDbPath()
{
    auto file = dataPath;
    file.append(L"clipboard.db");
    return file;
}

// 定义在下面的搜索条件附近；openClipboardDb 里要注册它，这里先声明
static void dbInitialsFunc(sqlite3_context* ctx, int argc, sqlite3_value** argv);

bool Setting::openClipboardDb(std::wstring* error)
{
    // 加密模式的内容在 local.fow 里，SQLite 只是旧版明文库（开启加密时已被删）。
    // 这里直接返回失败：所有按页/计数/写入的调用方都会走各自的“加密模式”分支
    // （剪贴板面板退回整份内存列表），也避免把空库重新建出来、让列表读到空白数据。
    if (getClipboardEncrypt()) return false;
    if (clipboardDb_) return true;
    const auto file = getClipboardDbPath();
    std::error_code ec;
    if (!file.parent_path().empty()) std::filesystem::create_directories(file.parent_path(), ec);
    clipboardDbExisted_ = std::filesystem::exists(file, ec);

    sqlite3* db = nullptr;
    const std::string path = toUtf8(file.wstring());
    if (sqlite3_open_v2(path.c_str(), &db,
            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
            nullptr) != SQLITE_OK) {
        if (error) *error = dbLastError(db);
        if (db) sqlite3_close(db);
        return false;
    }
    sqlite3_busy_timeout(db, 3000);
    // WAL：复制只写一行、提交快；退出时 checkpoint(TRUNCATE) 收回成单个 db 文件
    dbExec(db, "PRAGMA journal_mode=WAL;", nullptr);
    dbExec(db, "PRAGMA synchronous=NORMAL;", nullptr);
    if (!dbExec(db, kClipboardDbSchema, error)) {
        sqlite3_close(db);
        return false;
    }
    // 旧库还没有 textKind 列：补列 + 回填一次（见 dbBackfillTextKind）
    dbBackfillTextKind(db);
    // 旧库还没有 kind 列：补列 + 回填一次（见 dbBackfillClipboardKind）
    dbBackfillClipboardKind(db);
    // 隐藏搜索关键词列（二维码等）：只加列，不需要回填
    dbExec(db, "ALTER TABLE items ADD COLUMN searchTags TEXT;", nullptr);
    // 隐藏 OCR 全文列：只加列，不需要回填
    dbExec(db, "ALTER TABLE items ADD COLUMN ocrText TEXT;", nullptr);
    // 搜索用的标签缩写函数（gz → 工作）：只注册在这条连接上，见 dbInitialsFunc
    sqlite3_create_function(db, "snowair_initials", 1,
        SQLITE_UTF8 | SQLITE_DETERMINISTIC, nullptr, dbInitialsFunc, nullptr, nullptr);
    clipboardDb_ = db;
    return true;
}

void Setting::closeClipboardDb()
{
    if (!clipboardDb_) return;
    auto* db = static_cast<sqlite3*>(clipboardDb_);
    // 退出时把 WAL 合并回主文件：平时是 db + 两个临时文件，关掉后只剩一个 db
    sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    clipboardDb_ = nullptr;
    clipboardDbLoaded_ = false;
}

bool Setting::clipboardDbReady()
{
    if (!clipboardDb_ && !openClipboardDb(nullptr)) return false;
    if (!clipboardDbHasMarker()) clipboardDbMigrateFromLocalJson();
    return clipboardDb_ != nullptr;
}

bool Setting::clipboardDbHasMarker()
{
    if (!clipboardDb_) return false;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(static_cast<sqlite3*>(clipboardDb_),
            "SELECT 1 FROM meta WHERE k='migrated' LIMIT 1;", -1, &st, nullptr) != SQLITE_OK)
        return false;
    const bool found = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return found;
}

void Setting::clipboardDbSetMarker()
{
    if (!clipboardDb_) return;
    dbExec(static_cast<sqlite3*>(clipboardDb_),
        "INSERT OR REPLACE INTO meta(k,v) VALUES('migrated','1');", nullptr);
}

// 第一次启用 SQLite：把 local.json 里旧的 clipboard 节搬进库，然后从 local.json 删掉
// （先备份一份，出问题可以整体回退）。搬完写 meta.migrated，避免重复导入。
void Setting::clipboardDbMigrateFromLocalJson()
{
    if (!clipboardDb_ || clipboardDbHasMarker()) return;
    if (getClipboardEncrypt()) {   // 加密模式仍以 local.fow 为准，不迁移
        clipboardDbSetMarker();
        return;
    }
    auto* db = static_cast<sqlite3*>(clipboardDb_);
    int count = 0;
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM items;", -1, &st, nullptr) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW) count = sqlite3_column_int(st, 0);
            sqlite3_finalize(st);
        }
    }
    std::vector<ClipboardItem> items;
    if (count == 0) {
        auto data = loadLocalData();
        if (data.HasKey(L"clipboard") &&
            data.GetNamedValue(L"clipboard").ValueType() == JsonValueType::Object) {
            auto store = data.GetNamedObject(L"clipboard");
            if (store.HasKey(L"items") &&
                store.GetNamedValue(L"items").ValueType() == JsonValueType::Array)
                items = clipboardItemsFromArray(store.GetNamedArray(L"items"));
        }
        if (!items.empty() && !clipboardDbReplaceAll(items)) {
            OutputDebugStringW(L"[SnowAir] clipboard.db migration failed; keep local.json\n");
            return;   // 失败不写 marker，下次启动再试
        }
    }
    clipboardDbSetMarker();

    auto data = loadLocalData();
    if (data.HasKey(L"clipboard")) {
        const auto local = getLocalDataPath();
        std::error_code ec;
        std::filesystem::copy_file(local, local.wstring() + L".bak-clipdb",
            std::filesystem::copy_options::overwrite_existing, ec);
        data.Remove(L"clipboard");
        saveLocalData(data);
    }
}

bool Setting::clipboardDbLoadAll(std::vector<ClipboardItem>& out)
{
    out.clear();
    if (!clipboardDb_) return false;
    auto* db = static_cast<sqlite3*>(clipboardDb_);
    sqlite3_stmt* st = nullptr;
    const char* sql =
        "SELECT id,type,text,filePath,width,height,createdAt,hash,tags,files,sourceApp,pinned,searchTags,ocrText,"
        "imagePath,imageW,imageH,imageFirst,parts"
        " FROM items ORDER BY pinned DESC, createdAt DESC, rowid DESC;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
    // 原样装载：死行由 clipboardDbLoadIntoCache 统一删掉。
    // 这里如果先过滤，死行就从缓存里消失了，而差量写回是拿缓存当旧集合的，
    // 会永远看不到它们，也就永远发不出 DELETE（issue #200 的 ③）。
    while (sqlite3_step(st) == SQLITE_ROW) {
        ClipboardItem it;
        dbReadItem(st, it);
        out.push_back(std::move(it));
    }
    sqlite3_finalize(st);
    return true;
}

// 把 % _ \ 转义掉，供 LIKE ... ESCAPE '\' 用
static std::wstring dbLikeEscape(const std::wstring& text)
{
    std::wstring out;
    out.reserve(text.size() + 8);
    for (wchar_t c : text) {
        if (c == L'\\' || c == L'%' || c == L'_') out.push_back(L'\\');
        out.push_back(c);
    }
    return out;
}

// 搜索用：把一行的标签串（多行分隔）转成「首字母缩写」，让标签也能按拼音搜
// （gz → 工作）。放在 SQL 侧算，不用把整库标签读进内存，标签改了也不用清缓存。
static void dbInitialsFunc(sqlite3_context* ctx, int argc, sqlite3_value** argv)
{
    if (argc != 1) { sqlite3_result_null(ctx); return; }
    // tags 是 NULL / 空串时直接给空串（LIKE '%..%' 不会命中）
    const auto* text = static_cast<const wchar_t*>(sqlite3_value_text16(argv[0]));
    if (!text || !*text) {
        sqlite3_result_text16(ctx, L"", -1, SQLITE_STATIC);
        return;
    }
    const std::wstring initials = TextInitials::abbreviation(std::wstring(text));
    sqlite3_result_text16(ctx, initials.c_str(),
        (int)(initials.size() * sizeof(wchar_t)), SQLITE_TRANSIENT);
}

// 拼 WHERE 子句，参数按出现顺序 push 到 params（只用 ?，按位置绑定）
static std::wstring dbWhereClause(const Setting::ClipboardQuery& query,
                                  std::vector<std::wstring>& params)
{
    std::vector<std::wstring> conds;
    // 分类按「显示分类」kind 过滤（图片文件虽然 type=files，但 kind=image），
    // 与界面 MakeClipboardEntry 的分类保持一致。kind='' 的老行回退到 type，避免升级瞬间漏项。
    const std::wstring kindCond = ClipboardCategory::sqlForKind(query.kind);
    if (!kindCond.empty())
        conds.push_back(L"(" + kindCond + L")");

    if (query.favoritesOnly) {
        if (query.favoriteIds.empty()) {
            conds.push_back(L"0");
        } else {
            std::wstring in = L"id IN (";
            for (size_t i = 0; i < query.favoriteIds.size(); ++i) {
                if (i) in += L',';
                in += L'?';
                params.push_back(query.favoriteIds[i]);
            }
            in += L')';
            conds.push_back(std::move(in));
        }
    }
    if (!query.tag.empty()) {
        conds.push_back(L"(char(10)||tags||char(10)) LIKE ? ESCAPE '\\'");
        params.push_back(L"%\n" + dbLikeEscape(query.tag) + L"\n%");
    }
    if (!query.search.empty() && !query.searchAll) {
        const std::wstring pattern = L"%" + dbLikeEscape(query.search) + L"%";
        // 隐藏标签（身份证 / 银行卡）要整词命中：用换行把 searchTags 包起来做整行匹配，
        // 输入「身份」「银行」不会命中隐藏标签；普通 tags 仍是包含匹配。
        const std::wstring tagPattern = L"%\n" + dbLikeEscape(query.search) + L"\n%";
        // snowair_initials(tags)：标签 / 自定义分类名按拼音首字母也能搜（gz → 工作）。
        // 标签是逐条存的，在 SQL 侧算缩写就不用把整库标签读进内存，标签改了也不会有缓存陈旧问题。
        std::wstring expr = L"text LIKE ? ESCAPE '\\' OR filePath LIKE ? ESCAPE '\\'"
            L" OR files LIKE ? ESCAPE '\\' OR tags LIKE ? ESCAPE '\\'"
            L" OR ocrText LIKE ? ESCAPE '\\'"
            L" OR (char(10) || searchTags || char(10)) LIKE ? ESCAPE '\\'";
        for (int i = 0; i < 5; ++i) params.push_back(pattern);
        params.push_back(tagPattern);
        // 标签首字母：单字母不参与（「筛选」语义下会把太多条目带出来），两个字符起才匹配
        if (query.search.size() >= 2) {
            expr += L" OR snowair_initials(tags) LIKE ? ESCAPE '\\'";
            params.push_back(pattern);
        }
        // 关键词命中分类名（tp → 图片）：把这些分类下的条目一起 OR 进来
        for (int kind : query.searchKinds) {
            const std::wstring kindCond = ClipboardCategory::sqlForKind(kind);
            if (!kindCond.empty()) expr += L" OR (" + kindCond + L")";
        }
        // 关键词命中「收藏」：收藏条目一起 OR 进来
        if (!query.searchFavoriteIds.empty()) {
            std::wstring in = L"id IN (";
            for (size_t i = 0; i < query.searchFavoriteIds.size(); ++i) {
                if (i) in += L',';
                in += L'?';
                params.push_back(query.searchFavoriteIds[i]);
            }
            in += L')';
            expr += L" OR " + in;
        }
        conds.push_back(L"(" + expr + L")");
    }
    if (query.createdAfter > 0)
        conds.push_back(L"createdAt >= " + std::to_wstring(query.createdAfter));
    if (query.createdBefore > 0)
        conds.push_back(L"createdAt <= " + std::to_wstring(query.createdBefore));
    if (conds.empty()) return L"";
    std::wstring out = L" WHERE ";
    for (size_t i = 0; i < conds.size(); ++i) {
        if (i) out += L" AND ";
        out += conds[i];
    }
    return out;
}

static void dbBindParams(sqlite3_stmt* st, const std::vector<std::wstring>& params)
{
    for (size_t i = 0; i < params.size(); ++i) {
        const std::wstring& value = params[i];
        sqlite3_bind_text16(st, static_cast<int>(i + 1), value.c_str(),
            static_cast<int>(value.size() * sizeof(wchar_t)), SQLITE_TRANSIENT);
    }
}

// 自检（--selftest）：把搜索的 WHERE 子句 + snowair_initials 在真实 SQLite 上跑一遍。
// 用 ":memory:" 建临时库，不碰用户数据；只验证语法、函数注册和几类命中语义。
// 返回 0 表示通过；非 0 是失败所在的步骤号（写进自检日志，方便定位）。
int Setting::selfTestClipboardRichParts()
{
    // 解析 data:image 需要 WIC（COM）；--selftest 启动时还没走主程序的 OleInitialize。
    // 本进程是 --selftest 的一次性进程，COM 留给进程退出时统一回收即可。
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    // 一段「文字 + 图片 + 文字 + 图片 + 文字」的 HTML，图片用 16×16 的 PNG data URI。
    const std::string html =
        "<html><body><!--StartFragment-->"
        "<p>第一段 &amp; A</p>"
        "<img src=\"data:image/png;base64,"
        "iVBORw0KGgoAAAANSUhEUgAAABAAAAAQCAIAAACQkWg2AAAAI0lEQVR4nGO86aHNQApgIkk1w6gG4gATkergYFQDMYDkUAIAKyIBbHPGfIUAAAAASUVORK5CYII=\">"
        "<p>第二段 &lt;B&gt;</p>"
        "<img src=\"data:image/png;base64,"
        "iVBORw0KGgoAAAANSUhEUgAAABAAAAAQCAIAAACQkWg2AAAAI0lEQVR4nGO86aHNQApgIkk1w6gG4gATkergYFQDMYDkUAIAKyIBbHPGfIUAAAAASUVORK5CYII=\">"
        "<div>第三段</div>"
        "<!--EndFragment--></body></html>";
    const auto parts = parseHtmlClipboardParts(html);
    if (parts.size() != 5) return 1;
    if (parts[0].image || parts[0].text != L"第一段 & A") return 2;
    if (!parts[1].image || parts[1].width != 16 || parts[1].height != 16
        || parts[1].pixels.size() < 16u * 16u * 4u) return 3;
    if (parts[2].image || parts[2].text != L"第二段 <B>") return 4;
    if (!parts[3].image) return 5;
    if (parts[4].image || parts[4].text != L"第三段") return 6;

    // parts 持久化 JSON 往返：顺序、种类、文字、路径 / 宽高都不能丢。
    std::vector<ClipboardPart> saved;
    for (const auto& p : parts) {
        ClipboardPart c;
        c.image = p.image;
        c.text = p.text;
        if (p.image) {
            c.imagePath = L"C:\\test\\part.png";
            c.imageW = p.width;
            c.imageH = p.height;
        }
        saved.push_back(std::move(c));
    }
    const std::wstring dbText = clipboardPartsToDbText(saved);
    if (dbText.empty()) return 7;
    const auto back = clipboardPartsFromDbText(dbText);
    if (!clipboardPartsEqual(saved, back)) return 8;
    if (back.size() != 5 || back[1].imageW != 16 || back[2].text != L"第二段 <B>") return 9;
    return 0;
}

int Setting::selfTestClipboardSearchSql()
{
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return 1;
    }
    sqlite3_create_function(db, "snowair_initials", 1,
        SQLITE_UTF8 | SQLITE_DETERMINISTIC, nullptr, dbInitialsFunc, nullptr, nullptr);
    bool ok = dbExec(db, kClipboardDbSchema, nullptr);
    if (!ok) { sqlite3_close(db); return 2; }
    const std::wstring insert =
        L"INSERT INTO items(id,type,text,filePath,kind,tags) VALUES"
        L"('t1','text','普通文字','','text',''),"
        L"('t2','text','带标签的文字','','text','工作'),"
        L"('i1','image','','C:\\a.png','image',''),"
        L"('f1','files','','C:\\b.zip','files','');";
    if (!dbExec(db, toUtf8(insert).c_str(), nullptr)) { sqlite3_close(db); return 3; }
    auto countWith = [&](const ClipboardQuery& q, size_t& out) -> bool {
        std::vector<std::wstring> params;
        const std::wstring sql = L"SELECT COUNT(*) FROM items" + dbWhereClause(q, params) + L";";
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, toUtf8(sql).c_str(), -1, &st, nullptr) != SQLITE_OK) {
            // 自检失败时把 SQL 和错误留在临时目录，方便定位（不写用户数据目录）
            wchar_t tmp[MAX_PATH]{};
            if (GetTempPathW(MAX_PATH, tmp)) {
                FILE* f = nullptr;
                if (_wfopen_s(&f, (std::wstring(tmp) + L"SnowAir-selftest-sql.txt").c_str(), L"ab") == 0 && f) {
                    const std::string msg = std::string("ERR ") + sqlite3_errmsg(db) + "\nSQL " + toUtf8(sql) + "\n\n";
                    fwrite(msg.data(), 1, msg.size(), f);
                    fclose(f);
                }
            }
            return false;
        }
        dbBindParams(st, params);
        out = 0;
        const int step = sqlite3_step(st);
        if (step == SQLITE_ROW) out = static_cast<size_t>(sqlite3_column_int64(st, 0));
        sqlite3_finalize(st);
        return step == SQLITE_ROW;
    };
    auto stage = [&](const ClipboardQuery& q, size_t want, int stageNo) -> int {
        size_t n = 0;
        if (!countWith(q, n)) return stageNo;
        return n == want ? 0 : stageNo;
    };
    int result = 0;
    if ((result = stage(ClipboardQuery{}, 4, 4)) != 0) { sqlite3_close(db); return result; }
    if ((result = stage([] { ClipboardQuery q; q.search = L"文字"; return q; }(), 2, 5)) != 0) { sqlite3_close(db); return result; }
    // 分类名命中（tp → 图片）：图片条目也要被搜出来
    if ((result = stage([] { ClipboardQuery q; q.search = L"tp"; q.searchKinds = { 3 }; return q; }(), 1, 6)) != 0) { sqlite3_close(db); return result; }
    // 标签首字母（gz → 工作）：靠 SQL 侧的 snowair_initials(tags)
    if ((result = stage([] { ClipboardQuery q; q.search = L"gz"; return q; }(), 1, 7)) != 0) { sqlite3_close(db); return result; }
    // 命中「全部」：不按关键词过滤
    if ((result = stage([] { ClipboardQuery q; q.search = L"qb"; q.searchAll = true; return q; }(), 4, 8)) != 0) { sqlite3_close(db); return result; }
    sqlite3_close(db);
    return 0;
}

bool Setting::clipboardDbQueryCount(const ClipboardQuery& query, size_t& total)
{
    total = 0;
    if (!clipboardDb_ && !openClipboardDb(nullptr)) return false;
    std::vector<std::wstring> params;
    const std::wstring sql = L"SELECT COUNT(*) FROM items" + dbWhereClause(query, params) + L";";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(static_cast<sqlite3*>(clipboardDb_), toUtf8(sql).c_str(), -1, &st,
            nullptr) != SQLITE_OK)
        return false;
    dbBindParams(st, params);
    if (sqlite3_step(st) == SQLITE_ROW) total = static_cast<size_t>(sqlite3_column_int64(st, 0));
    sqlite3_finalize(st);
    return true;
}

bool Setting::clipboardDbQueryPage(const ClipboardQuery& query, size_t offset, size_t limit,
                                   std::vector<ClipboardItem>& out, size_t* rawCount,
                                   size_t textPreviewChars)
{
    out.clear();
    if (rawCount) *rawCount = 0;
    if (limit == 0) return true;
    if (!clipboardDb_ && !openClipboardDb(nullptr)) return false;
    std::vector<std::wstring> params;
    const std::wstring where = dbWhereClause(query, params);
    std::wstring sql;
    if (textPreviewChars > 0) {
        // 剪贴板浮层轻量分页：正文只取前 N 个字符（卡片只显示前三行），
        // 全文由 clipboardDbGetText() 在复制/悬停预览时按 id 补取。
        // textBytes / 截断标记 / textKind 都由 SQLite 顺带算好：长文本不必整段搬进内存。
        const std::wstring cap = std::to_wstring(textPreviewChars);
        sql = L"SELECT id,type,substr(text,1," + cap + L"),filePath,width,height,createdAt,hash,tags,files,"
            L"sourceApp,pinned,searchTags,'' as ocrText,imagePath,imageW,imageH,imageFirst,parts,"
            L"length(cast(text as blob)),(length(text)>" + cap + L") as textTruncated,textKind FROM items" +
            where + L" ORDER BY pinned DESC, createdAt DESC, rowid DESC LIMIT ? OFFSET ?;";
    } else {
        sql = L"SELECT id,type,text,filePath,width,height,createdAt,hash,tags,files,sourceApp,pinned,searchTags,ocrText,"
            L"imagePath,imageW,imageH,imageFirst,parts FROM items" +
            where + L" ORDER BY pinned DESC, createdAt DESC, rowid DESC LIMIT ? OFFSET ?;";
    }

    // 分页读取时顺手清理死行（文件已不在 / 正文为空）：
    //  - COUNT(*) 与列表必须同源，否则计数会比列表多，历史页按计数补格子就会越界（#200）；
    //  - 只检查本页返回的行，不扫全表，翻页成本和以前一样；
    //  - 删除都发生在当前 OFFSET 窗口内，后面的行整体前移，因此下一页只需
    //    offset += 本次返回的可用条数；COUNT 在删完之后查，两者口径始终一致；
    //  - 整页都是死行时在同一个 offset 上继续读，直到拿到可用条目或读完。
    ClipboardFileCheckCache fileCache;
    for (;;) {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(static_cast<sqlite3*>(clipboardDb_), toUtf8(sql).c_str(), -1, &st,
                nullptr) != SQLITE_OK)
            return false;
        dbBindParams(st, params);
        sqlite3_bind_int64(st, static_cast<int>(params.size() + 1),
            static_cast<sqlite3_int64>(limit));
        sqlite3_bind_int64(st, static_cast<int>(params.size() + 2),
            static_cast<sqlite3_int64>(offset));

        std::vector<ClipboardItem> page;
        std::vector<bool> usable;
        std::vector<std::wstring> dead;
        while (sqlite3_step(st) == SQLITE_ROW) {
            ClipboardItem it;
            dbReadItem(st, it);
            if (textPreviewChars > 0) {
                it.textBytes = static_cast<unsigned long long>(
                    (std::max)(sqlite3_int64(0), sqlite3_column_int64(st, 19)));
                it.textTruncated = sqlite3_column_int(st, 20) != 0;
                it.textKind = sqlite3_column_int(st, 21);
            }
            const bool ok = clipboardItemUsable(it, &fileCache);
            if (!ok) dead.push_back(it.id);
            usable.push_back(ok);
            page.push_back(std::move(it));
        }
        sqlite3_finalize(st);

        if (page.empty()) break;   // 到底了

        if (!dead.empty()) {
            if (!clipboardDbDeleteMany(dead)) {
                // 删除失败时把死行一并返回：宁可显示一张占位卡，也不能让列表比 COUNT(*) 少
                out = std::move(page);
                if (rawCount) *rawCount = out.size();
                return true;
            }
            // 缓存 / 快照里同步去掉，后续写路径不会把死行当成“仍存在”再写回库里
            if (clipboardDbLoaded_) {
                std::lock_guard<std::recursive_mutex> lock(localDataMutex());
                const std::set<std::wstring> deadSet(dead.begin(), dead.end());
                clipboardCacheItems_.erase(
                    std::remove_if(clipboardCacheItems_.begin(), clipboardCacheItems_.end(),
                        [&](const ClipboardItem& item) { return deadSet.count(item.id) != 0; }),
                    clipboardCacheItems_.end());
                clipboardSnapshot_.reset();
            }
        }

        for (size_t i = 0; i < page.size(); ++i) {
            if (usable[i]) out.push_back(std::move(page[i]));
        }
        if (!out.empty() || dead.empty()) break;
        // 本页全是死行且已删掉：后面的行顶到同一个 offset，继续读
    }

    if (rawCount) *rawCount = out.size();
    return true;
}

bool Setting::clipboardDbGetText(const std::wstring& id, std::wstring& out)
{
    out.clear();
    if (id.empty()) return false;
    if (!clipboardDb_ && !openClipboardDb(nullptr)) return false;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(static_cast<sqlite3*>(clipboardDb_),
            "SELECT text FROM items WHERE id=?1;", -1, &st, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text16(st, 1, id.c_str(), static_cast<int>(id.size() * sizeof(wchar_t)), SQLITE_TRANSIENT);
    bool ok = false;
    if (sqlite3_step(st) == SQLITE_ROW) {
        out = dbWide(sqlite3_column_text16(st, 0));
        ok = true;
    }
    sqlite3_finalize(st);
    return ok;
}

bool Setting::clipboardDbAllIds(std::set<std::wstring>& out)
{
    out.clear();
    if (!clipboardDb_ && !openClipboardDb(nullptr)) return false;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(static_cast<sqlite3*>(clipboardDb_), "SELECT id FROM items;", -1,
            &st, nullptr) != SQLITE_OK)
        return false;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const wchar_t* id = static_cast<const wchar_t*>(sqlite3_column_text16(st, 0));
        if (id && *id) out.insert(id);
    }
    sqlite3_finalize(st);
    return true;
}

bool Setting::clipboardDbTagCounts(std::map<std::wstring, int>& out)
{
    out.clear();
    if (!clipboardDb_ && !openClipboardDb(nullptr)) return false;
    sqlite3_stmt* st = nullptr;
    const char* sql = "SELECT tags FROM items WHERE tags IS NOT NULL AND tags<>'';";
    if (sqlite3_prepare_v2(static_cast<sqlite3*>(clipboardDb_), sql, -1, &st, nullptr) != SQLITE_OK)
        return false;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const std::wstring tags = dbWide(sqlite3_column_text16(st, 0));
        std::set<std::wstring> unique;
        for (auto& tag : dbSplitLines(tags)) {
            if (!tag.empty()) unique.insert(std::move(tag));
        }
        for (const auto& tag : unique) ++out[tag];
    }
    sqlite3_finalize(st);
    return true;
}

std::vector<std::wstring> Setting::getFavoriteClipboardIds()
{
    ensureFavoriteCache();
    std::vector<std::wstring> out;
    for (const auto& key : favoriteCache_) {
        if (key.rfind(L"clipboard:", 0) == 0)
            out.push_back(key.substr(10));
    }
    return out;
}

bool Setting::clipboardDbLoadIntoCache()
{
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    if (clipboardDbLoaded_) return true;
    if (!clipboardDbReady()) return false;
    std::vector<ClipboardItem> items;
    if (!clipboardDbLoadAll(items)) return false;
    // 库文件整个不见了（误删 / 换机器只带回 local.json）：从 local.json 或迁移备份救一次。
    // 注意只在「文件原本不存在」时做，用户主动清空后的空库不能被旧备份灌回来。
    if (items.empty() && !clipboardDbExisted_) {
        clipboardDbTryImportFromJson(items);
        clipboardDbExisted_ = true;
    }
    // 死行（文件已不在 / 空文本）从库里删掉：COUNT(*) 与列表同源的根基。
    // 删除失败时保留全量缓存，让缓存继续和库一致（下次加载或翻页时再清理）。
    {
        std::vector<std::wstring> dead;
        ClipboardFileCheckCache fileCache;
        for (const auto& it : items)
            if (!clipboardItemUsable(it, &fileCache)) dead.push_back(it.id);
        if (!dead.empty() && clipboardDbDeleteMany(dead)) {
            const std::set<std::wstring> deadSet(dead.begin(), dead.end());
            items.erase(std::remove_if(items.begin(), items.end(),
                [&](const ClipboardItem& it) { return deadSet.count(it.id) != 0; }),
                items.end());
        }
    }
    // 老数据的文本条目没有指纹：补一次（只在内存里，下次被“上移”时随行写回）
    for (auto& it : items) {
        if (it.type == L"text" && it.hash == 0)
            it.hash = dbTextHashOf(normalizedClipboardText(it.text));
    }
    clipboardCacheItems_ = std::move(items);
    clipboardDbLoaded_ = true;
    return true;
}

bool Setting::clipboardDbUpsert(const ClipboardItem& item)
{
    if (!clipboardDb_) return false;
    auto* db = static_cast<sqlite3*>(clipboardDb_);
    sqlite3_stmt* st = nullptr;
    const char* sql =
        "INSERT OR REPLACE INTO items"
        " (id,type,text,filePath,width,height,createdAt,hash,tags,files,textKind,sourceApp,pinned,kind,searchTags,ocrText,"
        "imagePath,imageW,imageH,imageFirst,parts)"
        " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21);";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
    dbBindItem(st, item);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

bool Setting::clipboardDbDelete(const std::wstring& id)
{
    if (!clipboardDb_ || id.empty()) return false;
    auto* db = static_cast<sqlite3*>(clipboardDb_);
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM items WHERE id=?1;", -1, &st, nullptr) != SQLITE_OK)
        return false;
    const std::wstring value = id;
    sqlite3_bind_text16(st, 1, value.c_str(),
        static_cast<int>(value.size() * sizeof(wchar_t)), SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

// 批量删行（死行清理用）：一次事务，避免逐行提交。
bool Setting::clipboardDbDeleteMany(const std::vector<std::wstring>& ids)
{
    if (!clipboardDb_ || ids.empty()) return false;
    auto* db = static_cast<sqlite3*>(clipboardDb_);
    if (!dbExec(db, "BEGIN IMMEDIATE;", nullptr)) return false;
    sqlite3_stmt* st = nullptr;
    bool ok = sqlite3_prepare_v2(db, "DELETE FROM items WHERE id=?1;", -1, &st, nullptr) == SQLITE_OK;
    if (ok) {
        for (const auto& id : ids) {
            if (id.empty()) continue;
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
            sqlite3_bind_text16(st, 1, id.c_str(),
                static_cast<int>(id.size() * sizeof(wchar_t)), SQLITE_TRANSIENT);
            if (sqlite3_step(st) != SQLITE_DONE) { ok = false; break; }
        }
        sqlite3_finalize(st);
    }
    if (ok) ok = dbExec(db, "COMMIT;", nullptr);
    if (!ok) dbExec(db, "ROLLBACK;", nullptr);
    return ok;
}

bool Setting::clipboardDbReplaceAll(const std::vector<ClipboardItem>& items)
{
    if (!clipboardDb_) return false;
    auto* db = static_cast<sqlite3*>(clipboardDb_);
    if (!dbExec(db, "BEGIN IMMEDIATE;", nullptr)) return false;
    bool ok = dbExec(db, "DELETE FROM items;", nullptr);
    sqlite3_stmt* st = nullptr;
    if (ok && sqlite3_prepare_v2(db,
            "INSERT OR REPLACE INTO items"
            " (id,type,text,filePath,width,height,createdAt,hash,tags,files,textKind,sourceApp,pinned,kind,searchTags,ocrText,"
            "imagePath,imageW,imageH,imageFirst,parts)"
            " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21);",
            -1, &st, nullptr) == SQLITE_OK) {
        for (const auto& it : items) {
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
            dbBindItem(st, it);
            if (sqlite3_step(st) != SQLITE_DONE) { ok = false; break; }
        }
        sqlite3_finalize(st);
    }
    else if (ok) {
        ok = false;
    }
    if (ok) ok = dbExec(db, "COMMIT;", nullptr);
    if (!ok) dbExec(db, "ROLLBACK;", nullptr);
    return ok;
}

// 切到加密存储（local.fow）后，把 SQLite 库整个丢掉：既避免过期数据，也少一份明文副本
void Setting::clipDbCloseAndRemove()
{
    closeClipboardDb();
    std::error_code ec;
    const auto db = getClipboardDbPath();
    std::filesystem::remove(db, ec);
    std::filesystem::remove(db.wstring() + L"-wal", ec);
    std::filesystem::remove(db.wstring() + L"-shm", ec);
    clipboardDbLoaded_ = false;
}

// 把「内存里的新列表」和「上一次的列表」做差，只写变化的行。
// 大多数调用只有一行变化（新增/上移/改标签），所以写盘成本与总条数无关。
bool Setting::clipboardDbApplyDiff(const std::vector<ClipboardItem>& items)
{
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    if (!clipboardDbLoadIntoCache()) return false;
    const auto& old = clipboardCacheItems_;

    std::unordered_map<std::wstring, const ClipboardItem*> oldById;
    oldById.reserve(old.size());
    for (const auto& it : old) oldById.emplace(it.id, &it);

    std::vector<const ClipboardItem*> puts;
    puts.reserve(8);
    for (const auto& it : items) {
        auto found = oldById.find(it.id);
        if (found == oldById.end() || !dbItemEquals(*found->second, it))
            puts.push_back(&it);
        if (found != oldById.end()) oldById.erase(found);
    }

    if (puts.empty() && oldById.empty()) return true;

    auto* db = static_cast<sqlite3*>(clipboardDb_);
    if (!dbExec(db, "BEGIN IMMEDIATE;", nullptr)) return false;
    bool ok = true;
    for (const auto* it : puts) {
        if (!clipboardDbUpsert(*it)) { ok = false; break; }
    }
    if (ok) {
        for (const auto& kv : oldById) {
            if (!clipboardDbDelete(kv.first)) { ok = false; break; }
        }
    }
    if (ok) ok = dbExec(db, "COMMIT;", nullptr);
    if (!ok) {
        dbExec(db, "ROLLBACK;", nullptr);
        return false;
    }
    return true;
}

// 单条写入完成后：缓存已经在调用方手里更新过，这里只做快照失效与通知。
void Setting::clipboardDbFinishWrite()
{
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        ++clipboardGeneration_;
        clipboardSnapshot_.reset();
        clipboardSnapshotGeneration_ = ~0ull;
    }
    if (clipboardChanged) clipboardChanged();
}

// 库空了但磁盘上还有旧数据（用户误删 clipboard.db、或只带回了 local.json）：
// 从 local.json 或迁移备份 local.json.bak-clipdb 里把 clipboard 节读回来。
bool Setting::clipboardDbTryImportFromJson(std::vector<ClipboardItem>& out)
{
    auto readFrom = [](const std::filesystem::path& file) {
        std::vector<Setting::ClipboardItem> items;
        std::ifstream in{ file, std::ios::binary };
        if (!in) return items;
        std::string bytes{ std::istreambuf_iterator<char>{ in }, std::istreambuf_iterator<char>{} };
        const std::wstring text = Ling::Util::readTextFromBytes(bytes.data(), bytes.size());
        JsonObject root{ nullptr };
        if (text.empty() || !JsonObject::TryParse(text, root) || !root) return items;
        if (!root.HasKey(L"clipboard") ||
            root.GetNamedValue(L"clipboard").ValueType() != JsonValueType::Object)
            return items;
        auto store = root.GetNamedObject(L"clipboard");
        if (!store.HasKey(L"items") ||
            store.GetNamedValue(L"items").ValueType() != JsonValueType::Array)
            return items;
        return clipboardItemsFromArray(store.GetNamedArray(L"items"));
    };

    out = readFrom(getLocalDataPath());
    if (out.empty())
        out = readFrom(getLocalDataPath().wstring() + L".bak-clipdb");
    if (out.empty()) return false;
    if (!clipboardDbReplaceAll(out)) {
        out.clear();
        return false;
    }
    clipboardDbSetMarker();
    // local.json 里若还留着 clipboard 节，搬进库后删掉，避免 base 文件又变大
    auto data = loadLocalData();
    if (data.HasKey(L"clipboard")) {
        data.Remove(L"clipboard");
        saveLocalData(data);
    }
    return true;
}

std::filesystem::path Setting::getClipboardDir()
{
    // 剪贴板原图与 SVG 预览缓存：Cache\Clipboard（和缩略图同根，但不混在一起）
    auto dir = getCacheRoot();
    dir.append(L"Images");
    dir.append(L"Clipboard");
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) std::filesystem::create_directories(dir, ec);
    return dir;
}

std::filesystem::path Setting::getPinHistoryDir()
{
    auto dir = getCacheRoot();
    dir.append(L"Images");
    dir.append(L"PinHistory");
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) std::filesystem::create_directories(dir, ec);
    return dir;
}

std::filesystem::path Setting::getRackQuickDir()
{
    auto dir = getCacheRoot();
    dir.append(L"Misc");
    dir.append(L"RackQuick");
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) std::filesystem::create_directories(dir, ec);
    return dir;
}

std::filesystem::path Setting::getIconCacheDir()
{
    auto dir = getCacheRoot();
    dir.append(L"Misc");
    dir.append(L"IconCache");
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) std::filesystem::create_directories(dir, ec);
    return dir;
}

namespace {
    void sortClipboardItems(std::vector<Setting::ClipboardItem>& items)
    {
        // 置顶的永远在最上面；同组内按时间倒序
        std::sort(items.begin(), items.end(),
            [](const Setting::ClipboardItem& a, const Setting::ClipboardItem& b) {
                if (a.pinned != b.pinned) return a.pinned > b.pinned;
                return a.createdAt > b.createdAt;
            });
    }
}

std::wstring Setting::clipboardLatestTextId()
{
    if (!getClipboardEncrypt())
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (!clipboardDbLoadIntoCache() || clipboardCacheItems_.empty()) return {};
        const auto& front = clipboardCacheItems_.front();
        return front.type == L"text" ? front.id : std::wstring{};
    }
    // 加密模式：条目较少，仍整份读取。
    auto items = getClipboardItems();
    if (items.empty() || items.front().type != L"text") return {};
    return items.front().id;
}

std::vector<Setting::ClipboardItem> Setting::getClipboardItems()
{
    // 未加密：SQLite 存储（一条记录一行）。整份读取只留给旧接口/快照回退；
    // 浮层、历史页、信封都走 clipboardDbQueryPage 按页取。
    if (!getClipboardEncrypt())
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (clipboardDbLoadIntoCache()) return clipboardCacheItems_;
        // 库打不开（磁盘/权限异常）就退回旧的 local.json 读取路径，至少还能用
    }

    const auto fow = getClipboardStorePath();
    std::error_code ec;
    if (std::filesystem::exists(fow, ec))
    {
        const unsigned long long stamp = fileStamp(fow);
        {
            std::lock_guard<std::recursive_mutex> lock(localDataMutex());
            if (clipboardCacheValid_ && stamp != 0 && clipboardCacheStamp_ == stamp)
            {
                clipboardUnreadable_.store(false);
                return clipboardCacheItems_;
            }
        }

        // 读取 + 解析 + 逐条 exists 都在锁外做：图片路径可能在 OneDrive / 网络盘，
        // 不能在持有 localDataMutex 时做文件 IO（会挡住剪切板写入）。
        std::wstring error;
        std::vector<ClipboardItem> items;
        if (loadClipboardFromFow(items, error))
        {
            sortClipboardItems(items);
            const unsigned long long after = fileStamp(fow);
            {
                std::lock_guard<std::recursive_mutex> lock(localDataMutex());
                // 读的过程中文件又变了：本次结果照常返回，但不写进缓存
                if (after == stamp && stamp != 0)
                {
                    clipboardCacheItems_ = items;
                    clipboardCacheStamp_ = stamp;
                    clipboardCacheValid_ = true;
                    ++clipboardGeneration_;   // 共享快照随之作废
                }
                clipboardUnreadable_.store(false);
            }
            return items;
        }

        OutputDebugStringW((L"[SnowAir] local.fow unreadable: " + error + L"\n").c_str());
        {
            std::lock_guard<std::recursive_mutex> lock(localDataMutex());
            clipboardCacheValid_ = false;
            clipboardCacheStamp_ = 0;
            clipboardCacheItems_.clear();
            ++clipboardGeneration_;
        }
        clipboardUnreadable_.store(true);
        return {};
    }

    // 没有 local.fow：旧格式，剪切板节还在 local.json 里。
    // 按 local.json 的「修改时间 + 大小」缓存，与 fow 路径一样只读一次。
    clipboardUnreadable_.store(false);
    const auto local = getLocalDataPath();
    const unsigned long long stamp = fileStamp(local);
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (legacyClipboardCacheValid_ && stamp != 0 && legacyClipboardStamp_ == stamp)
            return clipboardCacheItems_;
    }

    std::vector<ClipboardItem> out;
    auto data = loadLocalData();
    if (data.HasKey(L"clipboard") && data.GetNamedValue(L"clipboard").ValueType() == JsonValueType::Object)
    {
        auto store = data.GetNamedObject(L"clipboard");
        if (store.HasKey(L"items") && store.GetNamedValue(L"items").ValueType() == JsonValueType::Array)
            out = clipboardItemsFromArray(store.GetNamedArray(L"items"));
    }
    sortClipboardItems(out);
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        clipboardCacheItems_ = out;
        legacyClipboardStamp_ = stamp;
        legacyClipboardCacheValid_ = stamp != 0;
        clipboardCacheValid_ = false;   // fow 缓存与 legacy 缓存互斥
        ++clipboardGeneration_;
    }
    return out;
}

std::shared_ptr<const std::vector<Setting::ClipboardItem>> Setting::clipboardSnapshot()
{
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (clipboardSnapshot_ && clipboardSnapshotGeneration_ == clipboardGeneration_)
            return clipboardSnapshot_;
    }
    // getClipboardItems() 内部有缓存：正常情况下这里只是取一份现成的列表。
    auto items = std::make_shared<const std::vector<ClipboardItem>>(getClipboardItems());
    unsigned long long generation = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        generation = clipboardGeneration_;
        clipboardSnapshot_ = items;
        clipboardSnapshotGeneration_ = generation;
    }
    return items;
}

std::vector<std::wstring> Setting::getClipboardTags(const std::wstring& id)
{
    if (id.empty()) return {};
    for (const auto& it : getClipboardItems()) {
        if (it.id == id) return it.tags;
    }
    return {};
}

void Setting::setClipboardTags(const std::wstring& id, const std::vector<std::wstring>& tags)
{
    if (id.empty()) return;
    if (!getClipboardEncrypt())
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (clipboardDbLoadIntoCache())
        {
            for (auto& it : clipboardCacheItems_) {
                if (it.id != id) continue;
                it.tags = tags;
                clipboardDbUpsert(it);
                clipboardDbFinishWrite();
                return;
            }
            return;
        }
    }
    auto items = getClipboardItems();
    for (auto& it : items) {
        if (it.id != id) continue;
        it.tags = tags;
        writeClipboardItems(items);
        return;
    }
}

namespace {
    // 剪切板条目 → JSON：local.json 的 clipboard 节与 local.fow 的载荷共用同一份结构。
    JsonArray clipboardItemsToJsonArray(const std::vector<Setting::ClipboardItem>& items)
    {
        JsonArray arr;
        for (const auto& it : items) {
            JsonObject o;
            o.SetNamedValue(L"id", JsonValue::CreateStringValue(it.id));
            o.SetNamedValue(L"type", JsonValue::CreateStringValue(it.type));
            o.SetNamedValue(L"text", JsonValue::CreateStringValue(it.text));
            o.SetNamedValue(L"filePath", JsonValue::CreateStringValue(it.filePath));
            o.SetNamedValue(L"width", JsonValue::CreateNumberValue((double)it.width));
            o.SetNamedValue(L"height", JsonValue::CreateNumberValue((double)it.height));
            o.SetNamedValue(L"createdAt", JsonValue::CreateNumberValue((double)it.createdAt));
            o.SetNamedValue(L"hash", JsonValue::CreateNumberValue((double)it.hash));
            if (!it.sourceApp.empty())
                o.SetNamedValue(L"sourceApp", JsonValue::CreateStringValue(it.sourceApp));
            if (it.pinned) o.SetNamedValue(L"pinned", JsonValue::CreateBooleanValue(true));
            JsonArray ts;
            for (const auto& t : it.tags) ts.Append(JsonValue::CreateStringValue(t));
            o.SetNamedValue(L"tags", ts);
            JsonArray fs;
            for (const auto& f : it.files) fs.Append(JsonValue::CreateStringValue(f));
            o.SetNamedValue(L"files", fs);
            JsonArray st;
            for (const auto& t : it.searchTags) st.Append(JsonValue::CreateStringValue(t));
            o.SetNamedValue(L"searchTags", st);
            if (!it.ocrText.empty())
                o.SetNamedValue(L"ocrText", JsonValue::CreateStringValue(it.ocrText));
            if (!it.imagePath.empty()) {
                o.SetNamedValue(L"imagePath", JsonValue::CreateStringValue(it.imagePath));
                o.SetNamedValue(L"imageW", JsonValue::CreateNumberValue((double)it.imageW));
                o.SetNamedValue(L"imageH", JsonValue::CreateNumberValue((double)it.imageH));
                o.SetNamedValue(L"imageFirst", JsonValue::CreateBooleanValue(it.imageFirst));
            }
            if (!it.parts.empty())
                o.SetNamedValue(L"parts", clipboardPartsToJsonArray(it.parts));
            arr.Append(o);
        }
        return arr;
    }
}

std::filesystem::path Setting::getClipboardStorePath()
{
    auto file = dataPath;
    file.append(L"local.fow");
    return file;
}

bool Setting::getClipboardEncrypt()
{
    // 以文件是否存在为准：即使配置开关丢了、写盘失败，只要 local.fow 在，就仍按 .fow 读写，
    // 不会悄悄覆盖回 local.json。
    std::error_code ec;
    if (std::filesystem::exists(getClipboardStorePath(), ec)) return true;
    return featBool(L"clipboardEncrypt", false);
}

void Setting::invalidateClipboardCache()
{
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    clipboardCacheValid_ = false;
    clipboardCacheStamp_ = 0;
    clipboardCacheItems_.clear();
    legacyClipboardCacheValid_ = false;
    legacyClipboardStamp_ = 0;
    clipboardDbLoaded_ = false;   // SQLite 模式下下次重新从库加载
    ++clipboardGeneration_;
    clipboardSnapshot_.reset();
    clipboardSnapshotGeneration_ = ~0ull;
}

// 旧路径：剪切板节写在 local.json 里（未开启独立存储时）
bool Setting::writeClipboardToLocalJson(const std::vector<ClipboardItem>& items)
{
    JsonObject clipboard;
    clipboard.SetNamedValue(L"items", clipboardItemsToJsonArray(items));

    // 本地数据集中在一个文件：剪贴板、历史与状态分别修改各自节点，读-改-写必须串行，
    // 避免并发写入互相覆盖。
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    auto data = loadLocalData();
    data.SetNamedValue(L"clipboard", clipboard);
    if (!saveLocalData(data)) return false;
    // 写盘成功：直接换成本次写入的数据，省掉「写完整段再解析一遍」
    std::vector<ClipboardItem> sorted = items;
    sortClipboardItems(sorted);
    clipboardCacheItems_ = std::move(sorted);
    legacyClipboardStamp_ = fileStamp(getLocalDataPath());
    legacyClipboardCacheValid_ = legacyClipboardStamp_ != 0;
    clipboardCacheValid_ = false;
    ++clipboardGeneration_;
    return true;
}

// 独立存储路径：整个剪切板节写进 local.fow
bool Setting::writeClipboardToFow(const std::vector<ClipboardItem>& items, std::wstring& error)
{
    JsonObject store;
    store.SetNamedValue(L"items", clipboardItemsToJsonArray(items));
    const std::wstring payload{ store.Stringify() };
    const auto file = getClipboardStorePath();
    if (!FowStore::save(file, payload, error)) return false;

    // 写盘成功：顺手把读取缓存换成这份数据（同一份文件一次刷新会被读 2–3 次）
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    std::vector<ClipboardItem> sorted = items;
    sortClipboardItems(sorted);
    clipboardCacheItems_ = std::move(sorted);
    clipboardCacheStamp_ = fileStamp(file);
    clipboardCacheValid_ = clipboardCacheStamp_ != 0;
    legacyClipboardCacheValid_ = false;
    ++clipboardGeneration_;
    clipboardUnreadable_.store(false);
    return true;
}

bool Setting::loadClipboardFromFow(std::vector<ClipboardItem>& out, std::wstring& error)
{
    std::wstring payload;
    const auto status = FowStore::load(getClipboardStorePath(), payload, error);
    if (status != FowStore::Status::Ok) return false;

    JsonObject obj{ nullptr };
    if (!JsonObject::TryParse(payload, obj))
    {
        error = L"payload is not valid JSON";
        return false;
    }
    if (!obj.HasKey(L"items") || obj.GetNamedValue(L"items").ValueType() != JsonValueType::Array)
    {
        error = L"payload has no items array";
        return false;
    }
    out = clipboardItemsFromArray(obj.GetNamedArray(L"items"));
    return true;
}

// 把 local.json 里的 clipboard 节删掉（迁移的最后一步；失败可以下次再试）
bool Setting::stripClipboardFromLocalJson()
{
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    auto data = loadLocalData();
    if (!data.HasKey(L"clipboard")) return true;
    data.Remove(L"clipboard");
    return saveLocalData(data);
}

bool Setting::moveClipboardStore(bool toFow, std::wstring& error)
{
    std::lock_guard<std::recursive_mutex> lock(localDataMutex());
    const auto fow = getClipboardStorePath();
    std::error_code ec;
    const bool hasFow = std::filesystem::exists(fow, ec);

    if (toFow)
    {
        if (hasFow)
        {
            // 先确认这份文件能读出来：读不出时绝不能清 local.json 里的副本，
            // 否则等于把"也许还能在原来那台机器上救回来"的数据删了。
            std::vector<ClipboardItem> existing;
            std::wstring decryptError;
            if (!loadClipboardFromFow(existing, decryptError))
            {
                error = L"local.fow unreadable: " + decryptError;
                clipboardUnreadable_.store(true);
                return false;
            }
            // 已经搬进 local.fow：只需要把 local.json 里的残留清掉
            if (!stripClipboardFromLocalJson())
            {
                error = L"cannot strip clipboard from local.json";
                return false;
            }
            localJsonClipboardStripped_ = true;
            setFeatBool(L"clipboardEncrypt", true);
            // 改用 local.fow：SQLite 库里的副本不再需要（留着会在切回明文时变成过期数据）
            clipDbCloseAndRemove();
            return true;
        }

        std::vector<ClipboardItem> items = getClipboardItems();   // 此时只能来自 local.json
        if (!writeClipboardToFow(items, error)) return false;

        // 回读校验：确认这份文件确实能读、条目数一致，再删本地副本。
        // 顺序不能反——先删副本再发现文件坏了，历史就真没了。
        std::vector<ClipboardItem> verify;
        std::wstring verifyError;
        if (!loadClipboardFromFow(verify, verifyError) || verify.size() != items.size())
        {
            error = L"verify local.fow failed: " + verifyError;
            std::error_code removeEc;
            std::filesystem::remove(fow, removeEc);
            invalidateClipboardCache();
            return false;
        }
        if (!stripClipboardFromLocalJson())
        {
            // 文件已经可用，只是 local.json 里的副本没删掉：报失败让用户重试，
            // 下次启动/下次写入还会继续尝试清理。
            error = L"cannot strip clipboard from local.json";
            return false;
        }
        localJsonClipboardStripped_ = true;

        // 已经搬进 local.fow，旧版本的这些副本不再需要
        std::error_code legacyEc;
        std::filesystem::remove(dataPath / L"clipboard.json", legacyEc);
        if (auto features = getFeaturesObjectOrNull(configObj))
        {
            if (features.HasKey(L"clipboard"))
            {
                features.Remove(L"clipboard");
                save();
            }
        }

        setFeatBool(L"clipboardEncrypt", true);
        // 改用 local.fow：SQLite 库里的副本不再需要
        clipDbCloseAndRemove();
        return true;
    }

    // 关掉独立存储：把 .fow 读出来写回 local.json，再删 local.fow
    if (!hasFow)
    {
        setFeatBool(L"clipboardEncrypt", false);
        return true;
    }

    std::vector<ClipboardItem> items;
    std::wstring decryptError;
    if (!loadClipboardFromFow(items, decryptError))
    {
        // 读不出就什么都不动：既不改开关，也不删文件，否则等于丢历史
        error = L"cannot decrypt local.fow: " + decryptError;
        return false;
    }
    if (!writeClipboardToLocalJson(items))
    {
        error = L"write local.json failed";
        return false;
    }
    std::error_code removeEc;
    std::filesystem::remove(fow, removeEc);
    if (std::filesystem::exists(fow, removeEc))
    {
        // 副本已写回、local.fow 没删掉：读取仍以 .fow 为准，等于开关没关；报失败让用户重试
        error = L"remove local.fow failed";
        return false;
    }
    // 明文模式改用 SQLite：把刚写回的条目搬进 clipboard.db，再从 local.json 里移除；
    // 搬不进去就保留其中的 clipboard 节（旧路径仍可读）。
    if (openClipboardDb(nullptr))
    {
        if (clipboardDbReplaceAll(items))
        {
            clipboardDbSetMarker();
            auto data = loadLocalData();
            if (data.HasKey(L"clipboard"))
            {
                data.Remove(L"clipboard");
                saveLocalData(data);
            }
        }
    }
    clipboardDbLoaded_ = false;
    invalidateClipboardCache();
    clipboardUnreadable_.store(false);
    setFeatBool(L"clipboardEncrypt", false);
    return true;
}

bool Setting::setClipboardEncrypt(bool on, std::wstring* error)
{
    std::wstring localError;
    const bool changed = moveClipboardStore(on, localError);
    if (!changed)
    {
        if (error) *error = localError;
        OutputDebugStringW((L"[SnowAir] setClipboardEncrypt failed: " + localError + L"\n").c_str());
        return false;
    }
    if (error) error->clear();
    if (clipboardChanged) clipboardChanged();
    return true;
}

// 写回索引：新条目在前（不做条数截断，历史由用户手动清理）
bool Setting::writeClipboardItemsToFile(const std::vector<ClipboardItem>& items)
{
    if (!getClipboardEncrypt()) return writeClipboardToLocalJson(items);

    if (clipboardUnreadable_.load())
    {
        // 读不出就只读：绝不覆盖 .fow，否则等于替用户清空历史
        OutputDebugStringW(L"[SnowAir] local.fow is unreadable; refuse to overwrite\n");
        return false;
    }

    // 也可能是本会话还没读过（第一次写就发生在读之前）：先探一下，确认能解开再写，
    // 免得把"从别的机器拷来的数据"直接覆盖掉。
    {
        std::error_code probeEc;
        if (std::filesystem::exists(getClipboardStorePath(), probeEc) && !clipboardCacheValid_)
        {
            std::vector<ClipboardItem> probe;
            std::wstring probeError;
            if (!loadClipboardFromFow(probe, probeError))
            {
                clipboardUnreadable_.store(true);
                OutputDebugStringW((L"[SnowAir] local.fow unreadable, refuse to overwrite: "
                    + probeError + L"\n").c_str());
                return false;
            }
        }
    }

    std::wstring error;
    if (!writeClipboardToFow(items, error))
    {
        OutputDebugStringW((L"[SnowAir] write local.fow failed: " + error + L"\n").c_str());
        return false;
    }

    // 迁移可能上次只做了一半：local.json 里若还留着旧 clipboard 节，顺手清掉（成功一次就不再查）
    if (!localJsonClipboardStripped_ && stripClipboardFromLocalJson())
        localJsonClipboardStripped_ = true;
    return true;
}

void Setting::writeClipboardItems(std::vector<ClipboardItem>& items)
{
    bool ok = false;
    bool viaDb = false;
    if (getClipboardEncrypt()) {
        ok = writeClipboardItemsToFile(items);   // 加密模式：整份写 local.fow（隐私优先）
    } else {
        // 未加密：只把变化的行写进 clipboard.db（一条或几条），不再整份重写 local.json
        if (clipboardDbLoadIntoCache()) {
            ok = clipboardDbApplyDiff(items);
            viaDb = true;
        }
        if (!ok) ok = writeClipboardItemsToFile(items);   // 库不可用时退回 local.json
    }
    if (!ok) {
        OutputDebugStringW(L"[SnowAir] failed to write clipboard items\n");
        return;   // 写入失败时不通知界面刷新，避免显示未持久化的内容
    }
    {
        // 数据已经落盘：缓存换成这份列表，共享快照作废，下一次 clipboardSnapshot() 重建。
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (viaDb) {
            clipboardCacheItems_ = std::move(items);
            clipboardDbLoaded_ = true;
        }
        ++clipboardGeneration_;
        clipboardSnapshot_.reset();
        clipboardSnapshotGeneration_ = ~0ull;
    }
    if (clipboardChanged) clipboardChanged();
}

namespace {
    std::wstring normalizedClipboardText(const std::wstring& text)
    {
        std::wstring out;
        out.reserve(text.size());
        for (size_t i = 0; i < text.size(); ++i) {
            wchar_t c = text[i];
            if (c == L'\r') {
                if (i + 1 < text.size() && text[i + 1] == L'\n') ++i;
                out.push_back(L'\n');
            } else {
                out.push_back(c);
            }
        }
        while (!out.empty() &&
               (out.back() == L' ' || out.back() == L'\t' || out.back() == L'\n')) {
            out.pop_back();
        }
        return out;
    }

    std::wstring normalizedClipboardPath(const std::wstring& path)
    {
        std::wstring s = std::filesystem::path(path).lexically_normal().wstring();
        for (auto& c : s) c = (wchar_t)towlower(c);
        return s;
    }

    std::wstring clipboardFilesKey(const std::vector<std::wstring>& files)
    {
        std::vector<std::wstring> normalized;
        normalized.reserve(files.size());
        for (const auto& f : files) {
            if (!f.empty()) normalized.push_back(normalizedClipboardPath(f));
        }
        std::sort(normalized.begin(), normalized.end());
        std::wstring key;
        for (const auto& f : normalized) {
            key += f;
            key.push_back(L'\n');
        }
        return key;
    }

    bool sameClipboardContent(const Setting::ClipboardItem& a, const Setting::ClipboardItem& b)
    {
        if (a.type == L"text" && b.type == L"text") {
            return normalizedClipboardText(a.text) == normalizedClipboardText(b.text);
        }
        if (a.type == L"image" && b.type == L"image") {
            return a.hash == b.hash && a.width == b.width && a.height == b.height;
        }
        if (a.type == L"files" && b.type == L"files") {
            return clipboardFilesKey(a.files) == clipboardFilesKey(b.files);
        }
        // 同一个图片文件既可能以 image 记一条，也可能被外部程序当文件复制成 files；
        // 两条指向同一路径时视为同一内容。
        if (a.type == L"image" && b.type == L"files" && b.files.size() == 1) {
            return !a.filePath.empty() &&
                   normalizedClipboardPath(a.filePath) == normalizedClipboardPath(b.files.front());
        }
        if (a.type == L"files" && b.type == L"image" && a.files.size() == 1) {
            return !b.filePath.empty() &&
                   normalizedClipboardPath(b.filePath) == normalizedClipboardPath(a.files.front());
        }
        return false;
    }

    // 剪贴板内容去重：同一内容已经在历史里，就把它挪到最前并刷新时间（保留原 id 与标签），
    // 而不是再加一条。返回 -1 = 没有同内容；0 = 本来就在最前（不用动）；1 = 已挪到最前（需写回）
    template <typename Fn>
    int promoteClipboardItem(std::vector<Setting::ClipboardItem>& items, long long nowMs, Fn match)
    {
        for (size_t i = 0; i < items.size(); ++i) {
            if (!match(items[i])) continue;
            if (i == 0) return 0;
            auto hit = std::move(items[i]);
            items.erase(items.begin() + i);
            hit.createdAt = nowMs;
            items.insert(items.begin(), std::move(hit));
            return 1;
        }
        return -1;
    }

    std::wstring newClipboardId(long long nowMs)
    {
        static unsigned long long seq = 0;
        return wfmt(L"c%lld-%d", nowMs, (int)++seq);
    }

    // 去重内容键：每条只归一化一次，用哈希表 O(1) 查表；
    // 键命中后再用 sameClipboardContent 全文比较防碰撞。
    void clipboardContentKeys(const Setting::ClipboardItem& it, std::vector<std::wstring>& out)
    {
        out.clear();
        if (it.type == L"text") {
            const std::wstring normalized = normalizedClipboardText(it.text);
            unsigned long long hash = 1469598103934665603ull;   // FNV-1a 64
            for (wchar_t c : normalized) {
                hash ^= static_cast<unsigned long long>(c);
                hash *= 1099511628211ull;
            }
            out.push_back(L"t|" + std::to_wstring(normalized.size()) + L"|" + std::to_wstring(hash));
            return;
        }
        if (it.type == L"image") {
            out.push_back(L"i|" + std::to_wstring(it.hash) + L"|" + std::to_wstring(it.width)
                + L"x" + std::to_wstring(it.height));
            // 同一张图被外部程序当文件复制时会记成 files：路径键让两种类型能对上
            if (!it.filePath.empty()) out.push_back(L"p|" + normalizedClipboardPath(it.filePath));
            return;
        }
        if (it.type == L"files") {
            if (it.files.size() == 1) out.push_back(L"p|" + normalizedClipboardPath(it.files.front()));
            else out.push_back(L"f|" + clipboardFilesKey(it.files));
            return;
        }
        out.push_back(L"x|" + it.id);
    }
}

void Setting::addClipboardText(const std::wstring& text, bool dedup, const std::wstring& sourceApp)
{
    std::wstring s = text;
    // 去掉末尾的 \0 / 空白换行，避免把同一个内容记成不同条目
    while (!s.empty() && (s.back() == L'\0' || s.back() == L'\r' || s.back() == L'\n')) s.pop_back();
    if (s.empty()) return;

    // 未加密：在内存列表上「上移或插入一条」，只写这一行到 clipboard.db。
    if (!getClipboardEncrypt())
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (clipboardDbLoadIntoCache())
        {
            auto& items = clipboardCacheItems_;
            const auto nowMs = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            const std::wstring key = normalizedClipboardText(s);
            const unsigned hash = dbTextHashOf(key);
            if (dedup) {
                const int dup = promoteClipboardItem(items, nowMs, [&](const ClipboardItem& it) {
                    return it.type == L"text" && it.hash == hash
                        && normalizedClipboardText(it.text) == key;
                });
                if (dup >= 0) {
                    items.front().createdAt = nowMs;
                    items.front().hash = hash;
                    items.front().sourceApp = sourceApp;
                    clipboardDbUpsert(items.front());
                    clipboardDbFinishWrite();
                    return;
                }
            }
            ClipboardItem it;
            it.id = newClipboardId(nowMs);
            it.type = L"text";
            it.text = std::move(s);
            it.createdAt = nowMs;
            it.hash = hash;
            it.sourceApp = sourceApp;
            items.insert(items.begin(), std::move(it));
            clipboardDbUpsert(items.front());
            clipboardDbFinishWrite();
            return;
        }
        // 库打不开：退回旧的整份写路径
    }

    auto items = getClipboardItems();
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    // 同内容只把它移到最前（复制历史里的文字回来也会走到这里）
    if (dedup) {
        const std::wstring key = normalizedClipboardText(s);
        const int dup = promoteClipboardItem(items, (long long)nowMs, [&](const ClipboardItem& it) {
            return it.type == L"text" && normalizedClipboardText(it.text) == key;
        });
        if (dup >= 0) {
            const bool sourceChanged = items.front().sourceApp != sourceApp;
            items.front().sourceApp = sourceApp;
            if (dup > 0 || sourceChanged) writeClipboardItems(items);
            return;
        }
    }

    ClipboardItem it;
    it.id = newClipboardId((long long)nowMs);
    it.type = L"text";
    it.text = std::move(s);
    it.createdAt = (long long)nowMs;
    it.sourceApp = sourceApp;
    items.insert(items.begin(), std::move(it));
    writeClipboardItems(items);
}

// 文字 + 多张图同一次复制（网页 / Office 富文本）：按真实顺序存成一条图文卡。
// 图片各自落盘（id.png / id-p2.png…），parts 记录 [文字|图片] 的原始顺序；
// 点某一块只输出那一块、点卡片其余部分输出整体，悬停预览也按同一顺序还原。
void Setting::addClipboardRich(const std::wstring& text,
    const std::vector<ClipboardPartInput>& inputParts, const std::wstring& sourceApp)
{
    std::wstring s = text;
    while (!s.empty() && (s.back() == L'\0' || s.back() == L'\r' || s.back() == L'\n')) s.pop_back();

    auto trimText = [](std::wstring t) {
        while (!t.empty() && (t.back() == L'\0' || t.back() == L'\r' || t.back() == L'\n'
            || t.back() == L' ' || t.back() == L'\t')) t.pop_back();
        size_t first = 0;
        while (first < t.size() && (t[first] == L' ' || t[first] == L'\t' || t[first] == L'\n'
            || t[first] == L'\r')) ++first;
        if (first > 0) t.erase(0, first);
        return t;
    };

    bool anyImage = false;
    for (const auto& p : inputParts) {
        if (!p.image) continue;
        if (p.width > 0 && p.height > 0
            && p.pixels.size() >= (size_t)p.width * 4u * (size_t)p.height) anyImage = true;
    }
    if (s.empty()) {
        for (const auto& p : inputParts) {
            if (p.image) continue;
            const std::wstring t = trimText(p.text);
            if (t.empty()) continue;
            if (!s.empty()) s += L"\n";
            s += t;
        }
    }
    if (s.empty()) {
        for (const auto& p : inputParts)
            if (p.image && p.width > 0 && p.height > 0) addClipboardImage(p.width, p.height, p.pixels, sourceApp);
        return;
    }
    if (!anyImage) {
        addClipboardText(s, true, sourceApp);
        return;
    }

    const std::wstring key = normalizedClipboardText(s);
    const unsigned hash = dbTextHashOf(key);
    // 同一段文字之前可能已经复制过（纯文字卡片）：这次带图也命中同一条，
    // 在原记录上补/换图文块并挪到最前，不再另建一张「文字 + 图片」卡。
    const auto promoteExisting = [&](std::vector<ClipboardItem>& items, long long nowMs) {
        return promoteClipboardItem(items, nowMs, [&](const ClipboardItem& it) {
            return it.type == L"text" && it.hash == hash
                && normalizedClipboardText(it.text) == key;
        });
    };
    // 把这次复制里的文字块 / 图片块按原顺序写进条目自己的文件；同时更新第一张图
    // 的旧字段（imagePath/imageW/imageH/imageFirst），让 OCR 与老数据路径继续可用。
    const auto attachParts = [&](ClipboardItem& it) {
        std::vector<std::wstring> oldPaths;
        auto rememberOld = [&](const std::wstring& p) {
            if (p.empty()) return;
            if (std::find(oldPaths.begin(), oldPaths.end(), p) == oldPaths.end()) oldPaths.push_back(p);
        };
        rememberOld(it.imagePath);
        for (const auto& op : it.parts) if (op.image) rememberOld(op.imagePath);

        std::vector<ClipboardPart> built;
        int imgIndex = 0;
        for (const auto& src : inputParts) {
            if (!src.image) {
                std::wstring t = trimText(src.text);
                if (!t.empty()) {
                    ClipboardPart p;
                    p.text = std::move(t);
                    built.push_back(std::move(p));
                }
                continue;
            }
            if (src.width <= 0 || src.height <= 0
                || src.pixels.size() < (size_t)src.width * 4u * (size_t)src.height) continue;
            const std::wstring target = (getClipboardDir() / (it.id
                + (imgIndex == 0 ? L".png" : L".p" + std::to_wstring(imgIndex + 1) + L".png"))).wstring();
            std::vector<BYTE> copy = src.pixels;   // saveToFile 要非 const 指针
            if (Util::saveToFile(target, src.width, src.height, copy.data())) {
                ClipboardPart p;
                p.image = true;
                p.imagePath = target;
                p.imageW = src.width;
                p.imageH = src.height;
                built.push_back(std::move(p));
                if (imgIndex == 0) writeHistoryThumb(it.id, src.width, src.height, copy.data());
            }
            ++imgIndex;
        }
        it.parts = std::move(built);
        it.imagePath.clear();
        it.imageW = it.imageH = 0;
        for (const auto& p : it.parts) {
            if (!p.image) continue;
            it.imagePath = p.imagePath;
            it.imageW = p.imageW;
            it.imageH = p.imageH;
            break;
        }
        it.imageFirst = !it.parts.empty() && it.parts.front().image;
        // 上一次同样的文字可能带更多图：新内容没引用的旧图顺手删掉。
        for (const auto& old : oldPaths) {
            bool stillUsed = false;
            for (const auto& p : it.parts)
                if (p.image && p.imagePath == old) { stillUsed = true; break; }
            if (!stillUsed) {
                std::error_code ec;
                std::filesystem::remove(old, ec);
            }
        }
    };

    if (!getClipboardEncrypt())
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (clipboardDbLoadIntoCache())
        {
            auto& items = clipboardCacheItems_;
            const long long nowMs = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            const int dup = promoteExisting(items, nowMs);
            if (dup >= 0) {
                items.front().createdAt = nowMs;
                items.front().text = s;
                items.front().hash = hash;
                items.front().sourceApp = sourceApp;
                attachParts(items.front());
                clipboardDbUpsert(items.front());
                clipboardDbFinishWrite();
                enqueueClipboardAutoOcr(items.front());
                return;
            }
            ClipboardItem it;
            it.id = newClipboardId(nowMs);
            it.type = L"text";
            it.text = s;
            it.createdAt = nowMs;
            it.hash = hash;
            it.sourceApp = sourceApp;
            attachParts(it);
            items.insert(items.begin(), std::move(it));
            clipboardDbUpsert(items.front());
            clipboardDbFinishWrite();
            enqueueClipboardAutoOcr(items.front());
            return;
        }
        // 库打不开：退回整份写路径
    }

    auto items = getClipboardItems();
    const long long nowMs = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const int dup = promoteExisting(items, nowMs);
    if (dup >= 0) {
        items.front().createdAt = nowMs;
        items.front().text = s;
        items.front().hash = hash;
        items.front().sourceApp = sourceApp;
        attachParts(items.front());
        writeClipboardItems(items);
        enqueueClipboardAutoOcr(items.front());
        return;
    }
    ClipboardItem it;
    it.id = newClipboardId(nowMs);
    it.type = L"text";
    it.text = std::move(s);
    it.createdAt = nowMs;
    it.hash = hash;
    it.sourceApp = sourceApp;
    attachParts(it);
    items.insert(items.begin(), std::move(it));
    writeClipboardItems(items);
    enqueueClipboardAutoOcr(items.front());
}

bool Setting::setClipboardText(const std::wstring& id, const std::wstring& text)
{
    if (id.empty()) return false;
    std::wstring s = text;
    while (!s.empty() && (s.back() == L'\0' || s.back() == L'\r' || s.back() == L'\n')) s.pop_back();

    if (!getClipboardEncrypt())
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (clipboardDbLoadIntoCache())
        {
            auto& items = clipboardCacheItems_;
            for (size_t i = 0; i < items.size(); ++i) {
                if (items[i].id != id) continue;
                if (items[i].type != L"text") return false;
                auto hit = std::move(items[i]);
                items.erase(items.begin() + (std::ptrdiff_t)i);
                hit.text = std::move(s);
                hit.createdAt = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                hit.hash = dbTextHashOf(normalizedClipboardText(hit.text));
                items.insert(items.begin(), std::move(hit));
                clipboardDbUpsert(items.front());
                clipboardDbFinishWrite();
                return true;
            }
            return false;
        }
    }

    auto items = getClipboardItems();
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].id != id) continue;
        if (items[i].type != L"text") return false;
        auto hit = std::move(items[i]);
        hit.text = std::move(s);
        hit.createdAt = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        items.erase(items.begin() + (std::ptrdiff_t)i);
        items.insert(items.begin(), std::move(hit));
        writeClipboardItems(items);
        return true;
    }
    return false;
}

void Setting::addClipboardImage(int w, int h, const std::vector<BYTE>& bgra,
    const std::wstring& sourceApp)
{
    if (w <= 0 || h <= 0 || bgra.size() < (size_t)w * 4u * h) return;
    const unsigned hash = clipboardHash(bgra);
    // 二维码图片：记一条隐藏搜索词，搜索框输「二维码 / QR」能直接搜到（卡片不显示标签）
    const auto searchTags = detectImageSearchTags(w, h, bgra.data());

    if (!getClipboardEncrypt())
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (clipboardDbLoadIntoCache())
        {
            auto& items = clipboardCacheItems_;
            const auto nowMs = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            const int dup = promoteClipboardItem(items, nowMs, [&](const ClipboardItem& it) {
                return it.type == L"image" && it.hash == hash && it.width == w && it.height == h;
            });
            if (dup >= 0) {
                items.front().createdAt = nowMs;
                items.front().sourceApp = sourceApp;
                if (!searchTags.empty()) items.front().searchTags = searchTags;
                clipboardDbUpsert(items.front());
                clipboardDbFinishWrite();
                return;
            }
            ClipboardItem it;
            it.id = newClipboardId(nowMs);
            it.type = L"image";
            it.filePath = (getClipboardDir() / (it.id + L".png")).wstring();
            it.width = w;
            it.height = h;
            it.createdAt = nowMs;
            it.hash = hash;
            it.sourceApp = sourceApp;
            it.searchTags = searchTags;
            std::vector<BYTE> copy = bgra;   // saveToFile 要非 const 指针
            if (!Util::saveToFile(it.filePath, w, h, copy.data())) return;
            writeHistoryThumb(it.id, w, h, copy.data());
            items.insert(items.begin(), std::move(it));
            clipboardDbUpsert(items.front());
            clipboardDbFinishWrite();
            enqueueClipboardAutoOcr(items.front());
            return;
        }
    }

    auto items = getClipboardItems();
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    // 同一张图只挪到最前，不重复存一份 PNG
    const int dup = promoteClipboardItem(items, (long long)nowMs, [&](const ClipboardItem& it) {
        return it.type == L"image" && it.hash == hash && it.width == w && it.height == h;
    });
    if (dup >= 0) {
        const bool sourceChanged = items.front().sourceApp != sourceApp;
        items.front().sourceApp = sourceApp;
        bool tagsChanged = false;
        if (!searchTags.empty()) {
            const size_t before = items.front().searchTags.size();
            mergeSearchTags(items.front().searchTags, searchTags);
            tagsChanged = items.front().searchTags.size() != before;
        }
        if (dup > 0 || sourceChanged || tagsChanged) writeClipboardItems(items);
        enqueueClipboardAutoOcr(items.front());
        return;
    }

    ClipboardItem it;
    it.id = newClipboardId((long long)nowMs);
    it.type = L"image";
    it.filePath = (getClipboardDir() / (it.id + L".png")).wstring();
    it.width = w;
    it.height = h;
    it.createdAt = (long long)nowMs;
    it.hash = hash;
    it.sourceApp = sourceApp;
    it.searchTags = searchTags;
    std::vector<BYTE> copy = bgra;   // saveToFile 要非 const 指针
    if (!Util::saveToFile(it.filePath, w, h, copy.data())) return;
    writeHistoryThumb(it.id, w, h, copy.data());   // 历史页用的小图
    items.insert(items.begin(), std::move(it));
    writeClipboardItems(items);
    enqueueClipboardAutoOcr(items.front());
}

void Setting::addClipboardFiles(const std::vector<std::wstring>& files,
    const std::wstring& sourceApp)
{
    if (files.empty()) return;
    const std::wstring filesKey = clipboardFilesKey(files);
    const unsigned hash = dbTextHashOf(filesKey);
    // 单张图片文件：扫一次二维码，命中就记隐藏搜索词（多选不逐张扫，避免复制大组文件卡住）
    std::vector<std::wstring> searchTags;
    if (files.size() == 1) searchTags = detectImageSearchTags(files.front());

    if (!getClipboardEncrypt())
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (clipboardDbLoadIntoCache())
        {
            auto& items = clipboardCacheItems_;
            const auto nowMs = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            ClipboardItem probe;
            probe.type = L"files";
            probe.files = files;
            const int dup = promoteClipboardItem(items, nowMs, [&](const ClipboardItem& it) {
                return sameClipboardContent(it, probe);
            });
            if (dup >= 0) {
                items.front().createdAt = nowMs;
                items.front().sourceApp = sourceApp;
                mergeSearchTags(items.front().searchTags, searchTags);
                clipboardDbUpsert(items.front());
                clipboardDbFinishWrite();
                enqueueClipboardAutoOcr(items.front());
                return;
            }
            ClipboardItem it;
            it.id = newClipboardId(nowMs);
            it.type = L"files";
            it.files = files;
            it.createdAt = nowMs;
            it.hash = hash;
            it.sourceApp = sourceApp;
            it.searchTags = searchTags;
            items.insert(items.begin(), std::move(it));
            clipboardDbUpsert(items.front());
            clipboardDbFinishWrite();
            enqueueClipboardAutoOcr(items.front());
            return;
        }
    }

    auto items = getClipboardItems();
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    // 同一组文件只挪到最前，不再加一条；如果是某个已存在的图片缓存文件，也并回图片条目。
    ClipboardItem probe;
    probe.type = L"files";
    probe.files = files;
    const int dup = promoteClipboardItem(items, (long long)nowMs, [&](const ClipboardItem& it) {
        return sameClipboardContent(it, probe);
    });
    if (dup >= 0) {
        const bool sourceChanged = items.front().sourceApp != sourceApp;
        items.front().sourceApp = sourceApp;
        bool tagsChanged = false;
        if (!searchTags.empty()) {
            const size_t before = items.front().searchTags.size();
            mergeSearchTags(items.front().searchTags, searchTags);
            tagsChanged = items.front().searchTags.size() != before;
        }
        if (dup > 0 || sourceChanged || tagsChanged) writeClipboardItems(items);
        enqueueClipboardAutoOcr(items.front());
        return;
    }

    ClipboardItem it;
    it.id = newClipboardId((long long)nowMs);
    it.type = L"files";
    it.files = files;
    it.createdAt = (long long)nowMs;
    it.hash = hash;
    it.sourceApp = sourceApp;
    it.searchTags = searchTags;
    items.insert(items.begin(), std::move(it));
    writeClipboardItems(items);
    enqueueClipboardAutoOcr(items.front());
}

bool Setting::addClipboardSearchTags(const std::wstring& id, const std::vector<std::wstring>& tags,
    const std::wstring& ocrText)
{
    if (id.empty() || (tags.empty() && ocrText.empty())) return false;
    auto appendUnique = [&](ClipboardItem& item) {
        bool changed = false;
        for (const auto& t : tags) {
            if (t.empty()) continue;
            if (std::find(item.searchTags.begin(), item.searchTags.end(), t) != item.searchTags.end())
                continue;
            item.searchTags.push_back(t);
            changed = true;
        }
        if (!ocrText.empty() && item.ocrText != ocrText) {
            item.ocrText = ocrText;
            changed = true;
        }
        return changed;
    };
    if (!getClipboardEncrypt())
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (clipboardDbLoadIntoCache())
        {
            for (auto& it : clipboardCacheItems_) {
                if (it.id != id) continue;
                if (!appendUnique(it)) return true;
                clipboardDbUpsert(it);
                clipboardDbFinishWrite();
                return true;
            }
            return false;
        }
    }
    auto items = getClipboardItems();
    for (auto& it : items) {
        if (it.id != id) continue;
        if (!appendUnique(it)) return true;
        writeClipboardItems(items);
        return true;
    }
    return false;
}

bool Setting::removeClipboardSearchTag(const std::wstring& id, const std::wstring& tag)
{
    if (id.empty() || tag.empty()) return false;
    auto eraseTag = [&](ClipboardItem& item) {
        auto found = std::find(item.searchTags.begin(), item.searchTags.end(), tag);
        if (found == item.searchTags.end()) return false;
        item.searchTags.erase(found);
        return true;
    };
    if (!getClipboardEncrypt())
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (clipboardDbLoadIntoCache())
        {
            for (auto& it : clipboardCacheItems_) {
                if (it.id != id) continue;
                if (!eraseTag(it)) return true;
                clipboardDbUpsert(it);
                clipboardDbFinishWrite();
                return true;
            }
            return false;
        }
    }
    auto items = getClipboardItems();
    for (auto& it : items) {
        if (it.id != id) continue;
        if (!eraseTag(it)) return true;
        writeClipboardItems(items);
        return true;
    }
    return false;
}

std::vector<std::wstring> Setting::getClipboardSearchTags(const std::wstring& id)
{
    if (id.empty()) return {};
    if (!getClipboardEncrypt())
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (clipboardDbLoadIntoCache())
        {
            for (const auto& it : clipboardCacheItems_)
                if (it.id == id) return it.searchTags;
            return {};
        }
    }
    auto items = getClipboardItems();
    for (const auto& it : items)
        if (it.id == id) return it.searchTags;
    return {};
}

bool Setting::setClipboardPinned(const std::wstring& id, bool pinned)
{
    if (id.empty()) return false;
    if (!getClipboardEncrypt())
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (clipboardDbLoadIntoCache())
        {
            for (auto& it : clipboardCacheItems_)
            {
                if (it.id != id) continue;
                if (it.pinned == pinned) return true;
                it.pinned = pinned;
                clipboardDbUpsert(it);
                clipboardDbFinishWrite();
                ++clipboardGeneration_;
                return true;
            }
            return false;
        }
    }

    auto items = getClipboardItems();
    for (auto& it : items)
    {
        if (it.id != id) continue;
        if (it.pinned == pinned) return true;
        it.pinned = pinned;
        writeClipboardItems(items);
        return true;
    }
    return false;
}

void Setting::dedupeClipboardItems()
{
    // SQLite 模式：每次复制（addClipboardText/Image/Files）已经按内容指纹去重，
    // 启动时不再把全部正文读进内存做一遍 O(n) 扫描（几万条时这一遍就是几百毫秒）。
    if (!getClipboardEncrypt()) return;

    auto items = getClipboardItems();
    std::vector<ClipboardItem> out;
    // 内容键 → out 里已保留条目的下标。每条只归一化一次，查表 O(1)；
    // 键命中后再做一次完整比较，避免指纹碰撞把不同内容合并掉。
    std::unordered_map<std::wstring, std::vector<size_t>> index;
    std::vector<std::wstring> keys;
    bool changed = false;
    for (auto& it : items) {
        clipboardContentKeys(it, keys);
        size_t duplicate = static_cast<size_t>(-1);
        for (const auto& key : keys) {
            auto found = index.find(key);
            if (found == index.end()) continue;
            for (size_t pos : found->second) {
                if (sameClipboardContent(out[pos], it)) {
                    duplicate = pos;
                    break;
                }
            }
            if (duplicate != static_cast<size_t>(-1)) break;
        }
        if (duplicate == static_cast<size_t>(-1)) {
            const size_t pos = out.size();
            out.push_back(std::move(it));
            for (const auto& key : keys) index[key].push_back(pos);
            continue;
        }

        changed = true;
        ClipboardItem& kept = out[duplicate];
        for (const auto& tag : it.tags) {
            if (std::find(kept.tags.begin(), kept.tags.end(), tag) == kept.tags.end()) {
                kept.tags.push_back(tag);
            }
        }
        if (it.type == L"image" && !it.filePath.empty()) {
            // 只有确认没有别的条目还引用这个 PNG 时才删缓存。
            bool referenced = false;
            if (kept.type == L"image" && !kept.filePath.empty() &&
                normalizedClipboardPath(kept.filePath) == normalizedClipboardPath(it.filePath)) {
                referenced = true;
            }
            for (const auto& f : kept.files) {
                if (normalizedClipboardPath(f) == normalizedClipboardPath(it.filePath)) {
                    referenced = true;
                    break;
                }
            }
            if (!referenced) {
                std::error_code ec;
                std::filesystem::remove(it.filePath, ec);
            }
        }
    }
    if (changed) writeClipboardItems(out);
}

void Setting::removeClipboardItem(const std::wstring& id)
{
    if (!getClipboardEncrypt())
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (clipboardDbLoadIntoCache())
        {
            auto& items = clipboardCacheItems_;
            for (size_t i = 0; i < items.size(); ++i) {
                if (items[i].id != id) continue;
                removeClipboardOwnedFiles(items[i]);
                items.erase(items.begin() + (std::ptrdiff_t)i);
                clipboardDbDelete(id);
                clipboardDbFinishWrite();
                HistoryItem removedRef;
                removedRef.id = id;
                removedRef.source = L"clipboard";
                setItemFavorite(removedRef, false);
                return;
            }
            return;
        }
    }

    auto items = getClipboardItems();
    std::vector<ClipboardItem> keep;
    for (auto& it : items) {
        if (it.id == id) {
            removeClipboardOwnedFiles(it);
            continue;
        }
        keep.push_back(std::move(it));
    }
    writeClipboardItems(keep);
    HistoryItem removedRef;
    removedRef.id = id;
    removedRef.source = L"clipboard";
    setItemFavorite(removedRef, false);
}

bool Setting::touchClipboardItem(const std::wstring& id)
{
    if (!getClipboardEncrypt())
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (clipboardDbLoadIntoCache())
        {
            auto& items = clipboardCacheItems_;
            for (size_t i = 0; i < items.size(); ++i) {
                if (items[i].id != id) continue;
                if (i == 0) return false;   // 已经在最前面
                auto hit = std::move(items[i]);
                items.erase(items.begin() + (std::ptrdiff_t)i);
                hit.createdAt = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                items.insert(items.begin(), std::move(hit));
                clipboardDbUpsert(items.front());
                clipboardDbFinishWrite();
                return true;
            }
            return false;
        }
    }

    auto items = getClipboardItems();
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].id != id) continue;
        if (i == 0) return false;   // 已经在最前面
        ClipboardItem hit = std::move(items[i]);
        items.erase(items.begin() + (std::ptrdiff_t)i);
        hit.createdAt = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        items.insert(items.begin(), std::move(hit));
        writeClipboardItems(items);
        return true;
    }
    return false;
}

void Setting::clearClipboardHistory()
{
    const auto favoriteKeys = favoriteKeysFromStore(loadHistoryStore());
    auto items = getClipboardItems();
    std::vector<ClipboardItem> kept;
    for (auto& it : items) {
        if (favoriteKeysContain(favoriteKeys, L"clipboard:" + it.id)) { kept.push_back(it); continue; }
        removeClipboardOwnedFiles(it);
    }
    // 读不出时也允许用户「清空并重建」：删掉 .fow，稍后写入一份空历史。
    if (clipboardUnreadable_.load()) {
        std::error_code removeEc;
        std::filesystem::remove(getClipboardStorePath(), removeEc);
        invalidateClipboardCache();
        clipboardUnreadable_.store(false);
    }
    writeClipboardItems(kept);

    // 条目清空后，缓存目录里可能还留着早先删除/去重时变成孤儿的原图或 SVG 预览；
    // 这里立刻按"还有没有条目引用"清一遍，避免用户点了「清除全部」目录里仍有文件。
    pruneOrphanThumbCache();
}

void Setting::markOwnClipboardWrite()
{
    // 监听端靠序列号判断「有没有新内容」：自己的写入直接把序列号记下，
    // 随后的 WM_CLIPBOARDUPDATE / 定时轮询就会跳过，不会在剪切板历史里再生一条
    g_lastClipSeq = GetClipboardSequenceNumber();
}

namespace {
    // 只按 RGB 三个通道算指纹：剪贴板读回来的位图 alpha 可能与写入时不同（有的实现补 255），
    // 比较时必须忽略 alpha，否则同一张图会被认成两张。
    unsigned clipboardRgbHash(const BYTE* bgra, size_t w, size_t h)
    {
        unsigned hash = 2166136261u;
        const size_t pixels = w * h;
        for (size_t i = 0; i < pixels; ++i) {
            const BYTE* p = bgra + i * 4;
            hash = (hash ^ p[0]) * 16777619u;
            hash = (hash ^ p[1]) * 16777619u;
            hash = (hash ^ p[2]) * 16777619u;
        }
        return hash;
    }
}

void Setting::markOwnClipboardImage(int w, int h, const BYTE* bgra)
{
    if (!bgra || w <= 0 || h <= 0) return;
    ownClipImageHash_.store(clipboardRgbHash(bgra, (size_t)w, (size_t)h));
    ownClipImageW_.store(w);
    ownClipImageH_.store(h);
    ownClipImageTick_.store(GetTickCount64());
}

bool Setting::isOwnClipboardImage(int w, int h, const std::vector<BYTE>& bgra) const
{
    const unsigned long long tick = ownClipImageTick_.load();
    if (tick == 0 || w <= 0 || h <= 0) return false;
    // 只在刚写完的一小段时间内认：之后用户从别处再复制同一张图，仍要正常记一条
    if (GetTickCount64() - tick > 8000) return false;
    if (w != ownClipImageW_.load() || h != ownClipImageH_.load()) return false;
    if (bgra.size() < (size_t)w * 4u * (size_t)h) return false;
    return clipboardRgbHash(bgra.data(), (size_t)w, (size_t)h) == ownClipImageHash_.load();
}

// 历史文件被删除后调用：把剪贴板里引用同一路径的文件条目同步掉。
// 多条文件只裁掉被删的这一条路径；裁空了才删整条记录。
// 这样「复制历史截图 → 删除截图」不会在库里留下一行指向不存在文件的死记录。
void Setting::removeClipboardReferencesToPath(const std::wstring& filePath)
{
    if (filePath.empty()) return;
    const std::wstring target = normalizedClipboardPath(filePath);

    // 加密模式：条目在 local.fow 里，整份读改写。
    if (getClipboardEncrypt())
    {
        auto items = getClipboardItems();
        bool changed = false;
        std::vector<ClipboardItem> keep;
        keep.reserve(items.size());
        for (auto& it : items) {
            if (it.type != L"files") { keep.push_back(std::move(it)); continue; }
            const size_t before = it.files.size();
            it.files.erase(std::remove_if(it.files.begin(), it.files.end(),
                [&](const std::wstring& f) { return normalizedClipboardPath(f) == target; }),
                it.files.end());
            if (it.files.size() == before) { keep.push_back(std::move(it)); continue; }
            changed = true;
            if (!it.files.empty()) keep.push_back(std::move(it));
        }
        if (changed) writeClipboardItems(keep);
        return;
    }

    bool changed = false;
    {
        std::lock_guard<std::recursive_mutex> lock(localDataMutex());
        if (!clipboardDbReady()) return;
        sqlite3_stmt* st = nullptr;
        const char* sql =
            "SELECT id,type,text,filePath,width,height,createdAt,hash,tags,files,sourceApp,pinned,searchTags,ocrText,"
            "imagePath,imageW,imageH,imageFirst,parts"
            " FROM items WHERE type='files';";
        if (sqlite3_prepare_v2(static_cast<sqlite3*>(clipboardDb_), sql, -1, &st, nullptr) != SQLITE_OK)
            return;
        std::vector<ClipboardItem> updates;
        std::vector<std::wstring> removals;
        while (sqlite3_step(st) == SQLITE_ROW) {
            ClipboardItem it;
            dbReadItem(st, it);
            const size_t before = it.files.size();
            it.files.erase(std::remove_if(it.files.begin(), it.files.end(),
                [&](const std::wstring& f) { return normalizedClipboardPath(f) == target; }),
                it.files.end());
            if (it.files.size() == before) continue;
            if (it.files.empty()) removals.push_back(it.id);
            else updates.push_back(std::move(it));
        }
        sqlite3_finalize(st);
        if (updates.empty() && removals.empty()) return;

        for (auto& it : updates) clipboardDbUpsert(it);
        if (!removals.empty()) clipboardDbDeleteMany(removals);

        if (clipboardDbLoaded_) {
            const std::set<std::wstring> gone(removals.begin(), removals.end());
            for (const auto& it : updates) {
                for (auto& c : clipboardCacheItems_) {
                    if (c.id == it.id) { c.files = it.files; break; }
                }
            }
            clipboardCacheItems_.erase(
                std::remove_if(clipboardCacheItems_.begin(), clipboardCacheItems_.end(),
                    [&](const ClipboardItem& item) { return gone.count(item.id) != 0; }),
                clipboardCacheItems_.end());
        }
        ++clipboardGeneration_;
        clipboardSnapshot_.reset();
        clipboardSnapshotGeneration_ = ~0ull;
        changed = true;
    }
    if (changed && clipboardChanged) clipboardChanged();
}
