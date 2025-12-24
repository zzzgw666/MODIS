#include"Mem_pool.h"



int mp_create(mp_pool_t* pool, size_t size) {

    if (!pool || size <= 0)
        return -1;

    //小块儿先分配一页内存
    pool->max = (size < MP_MAX_ALLOC_FROM_POOL) ? size : MP_MAX_ALLOC_FROM_POOL;

    void* mem = malloc(size);
    if (mem == NULL)
        return -1;

    struct mp_node_s* node = (struct mp_node_s*)mem;

    node->last = (char*)mem + sizeof(struct mp_node_s);

    node->end = (char*)mem + size;
    node->next = NULL;
    pool->head = node;

    //大块儿先不管
    pool->large = NULL;

    return 0;
}

void mp_reset_pool(mp_pool_t* pool) {

    mp_node_t* h;
    mp_large_t* l;

    for (l = pool->large; l; l = l->next) {
        if (l->alloc) {
            free(l->alloc);
        }
    }

    pool->large = NULL;

    for (h = pool->head; h; h = h->next) {
        h->last = (unsigned char*)h + sizeof(struct mp_node_s);
    }
}

void mp_destory(mp_pool_t* pool) {

    if (!pool)
        return;
    while (pool->large) {
        struct mp_large_s* tmp;
        tmp = pool->large;
        pool->large = pool->large->next;
        free(tmp->alloc);
        free(tmp);
    }

    while (pool->head) {
        mp_node_t* tmp = pool->head;
        pool->head = pool->head->next;
        free(tmp);
    }
    pool->head = NULL;
}

//给小块儿内存分配一个整页的节点
void* mp_alloc_node(mp_pool_t* pool, size_t size) {
    struct mp_node_s* h = pool->head;

    //计算出之前分配的页的大小
    size_t psize = (size_t)(h->end - (unsigned char*)h);

    void* mem = malloc(psize);
    if (mem == NULL)
        return NULL;

    struct mp_node_s* node = (struct mp_node_s*)mem;

    //算出这次分配出去size大小的块儿的内存的起始位置
    unsigned char* start = (char*)mem + sizeof(struct mp_node_s);

    //分配出去size后last的位置更新
    node->last = (char*)mem + sizeof(struct mp_node_s) + size;

    node->end = (char*)mem + psize;

    node->next = pool->head;
    pool->head = node;
    return start;
}

void* mp_alloc_large(mp_pool_t* pool, size_t size) {

    if (!pool) {
        return NULL;
    }
    void* ptr = malloc(size);

    if (ptr == NULL)
        return NULL;

    mp_large_t* l;
    for (l = pool->large; l; l = l->next) {
        if (l->alloc == NULL) {
            l->alloc = ptr;
            return ptr;
        }
    }

    l = (mp_large_t*)malloc(sizeof(mp_large_t));

    if (l == NULL) {
        free(ptr);
        return NULL;
    }

    l->alloc = ptr;
    l->next = pool->large;
    pool->large = l;
    return ptr;
}

void* mp_alloc(mp_pool_t* pool, size_t size) {

    if (size > pool->max) {
        return mp_alloc_large(pool, size);
    }

    struct mp_node_s* node = pool->head;

    while (node) {
        if (node->end - node->last > size) {
            unsigned char* start = node->last;
            node->last += size;
            // printf("start: %p\n", start);
            return start;
        }
        node = node->next;
    }

    return mp_alloc_node(pool, size);
}

//释放指定的大块儿内存
void mp_free_large(mp_pool_t* pool, void* ptr) {

    mp_large_t* l;
    for (l = pool->large; l; l = l->next) {
        if (l->alloc == ptr) {
            free(l->alloc);
            l->alloc = NULL;
            return;
        }
    }
    // printf("mp_free_large: ptr not exist\n");
}

void* mp_calloc(struct mp_pool_s* pool, size_t size) {

    void* p = mp_alloc(pool, size);
    if (p) {
        memset(p, 0, size);
    }
    return p;
}



