#pragma once
#include <cstdio>

// 无窗口自检：`SnowAir.exe --selftest` 时运行；覆盖纯逻辑与 D2D 字体度量（getNoDevice，不开窗口）。
// 返回值 = 失败项数（0 表示全部通过），日志写到 exe 同目录 SnowAir-selftest.log。
int RunSelfTest();

// 其它模块导出的纯算法自检（由 RunSelfTest 调用；返回失败项数并写入 log）。
int RunOcrOverlaySelfTest(FILE* log);     // Tool/ToolOcr.cpp：小图背景/墨迹/译文字号
int RunOcrTextLayoutSelfTest(FILE* log);  // Win/WinCap.cpp：OCR 行合并与分段
