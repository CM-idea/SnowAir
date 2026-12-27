#include "fasttext_ngram.h"
#include "fasttext_utf8.h"
#include "model_data.h"
#include <string.h>

/* FNV-1a 32-bit hash with FastText's sign-extension quirk. */
uint32_t ftlid_hash(const char *data, int32_t len) {
    uint32_t h = 2166136261u;
    for (int32_t i = 0; i < len; i++) {
        /* FastText: h = h ^ uint32_t(int8_t(str[i])) */
        h ^= (uint32_t)(int8_t)data[i];
        h *= 16777619u;
    }
    return h;
}

/* Binary search in sorted pruning index.
 * Returns the pruned offset, or -1 if not found. */
static int32_t pruneidx_lookup(int32_t bucket_id) {
    int32_t lo = 0;
    int32_t hi = FTLID_PRUNEIDX_SIZE - 1;
    while (lo <= hi) {
        int32_t mid = lo + (hi - lo) / 2;
        int32_t key = g_pruneidx_keys[mid];
        if (key == bucket_id) {
            return g_pruneidx_vals[mid];
        } else if (key < bucket_id) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return -1;
}

/* Look up a token in the dictionary word hash table.
 * Returns the entry index (>=0) if found, or -1 if not. */
static int32_t dict_find(const char *word, int32_t word_len, uint32_t h) {
    int32_t id = (int32_t)(h % (uint32_t)FTLID_WORD2INT_SIZE);
    while (g_word2int[id] != -1) {
        int32_t entry_idx = g_word2int[id];
        /* Only compare word-type entries */
        if (g_word_types[entry_idx] == 0 && entry_idx < FTLID_NWORDS) {
            const char *stored = &g_word_strings[g_word_offsets[entry_idx]];
            int32_t stored_len = (int32_t)strlen(stored);
            if (stored_len == word_len && memcmp(stored, word, word_len) == 0) {
                return entry_idx;
            }
        }
        id = (id + 1) % FTLID_WORD2INT_SIZE;
    }
    return -1;
}

/* Add a hash to the output, applying pruning index lookup. */
static inline int32_t push_hash(int32_t bucket_id, int32_t *out, int32_t count, int32_t max) {
    if (count >= max) return count;
    int32_t pruned = pruneidx_lookup(bucket_id);
    if (pruned >= 0) {
        out[count++] = FTLID_NWORDS + pruned;
    }
    return count;
}

/* Compute character n-gram hashes for a single wrapped word (with BOW/EOW).
 * word: the token bytes (without BOW/EOW markers)
 * word_len: length of the token in bytes
 * out: output hash array
 * count: current count in output array
 * max: maximum size of output array
 * Returns updated count. */
static int32_t compute_subwords(const char *word, int32_t word_len,
                                 int32_t *out, int32_t count, int32_t max) {
    /* Build wrapped word: "<" + word + ">" */
    char buf[512];
    int32_t buf_len = word_len + 2;
    if (buf_len > (int32_t)sizeof(buf)) {
        buf_len = (int32_t)sizeof(buf);
        word_len = buf_len - 2;
    }
    buf[0] = '<';
    memcpy(buf + 1, word, word_len);
    buf[word_len + 1] = '>';

    /* Extract character n-grams (Unicode-aware).
     * Outer loop iterates over character start positions.
     * Inner loop collects n characters (n from minn to maxn). */
    for (int32_t i = 0; i < buf_len; i++) {
        if (ftlid_is_utf8_cont((uint8_t)buf[i])) {
            continue; /* skip continuation bytes */
        }

        /* j tracks byte position, n tracks character count */
        int32_t j = i;
        for (int32_t n = 1; j < buf_len && n <= FTLID_MAXN; n++) {
            /* Advance j past the current character */
            j += ftlid_utf8_char_len((uint8_t)buf[j]);
            /* Advance past any continuation bytes (safety) */
            while (j < buf_len && ftlid_is_utf8_cont((uint8_t)buf[j])) {
                j++;
            }

            if (n >= FTLID_MINN) {
                /* Skip single-char n-grams at BOW/EOW positions */
                if (n == 1 && (i == 0 || j == buf_len)) {
                    continue;
                }
                uint32_t h = ftlid_hash(buf + i, j - i);
                int32_t bucket = (int32_t)(h % (uint32_t)FTLID_BUCKET);
                count = push_hash(bucket, out, count, max);
                if (count >= max) return count;
            }
        }
    }

    return count;
}

int32_t ftlid_extract_features(const char *text, int32_t text_len,
                                int32_t *out_hashes, int32_t max_hashes) {
    int32_t count = 0;
    int32_t pos = 0;

    while (pos < text_len && count < max_hashes) {
        /* Skip whitespace */
        while (pos < text_len) {
            char c = text[pos];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
                c == '\v' || c == '\f' || c == '\0') {
                pos++;
            } else {
                break;
            }
        }
        if (pos >= text_len) break;

        /* Find end of token */
        int32_t tok_start = pos;
        while (pos < text_len) {
            char c = text[pos];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
                c == '\v' || c == '\f' || c == '\0') {
                break;
            }
            pos++;
        }
        int32_t tok_len = pos - tok_start;
        if (tok_len == 0) continue;

        const char *token = text + tok_start;

        /* Look up token in dictionary */
        uint32_t h = ftlid_hash(token, tok_len);
        int32_t wid = dict_find(token, tok_len, h);

        if (wid >= 0) {
            /* In-vocab word: add word's own embedding index */
            if (count < max_hashes) {
                out_hashes[count++] = wid;
            }
        }

        /* Always compute subword features (for both in-vocab and OOV) */
        count = compute_subwords(token, tok_len, out_hashes, count, max_hashes);
    }

    return count;
}
