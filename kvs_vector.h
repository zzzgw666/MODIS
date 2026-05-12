#ifndef KVS_VECTOR_H
#define KVS_VECTOR_H

#include "kvs_str.h"

#define KVS_VECTOR_DIM 512
#define KVS_VECTOR_BYTES (KVS_VECTOR_DIM * (int)sizeof(float))

typedef struct kvs_vector_node_s {
	float *vector;
	kvs_str_t *key;
	kvs_str_t *value;
	struct kvs_vector_node_s *next;
} kvs_vector_node_t;

typedef struct kvs_vector_collect_s {
	kvs_vector_node_t *head;
} kvs_vector_collect_t;

void kvs_vector_collect_init(kvs_vector_collect_t *collect);
void kvs_vector_collect_destroy(kvs_vector_collect_t *collect);

int kvs_vector_parse_blob(const kvs_str_t *blob, float **out_vec);
int kvs_vector_decode_blob(const kvs_str_t *blob, float *out_vec);
int kvs_vector_collect_push(kvs_vector_collect_t *collect, float *vector,
	kvs_str_t *key, kvs_str_t *value);
int kvs_vector_collect_best_match(const kvs_vector_collect_t *collect, const float *query,
	float *out_score, kvs_vector_node_t **out_node);

#endif
