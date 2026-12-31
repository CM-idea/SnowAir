#pragma once
#include <string>

// 本地 MCP（Model Context Protocol）stdio 服务。
// 由支持 MCP 的 AI 客户端以 `SnowAir.exe mcp` 拉起，通过 stdin/stdout 走 JSON-RPC 2.0。
// 不监听网络、不初始化托盘/图形界面，也不参与单实例逻辑。
namespace McpServer
{
	// 解析命令行并运行：`mcp` 服务、`mcp config` 打印客户端配置、`mcp tools` 打印工具表
	int RunCommandLine();
	// 用当前 exe 路径生成的 MCP 客户端配置 JSON（设置页「复制 MCP 配置」共用）
	std::wstring ClientConfigJson();
	// 写纯文本到剪贴板（设置页复制配置用）
	bool CopyTextToClipboard(const std::wstring& text);
}
