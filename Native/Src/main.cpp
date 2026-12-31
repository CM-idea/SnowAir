#include "pch.h"
#include "App.h"
#include "RunLog.h"
#include "Win/McpServer.h"
#include <cwchar>
#ifdef SNOWAIR_SELFTEST
#include "SelfTest.h"
#endif
int APIENTRY wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE hPrevInstance, _In_ LPTSTR lpCmdLine, _In_ int nCmdShow)
{
    // 本地 MCP stdio 服务：在单实例判定/托盘/图形初始化之前分流。
    // 由 AI 客户端作为子进程拉起，不能和常驻的托盘实例抢单实例。
    {
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        bool isMcp = false;
        if (argv) {
            isMcp = argc >= 2 && _wcsicmp(argv[1], L"mcp") == 0;
            LocalFree(argv);
        }
        if (isMcp) return McpServer::RunCommandLine();
    }
#ifdef SNOWAIR_SELFTEST
    // 无窗口自检：不初始化 App / 图形设备
    if (std::wstring(GetCommandLineW()).find(L"--selftest") != std::wstring::npos)
        return RunSelfTest();
#endif
    // 运行日志先起来：启动阶段（读配置 / 单实例 / 自启接管）出问题也要有记录
    RunLog::init();
    App::init();
    App::startDeferredStartup();
    // 启动后不主动建任何窗口：只挂托盘待命（见 App::App 里的启动分支）。
    // 截图 / 设置中心分别由托盘图标单击（按设置）、全局热键或再次运行 exe 触发。
    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
    App::dispose(); //趁 COM 还活着把单例拆掉，别留给 CoUninitialize 之后的静态析构
    Ling::dispose();
    RunLog::shutdown();
    return 0;
}
