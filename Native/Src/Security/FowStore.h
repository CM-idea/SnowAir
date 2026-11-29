#pragma once
// 剪切板独立存储文件（local.fow）的读写。
//
// 设计取舍：
//  - 整体交给 DPAPI：文件里只有一段不透明数据，改后缀 / 用记事本 / 用 JSON 解析器都看不出内容；
//  - 不落密钥：DPAPI 按「当前 Windows 账户 + 本机 + 本程序 entropy」派生，换账户、换机都读不出来；
//  - 不自造算法：DPAPI 自带完整性校验，也不需要管理 nonce / 密钥轮换；
//  - 代价：每次读写要走一次 DPAPI（30 KB 约 3–4 ms），所以 Setting 侧按
//    「文件修改时间 + 大小」缓存了读取结果，见 getClipboardItems()。
//
// 文件布局（小端）：
//   0   magic  'F','O','W','C'   （4 B）
//   4   u16    version = 1
//   6   u16    alg     = 1       （DPAPI：当前用户 + 本机）
//   8   u32    reserved = 0
//   12  ...    DPAPI blob
#include <filesystem>
#include <string>

namespace FowStore
{
    enum class Status
    {
        Ok,          // 读到了，payload 是可解析的 JSON 文本
        Missing,     // 文件不存在（全新安装 / 已被删掉）
        Unreadable,  // 文件在，但读不出来（换机 / 换账户 / 被改过 / 版本不认识）
    };

    // payload 为 UTF-8 JSON 的宽字符形式（即 JsonObject::Stringify() 的结果）。
    Status load(const std::filesystem::path& file, std::wstring& payload, std::wstring& error);

    // 原子写入（同目录临时文件 + MoveFileEx），失败时原文件保持不变。
    bool save(const std::filesystem::path& file, const std::wstring& payload, std::wstring& error);

    // 给自检用：判断当前账户下 DPAPI 是否可用（不读写文件）。
    bool selfCheck(std::wstring& error);
}
