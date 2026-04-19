/*
 * =============================================================================
 * RDMA 发送端（客户端）— 读本地文件并推到接收端
 * =============================================================================
 *
 * 【角色】本进程 = RDMA CLIENT：主动 connect 到「接收端 IP:端口」。
 * 对应 kvstore 里主机对 replica_announce_ip 发快照的那一侧。
 *
 * 【整体协议（与接收端配合）】
 *   1) 双方先通过 rdma_cm 建好 RC（可靠连接）类型的 QP。
 *   2) 发送端：读本地文件 → SEND 一个 rdma_filesize_msg（文件大小）。
 *   3) 接收端：收到大小后分配内存、注册 MR，再 SEND 一个 remote_buf_info（addr/rkey/len）。
 *   4) 发送端：RECV 到 remote_buf_info → 发 IBV_WR_RDMA_WRITE，把文件字节直接写到对端内存。
 *   5) 发送端：再 SEND 一个 rdma_done_msg，接收端 RECV 后把内存 fwrite 到磁盘。
 *
 * 为什么混用 SEND 和 RDMA WRITE？SEND/RECV 适合传小控制消息；大 payload 用 RDMA WRITE
 * 避免把整文件再包成多段 SEND，也更贴近生产里「零拷贝/少拷贝」的用法。
 */

#include "rdma_demo_common.h"
#include "file_transfer_timing.h"
#include <stdio.h>
#include <stdlib.h>

/* ========= 按环境修改：接收端（监听方）的 IP 与端口、要发送的文件 ========= */
#define RECV_HOST "192.168.150.148"
#define RECV_PORT "3000"
#define FILE_TO_SEND "send.txt"
/* ====================================================================== */

/* 发送端一次会话需要的 RDMA 资源句柄 */
struct rdma_sender_ctx {
    struct rdma_event_channel *ec; /* CM 事件通道（连接进度、建连结果都从这里取） */
    struct rdma_cm_id *id;         /* 本端 CM 标识，建连后内含 verbs 与 QP */
    struct ibv_pd *pd;             /* Protection Domain：MR/QP 都挂在同一个 PD 上 */
    struct ibv_comp_channel *comp_chan; /* 完成事件通道（本 demo 主要用 poll CQ，仍创建） */
    struct ibv_cq *cq;             /* 完成队列：poll 这里得知 SEND/WRITE 是否完成 */
    struct ibv_qp *qp;             /* 队列对：投递 SEND/RECV/RDMA_WRITE */
};

/*
 * 第一阶段：解析对端地址 + 解析路由（不创建 QP，与 socket 的 connect 前准备类似）。
 * 事件顺序：ADDR_RESOLVED → ROUTE_RESOLVED，每步都要 rdma_get_cm_event 取事件并 ack。
 */
static void rdma_sender_connect(struct rdma_sender_ctx *ctx, const char *recv_ip,
                                const char *port) {
    memset(ctx, 0, sizeof(*ctx));

    /* 事件通道：后面 rdma_resolve_* / connect 的进度都通过它用 rdma_get_cm_event 取 */
    ctx->ec = rdma_create_event_channel();
    if (!ctx->ec)
        DIE("rdma_create_event_channel");
    /* RDMA_PS_TCP：在 TCP 上传 CM 消息（RoCE 常用；IB 上同样可用 CM API） */
    if (rdma_create_id(ctx->ec, &ctx->id, NULL, RDMA_PS_TCP))
        DIE("rdma_create_id");

    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    int ret = getaddrinfo(recv_ip, port, &hints, &res);
    if (ret) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(ret));
        exit(EXIT_FAILURE);
    }
    /* 把「字符串 IP + 端口」解析成 sockaddr，供 rdma_resolve_addr 使用 */
    if (rdma_resolve_addr(ctx->id, NULL, res->ai_addr, 2000))
        DIE("rdma_resolve_addr");
    freeaddrinfo(res);

    struct rdma_cm_event *event;
    /* 异步操作完成后内核会投递事件；必须取走并 ack，否则会堵死后续事件 */
    if (rdma_get_cm_event(ctx->ec, &event))
        DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_ADDR_RESOLVED) {
        fprintf(stderr, "unexpected CM event %d\n", event->event);
        exit(EXIT_FAILURE);
    }
    rdma_ack_cm_event(event);

    /* 根据本机路由表选出口网卡/LID 等；超时单位 ms */
    if (rdma_resolve_route(ctx->id, 2000))
        DIE("rdma_resolve_route");
    if (rdma_get_cm_event(ctx->ec, &event))
        DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_ROUTE_RESOLVED) {
        fprintf(stderr, "unexpected CM event %d\n", event->event);
        exit(EXIT_FAILURE);
    }
    rdma_ack_cm_event(event);
}

