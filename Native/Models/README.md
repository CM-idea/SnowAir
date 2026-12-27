# FastText 语种识别模型

`fasttext_lid.bin` 是 compact-fasttext 的模型数据表，由 `lid.176.ftz` 转换而来，不编入主程序。
用户下载任意一个离线翻译语言包时，程序会把该文件下载到插件目录的 `translate` 子目录，并在离线翻译需要自动判断源语言时加载它。在线翻译的源语言自动检测仍由远程服务完成。

模型来源与许可信息见根目录 `NOTICE`：

- 推理代码：compact-fasttext，MIT License
- 模型权重：Facebook fastText `lid.176.ftz`，CC-BY-SA 3.0

文件格式为 little-endian：

- 头部 24 字节：`SNOWLID1`（8 字节）、版本 `1`（u32）、负载长度 `953608`（u32）、负载 FNV-1a 校验值（u32）、保留字段 `0`（u32）。
- 负载依次为：`g_pq_centroids`（4096 个 float）、`g_norm_centroids`（256 个 float）、`g_output_weights`（2816 个 float）、`g_hs_path_offsets`（177 个 int16）、`g_hs_path_nodes`（1855 个 int16）、`g_pruneidx_keys`（42765 个 int32）、`g_pruneidx_vals`（42765 个 int32）、`g_word2int`（10588 个 int32）、`g_word_offsets`（7235 个 int32）、`g_pq_codes`（400000 字节）、`g_norm_codes`（50000 字节）、`g_hs_path_codes`（1855 字节）、`g_word_types`（7411 字节）、`g_word_strings`（48194 字节）。

运行时由 `Native/Src/Translate/FastText/model_data.c` 校验头部、长度和 FNV-1a 校验值后加载。
