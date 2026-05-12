#include "kvs_vector.h"

#include "kvs_alloc.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

static int kvs_vector_blob_valid(const kvs_str_t *blob) {
	if (blob == NULL || blob->buf == NULL || blob->len != KVS_VECTOR_BYTES)
		return 0;
	if (blob->len % (int)sizeof(float) != 0)
		return 0;
	if (blob->len / (int)sizeof(float) != KVS_VECTOR_DIM)
		return 0;
	return 1;
}

static float kvs_vector_cosine_similarity_f32(const float *a, const float *b, size_t dim) {
	double dot = 0.0, na = 0.0, nb = 0.0;

	for (size_t i = 0; i < dim; i++) {
		double x = (double)a[i];
		double y = (double)b[i];
		dot += x * y;
		na += x * x;
		nb += y * y;
	}
	if (na <= 0.0 || nb <= 0.0)
		return 0.0f;
	return (float)(dot / (sqrt(na) * sqrt(nb)));
}

void kvs_vector_collect_init(kvs_vector_collect_t *collect) {
	if (collect == NULL)
		return;
	collect->head = NULL;
}

void kvs_vector_collect_destroy(kvs_vector_collect_t *collect) {
	if (collect == NULL)
		return;

	kvs_vector_node_t *node = collect->head;
	while (node != NULL) {
		kvs_vector_node_t *next = node->next;
		kvs_free(node->vector);
		kvs_free(node);
		node = next;
	}
	collect->head = NULL;
}

int kvs_vector_decode_blob(const kvs_str_t *blob, float *out_vec) {
	if (out_vec == NULL || !kvs_vector_blob_valid(blob))
		return -1;

	memcpy(out_vec, blob->buf, (size_t)KVS_VECTOR_BYTES);
	return 0;
}

int kvs_vector_parse_blob(const kvs_str_t *blob, float **out_vec) {
	if (blob == NULL || out_vec == NULL)
		return -1;

	*out_vec = NULL;
	if (!kvs_vector_blob_valid(blob))
		return -1;

	float *vec = (float *)kvs_malloc((size_t)KVS_VECTOR_DIM * sizeof(float));
	if (vec == NULL)
		return -1;

	memcpy(vec, blob->buf, (size_t)KVS_VECTOR_BYTES);
	*out_vec = vec;
	return 0;
}

int kvs_vector_collect_push(kvs_vector_collect_t *collect, float *vector,
	kvs_str_t *key, kvs_str_t *value) {
	if (collect == NULL || vector == NULL || key == NULL || value == NULL)
		return -1;

	kvs_vector_node_t *node = (kvs_vector_node_t *)kvs_malloc(sizeof(kvs_vector_node_t));
	if (node == NULL)
		return -1;

	node->vector = vector;
	node->key = key;
	node->value = value;
	node->next = collect->head;
	collect->head = node;
	return 0;
}

int kvs_vector_collect_best_match(const kvs_vector_collect_t *collect, const float *query,
	float *out_score, kvs_vector_node_t **out_node) {
	if (collect == NULL || query == NULL || out_score == NULL || out_node == NULL)
		return -1;

	kvs_vector_node_t *best = NULL;
	float best_score = 0.0f;
	int found = 0;

	for (kvs_vector_node_t *node = collect->head; node != NULL; node = node->next) {
		if (node->vector == NULL)
			continue;
		float score = kvs_vector_cosine_similarity_f32(query, node->vector, KVS_VECTOR_DIM);
		if (!found || score > best_score) {
			best = node;
			best_score = score;
			found = 1;
		}
	}

	if (!found)
		return -1;

	*out_score = best_score;
	*out_node = best;
	return 0;
}
