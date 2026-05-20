#include "kvs_alloc.h"

#include "Mem_pool.h"
#include "kvs_config.h"
#include "kvs_log.h"

#include <stdio.h>
#include <stdlib.h>

static mp_pool_t g_kvs_pool;
static int g_kvs_pool_inited = 0;

static void kvs_pool_init_once(void) {
    if (!g_kvs_pool_inited) {
        int ret = mp_create(&g_kvs_pool, MP_MAX_ALLOC_FROM_POOL);
        if (ret != 0) {
            KVS_LOGW("mem-pool", "mp_create for kvs failed, fallback to malloc");
            g_kvs_pool_inited = -1;
            return;
        }
        g_kvs_pool_inited = 1;
    }
}

void *kvs_alloc_raw(size_t size) {
    void *p;

    if (!g_kvs_config.mem_pool) {
        p = malloc(size);
    } else {
        kvs_pool_init_once();
        if (g_kvs_pool_inited != 1) {
            p = malloc(size);
        } else {
            p = mp_calloc(&g_kvs_pool, size);
        }
    }

    if (p == NULL) {
        fprintf(stderr, "kvs_malloc: out of memory\n");
        exit(EXIT_FAILURE);
    }
    return p;
}

void kvs_alloc_raw_free(void *ptr) {
    if (ptr == NULL)
        return;

    if (!g_kvs_config.mem_pool) {
        free(ptr);
        return;
    }

    mp_free_large(&g_kvs_pool, ptr);
}

#if !defined(KVS_MEM_LEAK_HOOK)

void *kvs_malloc(size_t size) {
    return kvs_alloc_raw(size);
}

void kvs_free(void *ptr) {
    kvs_alloc_raw_free(ptr);
}

#endif /* !KVS_MEM_LEAK_HOOK */
