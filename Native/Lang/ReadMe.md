# 语言包

1. 从 [`Native/Lang`](https://github.com/CM-idea/SnowAir/tree/main/Native/Lang) 下载需要的语言文件（文件名格式为 `显示名.语言代码.json`，例如 `简体中文.zh-CN.json`、`Русский.ru-RU.json`）。
2. 将语言文件放到以下任一目录：
   - `SnowAir.exe` 同目录下的 `Lang\` 文件夹（优先；该目录存在时不再读取下面那个目录）
   - `%AppData%\SnowAir\Lang\`
3. 重启 SnowAir，在「设置 → 外观 → 软件语言」中选择对应语言。

注意：

- 同一种语言只放一个文件，不要修改文件名中的语言代码。
- 缺少的文案会自动回退到内置英文。
- 简体中文与英文已内置，无需额外下载。

------

# Language Packs

1. Download the language file you need from [`Native/Lang`](https://github.com/CM-idea/SnowAir/tree/main/Native/Lang). File names follow the format `DisplayName.LanguageCode.json`, for example `简体中文.zh-CN.json` or `Русский.ru-RU.json`.
2. Place the file in either directory:
   - `Lang\` next to `SnowAir.exe` (preferred; when this folder exists, the AppData folder below is not read)
   - `%AppData%\SnowAir\Lang\`
3. Restart SnowAir and select the language in **Settings → Appearance → Software Language**.

Notes:

- Keep only one file per language, and do not change the language code in the file name.
- Missing strings fall back to the built-in English text.
- Simplified Chinese and English are built in and need no extra download.
