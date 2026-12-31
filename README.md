<p align="center">
  <picture>
    <source media="(prefers-color-scheme: light)" srcset="./images/banner.png">
    <img src="./images/banner.png" alt="SnowAir 轻雪">
  </picture>
</p>
<h1 align="center">
  <span>SnowAir 轻雪</span>
</h1>
<p align="center">
  <span align="center">SnowAir 轻雪是一款轻量化效率工具，涵盖截图、长截图、录屏、演示、白板、标注、贴图、OCR 识别、翻译、剪切板、图片编辑，提供 Lite 版与功能更完整的专业版。</span>
</p>
<h3 align="center">
  <a tabindex="-1" href="#-版本">版本</a>
  <span> · </span>
  <a tabindex="-1" href="#-下载使用">下载使用</a>
  <span> · </span>
  <a tabindex="-1" href="Native/ARCHITECTURE.md">架构文档</a>
  <span> · </span>
  <a tabindex="-1" href="https://github.com/CM-idea/SnowAir/releases">发布说明</a>
</h3>
<p align="center">
  <span>简体中文</span>
  <span> | </span>
  <a tabindex="-1" href="README.en.md">English</a>
</p>

<p align="center">
  <a href="https://github.com/CM-idea/SnowAir/releases"><img src="https://img.shields.io/github/v/release/CM-idea/SnowAir?label=release&style=flat-square&color=34C759" alt="Release"></a>
  <a href="https://github.com/CM-idea/SnowAir/releases"><img src="https://img.shields.io/github/downloads/CM-idea/SnowAir/total?label=downloads&style=flat-square&color=0969DA" alt="Downloads"></a>
  <a href="https://github.com/CM-idea/SnowAir/stargazers"><img src="https://img.shields.io/github/stars/CM-idea/SnowAir?label=stars&style=flat-square&color=FF8D28" alt="Stars"></a>
  <a href="https://github.com/CM-idea/SnowAir/blob/main/LICENSE"><img src="https://img.shields.io/github/license/CM-idea/SnowAir?label=license&style=flat-square&color=8250DF" alt="License"></a>
  <a href="https://github.com/CM-idea/SnowAir/releases"><img src="https://img.shields.io/badge/platform-Windows%2010%20%2F%2011-0078D6?style=flat-square" alt="Platform"></a>
</p>

## 💥 功能

从区域截图、屏幕录制、演示画布到贴图、剪切板与图片编辑，SnowAir 内置日常所需的一整套工具：

- 📸 **截图** ： 区域截图、全屏与长截图，支持截图回溯，长截图可滚动拼接长网页与聊天记录，适配不同场景；
- 🎬 **屏幕录制** ： 录制 MP4 或 GIF / WEBP / PNG 动图，支持边录边标注，适合演示与问题反馈；
- 📝 **演示画布** ： 全屏白板随手写画，可设纯色、图片或 PPT 背景，支持录制与快照导出，适合讲课与制作课件；
- 📌 **贴图 / 贴屏** ： 将画面钉在屏幕上轻松对照；「快速贴屏」还能把任意文件贴至屏幕随时调用；
- 🔍 **OCR/翻译** ： 识别文字与翻译，支持倾斜、垂直文本与二维码识别，另有 `Alt+C` 快捷翻译浮层和离线组件；
- 🤖 **MCP 服务** ： 截图、录制、演示、OCR、标注等能力支持 AI 客户端调用；仅本地通信，不开放网络端口；
- 📋 **剪切板** ： 自动记录文字、图片、文件与色值，支持分类标签与 OCR 快速检索，按 `Alt+V` 随时呼出取用；
- 🖼️ **图片编辑** ： 创造拼图与合并文档，支持自定义分割布局，可合并 PDF / PPT 或调整质量批量导出；
- ⚡ **超级动作*** ： 修饰键 + 鼠标动作，直接执行动作，如截图、OCR、翻译、音量 / 亮度、打开软件等；
- 📺 **屏幕镜像*** ： 把窗口实时画面或局部设为置顶贴图，支持贴图所有操作；鼠标穿透后可直接操作原窗口。
> 带星号为专业版功能。

