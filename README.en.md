<p align="center">
  <picture>
    <source media="(prefers-color-scheme: light)" srcset="./images/banner.png" />
    <img src="./images/banner.png" alt="SnowAir" />
  </picture>
</p>
<h1 align="center">
  <span>SnowAir</span>
</h1>
<p align="center">
  <span align="center">SnowAir is a lightweight productivity tool covering screenshots, scrolling capture, screen recording, presentation, whiteboard, annotation, pinning, OCR, translation, clipboard and image editing, available as a Lite edition and a more complete Professional edition.</span>
</p>
<h3 align="center">
  <a href="#-editions">Editions</a>
  <span> · </span>
  <a href="#-download-and-usage">Download and Usage</a>
  <span> · </span>
  <a href="Native/ARCHITECTURE.md">Architecture</a>
  <span> · </span>
  <a href="https://github.com/CM-idea/SnowAir/releases">Release Notes</a>
</h3>
<p align="center">
  <a href="README.md">简体中文</a>
  <span> | </span>
  <span>English</span>
</p>

<p align="center">
  <a href="https://github.com/CM-idea/SnowAir/releases"><img src="https://img.shields.io/github/v/release/CM-idea/SnowAir?label=release&style=flat-square&color=34C759" alt="Release"></a>
  <a href="https://github.com/CM-idea/SnowAir/releases"><img src="https://img.shields.io/github/downloads/CM-idea/SnowAir/total?label=downloads&style=flat-square&color=0969DA" alt="Downloads"></a>
  <a href="https://github.com/CM-idea/SnowAir/stargazers"><img src="https://img.shields.io/github/stars/CM-idea/SnowAir?label=stars&style=flat-square&color=FF8D28" alt="Stars"></a>
  <a href="https://github.com/CM-idea/SnowAir/blob/main/LICENSE"><img src="https://img.shields.io/github/license/CM-idea/SnowAir?label=license&style=flat-square&color=8250DF" alt="License"></a>
  <a href="https://github.com/CM-idea/SnowAir/releases"><img src="https://img.shields.io/badge/platform-Windows%2010%20%2F%2011-0078D6?style=flat-square" alt="Platform"></a>
</p>

## 💥 Features

From region capture and screen recording to the demo canvas, pinning, clipboard and image editing, SnowAir ships an entire toolkit for everyday needs:

- 📸 **Screenshots**: Region, fullscreen and scrolling capture with capture trail; scrolling capture stitches long pages and chats for any scenario.
- 🎬 **Screen Recording**: Record MP4 or GIF / WEBP / PNG animations, annotate while recording — great for demos and bug reports.
- 📝 **Demo Canvas**: A fullscreen whiteboard to sketch on, with solid, image or PPT backgrounds, recording and snapshot export — great for lessons and courseware.
- 📌 **Pin / Pin to Screen**: Pin a capture on screen for easy cross-monitor reference; Quick Pin also puts any file on the screen for instant use.
- 🔍 **OCR/Translation**: Recognize and translate text, including tilted and vertical text and QR codes, plus the `Alt+C` overlay and offline components.
- 🤖 **MCP Server**: Capture, recording, demo, OCR, annotation and other capabilities can be called by AI clients; local-only, with no network port opened.
- 📋 **Clipboard**: Automatically records text, images, files and colors, with categories and OCR search; press `Alt+V` to bring it up anytime.
- 🖼️ **Image Editing**: Collage and document merge with custom split layouts; merge into PDF / PPT or batch-export with adjustable quality.
- ⚡ **Super Action***: A modifier key plus a mouse action runs an action directly — capture, OCR, translation, volume / brightness, opening an app and more.
- 📺 **Screen Mirror***: Turn a window's live content or a region into an always-on-top pin that supports all pin operations; click-through lets you operate the source window inside it.

> \* Starred items are professional edition features.

Plus a resident tray, global hotkeys (default `F1` capture, `F2` recording, `F3` canvas, `Alt+V` clipboard, `Alt+C` quick translate), history, custom appearance, and the fun "SnowAir Rack" Beta plugin; the Professional edition adds AI model access and ongoing update support.

## 🖼️ Interface

Light and dark themes, switchable automatically with the system or set manually; the image editor and the Quick Translate / Clipboard panels share the same look.

| Light Theme | Dark Theme |
| :---: | :---: |
| ![Light Theme](images/Bright.png) | ![Dark Theme](images/dark.png) |

| Quick Translate / Clipboard | Image Editor |
| :---: | :---: |
| ![Quick Translate and Clipboard](images/quick-translate.png) | ![Image Editor: Collage / Merge](images/image-editor-v0.1.33.png) |

## 📣 Why SnowAir?

- **Small**: a single exe at 5 MB, no service or registry entries — runs straight from a USB drive
- **Fast**: native C++, instant startup and millisecond-level hotkey response
- **Light**: 0% CPU when idle, only 5 MB of resident memory, about 10 MB with the Rack
- **Works offline**: OCR falls back to the system engine automatically, with optional offline OCR components and translation packs — works without a connection
- **Clean**: no ads, no bundles, open-source and auditable
- **Simple**: a modern UI and intuitive menu logic, with every setting easy to find
- **Customizable**: toolbar style, features and default parameters, tuned to your own habits

## 🧩 Editions

SnowAir comes in two editions that share the same experience and feature layout:

