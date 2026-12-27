# compat-fasttext

Compact FastText — a pure C reimplementation of Facebook's [FastText](https://github.com/facebookresearch/fastText) language identification model. The inference code has no dependencies. In SnowAir, the model weights from [lid.176.ftz](https://fasttext.cc/docs/en/language-identification.html) are not compiled into the executable; `model_data.c` loads them from the file distributed with offline language packs.

Detects **176 languages** using product-quantized embeddings with hierarchical softmax.

## Features

- Pure C11, no C++ dependency
- Model tables are loaded on demand from `Native/Models/fasttext_lid.bin`
- Offline language packs carry the model; the main executable only retains the inference code
- Builds with CMake or Swift Package Manager
- Compiles to WebAssembly with Emscripten
- **100% agreement** with the official FastText Python library (tested on 3000 Tatoeba sentences)

## Build

**CMake:**
```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make
```

**Swift Package Manager:**
```bash
swift build
```

## Usage

```c
#include "fasttext_lid.h"

FTLIDResult result;
ftlid_detect("Bonjour le monde", -1, &result);
// result.languages[0].lang_code == "fr"
// result.languages[0].probability == 0.99
```

## API

```c
// Detect language of UTF-8 text. Returns 0 on success.
int ftlid_detect(const char *utf8_text, int32_t text_length, FTLIDResult *result);

// Number of supported languages (176).
int32_t ftlid_num_languages(void);

// Language code by index.
const char *ftlid_language_code(int32_t index);
```

`FTLIDResult` contains up to 3 language predictions, each with a language code, probability (0.0-1.0), and percentage (0-100).

## Architecture

Character n-grams (2-4) are hashed with FNV-1a into buckets, looked up in a product-quantized embedding table (8 subquantizers, dim=16), averaged into a hidden vector, then classified via hierarchical softmax over a Huffman tree of 176 language labels.

## License

- **Inference code**: MIT License — see [LICENSE](LICENSE)
- **Model weights**: CC-BY-SA-3.0 — see [LICENSE-MODEL](LICENSE-MODEL)

Based on Facebook's FastText: https://github.com/facebookresearch/fastText
Model: https://fasttext.cc/docs/en/language-identification.html
