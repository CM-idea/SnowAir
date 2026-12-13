#pragma once
#include <string>

// 轻量运行日志：写到 %LocalAppData%\SnowAir\Logs\SnowAir-YYYY-MM-DD.log，
// 只保留最近 2 天，便于用户把日志发回来定位问题。
//
// 约束：
//   - 只记动作、尺寸、路径、错误，不记剪贴板正文 / OCR 文本 / 图片内容；
//   - 每条立即 flush，进程被强杀也能留下最后几行；
//   - init() 可以重复调用（设置页「运行日志」打开前会再调一次，确保目录存在）。
namespace RunLog
{
	void init();
	void shutdown();
	// 每次启动写一次运行环境快照：Windows 版本/架构/内存、显示器数量与分辨率/DPI、
	// 显卡型号与显存、会话是否远程/是否提权、界面语言。只写硬件与系统信息，不写用户名/机器名。
	void environment(int verMajor, int verMinor, int verPatch);
	void info(const std::wstring& message);
	void warn(const std::wstring& message);
	void error(const std::wstring& message);
	// 日志目录（已创建）。可在 UI 里直接 ShellExecute 打开。
	std::wstring dir();
}
