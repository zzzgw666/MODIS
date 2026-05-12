#include "kvs_vector.h"

#include "kvs_alloc.h"

#include <string.h>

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

int kvs_vector_parse_blob(const kvs_str_t *blob, float **out_vec) {
	if (blob == NULL || out_vec == NULL)
		return -1;

	*out_vec = NULL;
	if (blob->buf == NULL || blob->len != KVS_VECTOR_BYTES)
		return -1;
	if (blob->len % (int)sizeof(float) != 0)
		return -1;
	if (blob->len / (int)sizeof(float) != KVS_VECTOR_DIM)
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
