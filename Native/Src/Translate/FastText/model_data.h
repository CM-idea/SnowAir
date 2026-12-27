/* Model tables for compact-fasttext (lid.176.ftz).
 * SnowAir loads these tables at runtime from the model file distributed with
 * offline language packs; they are not compiled into the executable. */
#ifndef MODEL_DATA_H
#define MODEL_DATA_H

#include <stdint.h>

#define FTLID_DIM 16
#define FTLID_BUCKET 2000000
#define FTLID_MINN 2
#define FTLID_MAXN 4
#define FTLID_NUM_LABELS 176
#define FTLID_NWORDS 7235
#define FTLID_DICT_SIZE 7411
#define FTLID_PRUNEIDX_SIZE 42765
#define FTLID_WORD2INT_SIZE 10588
#define FTLID_HS_MAX_PATH 15
#define FTLID_HS_TOTAL_PATH 1855

#define FTLID_PQ_NSUBQ 8
#define FTLID_PQ_DSUB 2
#define FTLID_PQ_LASTDSUB 2
#define FTLID_PQ_KSUB 256
#define FTLID_PQ_NUM_VECTORS 50000
#define FTLID_PQ_QNORM 1

#define FTLID_WORD_STRINGS_SIZE 48194u
#define FTLID_MODEL_PAYLOAD_SIZE 953608u
#define FTLID_MODEL_TOTAL_SIZE (24u + FTLID_MODEL_PAYLOAD_SIZE)

extern const float *g_pq_centroids;
extern const uint8_t *g_pq_codes;
extern const uint8_t *g_norm_codes;
extern const float *g_norm_centroids;

/* Labels stay static: this table is tiny and carries no model weights. */
extern const char *const g_labels[176];

extern const float *g_output_weights;
extern const int16_t *g_hs_path_nodes;
extern const uint8_t *g_hs_path_codes;
extern const int16_t *g_hs_path_offsets;
extern const int32_t *g_pruneidx_keys;
extern const int32_t *g_pruneidx_vals;
extern const int32_t *g_word2int;
extern const char *g_word_strings;
extern const int32_t *g_word_offsets;
extern const uint8_t *g_word_types;

#endif /* MODEL_DATA_H */
