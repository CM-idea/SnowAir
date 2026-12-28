# SnowAir

轻雪 — Windows 原生截图工具（C++20 / Ling / D2D）。

## 特性

- 区域截图、标注、长截图、录屏（GIF / MP4）、OCR、二维码识别
- 剪贴板历史与 Alt+V 浮层（不抢焦点；点卡片直接把内容贴进前台输入框、不关面板；点面板外空白 / × / Esc 才关闭）
- 托盘常驻、全局热键（默认 `F1`）
- 单 exe、静态链接 CRT，无额外运行库依赖（OCR 插件除外）

## 目录

| 路径 | 说明 |
|------|------|
| [`Src/`](Src/) | 主程序源码 |
| [`ARCHITECTURE.md`](ARCHITECTURE.md) | **架构速查**（Ling 框架 / SettingUi 浮层 / WinSetting 布局 / 待修 BUG），改代码前先读 |
| [`Lang/`](Lang/) | 多语言 JSON |
| `deps/Ling/` | 定制版 Ling GUI 框架（未随仓库发布） |

## 开发环境

如需阅读或修改源码，建议安装：

- Windows 10 1803+
- Visual Studio 2026（v145 工具集，含「使用 C++ 的桌面开发」）
- Windows 10 SDK

## 构建说明

SnowAir Lite 本体以 **Apache License 2.0** 开源；运行依赖定制版 Ling（含未公开实现），该分支不随仓库发布，因此不提供从源码直接构建。

需要运行请使用 [Releases](https://github.com/CM-idea/SnowAir/releases) 中的 `SnowAir-Lite.exe`。

### 本地自检构建

正式 Release 不再内嵌 `SelfTest.cpp`，也不再响应 `--selftest`。本地需要跑自检时，
用同一个工程加 `SnowAirSelfTest=true` 另出一份测试 exe（输出到 `x64\ReleaseSelfTest\`，不会覆盖发布版）：

```text
MSBuild.exe Native\Src\SnowAir.vcxproj /p:Configuration=Release /p:Platform=x64 /p:SnowAirSelfTest=true /m
Native\x64\ReleaseSelfTest\SnowAir-selftest.exe --selftest
```

自检日志写在测试 exe 同目录的 `SnowAir-selftest.log`；正常启动的用户运行日志仍在 `%LocalAppData%\SnowAir\Logs\`，两者互不影响。

### 语言包

`Src/Res/lang.zh-CN.json`、`lang.en-US.json` 明文是唯一可编辑源文件，始终保留在本地。
编译资源前 `tools/pack-lang.ps1` 会无损压成同目录的 `*.json.xpress`（SLZ1 头 + Windows XPRESS），
只有压缩版嵌进 exe；运行时由 `Lang::loadBuiltinJson` 解压回原始字节再解析。修改明文后直接重新构建即可，脚本会自动重打包并触发资源重编。

## 命令行

不带参数启动时**只挂托盘图标待命**，不会自动进入截图模式：

```text
SnowAir.exe                     # 托盘待命（默认）
SnowAir.exe --reset                   # 重置配置 config.json 后启动
SnowAir.exe --auto-quit=true          # 截完即退出
SnowAir.exe --enter=pin               # 贴图
SnowAir.exe --enter=long              # 长截图
SnowAir.exe --enter=video             # 录屏
SnowAir.exe --enter=ocr               # 文字识别
SnowAir.exe --enter=demo              # 演示画布
SnowAir.exe --enter=edit              # 图片编辑
SnowAir.exe --enter=tray              # 仅托盘（等同于默认行为）
```

截图入口：托盘图标单击（按「功能设置 → 单击托盘执行」：截图 / 打开设置 / 无操作）、
全局热键 `F1`、或再次运行 exe（打开设置中心）。

便携模式：在 exe 同目录放置空文件 `config.json`，配置与语言改从 exe 目录读取。

## 数据目录

默认：`%AppData%\SnowAir\`（配置、语言、插件、本机数据）

用户设置在 `config.json`；本机数据（剪贴板历史、截图/录屏历史、上次选区）在 `local.json`，图片缓存在 `Clipboard\`。本机数据即使配置放在便携目录 / 同步盘，也不会跟着同步。

运行日志在 `%LocalAppData%\SnowAir\Logs\`（按天一个文件，自动保留 2 天）；设置 → 关于 → 运行日志可直接打开。

## OCR 插件

将 [ImageReader.exe](https://github.com/xland/ImageReader/releases) 放到 `%AppData%\SnowAir\plugin` 或 exe 同目录。

由 [CM-idea](https://github.com/CM-idea) 维护。
