#include "pch.h"
#include <dwmapi.h>
#include <mmsystem.h>
#include <atomic>
#include <chrono>
#include <thread>
#include "App.h"
#include "RunLog.h"
#include "Setting.h"
#include "Tray.h"
#include "TrayIcon.h"
#include "Lang.h"
#include "Update.h"
#include "Util.h"
#include "./Win/WinCap.h"
#include "./Win/KeySimManager.h"
#include "./Win/WinPin.h"
#include "./Win/WinSetting.h"
#include "./Win/HotkeyToast.h"
#include "./Win/WinImageEdit.h"
#include "./Win/ScreenCapture.h"
#include "./Win/ClipPin.h"
#include "./Win/WinClipboard.h"
#include "Ocr/LwPpOcrEngine.h"
#include "Translate/BergamotEngine.h"
#include "Plugin/PluginHost.h"
#include "SingleInstance.h"
#include <dbghelp.h>
#include <cstdio>

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "dbghelp.lib")

std::unique_ptr<App> app;

namespace {
    // 诊断用环境快照（显示器/DXGI 显卡枚举）在冷机上要 1 秒以上：
    // 放到受管后台线程，App::dispose 里 join，不再阻塞托盘出现。
    std::thread g_environmentThread;
}

// —— 崩溃现场落盘 ——
// 之前整个程序没有任何崩溃捕获：用户只看到 WER 的「已停止工作」，报告里拿不到版本、异常码、
// 调用栈，贴图闪退（议题 #189）这类问题因此一直无法定位。这里在异常发生时写一份 minidump +
// 一行摘要到「数据目录\Crash\」，不改变原来的 WER 行为（返回 CONTINUE_SEARCH，照常弹窗/上报）。
// 路径在安装时就算好：崩溃当时再去读配置可能正卡在同一把锁上。
namespace {
    std::wstring g_crashDir;

    LONG WINAPI crashDumpFilter(EXCEPTION_POINTERS* info)
    {
        static LONG once = 0;
        if (InterlockedExchange(&once, 1) != 0) return EXCEPTION_CONTINUE_SEARCH;

        std::error_code ec;
        std::filesystem::path dir = g_crashDir.empty()
            ? std::filesystem::temp_directory_path(ec)
            : std::filesystem::path(g_crashDir);
        dir /= L"Crash";
        std::filesystem::create_directories(dir, ec);

        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t base[96]{};
        swprintf_s(base, L"crash-%04d%02d%02d-%02d%02d%02d-%lu",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
            (unsigned long)GetCurrentProcessId());

        const std::wstring stem{ base };
        HANDLE file = CreateFileW((dir / (stem + L".dmp")).c_str(), GENERIC_WRITE, 0, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            MINIDUMP_EXCEPTION_INFORMATION mei{};
            mei.ThreadId = GetCurrentThreadId();
            mei.ExceptionPointers = info;
            mei.ClientPointers = FALSE;
            MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file,
                (MINIDUMP_TYPE)(MiniDumpWithDataSegs | MiniDumpWithThreadInfo
                    | MiniDumpWithIndirectlyReferencedMemory),
                info ? &mei : nullptr, nullptr, nullptr);
            CloseHandle(file);
        }

        FILE* fp = nullptr;
        if (_wfopen_s(&fp, (dir / (stem + L".txt")).c_str(), L"w, ccs=UTF-8") == 0 && fp) {
            const auto ver = Util::getAppVersion();
            SYSTEM_INFO si{};
            GetNativeSystemInfo(&si);
            fwprintf(fp, L"SnowAir %d.%d.%d (x64, pid %lu)\n", ver[0], ver[1], ver[2],
                (unsigned long)GetCurrentProcessId());
            fwprintf(fp, L"exception 0x%08X at %p, thread %lu\n",
                (info && info->ExceptionRecord) ? info->ExceptionRecord->ExceptionCode : 0u,
                (info && info->ExceptionRecord) ? info->ExceptionRecord->ExceptionAddress : nullptr,
                (unsigned long)GetCurrentThreadId());
            fwprintf(fp, L"processors %lu, page size %lu\n",
                (unsigned long)si.dwNumberOfProcessors, (unsigned long)si.dwPageSize);
            fclose(fp);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    void installCrashDumpHandler()
    {
        if (auto* st = Setting::get()) g_crashDir = st->getDataPath().wstring();
        SetUnhandledExceptionFilter(&crashDumpFilter);
    }
}

namespace {
    // 静默截图成功后播放嵌入的快门声；资源缺失时保持静默。
    void playShutterSound()
    {
        PlaySoundW(MAKEINTRESOURCEW(1001), GetModuleHandleW(nullptr),
            SND_RESOURCE | SND_ASYNC | SND_NODEFAULT);
    }

    // —— 贴图 / 贴屏全部关掉后的空闲资源回收 ——
    constexpr int kIdleReleaseDelayMs = 1200;
    // 每安排一次回收就 +1：延迟期间又贴了新东西时，旧的那次自动作废
    std::atomic<unsigned> g_idleReleaseGen{ 0 };