此外还有托盘常驻、全局热键（默认 `F1` 截图、`F2` 录屏、`F3` 画布、`Alt+V` 剪切板、`Alt+C` 快捷翻译）、历史记录、自定义外观，以及有趣的「SnowAir 晾衣架」Beta 插件；专业版另提供 AI 大模型接入与持续更新支持。

## 🖼️ 界面

浅色 / 深色两种主题，可跟随系统自动切换，也可手动指定；图片编辑器与快捷浮层延续同一套观感。

| 浅色主题 | 深色主题 |
| :---: | :---: |
| ![浅色主题](images/Bright.png) | ![深色主题](images/dark.png) |

| 快捷翻译 / 剪切板浮层 | 图片编辑 |
| :---: | :---: |
| ![快捷翻译浮层](images/quick-translate.png) | ![图片编辑：创作拼图 / 合并文档](images/image-editor-v0.1.33.png) |

## 📣 为什么选择 SnowAir ？

- **小**：一个 exe，5MB 级，不装服务、不写注册表，扔进 U 盘就能用
- **快**：C++ 原生实现，启动即用，热键毫秒级响应
- **轻**：闲时 CPU 占用 0%，常驻内存仅 5M，含晾衣架 10M 左右
- **离线可用**：OCR 自动回退到系统引擎，另有离线 OCR 组件与翻译语言包，断网也可用
- **干净**：无广告、无捆绑，代码开源可查
- **简洁**：现代化 UI 和直观的菜单逻辑，各种设置一目了然
- **自定义**：可自定义工具栏样式、功能、默认参数，打造自己的使用习惯

## 🧩 版本

SnowAir 分为两个版本，共享同一套使用体验与功能布局：

