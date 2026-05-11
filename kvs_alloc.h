#ifndef KVS_ALLOC_H
#define KVS_ALLOC_H

#include <stddef.h>

void *kvs_malloc(size_t size);
void kvs_free(void *ptr);

#endif