    void releaseIdleGraphicsNow()
    {
        // 期间又贴上了新的贴图 / 贴屏：这次不收了
        if (WinPin::hasWindow() || ClipPin::hasAny()) return;
        // 仍有其他 Ling 窗口（截图 / 设置 / 工具条 / 菜单）存在：暂不销毁图形设备
        auto* lingApp = Ling::App::get();
        if (!lingApp) return;
        const bool noWindows = lingApp->windows.empty();
        if (!noWindows && !KeySimManager::get().isOnlyBadgeWindow()) return;
        // 识别 / 翻译引擎常驻几十到几百 MB，只有贴图和截图会用，这里一并还回去。
        // 识别可能还有贴图的后台任务在跑：不阻塞 UI（下次收工点再还）。
        LwPpOcrEngine::releaseIfIdle();
        BergamotEngine::release();
        // 标注复制缓冲中的形状可能仍持有设备资源，释放设备前先清理
        AnnotHost::clearShapeClipboard();
        // 图形设备（D3D/D2D + 它内部的显存 / 内存分配池）：一个窗口都没有了就没有用处
        // 只剩常驻的鼠标状态图标时，D2D 设备还要给它绘制；工作集闲页照样可以回收。
        if (noWindows) Ling::D2D::dispose();
        // 已释放的页还给系统，任务管理器里能直接看到内存回落
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
    }
}

void App::scheduleIdleRelease(int delayMs)
{
    auto* lingApp = Ling::App::get();
    if (!lingApp) return;
    // 延迟一拍再收：关掉一张又马上贴下一张时不会反复重建 D3D 设备。
    // 用工作线程等一拍再回 UI 线程执行（DispatcherQueue 可以从任意线程投递）。
    const auto dq = lingApp->dq;
    const unsigned myGen = ++g_idleReleaseGen;
    if (delayMs <= 0) delayMs = kIdleReleaseDelayMs;
    std::thread([dq, myGen, delayMs]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
        dq.TryEnqueue([myGen]() {
            if (myGen != g_idleReleaseGen.load()) return;   // 期间又贴过：作废
            releaseIdleGraphicsNow();
        });
    }).detach();
}

namespace {
    // 前台窗口是否占满整个显示器：其他程序的无边框全屏 / 独占全屏都算。
    // 本进程自己的窗口（截图、演示画布、贴图等全屏）不算，避免自己全屏时把热键关掉。
    bool foregroundFullscreen()
    {
        HWND fg = GetForegroundWindow();
        if (!fg || !IsWindowVisible(fg) || IsIconic(fg)) return false;
        DWORD pid{ 0 };
        GetWindowThreadProcessId(fg, &pid);
        if (pid == GetCurrentProcessId()) return false;
        wchar_t cls[64]{};
        GetClassNameW(fg, cls, _countof(cls));
        // 桌面 / 任务栏这类壳窗口本身就是"满屏"的，不算全屏应用
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0
            || wcscmp(cls, L"Shell_TrayWnd") == 0) return false;
        // 带标题栏的最大化窗口不算全屏：任务栏设成自动隐藏时，最大化的窗口矩形同样铺满显示器，
        // 只看矩形会误判 —— 用户只是最大化浏览网页就把全局热键全关了。真全屏窗口不处于
        // 「带标题栏 + 最大化」状态（游戏常见的无边框窗口模式即使被最大化也照样算全屏）。
        if (IsZoomed(fg) && (GetWindowLongW(fg, GWL_STYLE) & WS_CAPTION)) return false;
        RECT rc{};
        if (!GetWindowRect(fg, &rc)) return false;
        MONITORINFO mi{ sizeof(MONITORINFO) };
        if (!GetMonitorInfoW(MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST), &mi)) return false;
        const RECT& m = mi.rcMonitor;
        // 留 1px 容差：部分全屏窗口带不可见的 1px 边框
        return rc.left <= m.left + 1 && rc.top <= m.top + 1
            && rc.right >= m.right - 1 && rc.bottom >= m.bottom - 1;
    }
}


namespace {
    // ---- GPU 设备丢失（DXGI_ERROR_DEVICE_REMOVED 等）----
    // 驱动重置、显卡驱动升级、TDR 之后，进程里原来的 D3D/DXGI 设备已经失效；D2D 资源、各窗口的
    // CompositionGraphicsDevice / swap chain、Ling 的 Text 文字表面全部挂在那个设备上。
    // 这种失效只能整机重建（只重建单个 surface 仍会一直返回 0x887A0005）：先关闭所有 Ling 窗口，
    // 等对象析构完再放掉 D2D，下一次绘制时 Ling::D2D::get() 会用全新的硬件设备重建全部资源。
    std::atomic<bool> g_gfxRecovering{ false };

    bool isDeviceLostHresult(HRESULT hr) noexcept
    {
        switch (static_cast<unsigned int>(hr)) {
        case 0x887A0005u:   // DXGI_ERROR_DEVICE_REMOVED
        case 0x887A0006u:   // DXGI_ERROR_DEVICE_HUNG
        case 0x887A0007u:   // DXGI_ERROR_DEVICE_RESET
        case 0x887A0020u:   // DXGI_ERROR_DRIVER_INTERNAL_ERROR
        case 0x8899000Cu:   // D2DERR_RECREATE_TARGET
            return true;
        default:
            return false;
        }
    }