/*
 * 创建 PD、CQ、QP。此时还未 rdma_connect，但 create_qp 绑定在 ctx->id 上，
 * 后续 rdma_connect 会带着 QP 信息完成 RDMA 层的握手。
 */
static void rdma_sender_build_qp(struct rdma_sender_ctx *ctx) {
    /* verbs 来自 ctx->id，resolve 成功后可用；PD 把后续 MR/QP 绑在同一隔离域 */
    ctx->pd = ibv_alloc_pd(ctx->id->verbs);
    if (!ctx->pd)
        DIE("ibv_alloc_pd");
    /* 完成通道：可与 epoll 结合；本 demo 只用 poll CQ，创建是为与常见模板一致 */
    ctx->comp_chan = ibv_create_comp_channel(ctx->id->verbs);
    if (!ctx->comp_chan)
        DIE("ibv_create_comp_channel");
    /* 16 = 队列深度（最多积压的完成条数），太小可能 CQ 溢出 */
    ctx->cq = ibv_create_cq(ctx->id->verbs, 16, NULL, ctx->comp_chan, 0);
    if (!ctx->cq)
        DIE("ibv_create_cq");
    if (ibv_req_notify_cq(ctx->cq, 0))
        DIE("ibv_req_notify_cq");

    struct ibv_qp_init_attr qp_attr;
    memset(&qp_attr, 0, sizeof(qp_attr));
    qp_attr.send_cq = ctx->cq; /* 发送侧 WR（SEND/WRITE）完成进此 CQ */
    qp_attr.recv_cq = ctx->cq; /* 接收侧 RECV 完成也进同一 CQ，便于一个循环里 poll */
    qp_attr.qp_type = IBV_QPT_RC; /* Reliable Connection：有序、可靠，类似 TCP 语义 */
    qp_attr.cap.max_send_wr = 16; /* 发送队列最多同时挂多少条 WR */
    qp_attr.cap.max_recv_wr = 16; /* 接收队列：本 demo 同时最多几条未完成的 post_recv */
    qp_attr.cap.max_send_sge = 1; /* 每个 WR 最多 1 个散列段，够本 demo */
    qp_attr.cap.max_recv_sge = 1;
    /* QP 创建在 ctx->id 上，后面 rdma_connect 会交换信息把 QP 拉到 READY */
    if (rdma_create_qp(ctx->id, ctx->pd, &qp_attr))
        DIE("rdma_create_qp");
    ctx->qp = ctx->id->qp;
}