| 版⁠本 | 说明 | 获⁠取⁠方⁠式 |
| --- | --- | --- |
| **Lite 版** | 5MB 级超小体积、单文件免安装，覆盖截图、长截图、录屏、演示画布、贴图、识别、翻译、剪切板与图片编辑等日常功能。 | [点⁠此⁠获⁠取](https://github.com/CM-idea/SnowAir/releases) |
| **专⁠业⁠版** | 基于 Qt6 开发，在 Lite 版基础上提供更完整的专业功能（AI 大模型、屏幕镜像、超级动作等）与持续更新支持。 | [点⁠此⁠获⁠取](https://github.com/CM-idea/SnowAir/releases) |

## 📦 下载使用

以下为软件的获取、运行与扩展组件说明，详细说明见 [`Native/README.md`](Native/README.md)：

**Lite 版系统要求**：Windows 10 1809 以上 / 11，64 位；单文件免安装。

<details open>
<summary><strong>软件下载</strong></summary>
<br/>

前往 [SnowAir Releases](https://github.com/CM-idea/SnowAir/releases)，展开 **Assets** 下载 `SnowAir-Lite.exe`，双击即可运行，无需安装。

配置、语言与插件默认在 `%AppData%\SnowAir\`；在 `SnowAir-Lite.exe` 同目录放一个空 `config.json` 即可整包便携，删掉即恢复默认。截图/录屏历史与上次选区等本机状态固定放在 `%AppData%\SnowAir\local.json`，不随配置同步；剪贴板历史明文存于同目录的 `clipboard.db`，可在「功能设置 → 快捷浮窗 → 剪切板 → 内容加密」加密改存为 `local.fow`（DPAPI，绑定本机账户）。缩略图、录屏封面与剪贴板图片缓存默认在 `%LocalAppData%\SnowAir\Cache\`，可在设置中自定义。

运行日志在 `%LocalAppData%\SnowAir\Logs\`（按天一个文件，保留最近 2 天），可从「设置 → 关于 → 运行日志」打开，反馈问题时附上即可。

</details>

<details>
<summary><strong>开源范围</strong></summary>
<br/>

SnowAir Lite 本体以 Apache License 2.0 开源；运行依赖未公开定制版 Ling，该分支不随仓库发布，因此不提供从源码直接构建。

</details>

<details>
<summary><strong>离线组件</strong></summary>
<br/>

包含离线 OCR、离线翻译与 SnowAir 晾衣架等插件，按需下载、不随安装包内置：在设置中心的「插件集成」里选装，离线 OCR / 翻译再到「功能设置」启用，断网也能识别与翻译，引擎用完即释放、不长期占用内存；晾衣架在屏幕顶端提供一条常驻暂存区，用于存放截图、图片、文件、文本、颜色、便签等临时内容，点按复制、拖出分享，鼠标移开自动收起。

<br/>

| 组件 | 上游来源 |
| --- | --- |
| 离线 OCR（引擎与模型） | [lxw112190/lw.PPOCR.C](https://github.com/lxw112190/lw.PPOCR.C/releases) |
| 离线翻译引擎 | [BergamotTranslatorsSharp](https://api.nuget.org/v3-flatcontainer/bergamottranslatorsharp/0.5.1/bergamottranslatorsharp.0.5.1.nupkg) |
| 离线翻译语言包 | [Mozilla Firefox Translations](https://storage.googleapis.com/moz-fx-translations-data--303e-prod-translations-data/) |
| SnowAir 晾衣架 | [CM-idea/SnowAir-Rack](https://github.com/CM-idea/SnowAir-Rack/releases) |

</details>

<details>
<summary><strong>命令行</strong></summary>
<br/>

不带参数启动时**只挂托盘图标待命**，不会自动进入截图模式：

```text
SnowAir-Lite.exe                     # 托盘待命，默认
SnowAir-Lite.exe --reset             # 重置配置 config.json 后启动（不动截图/剪贴板历史）
SnowAir-Lite.exe --auto-quit=true    # 截完即退出
SnowAir-Lite.exe --enter=pin         # 贴图
SnowAir-Lite.exe --enter=long        # 长截图
SnowAir-Lite.exe --enter=video       # 录屏
SnowAir-Lite.exe --enter=ocr         # 文字识别
SnowAir-Lite.exe --enter=demo        # 演示画布
SnowAir-Lite.exe --enter=edit        # 图片编辑
SnowAir-Lite.exe --enter=tray        # 仅托盘，等同于默认行为
```

托盘入口：托盘图标单击，按「功能设置 → 单击托盘执行」选择截图 / 打开设置 / 无操作。

</details>

## ✨ 新特性

想了解最新版本变化？请查看 [发布说明](https://github.com/CM-idea/SnowAir/releases)。

## 🛣️ 开发规划

持续优化 Lite 版使用体验，完善 OCR / 翻译服务集成，并平稳推进专业版测试与开发。

## ❤️ 轻雪社区

SnowAir 由 [Liuyiran](https://github.com/CM-idea) 维护，欢迎通过 [Issue](https://github.com/CM-idea/SnowAir/issues) 反馈问题或提出建议。

## 🔒 隐私声明

SnowAir 是本地工具，默认不上传任何截图或文本；联网仅用于检查更新、在线 OCR / 翻译服务与插件下载。

## 🙏 特别鸣谢

感谢 [xland](https://github.com/xland) 及 [ScreenCapture](https://github.com/xland/ScreenCapture) 的开源与分享。

[![LINUX DO](https://img.shields.io/badge/LINUX%20DO-Community-1677FF?style=flat-square)](https://linux.do/)

## 📄 许可证

SnowAir Lite 以 **Apache License 2.0** 协议开源，全文见 [`LICENSE`](LICENSE)；第三方组件与上游署名见 [`NOTICE`](NOTICE)。