    // 等窗口 onDestroy 里排队的 reset 回调先跑完（对象析构后才会从 Ling::App::windows 注销）。
    // settle 自身也排在它们之后；偶尔需要一两拍让多层对象收尾，所以带次数上限地重试。
    void settleGraphicsRecovery(std::shared_ptr<int> tries)
    {
        auto* la = Ling::App::get();
        if (!la) {
            g_gfxRecovering.store(false);
            return;
        }
        if (!la->windows.empty()) {
            if (*tries < 100) {
                ++*tries;
                const auto dq = la->dq;
                std::thread([dq, tries]() {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    dq.TryEnqueue([tries]() { settleGraphicsRecovery(tries); });
                }).detach();
                return;
            }
            RunLog::error(wfmt(L"graphics: recovery left %llu window objects alive; D2D not disposed",
                static_cast<unsigned long long>(la->windows.size())));
            g_gfxRecovering.store(false);
            return;
        }
        // 标注复制缓存是进程级静态对象，可能仍持有旧设备的位图与画刷；释放设备前先清理（同空闲回收）。
        AnnotHost::clearShapeClipboard();
        Ling::D2D::dispose();
        g_gfxRecovering.store(false);
        RunLog::warn(L"graphics: recovery complete; the next paint will build a new D3D/D2D device");
    }

    void beginGraphicsRecovery()
    {
        auto* la = Ling::App::get();
        if (!la) {
            g_gfxRecovering.store(false);
            return;
        }
        // 只快照 HWND 再按逆序 DestroyWindow：关闭父窗/子窗的 onDestroy 可能立刻释放其它窗口对象，
        // 不能在这里持有或继续解引用 WinBase*。
        std::vector<HWND> hwnds;
        hwnds.reserve(la->windows.size());
        for (auto* w : la->windows)
            if (w && w->hwnd && IsWindow(w->hwnd)) hwnds.push_back(w->hwnd);
        RunLog::warn(wfmt(L"graphics: GPU device lost; closing %llu windows to rebuild graphics resources",
            static_cast<unsigned long long>(hwnds.size())));
        for (auto it = hwnds.rbegin(); it != hwnds.rend(); ++it) {
            if (IsWindow(*it)) DestroyWindow(*it);
        }
        auto tries = std::make_shared<int>(0);
        if (!la->dq.TryEnqueue([tries]() { settleGraphicsRecovery(tries); })) {
            RunLog::error(L"graphics: unable to queue graphics recovery on the UI thread");
            g_gfxRecovering.store(false);
        }
    }

    void onGraphicsMessageException(HRESULT hr, UINT msg)
    {
        HRESULT removedReason = S_OK;
        if (auto* d = Ling::D2D::getNoDevice(); d && d->d3dDevice)
            removedReason = d->d3dDevice->GetDeviceRemovedReason();
        // GetDeviceRemovedReason 是原始失效原因（例如 DEVICE_HUNG / DEVICE_RESET），而窗口过程捕获到的
        // HRESULT 往往是后续 API 的 DEVICE_REMOVED；两个都记，方便区分最初触发原因。
        if (msg == UINT(-1)) {
            RunLog::warn(wfmt(L"graphics: CreateDrawingSurface threw HRESULT 0x%08X (deviceRemovedReason=0x%08X)",
                static_cast<unsigned int>(hr), static_cast<unsigned int>(removedReason)));
        }
        else {
            RunLog::warn(wfmt(L"graphics: window message 0x%04X threw HRESULT 0x%08X (deviceRemovedReason=0x%08X)",
                static_cast<unsigned int>(msg), static_cast<unsigned int>(hr), static_cast<unsigned int>(removedReason)));
        }
        if (!isDeviceLostHresult(hr) && !isDeviceLostHresult(removedReason)) return;
        if (g_gfxRecovering.exchange(true)) return;                                      // 同一轮恢复只排一次
        auto* la = Ling::App::get();
        if (!la) {
            g_gfxRecovering.store(false);
            return;
        }
        if (!la->dq.TryEnqueue([]() { beginGraphicsRecovery(); })) {
            RunLog::error(L"graphics: unable to queue graphics recovery on the UI thread");
            g_gfxRecovering.store(false);
        }
    }
}


App::~App()
{
    FeatureDemo::shutdown();
    PluginHost::instance().shutdown();
}