void mp_dump_all_diagnostic(mp_pool_t* pool, const char* msg) {
    printf("\n>>>>>> 状态报告: [%s] <<<<<<\n", msg);

    // 1. 扫描小块页 (Nodes)
    printf("[小块内存页状态]:\n");
    mp_node_t* h = pool->head;
    int i = 0;
    while (h) {
        size_t total = (size_t)(h->end - (unsigned char*)h);
        size_t used = (size_t)(h->last - (unsigned char*)h);
        size_t free_space = (size_t)(h->end - h->last);
        printf("  页 [%d]: 地址:%p | 已用:%4zu | 剩余:%4zu | 范围:[%p ~ %p]\n", i++, (void*)h, used, free_space, (void*)h, (void*)h->end);
        h = h->next;
    }

    // 2. 扫描大块链表 (Large)
    printf("[大块内存链表状态]:\n");
    mp_large_t* l = pool->large;
    int j = 0;
    while (l) {
        if (l->alloc != NULL) {
            printf("  槽位 [%d]: [占用] | 内存指针: %p | 管理节点地址: %p\n", j++, l->alloc, (void*)l);
        } else {
            printf("  槽位 [%d]: [空闲] | 内存指针: NULL (已释放/待复用)\n", j++);
        }
        l = l->next;
    }
    if (j == 0)
        printf("  (暂无大块分配记录)\n");
    printf("==========================================================\n");
}

#if 0
int main() {
    mp_pool_t pool;
    size_t page_size = 1024; // 设置较小的页以便观察翻页

    printf("--- 开始全方位混合压力测试 ---\n");
    mp_create(&pool, page_size);
    mp_dump_all_diagnostic(&pool, "池初始化 (1KB/页)");

    // 场景 1: 小块填充
    printf("\n* 动作: 申请 300 字节 x 2\n");
    mp_alloc(&pool, 300);
    mp_alloc(&pool, 300);
    mp_dump_all_diagnostic(&pool, "第一页占用约 60%");

    // 场景 2: 大块介入
    printf("\n* 动作: 申请大块 L1(5000字节) 和 L2(8000字节)\n");
    void* l1 = mp_alloc(&pool, 5000);
    void* l2 = mp_alloc(&pool, 8000);
    mp_dump_all_diagnostic(&pool, "大块 L1, L2 分配完成");

    // 场景 3: 触发翻页
    printf("\n* 动作: 申请小块 500 字节 (第一页必放不下)\n");
    void* p_page2 = mp_alloc(&pool, 500);
    mp_dump_all_diagnostic(&pool, "触发翻页，产生新 Node");

    // 场景 4: 特定大块释放
    printf("\n* 动作: 手动释放大块 L1 (%p)\n", l1);
    mp_free_large(&pool, l1);
    mp_dump_all_diagnostic(&pool, "L1 释放后，观察槽位 0 状态");

    // 场景 5: 大块槽位复用测试
    printf("\n* 动作: 再次申请大块 L3(7000字节)\n");
    void* l3 = mp_alloc(&pool, 7000);
    mp_dump_all_diagnostic(&pool, "L3 分配完成，检查是否复用了刚才 L1 的槽位");

    // 场景 6: 连续翻页压力
    printf("\n* 动作: 连续申请 3 个 600 字节小块 (强制产生多个新页)\n");
    for (int i = 0; i < 3; i++)
        mp_alloc(&pool, 600);
    mp_dump_all_diagnostic(&pool, "多页并存状态");

    // 场景 7: 重置测试 (Reset)
    printf("\n* 动作: 执行 mp_reset_pool()\n");
    mp_reset_pool(&pool);
    mp_dump_all_diagnostic(&pool, "重置后状态: 大块应全无，小块笔尖应归位");

    // 场景 8: 重置后的分配
    printf("\n* 动作: 重置后分配 100 字节\n");
    void* p_after_reset = mp_alloc(&pool, 100);
    mp_dump_all_diagnostic(&pool, "观察重置后第一个分配的地址");

    // 场景 9: 销毁
    printf("\n* 动作: mp_destory()\n");
    mp_destory(&pool);
    printf("--- 测试圆满结束 ---\n");

    return 0;
}
#endif