/* 发起连接并等待 ESTABLISHED；成功后 RC QP 可用 */
static void rdma_sender_do_connect(struct rdma_sender_ctx *ctx) {
    struct rdma_conn_param param;
    memset(&param, 0, sizeof(param));
    /* 与对端 accept 时参数需匹配；depth/resources 表示 RDMA 读/原子等资源配额 */
    param.initiator_depth = 1;
    param.responder_resources = 1;
    param.rnr_retry_count = 7; /* 对端暂时没 recv 时重试次数，避免偶发 RNR 直接断 */
    if (rdma_connect(ctx->id, &param))
        DIE("rdma_connect");

    struct rdma_cm_event *event;
    if (rdma_get_cm_event(ctx->ec, &event))
        DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_ESTABLISHED) {
        fprintf(stderr, "unexpected CM event %d\n", event->event);
        exit(EXIT_FAILURE);
    }
    rdma_ack_cm_event(event);
    /* 此时 QP 状态已到可传输数据，下面才能 post_send/post_recv */
    printf("send: connected to recv (RDMA client, same role as kvs_rdma_sync_send).\n");
}

/*
 * 核心数据传输阶段（要点）：
 *  A) 读文件到 send_buf。
 *  B) 先 post_recv(remote_buf_info)，再 SEND(file_size)。对端每发一条 SEND，本端必须
 *     事先贴好匹配的 RECV，否则会 RNR（Receive Not Ready）。
 *  C) 等待：SEND(file_size) 完成 + RECV(info) 完成。
 *  D) 注册 send_buf 为 MR，post IBV_WR_RDMA_WRITE（目标为 info.addr + rkey），再
 *     SEND(done_msg)。真正「允许被远程写入」的是接收端的 buf MR（REMOTE_WRITE）；
 *     发送端这里是写操作的源缓冲区，本示例与栈习惯使用 LOCAL_WRITE|REMOTE_WRITE。
 */