void App::init()
{
    auto ptr = new App();
    app.reset(ptr);
    // GPU 设备被重置后 Composition/D2D 会抛出 winrt::hresult_error；由 Ling 的窗口过程捕获并交由这里恢复。
    Ling::WinBase::setMessageExceptionHandler(&onGraphicsMessageException);
    // 启动阶段只挂托盘待命：托盘图标走 Ling::D2D::getNoDevice()，只建 D2D 工厂与字体，不建 D3D 设备。
    // 但启动流程里若有人真的用到了图形设备，那一刻还没有任何窗口，用完也就没人回收 —— 于是"什么都没操作"
    // 也要常驻二十几 MB，一直到第一次截图/设置窗口关闭（窗口数归零）才降下来。这里等启动流程走完补一刀：
    // 仍然没有窗口就把设备放掉，下次真正要画时 D2D::get() 会自动重建。
    SetTimer(nullptr, 0, 1500, +[](HWND, UINT, UINT_PTR id, DWORD) {
        KillTimer(nullptr, id);
        auto* lapp = Ling::App::get();
        if (lapp && lapp->windows.empty())
            Ling::D2D::dispose();
    });
    // 首次截图慢的大头是 Tip/comctl32 首次初始化（约 150ms）。启动 2s 后（1.5s 的 D2D dispose
    // 之后）用一个隐藏小窗 + Tip 预热一次，代价约 0.2MB；首次截图从 ~256ms 降到 ~101ms。
    // SNOWAIR_WARMUP=off 可关闭；=tipd2d 可切到极速档（常驻 D2D 设备，~15.8MB，~48ms）。
    SetTimer(nullptr, 0x5A1A, 2000, +[](HWND, UINT, UINT_PTR id, DWORD) {
        KillTimer(nullptr, id);
        auto* lapp = Ling::App::get();
        if (lapp && lapp->windows.empty())
            WinCap::warmupOnce();
    });
    // 剪贴板首次呼出要打开数据库、扫描历史目录并组装首屏；启动后空闲时先做一遍，
    // 把冷磁盘读取提前消化掉，避免开机后第一次按热键时卡顿。
    SetTimer(nullptr, 0x5A1C, 2500, +[](HWND, UINT, UINT_PTR id, DWORD) {
        KillTimer(nullptr, id);
        auto* lapp = Ling::App::get();
        if (lapp && lapp->windows.empty())
            WinClipboard::warmupOnce();
    });
    // 全屏窗口监听：设置里开了「全屏窗口时关闭全局热键」后，其他程序全屏时暂停全部热键，
    // 退出全屏自动恢复。1 秒轮询足够（切全屏/退出全屏本来就有过渡帧）。
    // 注意 hWnd 传 NULL 的线程定时器：系统会**忽略 nIDEvent，另发一个 id**（回调里的 id 不是 0x5A1B），
    // 所以回调里不能按 id 过滤，否则每次都直接 return —— 定时器等于没开，热键永远不会暂停。
    // 这个回调只由本定时器触发（WM_TIMER 的 lParam 就是它），不需要再校验 id。
    SetTimer(nullptr, 0x5A1B, 1000, +[](HWND, UINT, UINT_PTR, DWORD) {
        auto* st = Setting::get();
        if (!st) return;
        st->setHotkeysSuppressed(st->getPauseHotkeysFullscreen() && foregroundFullscreen());
    });
}

void App::startDeferredStartup()
{
    // 在 App 构造（托盘/热键/ready）结束后调用：环境快照异步输出，
    // Setting 的清理/迁移/备份交给事件循环分步执行，都不占启动关键路径。
    if (!g_environmentThread.joinable()) {
        const auto ver = Util::getAppVersion();
        g_environmentThread = std::thread([ver]() {
            RunLog::environment(ver[0], ver[1], ver[2]);
        });
    }
    Setting::startDeferredMaintenance();
}

void App::dispose()
{
    // 先停掉启动后维护与后台环境快照，避免它们继续访问 Setting/RunLog 直到退出流程拆掉。
    Setting::stopDeferredMaintenance();
    if (g_environmentThread.joinable()) g_environmentThread.join();
    KeySimManager::get().shutdown();
    // 托盘单例的析构还会访问 Ling 的事件表、菜单窗口和图标缓存，必须在其之前完成销毁；
    // 若留到静态析构阶段，图标缓存（TrayIcon 中的 g_cache）可能已被提前销毁，导致退出时崩溃。
    Tray::dispose();
    // 窗口对象是文件级静态变量，交给静态析构就晚了（那时 CoUninitialize 已经跑完），
    // 所以趁这里把还开着的窗口先放掉
    WinPin::dispose();
    WinCap::dispose();
    WinSetting::dispose();
    HotkeyToast::dispose();
    // 标注复制缓冲中的形状可能仍持有设备资源，Ling::dispose 释放设备前先清理
    AnnotHost::clearShapeClipboard();
    Lang::dispose();
    Setting::dispose();
    app.reset();
}

App* App::get()
{
    return app.get();
}

namespace {
    // 重启用的命令行：沿用当前参数，去掉提权 / 等待标记，再补上 --wait-pid=<本进程>，
    // 新实例等待本进程完全退出后再创建单实例；窗口销毁晚于进程退出，过早创建会失败。
    std::wstring relaunchParams(bool elevated)
    {
        std::wstring params;
        if (auto* la = Ling::App::get()) {
            for (const auto& [key, val] : la->args) {
                if (key == L"--elevated" || key == L"--wait-pid"
                    || key == L"--reset" || key == L"--reset-config") continue;
                params += L" " + key;
                if (val != L"true") params += L"=" + val;
            }
        }
        if (elevated) params += L" --elevated";
        params += L" --wait-pid=" + std::to_wstring(GetCurrentProcessId());
        return params;
    }
}

