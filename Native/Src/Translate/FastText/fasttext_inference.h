#ifndef FASTTEXT_INFERENCE_H
#define FASTTEXT_INFERENCE_H

#include <stdint.h>

/* Decode a PQ-encoded embedding vector and add it (scaled by alpha)
 * to the output vector. */
void ftlid_pq_add_vector(float *out, int32_t row_index, float alpha);

/* Compute the dot product of hidden with output weights row i. */
float ftlid_dot_output(const float *hidden, int32_t row);

/* Compute hierarchical softmax probability for a single label. */
float ftlid_hs_probability(const float *hidden, int32_t label);

#endif /* FASTTEXT_INFERENCE_H */