| E&#8288;d&#8288;i&#8288;t&#8288;i&#8288;o&#8288;n | Description | H&#8288;o&#8288;w&#8288; t&#8288;o&#8288; G&#8288;e&#8288;t |
| --- | --- | --- |
| **L&#8288;i&#8288;t&#8288;e** | A 5 MB-class ultra-small, single-file portable build covering everyday features like screenshots, scrolling capture, screen recording, demo canvas, pinning, recognition, translation, clipboard and image editing. | [G&#8288;e&#8288;t&#8288; i&#8288;t][releases-link] |
| **P&#8288;r&#8288;o&#8288;f&#8288;e&#8288;s&#8288;s&#8288;i&#8288;o&#8288;n&#8288;a&#8288;l** | Built on Qt6, it offers a more complete set of professional features on top of the Lite edition (AI large models, screen mirror, super action, etc.) along with ongoing update support | [G&#8288;e&#8288;t&#8288; i&#8288;t][releases-link] |

## 📦 Download and Usage

The following covers how to obtain, run and extend the software; see [`Native/README.md`](Native/README.md) for details:

**Lite edition system requirements**: Windows 10 1809 or later / Windows 11, 64-bit; single-file and portable, no installation required.

<details open>
<summary><strong>Software Download</strong></summary>
<br/>

Go to [SnowAir Releases](https://github.com/CM-idea/SnowAir/releases), expand **Assets**, download `SnowAir-Lite.exe`, and double-click to run — no installation required.

Configuration, language and plugins live in `%AppData%\SnowAir\` by default; drop an empty `config.json` next to `SnowAir-Lite.exe` to keep the whole folder portable, and delete it to restore defaults. Capture history and the last selection are machine-local state kept in `%AppData%\SnowAir\local.json` and are not carried along. Clipboard history is stored in plain text in `clipboard.db` in the same folder; it can be encrypted into `local.fow` instead (Feature Settings → Quick Float → Clipboard → Encrypt contents; DPAPI-bound to this account and PC). Thumbnails, recording covers and clipboard images are cached under `%LocalAppData%\SnowAir\Cache\` by default and the location can be customized in Settings.

Run logs live in `%LocalAppData%\SnowAir\Logs\` (one file per day, the last 2 days kept); open them from Settings → About → Run logs and attach them when reporting an issue.

</details>


<details>
<summary><strong>Open-Source Scope</strong></summary>
<br/>

SnowAir Lite is open source under the Apache License 2.0. It depends on an unpublished customized Ling branch, which is not distributed here, so building from this repository alone is not supported.

</details>

<details>
<summary><strong>Offline Components</strong></summary>
<br/>

Includes optional plugins such as offline OCR, offline translation and the SnowAir Rack, downloaded on demand rather than bundled: install them under "Plugin Integrations" in the settings center, then enable offline OCR / translation in "Feature Settings" to recognize and translate without a connection — the engine is released as soon as it finishes and never holds memory long-term. The Rack adds a persistent staging area at the top of the screen for screenshots, images, files, text, colors, notes and other temporary items: click to copy, drag out to share, and it tucks away when the mouse leaves.

<br/>

| Component | Upstream source |
| --- | --- |
| Offline OCR (engine and models) | [lxw112190/lw.PPOCR.C](https://github.com/lxw112190/lw.PPOCR.C/releases) |
| Offline translation engine | [BergamotTranslatorsSharp](https://api.nuget.org/v3-flatcontainer/bergamottranslatorsharp/0.5.1/bergamottranslatorsharp.0.5.1.nupkg) |
| Offline translation language packs | [Mozilla Firefox Translations](https://storage.googleapis.com/moz-fx-translations-data--303e-prod-translations-data/) |
| SnowAir Rack | [CM-idea/SnowAir-Rack](https://github.com/CM-idea/SnowAir-Rack/releases) |

</details>

<details>
<summary><strong>Command Line</strong></summary>
<br/>

When launched without arguments, it **only sits in the system tray on standby** and does not automatically enter capture mode:

```text
SnowAir-Lite.exe                     # Tray standby, default
SnowAir-Lite.exe --reset             # Reset config.json, then start (screenshots / clipboard history untouched)
SnowAir-Lite.exe --auto-quit=true    # Quit right after capturing
SnowAir-Lite.exe --enter=pin         # Pin
SnowAir-Lite.exe --enter=long        # Scrolling capture
SnowAir-Lite.exe --enter=video       # Screen recording
SnowAir-Lite.exe --enter=ocr         # Text recognition
SnowAir-Lite.exe --enter=demo        # Presentation canvas
SnowAir-Lite.exe --enter=edit        # Image editor
SnowAir-Lite.exe --enter=tray        # Tray only, same as default behavior
```

Tray entry: click the tray icon, and choose Capture / Open Settings / None under "Feature Settings → Tray click action".

</details>

## ✨ What's New

Want to know what changed in the latest version? Check the [Release Notes](https://github.com/CM-idea/SnowAir/releases).

## 🛣️ Roadmap

Keep improving the Lite edition experience, refine OCR / translation service integration, and steadily advance Professional edition testing and development.

## ❤️ SnowAir Community

SnowAir is maintained by [Liuyiran](https://github.com/CM-idea). Feel free to report issues or share suggestions via [Issues](https://github.com/CM-idea/SnowAir/issues).

## 🔒 Privacy Statement

SnowAir is a local tool and does not upload any screenshots or text by default; network access is used only for checking updates, online OCR / translation services, and plugin downloads.

## 🙏 Special Thanks

Thanks to [xland](https://github.com/xland) and [ScreenCapture](https://github.com/xland/ScreenCapture) for their open source and sharing.

[![LINUX DO](https://img.shields.io/badge/LINUX%20DO-Community-1677FF?style=flat-square)](https://linux.do/)

## 📄 License

SnowAir Lite is open source under the **Apache License 2.0**; see [`LICENSE`](LICENSE) for the full text, and [`NOTICE`](NOTICE) for third-party components and upstream attributions.

[releases-link]: https://github.com/CM-idea/SnowAir/releases
[issues-link]: https://github.com/CM-idea/SnowAir/issues