// 以管理员身份重新启动：先以 runas 拉起一个提权新实例（带上本进程 PID 让它等我们退干净），
// 本进程随即退出。
bool App::restartAsAdmin()
{
    const auto params = relaunchParams(true);
    if (!Util::spawnElevated(params)) return false;
    if (auto* la = Ling::App::get()) la->quit(0);
    return true;
}

// 以当前权限重新启动：导入配置后调用，配置在新实例启动时自然会重新读一遍
bool App::restart()
{
    const auto params = relaunchParams(false);
    wchar_t exePath[MAX_PATH];
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    SHELLEXECUTEINFOW sei{ sizeof(sei) };
    sei.lpFile = exePath;
    sei.lpParameters = params.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) return false;
    if (auto* la = Ling::App::get()) la->quit(0);
    return true;
}

void App::createBitmapFromBGRA(int w, int h, const std::vector<BYTE>& data, ID2D1Bitmap1** img)
{
    if (!img || w <= 0 || h <= 0) return;
    if (data.size() < (size_t)w * 4 * h) return;
    D2D1_BITMAP_PROPERTIES1 props = {
       .pixelFormat{D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)},
       .dpiX{96.0f}, .dpiY{96.0f}, .bitmapOptions{D2D1_BITMAP_OPTIONS_NONE}
    };
    auto d2d = Ling::D2D::get();
    d2d->deviceContext->CreateBitmap(D2D1::SizeU(w, h), data.data(), w * 4, props, img);
}

void App::takeScreenShot(int x, int y, int w, int h, ID2D1Bitmap1** img)
{
    // GDI 抓屏（BitBlt+GetDIBits）与建位图分开：前者可放工作线程（见 WinCap::init），
    // 这里保留同步实现作为备用路径。截图走 ScreenCapture（HDR 屏优先生效），失败时回退到 GDI。
    auto data = ScreenCapture::captureOrGdi(x, y, w, h);
    createBitmapFromBGRA(w, h, data, img);
}

std::tuple<int, int, int, int> App::getScreenArea()
{
	return std::make_tuple(GetSystemMetrics(SM_XVIRTUALSCREEN), 
        GetSystemMetrics(SM_YVIRTUALSCREEN), 
        GetSystemMetrics(SM_CXVIRTUALSCREEN), 
        GetSystemMetrics(SM_CYVIRTUALSCREEN));
}

