#ifndef FASTTEXT_LID_H
#define FASTTEXT_LID_H

#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FTLID_MAX_RESULTS 3

typedef struct {
    const char *lang_code;   /* ISO 639 code, points to static storage */
    float probability;       /* 0.0 to 1.0 */
    int32_t percent;         /* 0 to 100 */
} FTLIDLanguage;

typedef struct {
    FTLIDLanguage languages[FTLID_MAX_RESULTS];
    int32_t num_languages;   /* number of valid entries in languages[] */
    int8_t is_reliable;      /* 1 if top prediction confidence > 0.5 */
} FTLIDResult;

/*
 * Detect the language of UTF-8 text.
 *
 * utf8_text: pointer to UTF-8 encoded text
 * text_length: length in bytes (or -1 for null-terminated)
 * result: output struct filled with top-3 language predictions
 *
 * Returns 0 on success, -1 on error (null input or empty text).
 */
int ftlid_detect(const char *utf8_text, int32_t text_length, FTLIDResult *result);

/* Returns the number of supported languages. */
int32_t ftlid_num_languages(void);

/* Returns the ISO 639 code for the given language index. */
const char *ftlid_language_code(int32_t index);

/*
 * Load the model tables distributed with an offline language pack.
 * path is the packed lid.176.ftz model file. Returns 0 on success.
 */
int ftlid_model_load(const wchar_t *path);

/* Validate a model file without loading or modifying the active model. */
int ftlid_model_check_file(const wchar_t *path);

/* Returns 1 after ftlid_model_load has succeeded, otherwise 0. */
int ftlid_model_ready(void);

#ifdef __cplusplus
}
#endif

#endif /* FASTTEXT_LID_H */
