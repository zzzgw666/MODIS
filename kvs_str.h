#ifndef KVS_STR_H
#define KVS_STR_H

typedef struct kvs_str_s {
	char *buf;
	int len;
} kvs_str_t;

const char *kvs_str_ptr(const kvs_str_t *s);
int kvs_str_len(const kvs_str_t *s);

kvs_str_t *kvs_str_new_copy(const char *str, int len);
void kvs_str_free(kvs_str_t *s);

int kvs_str_cmp(const kvs_str_t *a, const kvs_str_t *b);
int kvs_str_casecmp(const kvs_str_t *a, const kvs_str_t *b);

#endif