bool App::supportsCaptureExclusion()
{
    // 老系统上这个调用不但不失败，还会把窗口变成捕获画面里的一整块黑（实测 build 18363：
    // 返回 TRUE，读回来的 affinity 就是 0x11 —— 内核照存，可那会儿的 DWM 只认"非零即
    // 受保护内容"，一律涂黑）。所以必须自己拦住，让老系统退回"照旧被录进去"。
    // GetVersionEx 会被兼容性清单骗，只有 RtlGetVersion 给的是真版本号
    static const bool supported = []() {
        OSVERSIONINFOW vi{ sizeof(vi) };
        auto rtlGetVersion = (LONG(WINAPI*)(OSVERSIONINFOW*))GetProcAddress(
            GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
        return rtlGetVersion && rtlGetVersion(&vi) == 0 && vi.dwBuildNumber >= 19041;
    }();
    return supported;
}

void App::excludeFromCapture(HWND hwnd)
{
    if (!hwnd || !supportsCaptureExclusion()) return;
    SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
}

void App::clearCaptureExclusion(HWND hwnd)
{
	if (!hwnd) return;
	SetWindowDisplayAffinity(hwnd, WDA_NONE);
}

// 托盘「截取全屏」：静默模式下直接抓图；关闭「静默截图」时带整屏选区进入工具栏，由用户手动完成。
void App::captureFullScreenSilent(bool simulated)
{
	auto [sx, sy, sw, sh] = getScreenArea();
	if (sw <= 0 || sh <= 0) return;
	// 「静默截图」关闭：跳过框选直接带选区进标注，显示工具栏，由用户手动完成
	if (!Setting::get()->getSilentCapture()) {
		WinCap::beginWithRect(RECT{ sx, sy, sx + sw, sy + sh }, false, simulated);
		return;
	}
	auto pixels = ScreenCapture::captureOrGdi(sx, sy, sw, sh);
	if (pixels.empty()) return;
	playShutterSound();
	if (simulated) {
		// 功能演示：静默截图也只模拟成功反馈，不落盘、不写剪贴板、不记历史。
		if (auto* st = Setting::get()) st->setLastCaptureRect(sx, sy, sw, sh);
		TrayIcon::flashSuccess();
		return;
	}

	// 文件名与「功能设置 → 文件输出 → 手动保存文件名格式」同一套模板（默认 SnowAir_{{YYYY-MM-DD_HH-mm-ss}}），
	// 落到 图片\SnowAir 下；扩展名与编码取「保存格式」（PNG/JPEG/WebP/BMP）。
	// 「仅复制图片」档不落盘
	auto* st = Setting::get();
	const int action = st->getCaptureFinishAction();
	const std::wstring ext = Util::extensionFromSaveFormat(st->getSaveFormat());
	const std::wstring path = (action != 3) ? Util::buildSavePath(
		st->getManualSaveFormat(), Setting::defaultManualSaveFormat(), ext) : std::wstring{};
	const bool saved = !path.empty() && Util::saveToFile(path, sw, sh, pixels.data());

	if (action == 1 && saved) Util::addFileToClipboard(path);
	else if (action == 2 && saved) Util::addFileToClipboardCut(path);
	else Util::saveToClipboard(sw, sh, pixels.data());
	st->setLastCaptureRect(sx, sy, sw, sh);
	if (saved) st->addHistoryFile(path, sw, sh, L"fullscreen", &pixels);
	// 静默截图没有窗口可反馈：托盘图标临时换成绿色的「成功」勾，1.2s 后自动恢复
	TrayIcon::flashSuccess();
}

// 全局热键「截取焦点窗口」：静默模式直接抓当前前台窗口；关闭「静默截图」时改为带窗口选区进入工具栏。
// 与 captureFullScreenSilent 的差别只在"抓哪块"；打开「其他功能 → 保存窗口名」后文件名固定为
// 「焦点窗口_<时间>」，关闭时仍跟「手动保存文件名格式」走。
void App::captureFocusedWindowSilent(bool simulated)
{
	HWND fg = GetForegroundWindow();
	if (!fg) return;
	DWORD pid = 0;
	GetWindowThreadProcessId(fg, &pid);
	if (!pid) return;
	// 自己的窗口里只认「真正的窗口」：设置页 / 图片编辑页；
	// 截图遮罩、托盘菜单、工具条这些不截（截出来是废图）
	const bool ownWindow = (pid == GetCurrentProcessId());
	if (ownWindow) {
		bool allowed = false;
		if (auto* lapp = Ling::App::get()) {
			for (auto* w : lapp->windows) {
				if (!w || w->hwnd != fg) continue;
				allowed = castAs<WinSetting>(w) != nullptr
					|| castAs<WinImageEdit>(w) != nullptr;
				break;
			}
		}
		if (!allowed) return;
	}

	// 扩展边框（DWM）比 GetWindowRect 更贴近用户看到的那一圈；取不到再退回 GetWindowRect
	RECT rc{};
	if (FAILED(DwmGetWindowAttribute(fg, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
		if (!GetWindowRect(fg, &rc)) return;
	}
	const int w = rc.right - rc.left;
	const int h = rc.bottom - rc.top;
	if (w <= 0 || h <= 0) return;
	// 「静默截图」关闭：跳过框选，直接把前台窗口区域带进标注工具栏
	if (!Setting::get()->getSilentCapture()) {
		WinCap::beginWithRect(rc, true, simulated);
		return;
	}

	// 应用名要在覆盖/任何窗口出现前取（此刻前台仍是目标窗口）。
	// 只有「保存窗口名」打开时才用固定名；关闭时仍走「手动保存文件名格式」，
	// 其中的 {{FOCUS_WINDOW_APP_NAME}} 需要它。
	std::wstring appName = Util::foregroundAppName();
	// 截自己的窗口时 foregroundAppName 会返回空（同进程不取名字），文件名占位符补一个
	if (appName.empty() && ownWindow) appName = L"SnowAir";
	auto pixels = ScreenCapture::captureOrGdi(rc.left, rc.top, w, h);
	if (pixels.empty()) return;
	playShutterSound();
	if (simulated) {
		// 功能演示：静默截图只模拟成功反馈，不落盘、不写剪贴板、不记历史。
		if (auto* st = Setting::get()) st->setLastCaptureRect(rc.left, rc.top, w, h);
		TrayIcon::flashSuccess();
		return;
	}

	// 「保存窗口名」打开：文件名固定「焦点窗口_<时间>」，不读任何文件名设置；
	// 关闭：沿用「手动保存文件名格式」（默认 SnowAir_<时间>）。
	// 「仅复制图片」档不落盘
	const bool saveFile = Setting::get()->getCaptureFinishAction() != 3;
	const std::wstring path = saveFile
		? (Setting::get()->getSaveWindowName()
			? Util::saveFocusedWindowCapture(pixels, w, h)
			: Util::saveCompletedCapture(pixels, w, h, appName))
		: std::wstring{};
	const bool saved = !path.empty();

	if (Setting::get()->getCaptureFinishAction() == 1 && saved) Util::addFileToClipboard(path);
	else if (Setting::get()->getCaptureFinishAction() == 2 && saved) Util::addFileToClipboardCut(path);
	else Util::saveToClipboard(w, h, pixels.data());
	Setting::get()->setLastCaptureRect(rc.left, rc.top, w, h);
	if (saved) Setting::get()->addHistoryFile(path, w, h, L"focused", &pixels);
	// 静默截图没有窗口可反馈：托盘图标临时换成绿色的「成功」勾，1.2s 后自动恢复
	TrayIcon::flashSuccess();
}

// 全局热键「重复截图」：静默模式按上次选区直接再抓一次；关闭「静默截图」时带该选区进入工具栏。
void App::captureLastRegionSilent(bool simulated)
{
	int rx = 0, ry = 0, rw = 0, rh = 0;
	if (!Setting::get()->getLastCaptureRect(rx, ry, rw, rh)) return;

	// 分辨率/显示器数量变了就把选区夹回当前虚拟桌面，别抓到桌面外
	auto [sx, sy, sw, sh] = getScreenArea();
	if (sw <= 0 || sh <= 0) return;
	if (rx < sx) { rw -= (sx - rx); rx = sx; }
	if (ry < sy) { rh -= (sy - ry); ry = sy; }
	if (rx + rw > sx + sw) rw = sx + sw - rx;
	if (ry + rh > sy + sh) rh = sy + sh - ry;
	if (rw <= 0 || rh <= 0) return;

	// 「静默截图」关闭：跳过框选，按上次选区直接进入标注工具栏
	if (!Setting::get()->getSilentCapture()) {
		WinCap::beginWithRect(RECT{ rx, ry, rx + rw, ry + rh }, false, simulated);
		return;
	}

	auto pixels = ScreenCapture::captureOrGdi(rx, ry, rw, rh);
	if (pixels.empty()) return;
	playShutterSound();
	if (simulated) {
		// 功能演示：静默截图只模拟成功反馈，不落盘、不写剪贴板、不记历史。
		if (auto* st = Setting::get()) st->setLastCaptureRect(rx, ry, rw, rh);
		TrayIcon::flashSuccess();
		return;
	}

	// 与区域截图收工一致：按「截图完成执行」三档决定存不存文件、剪贴板放位图还是文件
	const int action = Setting::get()->getCaptureFinishAction();
	const auto saved = (action != 3) ? Util::saveCompletedCapture(pixels, rw, rh) : std::wstring{};
	if (!saved.empty() && action == 1) Util::addFileToClipboard(saved);
	else if (!saved.empty() && action == 2) Util::addFileToClipboardCut(saved);
	else Util::saveToClipboard(rw, rh, pixels.data());
	if (!saved.empty()) Setting::get()->addHistoryFile(saved, rw, rh, L"capture", &pixels);
	// 刷新「最近截图」时间戳：紧接着按「快速贴屏」时仍能贴回这块选区
	Setting::get()->setLastCaptureRect(rx, ry, rw, rh);
	// 静默截图没有窗口可反馈：托盘图标临时换成绿色的「成功」勾，1.2s 后自动恢复
	TrayIcon::flashSuccess();
}

App::App()
{
    const ULONGLONG startupTick = GetTickCount64();
    auto stage = [startupTick](const wchar_t* name) {
        RunLog::info(wfmt(L"startup: %s (+%llu ms)", name,
            (unsigned long long)(GetTickCount64() - startupTick)));
    };
    stage(L"begin");

    Ling::init();
    // 点击放大的「点击穿透临时空白系统光标」若因异常退出没来得及恢复，启动时兜底还原用户光标方案。
    SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);
    auto app = Ling::App::get();
    app->initArgs();
    {
        std::wstring keys;
        for (const auto& [key, value] : app->args) {
            (void)value;
            if (!keys.empty()) keys += L' ';
            keys += key;
        }
        RunLog::info(L"startup: args=" + keys);
    }
    Ling::D2D::addFonts({ L"icon.ttf" });
    // 录制中直接退出会让编码线程和 D3D 设备一起卡住，退出前先把录制停掉
    app->onBeforeQuit.add([]() { WinCap::stopIfRecording(); });

    // 提权重启时需等待上一实例退出，该步骤必须在单实例判定之前
    if (auto it = app->args.find(L"--wait-pid"); it != app->args.end()) {
        DWORD pid = static_cast<DWORD>(std::stoul(it->second));
        if (HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid)) {
            WaitForSingleObject(h, 15000);
            CloseHandle(h);
        }
    }
    stage(L"wait-pid");

    // 单实例判定在读取配置之前进行：第二个实例仅通知已有实例打开设置中心，
    // 不读写 config / local.json，避免多余的同步盘写入，以及仅应由主实例执行的迁移。
    bool hotkeysYielded = false;
    const bool resetConfig = app->args.find(L"--reset") != app->args.end()
        || app->args.find(L"--reset-config") != app->args.end();
    const auto autoQuitIt = app->args.find(L"--auto-quit");
    const bool autoQuit = autoQuitIt != app->args.end() && autoQuitIt->second == L"true";
    if (!autoQuit) {
        // 单实例 + 全局热键归属：完整版与 Lite 版可以并存，但热键只归完整版
        const auto decision = enforceSingleInstance();
        if (!decision.continueLaunch) {
            // 已经由同类实例接管：本进程必须真的退出（仅从 init 返回的话
            // wWinMain 会继续跑消息循环，进程会挂着不走）
            if (resetConfig) {
                RunLog::warn(L"reset: skipped, another instance is running");
                MessageBoxW(nullptr,
                    L"SnowAir 已经在运行，请先从托盘退出，再执行「启动并重置」。\n\n"
                    L"SnowAir is already running. Exit it from the tray first, then run --reset again.",
                    L"SnowAir", MB_OK | MB_ICONINFORMATION);
            }
            if (auto* lingApp = Ling::App::get()) lingApp->exit(0);
            return;
        }
        hotkeysYielded = !decision.ownHotkeys;
    }
    stage(L"single-instance");

    // 命令行「启动并重置」：只把 config.json 备份后移走，local.json / 截图 / 剪贴板历史都不动。
    if (resetConfig) {
        std::wstring backup;
        if (Setting::resetConfigFile(&backup)) {
            RunLog::info(backup.empty() ? L"reset: no config file"
                                        : L"reset: config backed up to " + backup);
        }
        else {
            RunLog::error(L"reset: failed to move config file");
            MessageBoxW(nullptr,
                L"重置配置失败：config.json 可能被占用或没有权限。\n\n"
                L"Reset failed: config.json may be in use or not writable.",
                L"SnowAir", MB_OK | MB_ICONWARNING);
        }
    }

    Setting::init();
    stage(L"settings");
    // 配置就绪后立刻挂崩溃落盘（路径要用数据目录，见 crashDumpFilter 的注释）
    installCrashDumpHandler();
    // 上面判定出的热键归属要等配置就绪再应用（applyHotkeys 会据此决定注册与否）
    if (hotkeysYielded && Setting::get()) Setting::get()->setHotkeysYielded(true);
    if (auto* s = Setting::get()) {
        const auto ver = Util::getAppVersion();
        RunLog::info(wfmt(L"startup: version %d.%d.%d data=%s",
            ver[0], ver[1], ver[2], s->getDataPath().wstring().c_str()));
        // 运行环境快照（含 DXGI 显卡枚举）改由 App::startDeferredStartup() 在后台线程输出。
    }
    Lang::init();
    PluginHost::instance().init();
    stage(L"language/plugins");

    // 使用 find 读取，不要使用 operator[]：后者会把未传入的键以空值插入 args，
    // 后面重建命令行时会混进 --elevated= / --auto-quit= 这类空值噪声。
    auto elevIt = app->args.find(L"--elevated");
    const bool launchedElevated = elevIt != app->args.end() && elevIt->second == L"true";

    // 以管理员身份运行：开局自举。配置开启、当前进程尚未提权、且本次启动不是提权进程时，
    // 用 runas 重启自身并退出，让"下一次打开软件"（限手工重开 / 开机自启等）都以管理员身份运行。
    if (Setting::get()->getRunAsAdmin() && !launchedElevated && !Util::isElevated()) {
        const auto params = relaunchParams(true);
        if (Util::spawnElevated(params)) app->exit(0); // 提权进程已拉起，原进程退出
    }

    // 提权重启后，用提权身份把自启补登记一次：非提权进程建不出"最高权限"的计划任务，
    // 打开开关时那一次登记可能已被系统拒绝，这里补上，免得自启悄悄失效。
    if (launchedElevated && Setting::get()->getAutoStart()) {
        Setting::get()->setAutoStart(true);
    }
    // 开了自启就确保登记项指向当前这个 exe：换目录 / 重装 / 升级换版本后，旧的自启项
    // 还指着老 exe，这里按当前 exe 重登记一次把它接管过来（路径没变则什么都不做）。
    Setting::get()->takeOverAutoStart();
    stage(L"auto-start");

    // 鼠标模拟的常驻控制器（全局模式不依赖任何 WinCap 会话；场景模式由 WinCap 通知开关）。
    KeySimManager::get().init();
    if (autoQuit) {
        WinCap::init();
    }
    else {
        Tray::init();
        stage(L"tray");
        // 打开软件不再"随即进入截图模式"：一律先只挂托盘图标待命。
        // 截图的触发交给：托盘图标单击（按设置 → 截图 / 打开设置 / 无操作，见 Tray.cpp）、
        // 全局热键，或再次运行 exe（等同"打开设置"）。
        // 只有显式命令行入口 --enter=pin/long/video/ocr/demo/edit 才直接进入对应模式
        // （--enter=demo 由 WinCap::init() 换成演示画布，不需要框选）；
        // --enter=tray 与 --auto-start（开机自启）同样是纯托盘待命。
        const auto enterIt = app->args.find(L"--enter");
        const bool enterDirect = enterIt != app->args.end()
            && enterIt->second != L"tray" && enterIt->second != L"true";
        if (enterDirect) {
            // 图片编辑不是截图会话：直接开编辑窗口（--enter=edit，别名 image）。
            // 参数一次性，取走后清掉，后续逻辑不会再看到它。
            const std::wstring enterVal = enterIt->second;
            if (enterVal == L"edit" || enterVal == L"image") {
                app->args.erase(enterIt);
                WinImageEdit::init();
                return;
            }
            WinCap::init();
            return;
        }
        Update::checkLater();
    }
    stage(L"ready");
}
