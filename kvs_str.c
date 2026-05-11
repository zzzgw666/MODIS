#include "kvs_str.h"

#include <stddef.h>
#include <string.h>
#include <strings.h>

extern void *kvs_malloc(size_t size);
extern void kvs_free(void *ptr);

kvs_str_t *kvs_str_new_copy(const char *string, int length)
{
	if (string == NULL)
		return NULL;
	if (length <= 0)
		return NULL;

	kvs_str_t *res = (kvs_str_t *)kvs_malloc(sizeof(kvs_str_t));
	if (!res)
		return NULL;

	res->buf = (char *)kvs_malloc((size_t)length);
	if (!res->buf) {
		kvs_free(res);
		return NULL;
	}

	res->len = length;
	strncpy(res->buf, string, (size_t)length);
	return res;
}

void kvs_str_free(kvs_str_t *m)
{
	if (!m)
		return;
	if (m->buf)
		kvs_free(m->buf);
	kvs_free(m);
}

const char *kvs_str_ptr(const kvs_str_t *mb)
{
	return (const char *)mb->buf;
}

int kvs_str_len(const kvs_str_t *mb)
{
	return mb->len;
}

int kvs_str_cmp(const kvs_str_t *a, const kvs_str_t *b)
{
	if (a == NULL || b == NULL) {
		return -2;
	}

	int lengtha = a->len;
	int lengthb = b->len;

	size_t len_a = (lengtha < 0) ? 0 : (size_t)lengtha;
	size_t len_b = (lengthb < 0) ? 0 : (size_t)lengthb;
	size_t compare_len = (len_a <= len_b) ? len_a : len_b;

	int res = strncmp(a->buf, b->buf, compare_len);
	if (res == 0) {
		if (lengtha < lengthb)
			res = -1;
		else if (lengtha > lengthb)
			res = 1;
		else
			res = 0;
	}

	return res;
}

int kvs_str_casecmp(const kvs_str_t *a, const kvs_str_t *b)
{
	if (a == NULL || b == NULL || a->buf == NULL || b->buf == NULL)
		return -2;
	int lengtha = a->len;
	int lengthb = b->len;
	size_t len_a = (lengtha < 0) ? 0 : (size_t)lengtha;
	size_t len_b = (lengthb < 0) ? 0 : (size_t)lengthb;
	size_t compare_len = (len_a <= len_b) ? len_a : len_b;
	int res = strncasecmp(a->buf, b->buf, compare_len);
	if (res != 0)
		return res;
	if (lengtha < lengthb)
		return -1;
	if (lengtha > lengthb)
		return 1;
	return 0;
}
