#include "kvs_alloc.h"

#include "Mem_pool.h"
#include "kvs_config.h"
#include "kvs_log.h"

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

void *kvs_malloc(size_t size) {
    if (!g_kvs_config.mem_pool) {
        return malloc(size);
    }

    kvs_pool_init_once();

    if (g_kvs_pool_inited != 1) {
        return malloc(size);
    }
    return mp_calloc(&g_kvs_pool, size);
}

void kvs_free(void *ptr) {
    if (ptr == NULL)
        return;

    if (!g_kvs_config.mem_pool) {
        free(ptr);
        return;
    }

    mp_free_large(&g_kvs_pool, ptr);
}
