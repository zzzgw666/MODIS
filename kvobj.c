#include "kvobj.h"

#include "kvs_alloc.h"

kvs_str_t *kvobj_str(kvobj_t *v)
{
	if (v == NULL)
		return NULL;
	return v->str;
}

long long kvobj_expire(const kvobj_t *v)
{
	if (v == NULL)
		return 0;
	return v->expire;
}

kvobj_t *kvobj_new(kvs_str_t *str, long long expire)
{
	kvobj_t *v = (kvobj_t *)kvs_malloc(sizeof(kvobj_t));
	if (v == NULL)
		return NULL;
	v->str = str;
	v->expire = expire;
	return v;
}

kvobj_t *kvobj_new_copy(const char *string, int length, long long expire)
{
	kvs_str_t *s = kvs_str_new_copy(string, length);
	if (s == NULL)
		return NULL;
	kvobj_t *v = kvobj_new(s, expire);
	if (v == NULL) {
		kvs_str_free(s);
		return NULL;
	}
	return v;
}

void kvs_free_kv_val(kv_val_t *v)
{
	if (v == NULL)
		return;
	if (v->str)
		kvs_str_free(v->str);
	kvs_free(v);
}
