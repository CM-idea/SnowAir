/* Runtime loader for the compact-fasttext tables distributed separately from
 * SnowAir.exe. The file is little-endian and starts with a 24-byte header:
 *   "SNOWLID1" (8 bytes), version (u32), payload bytes (u32),
 *   FNV-1a checksum (u32), reserved (u32).
 * Payload order is fixed by model_data.c and mirrored by
 * Native/Models/README.md. */
#include "model_data.h"
#include "include/fasttext_lid.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const float *g_pq_centroids;
const uint8_t *g_pq_codes;
const uint8_t *g_norm_codes;
const float *g_norm_centroids;
const float *g_output_weights;
const int16_t *g_hs_path_nodes;
const uint8_t *g_hs_path_codes;
const int16_t *g_hs_path_offsets;
const int32_t *g_pruneidx_keys;
const int32_t *g_pruneidx_vals;
const int32_t *g_word2int;
const char *g_word_strings;
const int32_t *g_word_offsets;
const uint8_t *g_word_types;

static uint8_t *g_model_buf;

static uint32_t read_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
        | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t fnv1a(const uint8_t *p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static int read_header(FILE *f, uint32_t *payload_bytes, uint32_t *checksum) {
    uint8_t h[24];
    if (fread(h, 1, sizeof(h), f) != sizeof(h)) return 0;
    if (memcmp(h, "SNOWLID1", 8) != 0) return 0;
    if (read_u32(h + 8) != 1u) return 0;
    if (read_u32(h + 20) != 0) return 0;
    *payload_bytes = read_u32(h + 12);
    *checksum = read_u32(h + 16);
    return *payload_bytes == FTLID_MODEL_PAYLOAD_SIZE;
}

int ftlid_model_check_file(const wchar_t *path) {
    if (!path) return 0;
    FILE *f = _wfopen(path, L"rb");
    if (!f) return 0;
    uint32_t bytes = 0, checksum = 0;
    int ok = read_header(f, &bytes, &checksum);
    if (ok) {
        if (_fseeki64(f, 0, SEEK_END) != 0 || _ftelli64(f) != (__int64)FTLID_MODEL_TOTAL_SIZE) {
            ok = 0;
        } else if (_fseeki64(f, 24, SEEK_SET) != 0) {
            ok = 0;
        }
    }
    if (ok) {
        uint8_t *buf = (uint8_t *)malloc(bytes);
        if (!buf) ok = 0;
        else {
            if (fread(buf, 1, bytes, f) != bytes || fnv1a(buf, bytes) != checksum) ok = 0;
            free(buf);
        }
    }
    fclose(f);
    return ok;
}

int ftlid_model_ready(void) {
    return g_model_buf != NULL;
}

int ftlid_model_load(const wchar_t *path) {
    if (g_model_buf) return 0;
    if (!ftlid_model_check_file(path)) return -1;
    FILE *f = _wfopen(path, L"rb");
    if (!f) return -1;
    uint32_t bytes = 0, checksum = 0;
    int ok = read_header(f, &bytes, &checksum);
    uint8_t *buf = ok ? (uint8_t *)malloc(bytes) : NULL;
    if (!buf) ok = 0;
    if (ok && (fread(buf, 1, bytes, f) != bytes || fnv1a(buf, bytes) != checksum)) ok = 0;
    fclose(f);
    if (!ok) {
        free(buf);
        return -1;
    }

    size_t off = 0;
    g_pq_centroids = (const float *)(buf + off); off += 4096u * sizeof(float);
    g_norm_centroids = (const float *)(buf + off); off += 256u * sizeof(float);
    g_output_weights = (const float *)(buf + off); off += 2816u * sizeof(float);
    g_hs_path_offsets = (const int16_t *)(buf + off); off += 177u * sizeof(int16_t);
    g_hs_path_nodes = (const int16_t *)(buf + off); off += 1855u * sizeof(int16_t);
    g_pruneidx_keys = (const int32_t *)(buf + off); off += 42765u * sizeof(int32_t);
    g_pruneidx_vals = (const int32_t *)(buf + off); off += 42765u * sizeof(int32_t);
    g_word2int = (const int32_t *)(buf + off); off += 10588u * sizeof(int32_t);
    g_word_offsets = (const int32_t *)(buf + off); off += 7235u * sizeof(int32_t);
    g_pq_codes = buf + off; off += 400000u;
    g_norm_codes = buf + off; off += 50000u;
    g_hs_path_codes = buf + off; off += 1855u;
    g_word_types = buf + off; off += 7411u;
    g_word_strings = (const char *)(buf + off); off += FTLID_WORD_STRINGS_SIZE;
    if (off != bytes) {
        free(buf);
        g_pq_centroids = NULL;
        g_norm_centroids = NULL;
        g_output_weights = NULL;
        g_hs_path_offsets = NULL;
        g_hs_path_nodes = NULL;
        g_pruneidx_keys = NULL;
        g_pruneidx_vals = NULL;
        g_word2int = NULL;
        g_word_offsets = NULL;
        g_pq_codes = NULL;
        g_norm_codes = NULL;
        g_hs_path_codes = NULL;
        g_word_types = NULL;
        g_word_strings = NULL;
        return -1;
    }
    g_model_buf = buf;
    return 0;
}
