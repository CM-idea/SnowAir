#pragma once
#include <windows.h>
#include <string>

// 跨版本单实例 + 全局热键归属。
//
// 不用 Ling 自带的 refuseSecondInstance：它的身份是编译期随机串，每次编译都变，
// 不同版本互相找不到，会同时跑起来 —— 热键注册两遍、配置互相覆盖。
//
// 身份按代号区分：完整版 SnowAir、Lite 版 SnowAir.Lite（由编译期宏 SNOWAIR_LITE 决定，不再看文件名）。
// 代号决定互斥体、实例窗口标题和 AUMID，所以两个代号可以并存。
// 同一代号内只留一个实例：版本新的留，版本相同则先启动的留。
// 全局热键只归完整版：Lite 启动时发现完整版在跑就不注册，完整版启动时通知 Lite 让出，
// 完整版退出时通知它取回。
//
// --auto-quit=true 不参与：脚本并发截图是允许的。
struct InstanceDecision
{
	bool continueLaunch{ true };  // false = 本进程应立刻退出（已有同类实例接管）
	bool ownHotkeys{ true };      // false = 热键归完整版，本进程不注册
};

InstanceDecision enforceSingleInstance();

// 跨进程触发已有实例的交互界面（MCP 子进程等）：PostMessage 到实例窗口。
constexpr UINT kRunUiCommandMsg = WM_APP + 15;
enum class UiCommand : WPARAM
{
	History = 1,          // 打开历史记录页（WinSetting::init(5)）
	ClipboardPanel = 2,   // 切换剪切板历史浮层
	QuickTranslate = 3,   // 切换快捷翻译浮层
	ImageEditor = 4,      // 打开图片编辑器
	DemoCanvas = 5,       // 打开全屏演示画布
};
