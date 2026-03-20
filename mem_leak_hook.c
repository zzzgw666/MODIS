#define _GNU_SOURCE

#include "kvstore.h"

#if ENABLE_MEM_LEAK_CHECK

#include <dlfcn.h>
#include <link.h>

#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>

/* 如果 kvstore.h 里有把 malloc/free 定义成宏，这里先取消，
 * 否则没法正确定义真正的 hook 函数。
 */
#undef malloc
#undef free

// 0x24f5010, hot update

/* 保证 ./block 目录存在 */
static void ensure_block_dir(void) {
    struct stat st;
    if (stat("./block", &st) == 0) {
        if (S_ISDIR(st.st_mode)) {
            return; // 已经是目录
        }
        fprintf(stderr, "./block exists but is not a directory\n");
        return;
    }

    if (mkdir("./block", 0755) < 0) {
        perror("mkdir ./block");
    }
}

/* ======================= hook 版本 ======================= */

typedef void *(*malloc_t)(size_t size);
typedef void (*free_t)(void *ptr);

static malloc_t malloc_f = NULL;
static free_t  free_f   = NULL;

static int enable_malloc = 1;

static void* TranslateToSymbol(void* addr) {

    Dl_info info;
    struct link_map* link = NULL;

    if (dladdr1(addr, &info, (void*)&link, RTLD_DL_LINKMAP) == 0 || link == NULL) {
        return addr;
    }
    // printf("(void *)((char *)addr - link->l_addr): %p\n", (void*)((char*)addr - link->l_addr));
    return (void*)((char*)addr - link->l_addr);
}

void *malloc(size_t size) {

    if (!malloc_f) {
        malloc_f = (malloc_t)dlsym(RTLD_NEXT, "malloc");
        if (!malloc_f) {
            fprintf(stderr, "dlsym(RTLD_NEXT, \"malloc\") failed\n");
            abort();
        }
    }
    if (!free_f) {
        free_f = (free_t)dlsym(RTLD_NEXT, "free");
        if (!free_f) {
            fprintf(stderr, "dlsym(RTLD_NEXT, \"free\") failed\n");
            abort();
        }
    }

    void *ptr = NULL;

    if (enable_malloc) {
        enable_malloc = 0;

        ptr = malloc_f(size);

        void *caller = __builtin_return_address(0);

        ensure_block_dir();  // 确保 ./block 存在

        char buff[128] = {0};
        snprintf(buff, sizeof(buff), "./block/%p.mem", ptr);

        FILE* fp = fopen(buff, "w");
        if (!fp) {
            /* 打不开日志文件，只能放弃记录，但一定要用真实 free_f 释放 */
            free_f(ptr);
            enable_malloc = 1;
            return NULL;
        }

        fprintf(fp, "[+][%p] %p: %zu malloc\n",
                TranslateToSymbol(caller), ptr, size);
        fflush(fp);
        fclose(fp);

        enable_malloc = 1;
    } else {
        /* 递归/内部使用，直接走真实 malloc */
        ptr = malloc_f(size);
    }

    return ptr;
}

void free(void *ptr) {
    if (!free_f) {
        free_f = (free_t)dlsym(RTLD_NEXT, "free");
        if (!free_f) {
            fprintf(stderr, "dlsym(RTLD_NEXT, \"free\") failed in free()\n");
            abort();
        }
    }

    if (!ptr) {
        return;
    }

    char buff[128] = {0};
    snprintf(buff, sizeof(buff), "./block/%p.mem", ptr);

    /* 不打印任何东西，只是尝试删记录文件；
     * 如果 unlink 失败，说明这是“未记录/系统内部”的 free，直接忽略。
     */
    unlink(buff);

    /* 一定要调用真实 free，否则堆结构会坏 */
    free_f(ptr);
}

#endif /* ENABLE_MEM_LEAK_CHECK */