/*
 * =============================================================================
 * RDMA 文件传输 Demo — 公共头文件
 * =============================================================================
 *
 * 【给小白：RDMA 是什么？】
 * 普通 TCP 收发数据时，数据路径大致是：网卡 → 内核协议栈 → 拷到用户态缓冲区。
 * RDMA（Remote Direct Memory Access）让一块网卡能直接读写**对端机器上的内存**，
 * 往往可以绕过内核多次拷贝，延迟更低、CPU 占用更少。本 demo 用「RDMA WRITE」
 * 把发送端内存里的文件内容写到接收端预先登记好的一块内存里。
 *
 * 【本 demo 里你会反复看到的几个词】
 *
 * - rdma_cm（Connection Management）：像「带 RDMA 能力的 socket」，负责解析地址、
 *   建连、建 QP（队列对）。本代码用 librdmacm，API 以 rdma_ 开头。
 *
 * - QP（Queue Pair）+ CQ（Completion Queue）：QP 上投递 SEND/RECV/RDMA_WRITE 等
 *   工作请求（WR）；操作完成后，网卡在 CQ 上产生完成事件。我们用 ibv_poll_cq
 *   轮询等待完成（与 kvstore 里 kvs_rdma_sync 一致，不用 ibv_get_cq_event）。
 *
 * - MR（Memory Region）：在网卡上「登记」一块用户内存，得到 lkey（本端本地 key）
 *   和 rkey（给对端远程写时用的 key）。没有 MR，对端不能合法地 RDMA 到你的内存。
 *
 * - SEND / RECV：走 QP 的普通消息，像可靠字节流上的一小段报文，用于传控制信息
 *  （例如文件大小、远程缓冲区坐标）。真正的文件payload 用 RDMA WRITE 一次推过去。
 *
 * 【与 kvstore 的关系】
 * 定义与 kvs_rdma_sync.c / ReplicaSync 里 RDMA 同步快照的流程对齐；本目录独立编译，
 * 不依赖 kvstore 的日志与 Makefile 路径。
 */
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

/* 出错时打印 errno 对应信息并退出 */
#define DIE(msg)                                                               \
    do {                                                                       \
        perror(msg);                                                           \
        exit(EXIT_FAILURE);                                                  \
    } while (0)

/*
 * 接收端把「我要让你写到哪里」告诉发送端时用的结构（通过一次 SEND 发过去）。
 * - addr：接收端缓冲区的虚拟地址（对端 RDMA WRITE 的目标地址）。
 * - rkey ：该 MR 的 remote key，发送端在 WR 里必须填对，否则网卡拒绝写。
 * - length：缓冲区长度（字节），发送端不应写出界。
 * __attribute__((packed))：紧凑布局，避免结构体填充导致双方解析不一致。
 */
struct remote_buf_info {
    uint64_t addr;
    uint32_t rkey;
    uint32_t length;
} __attribute__((packed));

/*
 * 发送端在 RDMA WRITE 之后再发一条 SEND，通知接收端「写完了、可以落盘」。
 * - magic：简单魔数，便于以后扩展协议或排查错包（本 demo 用 "DONEv1"）。
 * - file_size：实际文件字节数（与前面协商的一致，接收端 fwrite 用）。
 */
struct rdma_done_msg {
    char magic[8];
    uint64_t file_size;
} __attribute__((packed));

/* 第一步控制面：发送端告诉接收端「文件有多大」，接收端据此 calloc 接收缓冲区。 */
struct rdma_filesize_msg {
    uint64_t file_size;
} __attribute__((packed));

/*
 * 阻塞直到 CQ 上出现一条成功完成事件，返回该 WR 的 wr_id。
 * 与 kvs_rdma_sync.c 中 rdma_sync_wait_completion 相同：只轮询 CQ，不用事件回调。
 * wr_id 由发帖方在 ibv_post_send / ibv_post_recv 时设置，本 demo 用它区分是哪一步完成。
 */
static inline uint64_t rdma_demo_wait_completion(struct ibv_cq *cq) {
    struct ibv_wc wc; /* work completion：一条 WR 完成后的结果（状态、字节数、wr_id 等） */

    for (;;) {
        /* 从 CQ 最多取 1 条完成；n==0 表示当前还没有完成，忙等再试 */
        int n = ibv_poll_cq(cq, 1, &wc);
        if (n < 0)
            DIE("ibv_poll_cq");
        if (n == 0)
            continue;

        /* 非 SUCCESS 说明链路/MR/权限等问题，打印后退出便于调试 */
        if (wc.status != IBV_WC_SUCCESS) {
            fprintf(stderr, "RDMA completion error status=%d wr_id=%" PRIu64 "\n",
                    (int)wc.status, wc.wr_id);
            exit(EXIT_FAILURE);
        }
        /* 与 post_send/post_recv 时填的 wr_id 一致，用于区分是哪一步完成 */
        return wc.wr_id;
    }
}
