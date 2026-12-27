#include "fasttext_inference.h"
#include "fasttext_ngram.h"
#include "model_data.h"
#include "include/fasttext_lid.h"
#include <math.h>
#include <string.h>

void ftlid_pq_add_vector(float *out, int32_t row_index, float alpha) {
    float norm = 1.0f;
#if FTLID_PQ_QNORM
    {
        uint8_t nc = g_norm_codes[row_index];
        norm = g_norm_centroids[nc];
    }
#endif

    float scaled_alpha = alpha * norm;
    const uint8_t *code = g_pq_codes + row_index * FTLID_PQ_NSUBQ;

    for (int32_t m = 0; m < FTLID_PQ_NSUBQ; m++) {
        int32_t d = (m == FTLID_PQ_NSUBQ - 1) ? FTLID_PQ_LASTDSUB : FTLID_PQ_DSUB;
        const float *centroid;
        if (m == FTLID_PQ_NSUBQ - 1) {
            centroid = g_pq_centroids + m * FTLID_PQ_KSUB * FTLID_PQ_DSUB + code[m] * FTLID_PQ_LASTDSUB;
        } else {
            centroid = g_pq_centroids + (m * FTLID_PQ_KSUB + code[m]) * FTLID_PQ_DSUB;
        }
        for (int32_t j = 0; j < d; j++) {
            out[m * FTLID_PQ_DSUB + j] += scaled_alpha * centroid[j];
        }
    }
}

float ftlid_dot_output(const float *hidden, int32_t row) {
    float dot = 0.0f;
    const float *w = g_output_weights + row * FTLID_DIM;
    for (int32_t j = 0; j < FTLID_DIM; j++) {
        dot += w[j] * hidden[j];
    }
    return dot;
}

static float sigmoid(float x) {
    if (x > 30.0f) return 1.0f;
    if (x < -30.0f) return 0.0f;
    return 1.0f / (1.0f + expf(-x));
}

float ftlid_hs_probability(const float *hidden, int32_t label) {
    int32_t start = g_hs_path_offsets[label];
    int32_t end = g_hs_path_offsets[label + 1];
    float log_prob = 0.0f;

    for (int32_t i = start; i < end; i++) {
        int32_t node = g_hs_path_nodes[i];
        int32_t code = g_hs_path_codes[i];
        float f = ftlid_dot_output(hidden, node);
        float s = sigmoid(f);
        if (code) {
            /* Left child: probability = (1 - sigmoid) */
            log_prob += logf(1.0f - s + 1e-15f);
        } else {
            /* Right child: probability = sigmoid */
            log_prob += logf(s + 1e-15f);
        }
    }

    return expf(log_prob);
}

int ftlid_detect(const char *utf8_text, int32_t text_length, FTLIDResult *result) {
    if (!utf8_text || !result) return -1;
    if (!ftlid_model_ready()) return -1;

    if (text_length < 0) {
        text_length = (int32_t)strlen(utf8_text);
    }
    if (text_length == 0) return -1;

    if (text_length > 4096) {
        text_length = 4096;
    }

    memset(result, 0, sizeof(FTLIDResult));

    /* Extract feature hashes */
    int32_t hashes[FTLID_MAX_HASHES];
    int32_t num_hashes = ftlid_extract_features(utf8_text, text_length,
                                                 hashes, FTLID_MAX_HASHES);

    /* Add EOS token (</s> = word_id 0) to match FastText's predict behavior */
    if (num_hashes < FTLID_MAX_HASHES) {
        hashes[num_hashes++] = 0;
    }

    if (num_hashes == 0) return -1;

    /* Compute hidden layer: average of all embedding vectors */
    float hidden[FTLID_DIM];
    memset(hidden, 0, sizeof(hidden));

    float alpha = 1.0f / (float)num_hashes;
    for (int32_t i = 0; i < num_hashes; i++) {
        int32_t idx = hashes[i];
        if (idx >= 0 && idx < FTLID_PQ_NUM_VECTORS) {
            ftlid_pq_add_vector(hidden, idx, alpha);
        }
    }

    /* Compute hierarchical softmax probabilities for all labels */
    int32_t top_idx[FTLID_MAX_RESULTS] = {-1, -1, -1};
    float top_prob[FTLID_MAX_RESULTS] = {-1.0f, -1.0f, -1.0f};

    for (int32_t i = 0; i < FTLID_NUM_LABELS; i++) {
        float p = ftlid_hs_probability(hidden, i);

        for (int32_t k = 0; k < FTLID_MAX_RESULTS; k++) {
            if (p > top_prob[k]) {
                for (int32_t s = FTLID_MAX_RESULTS - 1; s > k; s--) {
                    top_idx[s] = top_idx[s - 1];
                    top_prob[s] = top_prob[s - 1];
                }
                top_idx[k] = i;
                top_prob[k] = p;
                break;
            }
        }
    }

    /* Fill result */
    int32_t num_results = 0;
    for (int32_t k = 0; k < FTLID_MAX_RESULTS; k++) {
        if (top_idx[k] >= 0 && top_prob[k] > 0.0f) {
            result->languages[num_results].lang_code = g_labels[top_idx[k]];
            result->languages[num_results].probability = top_prob[k];
            result->languages[num_results].percent = (int32_t)(top_prob[k] * 100.0f + 0.5f);
            num_results++;
        }
    }
    result->num_languages = num_results;
    result->is_reliable = (num_results > 0 && top_prob[0] > 0.5f) ? 1 : 0;

    return 0;
}

int32_t ftlid_num_languages(void) {
    return FTLID_NUM_LABELS;
}

const char *ftlid_language_code(int32_t index) {
    if (index < 0 || index >= FTLID_NUM_LABELS) return 0;
    return g_labels[index];
}
