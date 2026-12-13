#pragma once
#include <Windows.h>
#include <imm.h>

// 会话里的键**统一**在这里还原一次，不要在各自的窗口里各处理一遍。
//
// 背景：中文输入法激活时，字符键会先被输入法处理，窗口收到的是 WM_KEYDOWN + VK_PROCESSKEY，
// 真实按键只剩在 lParam 的扫描码 / 输入法自己的记录里。不还原的话，所有不带修饰键的
// 「系统按键」（`、W/Q/F、1~9）在中文状态下都命中不了 —— 表现就是"快捷键录进去了、按了
// 没反应，切一下输入法又好了"。
//
// 走过的弯路：只在截图覆盖窗上子类化改 wParam。可是覆盖窗、工具栏、属性栏是三个窗口，
// 键可能先落到后两个（它们带着线程默认的输入法上下文）再转发过来，那一步没有 lParam，
// 子类化那条路根本管不到 —— 于是同一个键"时有反应时没有"。
// ImmGetVirtualKey 就是为这件事提供的：hwnd 传**收到这条 WM_KEYDOWN 的窗口**。
inline UINT realKeyFromIme(HWND hwnd, UINT key)
{
	if (key != VK_PROCESSKEY) return key;
	// 输入法上下文挂在顶层窗口上，子窗口/控件拿不到；统一先走到根窗口
	HWND target = hwnd ? GetAncestor(hwnd, GA_ROOT) : nullptr;
	if (!target) target = hwnd;
	const UINT vk = target ? ImmGetVirtualKey(target) : 0;
	return (vk != 0 && vk != VK_PROCESSKEY) ? vk : key;
}
