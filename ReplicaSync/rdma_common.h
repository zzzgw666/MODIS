// E:/kvstore/ReplicaSync/rdma_common.h
// RDMA 传输公共定义：只放双方都要用到的结构和工具宏。

#pragma once

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <netdb.h>
#include <rdma/rdma_cma.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DIE(msg)                                                             \
    do {                                                                     \
        perror(msg);                                                         \
        exit(EXIT_FAILURE);                                                  \
    } while (0)

// 从机暴露给主机的远端缓冲信息
struct remote_buf_info {
    uint64_t addr;
    uint32_t rkey;
    uint32_t length;
} __attribute__((packed));

// Master -> Slave 的“完成”控制消息。
// 用 DONE 消息携带实际文件大小，避免 slave 固定 fwrite 整块 BUF 导致尾部出现大量 '\0'。
struct rdma_done_msg {
    char magic[8];      // "DONEv1\0"
    uint64_t file_size; // bytes
} __attribute__((packed));