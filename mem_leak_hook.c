#define _GNU_SOURCE

#include <dlfcn.h>
#include <link.h>

#include <stddef.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>

extern void *kvs_alloc_raw(size_t size);
extern void kvs_alloc_raw_free(void *ptr);

static void ensure_block_dir(void) {
    struct stat st;
    if (stat("./block", &st) == 0) {
        if (S_ISDIR(st.st_mode)) {
            return;
        }
        fprintf(stderr, "./block exists but is not a directory\n");
        return;
    }

    if (mkdir("./block", 0755) < 0) {
        perror("mkdir ./block");
    }
}

static int enable_track = 1;

static void *TranslateToSymbol(void *addr) {
    Dl_info info;
    struct link_map *link = NULL;

    if (dladdr1(addr, &info, (void *)&link, RTLD_DL_LINKMAP) == 0 || link == NULL) {
        return addr;
    }
    return (void *)((char *)addr - link->l_addr);
}

void *kvs_malloc(size_t size) {
    void *ptr = NULL;

    if (enable_track) {
        enable_track = 0;

        ptr = kvs_alloc_raw(size);

        void *caller = __builtin_return_address(0);

        ensure_block_dir();

        char buff[128] = {0};
        snprintf(buff, sizeof(buff), "./block/%p.mem", ptr);

        FILE *fp = fopen(buff, "w");
        if (!fp) {
            kvs_alloc_raw_free(ptr);
            enable_track = 1;
            return NULL;
        }

        fprintf(fp, "[+][%p] %p: %zu kvs_malloc\n",
                TranslateToSymbol(caller), ptr, size);
        fflush(fp);
        fclose(fp);

        enable_track = 1;
    } else {
        ptr = kvs_alloc_raw(size);
    }

    return ptr;
}

void kvs_free(void *ptr) {
    if (!ptr) {
        return;
    }

    char buff[128] = {0};
    snprintf(buff, sizeof(buff), "./block/%p.mem", ptr);
    unlink(buff);

    kvs_alloc_raw_free(ptr);
}
