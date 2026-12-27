#ifndef FASTTEXT_NGRAM_H
#define FASTTEXT_NGRAM_H

#include <stdint.h>

/* FNV-1a 32-bit hash matching FastText's implementation.
 * Uses sign-extension for bytes >= 0x80 (critical for non-ASCII). */
uint32_t ftlid_hash(const char *data, int32_t len);

/* Maximum number of hash indices that can be generated from one input.
 * Sized for up to 4096 bytes of input text. */
#define FTLID_MAX_HASHES 16384

/* Extract character n-gram hashes from the input text.
 * Tokenizes by whitespace, wraps each token with BOW/EOW markers,
 * extracts character n-grams, and hashes them.
 *
 * text: UTF-8 input text
 * text_len: length in bytes
 * out_hashes: output array of feature indices (word index or nwords + pruned bucket)
 * max_hashes: size of out_hashes array
 *
 * Returns the number of hashes written. */
int32_t ftlid_extract_features(const char *text, int32_t text_len,
                                int32_t *out_hashes, int32_t max_hashes);

#endif /* FASTTEXT_NGRAM_H */
