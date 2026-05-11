#ifndef KVOBJ_H
#define KVOBJ_H

#include "kvs_str.h"

typedef struct kvobj_s {
	kvs_str_t *str;
	long long expire;
} kvobj_t;

/* kv_key_t / kv_val_t：仅用于「持久存在于索引结构里的槽位」成员（见下方 struct）。
 * 协议 token、API 入参、kvs_str_new_copy 返回值等流程中的量一律用 kvs_str_t*，勿写 kv_*。 */
typedef kvs_str_t kv_key_t;
typedef kvobj_t kv_val_t;

kvs_str_t *kvobj_str(kvobj_t *v);
long long kvobj_expire(const kvobj_t *v);

kvobj_t *kvobj_new(kvs_str_t *str, long long expire);
kvobj_t *kvobj_new_copy(const char *string, int length, long long expire);

void kvs_free_kv_val(kv_val_t *v);

#endif /* KVOBJ_H */
