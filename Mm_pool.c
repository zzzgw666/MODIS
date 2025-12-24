#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MEM_PAGE_SIZE 4096
typedef struct mempool_s {

    int blocksize;
    int freecount;
    char* free_ptr;
    char* mem;

} mempool_t;

int memp_create(mempool_t* m, int block_size) {
    if (!m)
        return -1;

    m->blocksize = block_size;
    m->freecount = MEM_PAGE_SIZE / block_size;
    m->mem = (char*)malloc(MEM_PAGE_SIZE);

    if (!m->mem) {
        return -2;
    }

    memset(m->mem, 0, MEM_PAGE_SIZE);

     m->free_ptr = m->mem; 
    char* ptr = m->mem;
    for (int i = 0; i < m->freecount - 1; i++) {
        *(char**)ptr = ptr + block_size;
        ptr = ptr + block_size;
    }
    *(char**)ptr = NULL;
    return 0;
}

int memp_destory(mempool_t* m) {
    if (!m)
        return -1;
    free(m->mem);
}

void* memp_alloc(mempool_t* m) {

    if (!m || m->freecount == 0) {
        return NULL;
    }

    void* ptr = m->free_ptr;
    m->free_ptr = *(char**)ptr;
    m->freecount--;
    return ptr;
}

void memp_free(mempool_t* m, void* ptr) {
    *(char**)ptr = m->free_ptr;
    m->free_ptr = (char*)ptr;   
    m->freecount++;
}

int main() {

    mempool_t m;
    memp_create(&m, 32);

    void* p1 = memp_alloc(&m);
    printf("memp_alloc: %p\n", p1);

    void* p2 = memp_alloc(&m);
    printf("memp_alloc: %p\n", p2);

    void* p3 = memp_alloc(&m);
    printf("memp_alloc: %p\n", p3);

    memp_free(&m, p2);
}