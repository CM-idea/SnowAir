# SnowAir

轻雪 — Windows 原生截图与效率工具（C++20 / Ling / D2D）。

## 特性

- **截图**：区域 / 全屏 / 长截图、标注、贴图与贴屏、OCR（PP-OCRv6 离线组件 / Windows 系统 OCR 自动回退）、二维码与一维码识别
- **录屏**：MP4 / GIF / WEBP / PNG 动图，支持边录边标注
- **演示**：演示画布（全屏白板，可设纯色 / 图片 / PPT 背景，支持快照导出与录制）
- **快捷浮层**：剪贴板（默认 `Alt+V`）与快捷翻译（默认 `Alt+C`）；剪贴板支持富文本 / 图片 / 文件 / 色值，支持加密存储，不抢焦点，点卡片直接贴进前台输入框且不关面板，点面板外空白 / × / Esc / 再按一次 Alt+V 关闭，支持窗口固定
- **图片编辑**：图片编辑、拼图与合并文档
- 托盘常驻、全局热键（默认 `F1` 截图、`F2` 录屏、`F3` 演示画布、`Alt+V` 剪贴板、`Alt+C` 快捷翻译）
- 单 exe、静态链接 CRT，无额外运行库依赖（离线 OCR、离线翻译等按需下载的可选组件除外）

## 目录

| 路径 | 说明 |
|------|------|
| [`Src/`](Src/) | 主程序源码 |
| [`ARCHITECTURE.md`](ARCHITECTURE.md) | 架构速查 |
| [`Src/Res/`](Src/Res/) | 内置中英文语言包 |
| [`Lang/`](Lang/) | 额外语言包 |

## 开源与下载

SnowAir Lite 本体以 **Apache License 2.0** 开源；运行依赖定制版 Ling（含未公开实现），该分支不随仓库发布，因此不提供从源码直接构建。

需要运行请使用 [Releases](https://github.com/CM-idea/SnowAir/releases) 中的 `SnowAir-Lite.exe`。

### 语言包

内置中英文语言包源文件为 `Src/Res/lang.zh-CN.json` 与 `lang.en-US.json`；其他语言包见 [`Lang/`](Lang/)。

## 命令行

不带参数启动时**只挂托盘图标待命**，不会自动进入截图模式：

```text
SnowAir.exe                     # 托盘待命（默认）
SnowAir.exe --reset                   # 重置配置 config.json 后启动
SnowAir.exe --reset-config            # 同 --reset
SnowAir.exe --auto-quit=true          # 截完即退出
SnowAir.exe --auto-start              # 开机自启入口：仅托盘待命
SnowAir.exe --enter=pin               # 贴图
SnowAir.exe --enter=long              # 长截图
SnowAir.exe --enter=video             # 录屏
SnowAir.exe --enter=ocr               # 文字识别
SnowAir.exe --enter=demo              # 演示画布（别名 canvas）
SnowAir.exe --enter=edit              # 图片编辑（别名 image）
SnowAir.exe --enter=tray              # 仅托盘（等同于默认行为）
```

截图入口：托盘图标单击（按「功能设置 → 单击托盘执行」：截图 / 打开设置 / 无操作）、
全局热键 `F1`、或再次运行 exe（打开设置中心）。

便携模式：在 exe 同目录放置空文件 `config.json`，配置与语言改从 exe 目录读取。

## 数据目录

默认数据目录：`%AppData%\SnowAir\`（配置、语言、插件、本机状态）

- 用户设置在 `config.json`
- 截图 / 录屏历史、上次选区等本机状态在 `local.json`，不随配置同步
- 剪贴板历史明文存于 `clipboard.db`（SQLite）；开启「内容加密」后改存 `local.fow`（DPAPI，绑定本机账户）
- 缩略图、录屏封面与剪贴板图片缓存默认在 `%LocalAppData%\SnowAir\Cache\`（`Images` / `Misc`），可在设置中自定义

即使配置放在便携目录 / 同步盘，本机数据也不会跟着同步。

运行日志在 `%LocalAppData%\SnowAir\Logs\`（按天一个文件，自动保留 2 天）；设置 → 关于 → 运行日志可直接打开。

## 离线 OCR（可选组件）

截图与剪贴板 OCR 在进程内完成：默认偏好 PP-OCRv6，未安装或不可用时自动回退到 Windows 系统 OCR。
在设置 →「插件集成」中下载 PP-OCRv6 运行时与模型包（轻量 / 标准档）后即可离线识别；组件装在插件目录下的 `ocr-runtime\ppocr-v6` 与 `ocr-models`。
插件目录优先级：设置中的自定义目录 → exe 同目录 `plugin\` → `%AppData%\SnowAir\plugin\`。

由 [Liuyiran](https://github.com/CM-idea) 维护。
