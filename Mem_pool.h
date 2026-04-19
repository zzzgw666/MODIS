#ifndef _MP_POOL_H_
#define _MP_POOL_H_

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>




/* 
 * 默认小块内存池每页的最大分配阈值 
 * 建议设置为 4095，确保物理页（4KB）除去管理头后能放下
 */
#define MP_MAX_ALLOC_FROM_POOL 40950

/* -------------------------------------------------------------------------- */
/*                                数据结构定义                                 */
/* -------------------------------------------------------------------------- */

// 小块内存页节点
typedef struct mp_node_s {
    unsigned char* last;      // 当前可用位置（笔尖）
    unsigned char* end;       // 当前页的结尾（围栏）
    struct mp_node_s* next;   // 指向下一个页节点
} mp_node_t;

// 大块内存分配记录节点
typedef struct mp_large_s {
    struct mp_large_s* next;  // 指向下一个大块记录
    void* alloc;              // 实际通过 malloc 分配的地址
} mp_large_t;

// 内存池控制头
typedef struct mp_pool_s {
    size_t max;               // 小块分配的最大上限
    struct mp_node_s* head;   // 小块内存页链表头
    struct mp_large_s* large; // 大块内存记录链表头
} mp_pool_t;

/* -------------------------------------------------------------------------- */
/*                                核心功能接口                                 */
/* -------------------------------------------------------------------------- */

/**
 * @brief 创建内存池
 * @param pool 指向内存池控制结构的指针
 * @param size 初始页的大小（建议 4096）
 * @return 0 成功, -1 失败
 */
int mp_create(mp_pool_t* pool, size_t size);

/**
 * @brief 销毁内存池
 * @param pool 内存池指针
 * @note 内部会物理释放所有大块、所有小块页。
 */
void mp_destory(mp_pool_t* pool);

/**
 * @brief 重置内存池
 * @param pool 内存池指针
 * @note 物理释放所有大块，但逻辑抹除小块（仅移动指针），实现内存复用。
 */
void mp_reset_pool(mp_pool_t* pool);

/**
 * @brief 内存分配（自动判断大小）
 * @param pool 内存池指针
 * @param size 申请的字节数
 * @return void* 分配好的内存首地址
 */
void* mp_alloc(mp_pool_t* pool, size_t size);

/**
 * @brief 内存分配并清零
 * @param pool 内存池指针
 * @param size 申请的字节数
 * @return void* 清零后的内存首地址
 */
void* mp_calloc(mp_pool_t* pool, size_t size);

/**
 * @brief 提前释放指定的大块内存
 * @param pool 内存池指针
 * @param ptr 需要释放的大块内存地址
 */
void mp_free_large(mp_pool_t* pool, void* ptr);

/* -------------------------------------------------------------------------- */
/*                                内部/辅助函数                                */
/* -------------------------------------------------------------------------- */

/**
 * @brief 申请并增加一个新的小块内存页（内部使用）
 */
void* mp_alloc_node(mp_pool_t* pool, size_t size);

/**
 * @brief 申请一个大块内存（内部使用）
 */
void* mp_alloc_large(mp_pool_t* pool, size_t size);

/**
 * @brief 内存池诊断工具：打印当前池中所有节点的状态
 */
void mp_dump_all_diagnostic(mp_pool_t* pool, const char* msg);

#endif // _MP_POOL_H_