static void rdma_sender_recv_info_write_done(struct rdma_sender_ctx *ctx,
                                             const char *file_path) {
    uint64_t wr_id; /* 各阶段 wait_completion 返回的 wr_id，用于区分是哪条 WR */

    /* ---- 读整个文件到内存（demo 简单起见；大文件应分块） ---- */
    FILE *f = fopen(file_path, "rb");
    if (!f)
        DIE("fopen file");
    if (fseek(f, 0, SEEK_END) != 0) /* 移到末尾以便 ftell 得长度 */
        DIE("fseek end");
    long sz = ftell(f);
    if (sz < 0)
        DIE("ftell");
    if (fseek(f, 0, SEEK_SET) != 0) /* 回到开头准备 fread */
        DIE("fseek set");

    size_t file_size = (size_t)sz;
    /* file_size==0 时仍 malloc(1)：后面 ibv_reg_mr 长度不能为 0 */
    char *send_buf = malloc(file_size ? file_size : 1);
    if (!send_buf)
        DIE("malloc send_buf");
    if (file_size > 0) {
        size_t n = fread(send_buf, 1, file_size, f);
        if (n != file_size) {
            fprintf(stderr, "fread short read\n");
            exit(EXIT_FAILURE);
        }
    }
    fclose(f);
    printf("send: file size = %zu bytes\n", file_size);

    /*
     * 吞吐计时起点：与 sendfile_file_client 一致，不包含上面 fread 整文件时间，
     * 只统计「从走 RDMA 控制面/数据面到发送完成」。
     */
    struct timespec t_xfer0, t_xfer1;
    clock_gettime(CLOCK_MONOTONIC, &t_xfer0);

    /* ========= 阶段 1：告诉对方文件多大 + 等对方告诉「写到哪」 ========= */
    /*
     * info：对端即将 SEND 过来的 remote_buf_info 落点；必须先在网卡上登记成 MR，
     * 否则不能把这片内存交给 post_recv。
     */
    struct remote_buf_info info;
    struct ibv_mr *mr_info =
        ibv_reg_mr(ctx->pd, &info, sizeof(info), IBV_ACCESS_LOCAL_WRITE);
    if (!mr_info)
        DIE("ibv_reg_mr info");

    /* sge：scatter/gather 元素，描述「数据在哪、多长、用哪个 lkey」 */
    struct ibv_sge sge_info_recv = {
        .addr = (uint64_t)(uintptr_t)&info,
        .length = sizeof(info),
        .lkey = mr_info->lkey, /* 本端访问该 MR 用 lkey（local key） */
    };
    struct ibv_recv_wr wr_info_recv = {0}, *bad_recv = NULL;
    wr_info_recv.wr_id = 1; /* 与下面 wait 循环里 wr_id==1 对应 */
    wr_info_recv.sg_list = &sge_info_recv;
    wr_info_recv.num_sge = 1;
    if (ibv_post_recv(ctx->qp, &wr_info_recv, &bad_recv))
        DIE("ibv_post_recv info");

    /* 对端会为这条消息准备 RECV；我们发的是「小控制消息」，用 SEND opcode */
    struct rdma_filesize_msg fsmsg = {.file_size = (uint64_t)file_size};
    struct ibv_mr *mr_fs =
        ibv_reg_mr(ctx->pd, &fsmsg, sizeof(fsmsg), IBV_ACCESS_LOCAL_WRITE);
    if (!mr_fs)
        DIE("ibv_reg_mr fsmsg");

    struct ibv_sge sge_fs = {
        .addr = (uint64_t)(uintptr_t)&fsmsg,
        .length = sizeof(fsmsg),
        .lkey = mr_fs->lkey,
    };
    struct ibv_send_wr wr_fs = {0}, *bad_fs = NULL;
    wr_fs.wr_id = 2;
    wr_fs.opcode = IBV_WR_SEND;
    wr_fs.sg_list = &sge_fs;
    wr_fs.num_sge = 1;
    /* 不设 SIGNALED 则这条 send 可能不在 CQ 上报完成（依实现而定），这里要显式等 CQ */
    wr_fs.send_flags = IBV_SEND_SIGNALED;
    if (ibv_post_send(ctx->qp, &wr_fs, &bad_fs))
        DIE("ibv_post_send file_size");

    /*
     * 两条异步操作并行：我方 SEND(2) 完成 vs 我方 RECV(1) 收到对端数据。
     * 谁先完成不一定，所以用两个标志位收齐。
     */
    int fs_sent = 0, info_recvd = 0;
    while (!fs_sent || !info_recvd) {
        wr_id = rdma_demo_wait_completion(ctx->cq);
        if (wr_id == 2)
            fs_sent = 1;
        else if (wr_id == 1)
            info_recvd = 1;
        else {
            fprintf(stderr, "unexpected wr_id %" PRIu64 "\n", wr_id);
            exit(EXIT_FAILURE);
        }
    }
    ibv_dereg_mr(mr_fs);
    ibv_dereg_mr(mr_info);

    printf("send: got remote buf addr=0x%016" PRIx64 " rkey=%08x len=%u\n", info.addr,
           info.rkey, info.length);

    /* ========= 阶段 2：RDMA WRITE 文件，再 SEND 完成通知 ========= */
    /*
     * send_buf：RDMA WRITE 的源；lkey 给本端 HCA 读这份内存用。
     * REMOTE_WRITE 在部分环境对「发起写的一方源缓冲区」也有要求，故与示例一致写上。
     */
    struct ibv_mr *mr_send =
        ibv_reg_mr(ctx->pd, send_buf, file_size ? file_size : 1,
                   IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    if (!mr_send)
        DIE("ibv_reg_mr send_buf");

    struct rdma_done_msg done_buf;
    memset(&done_buf, 0, sizeof(done_buf));
    memcpy(done_buf.magic, "DONEv1", 6);
    done_buf.file_size = (uint64_t)file_size;

    struct ibv_mr *mr_done =
        ibv_reg_mr(ctx->pd, &done_buf, sizeof(done_buf), IBV_ACCESS_LOCAL_WRITE);
    if (!mr_done)
        DIE("ibv_reg_mr done_buf");

    /* bad：若 post_send 失败，驱动可能返回「哪条 WR 非法」的指针 */
    struct ibv_send_wr *bad = NULL;
    struct ibv_sge sge_write = {
        .addr = (uint64_t)(uintptr_t)send_buf,
        .length = (uint32_t)(file_size ? file_size : 1),
        .lkey = mr_send->lkey,
    };
    struct ibv_send_wr wr_write = {0};
    wr_write.wr_id = 3;
    wr_write.opcode = IBV_WR_RDMA_WRITE;
    wr_write.sg_list = &sge_write;
    wr_write.num_sge = 1;
    wr_write.send_flags = IBV_SEND_SIGNALED;
    /* 关键：remote_addr / rkey 是「对端内存」的地址与钥匙，来自 remote_buf_info */
    wr_write.wr.rdma.remote_addr = info.addr;
    wr_write.wr.rdma.rkey = info.rkey;
    if (ibv_post_send(ctx->qp, &wr_write, &bad))
        DIE("ibv_post_send WRITE");

    /* 另一条 SEND：把 done_buf 推到对端已 post 的 recv 里；长度与对端 recv 一致 */
    struct ibv_sge sge_done = {
        .addr = (uint64_t)(uintptr_t)&done_buf,
        .length = sizeof(done_buf),
        .lkey = mr_done->lkey,
    };
    struct ibv_send_wr wr_done = {0};
    wr_done.wr_id = 4;
    wr_done.opcode = IBV_WR_SEND;
    wr_done.sg_list = &sge_done;
    wr_done.num_sge = 1;
    wr_done.send_flags = IBV_SEND_SIGNALED;
    if (ibv_post_send(ctx->qp, &wr_done, &bad))
        DIE("ibv_post_send DONE");

    /*
     * 队列里现在有两条未完成的 send：WRITE(3) 与 DONE(4)。
     * RC 上通常按投递顺序完成，但稳妥起见两次都检查 wr_id。
     */
    wr_id = rdma_demo_wait_completion(ctx->cq);
    if (wr_id != 3) {
        fprintf(stderr, "expected wr_id 3 (WRITE), got %" PRIu64 "\n", wr_id);
        exit(EXIT_FAILURE);
    }
    wr_id = rdma_demo_wait_completion(ctx->cq);
    if (wr_id != 4) {
        fprintf(stderr, "expected wr_id 4 (DONE send), got %" PRIu64 "\n", wr_id);
        exit(EXIT_FAILURE);
    }

    ibv_dereg_mr(mr_done);
    ibv_dereg_mr(mr_send);
    free(send_buf);

    clock_gettime(CLOCK_MONOTONIC, &t_xfer1);
    file_xfer_print_stats("[rdma client] xfer", file_size, &t_xfer0, &t_xfer1);
    printf("send: file transfer finished.\n");
}

static void rdma_sender_cleanup(struct rdma_sender_ctx *ctx) {
    rdma_disconnect(ctx->id); /* 通知对端断开 CM 连接 */
    if (ctx->qp)
        rdma_destroy_qp(ctx->id); /* QP 挂在 id 上，用 id 销毁 */
    if (ctx->cq)
        ibv_destroy_cq(ctx->cq);
    if (ctx->comp_chan)
        ibv_destroy_comp_channel(ctx->comp_chan);
    if (ctx->pd)
        ibv_dealloc_pd(ctx->pd);
    rdma_destroy_id(ctx->id);
    rdma_destroy_event_channel(ctx->ec);
}

int main(void) {
    struct rdma_sender_ctx ctx;

    rdma_sender_connect(&ctx, RECV_HOST, RECV_PORT); /* 地址 + 路由 */
    rdma_sender_build_qp(&ctx);                    /* PD/CQ/QP */
    rdma_sender_do_connect(&ctx);                  /* 与对端 ESTABLISHED */
    rdma_sender_recv_info_write_done(&ctx, FILE_TO_SEND); /* 传文件 */
    rdma_sender_cleanup(&ctx);

    printf("send: exit.\n");
    return 0;
}
