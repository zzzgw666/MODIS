/*
 * =============================================================================
 * RDMA 接收端（服务端）— 监听端口，把对端写入内存的数据落盘
 * =============================================================================
 *
 * 【角色】本进程 = RDMA SERVER：bind + listen，收到 CONNECT_REQUEST 后 accept。
 * 对应 kvstore 里从机监听 SYNC_RDMA_PORT、接收快照的那一侧。
 *
 * 【与发送端配对的步骤】
 *   1) listen，等到一条连接请求，得到新的 rdma_cm_id（与客户端 QP 配对）。
 *   2) 创建 PD/CQ/QP，rdma_accept，等到 ESTABLISHED。
 *   3) post_recv 等待 file_size → 收到后按大小 calloc 接收缓冲区，注册 MR，
 *      权限含 REMOTE_WRITE，这样发送端才能 RDMA WRITE 进来。
 *   4) post_recv 等待 done_msg，同时 SEND remote_buf_info 给发送端。
 *   5) 等 CQ：info 的 SEND 完成 + DONE 的 RECV 完成；最后把 buf 写入 FILE_SAVE_AS。
 *
 * 【为何接收缓冲区要 REMOTE_WRITE？】
 * 对端执行的是 RDMA WRITE **到本机内存**，在接收端视角，这块内存必须登记为
 * 允许「远程写入」的 MR，否则硬件不允许。
 */

#include "rdma_demo_common.h"
#include "file_transfer_timing.h"
#include <stdio.h>
#include <stdlib.h>

/* ========= 按环境修改：监听端口、保存路径 ========= */
#define LISTEN_PORT "3000"
#define FILE_SAVE_AS "received.txt"
/* ============================================== */

struct rdma_recver_ctx {
    struct rdma_event_channel *ec;
    struct rdma_cm_id *listener; /* listen 用的 id */
    struct rdma_cm_id *id;     /* accept 后每条连接一个 id（本 demo 只处理一条） */
    struct ibv_pd *pd;
    struct ibv_comp_channel *comp_chan;
    struct ibv_cq *cq;
    struct ibv_qp *qp;
};

/*
 * 创建监听 id，绑定端口，rdma_listen；阻塞等待第一条 CONNECT_REQUEST。
 * 从 event 里取出新的 cm_id 存到 ctx->id，用于后续 create_qp / accept。
 */
static void rdma_recver_listen(struct rdma_recver_ctx *ctx, const char *port) {
    memset(ctx, 0, sizeof(*ctx));

    ctx->ec = rdma_create_event_channel();
    if (!ctx->ec)
        DIE("rdma_create_event_channel");
    /* listener：专门用来 bind/listen；真正通信的 id 在 CONNECT_REQUEST 里再给 */
    if (rdma_create_id(ctx->ec, &ctx->listener, NULL, RDMA_PS_TCP))
        DIE("rdma_create_id");

    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_flags = AI_PASSIVE; /* 服务端 bind：地址用 INADDR_ANY 类 */
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    /* host=NULL + AI_PASSIVE：只填端口，监听所有网卡 */
    int ret = getaddrinfo(NULL, port, &hints, &res);
    if (ret) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(ret));
        exit(EXIT_FAILURE);
    }
    if (rdma_bind_addr(ctx->listener, res->ai_addr))
        DIE("rdma_bind_addr");
    freeaddrinfo(res);
    /* backlog=1：本 demo 只接受一个连接 */
    if (rdma_listen(ctx->listener, 1))
        DIE("rdma_listen");

    printf("recv: listening on port %s (RDMA server, same role as kvs_rdma_sync_recv) ...\n",
           port);

    struct rdma_cm_event *event;
    /* 阻塞直到有客户端发起连接；事件里带来「新连接」专用的 rdma_cm_id */
    if (rdma_get_cm_event(ctx->ec, &event))
        DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_CONNECT_REQUEST) {
        fprintf(stderr, "unexpected CM event %d\n", event->event);
        exit(EXIT_FAILURE);
    }
    ctx->id = event->id; /* 后续 create_qp/accept 都用这个 id，不是 listener */
    rdma_ack_cm_event(event);
}

static void rdma_recver_build_qp(struct rdma_recver_ctx *ctx) {
    /* 注意 verbs 来自「连接请求」里的 ctx->id，不是 listener */
    ctx->pd = ibv_alloc_pd(ctx->id->verbs);
    if (!ctx->pd)
        DIE("ibv_alloc_pd");
    ctx->comp_chan = ibv_create_comp_channel(ctx->id->verbs);
    if (!ctx->comp_chan)
        DIE("ibv_create_comp_channel");
    ctx->cq = ibv_create_cq(ctx->id->verbs, 16, NULL, ctx->comp_chan, 0);
    if (!ctx->cq)
        DIE("ibv_create_cq");
    if (ibv_req_notify_cq(ctx->cq, 0))
        DIE("ibv_req_notify_cq");

    struct ibv_qp_init_attr qp_attr;
    memset(&qp_attr, 0, sizeof(qp_attr));
    qp_attr.send_cq = ctx->cq;
    qp_attr.recv_cq = ctx->cq;
    qp_attr.qp_type = IBV_QPT_RC;
    qp_attr.cap.max_send_wr = 16;
    qp_attr.cap.max_recv_wr = 16;
    qp_attr.cap.max_send_sge = 1;
    qp_attr.cap.max_recv_sge = 1;
    if (rdma_create_qp(ctx->id, ctx->pd, &qp_attr))
        DIE("rdma_create_qp");
    ctx->qp = ctx->id->qp; /* rdma_create_qp 会把 qp 指针写回 ctx->id */
}

static void rdma_recver_accept(struct rdma_recver_ctx *ctx) {
    struct rdma_conn_param param;
    memset(&param, 0, sizeof(param));
    /* 与客户端 rdma_connect 传入的一致，否则握手失败 */
    param.initiator_depth = 1;
    param.responder_resources = 1;
    param.rnr_retry_count = 7;
    if (rdma_accept(ctx->id, &param))
        DIE("rdma_accept");

    struct rdma_cm_event *event;
    if (rdma_get_cm_event(ctx->ec, &event))
        DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_ESTABLISHED) {
        fprintf(stderr, "unexpected CM event %d\n", event->event);
        exit(EXIT_FAILURE);
    }
    rdma_ack_cm_event(event);
    printf("recv: connection ESTABLISHED.\n");
}

/*
 * 收文件主体：
 *  1) post_recv fsmsg，等待发送端 SEND file_size（wr_id=1）。
 *  2) 按大小分配 buf，注册 MR（LOCAL_WRITE | REMOTE_WRITE）。
 *  3) 填 remote_buf_info（addr=buf 指针，rkey=MR 的 rkey，length=容量）。
 *  4) post_recv done_buf（wr_id=2），再 SEND info（wr_id=3）。顺序很重要：接收端必须先
 *     贴好 RECV for DONE，发送端才会发 WRITE+SEND DONE；本 demo 发送端在收到 info 后才
 *     发 WRITE，故接收端先发 recv done、再 send info 即可与客户端代码匹配。
 *  5) 等待 SEND info 与 RECV done 都完成，把 buf 写入磁盘。
 */
static void rdma_recver_expose_recv_file(struct rdma_recver_ctx *ctx,
                                         const char *out_path) {
    /* ---- 子步骤 A：先能收一条「文件大小」；对端会 SEND 这个结构体 ---- */
    struct rdma_filesize_msg fsmsg;
    struct ibv_mr *mr_fs =
        ibv_reg_mr(ctx->pd, &fsmsg, sizeof(fsmsg), IBV_ACCESS_LOCAL_WRITE);
    if (!mr_fs)
        DIE("ibv_reg_mr fsmsg");

    struct ibv_sge sge_fs_recv = {
        .addr = (uint64_t)(uintptr_t)&fsmsg,
        .length = sizeof(fsmsg),
        .lkey = mr_fs->lkey,
    };
    struct ibv_recv_wr wr_fs_recv = {0}, *bad_recv = NULL;
    wr_fs_recv.wr_id = 1;
    wr_fs_recv.sg_list = &sge_fs_recv;
    wr_fs_recv.num_sge = 1;
    if (ibv_post_recv(ctx->qp, &wr_fs_recv, &bad_recv))
        DIE("ibv_post_recv file_size");

    /* 对端紧接着会 post_send(file_size)，这里阻塞直到 RECV 完成 */
    uint64_t wr_id = rdma_demo_wait_completion(ctx->cq);
    if (wr_id != 1) {
        fprintf(stderr, "unexpected wr_id %" PRIu64 "\n", wr_id);
        exit(EXIT_FAILURE);
    }
    ibv_dereg_mr(mr_fs);

    size_t file_size = (size_t)fsmsg.file_size;
    printf("recv: got file_size = %zu bytes\n", file_size);

    /*
     * 吞吐计时起点：与 sendfile_file_server 一致——已知长度之后，到落盘写完为止
     *（不含上面等待 file_size 的那次 RECV）。
     */
    struct timespec t_xfer0, t_xfer1;
    clock_gettime(CLOCK_MONOTONIC, &t_xfer0);

    /* 至少分配 1 字节，避免 file_size==0 时 malloc(0) 的可移植性问题 */
    size_t alloc_size = file_size ? file_size : 1;
    char *buf = calloc(1, alloc_size);
    if (!buf)
        DIE("calloc buf");

    /*
     * 这是「数据真正落地」的缓冲区：对端 RDMA WRITE 的目标。
     * REMOTE_WRITE：允许对端以 RDMA 方式写入；没有它，WRITE 会被硬件拒绝。
     */
    struct ibv_mr *mr_buf =
        ibv_reg_mr(ctx->pd, buf, alloc_size,
                   IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    if (!mr_buf)
        DIE("ibv_reg_mr buf");

    /* 把 buf 的地址与 rkey 打包发给对端；对端 WR 里填 remote_addr=rkey */
    struct remote_buf_info info;
    info.addr = (uint64_t)(uintptr_t)buf;
    info.rkey = mr_buf->rkey; /* 对端用的是 rkey，不是 lkey */
    info.length = (uint32_t)alloc_size;

    struct ibv_mr *mr_info =
        ibv_reg_mr(ctx->pd, &info, sizeof(info), IBV_ACCESS_LOCAL_WRITE);
    if (!mr_info)
        DIE("ibv_reg_mr info");

    /* done_buf：接收对端最后一条 SEND（完成通知）；先登记 MR 再 post_recv */
    struct rdma_done_msg done_buf;
    memset(&done_buf, 0, sizeof(done_buf));
    struct ibv_mr *mr_done =
        ibv_reg_mr(ctx->pd, &done_buf, sizeof(done_buf), IBV_ACCESS_LOCAL_WRITE);
    if (!mr_done)
        DIE("ibv_reg_mr done");

    /*
     * 必须先 post_recv(DONE)，再 post_send(info)。
     * 原因：对端一收到 info 就会立刻 RDMA WRITE + SEND(done)；
     * 若 DONE 的 recv 还没贴上，对端 SEND 会 RNR。
     */
    struct ibv_sge sge_done_recv = {
        .addr = (uint64_t)(uintptr_t)&done_buf,
        .length = sizeof(done_buf),
        .lkey = mr_done->lkey,
    };
    struct ibv_recv_wr wr_done_recv = {0}, *bad_done_recv = NULL;
    wr_done_recv.wr_id = 2;
    wr_done_recv.sg_list = &sge_done_recv;
    wr_done_recv.num_sge = 1;
    if (ibv_post_recv(ctx->qp, &wr_done_recv, &bad_done_recv))
        DIE("ibv_post_recv DONE");

    struct ibv_sge sge_info_send = {
        .addr = (uint64_t)(uintptr_t)&info,
        .length = sizeof(info),
        .lkey = mr_info->lkey,
    };
    struct ibv_send_wr wr_info_send = {0}, *bad_send = NULL;
    wr_info_send.wr_id = 3;
    wr_info_send.opcode = IBV_WR_SEND;
    wr_info_send.sg_list = &sge_info_send;
    wr_info_send.num_sge = 1;
    wr_info_send.send_flags = IBV_SEND_SIGNALED;
    if (ibv_post_send(ctx->qp, &wr_info_send, &bad_send))
        DIE("ibv_post_send info");

    /*
     * 此时网卡上并行发生：
     *  - 我方 SEND info(3) 完成
     *  - 对端：先 WRITE 到我方 buf，再 SEND done → 我方 RECV done(2) 完成
     * 两者完成顺序不固定，所以循环收齐 wr_id 2 和 3。
     */
    int info_sent = 0, got_done = 0;
    while (!info_sent || !got_done) {
        wr_id = rdma_demo_wait_completion(ctx->cq);
        if (wr_id == 3)
            info_sent = 1;
        else if (wr_id == 2)
            got_done = 1;
        else {
            fprintf(stderr, "unexpected wr_id %" PRIu64 "\n", wr_id);
            exit(EXIT_FAILURE);
        }
    }

    printf("recv: RDMA WRITE done, writing %" PRIu64 " bytes to '%s'\n",
           done_buf.file_size, out_path);

    /* 此时 buf 里已是完整文件内容；file_size 以 done_msg 为准（应与协商一致） */
    FILE *f = fopen(out_path, "wb");
    if (!f)
        DIE("fopen out_path");
    size_t written = fwrite(buf, 1, (size_t)done_buf.file_size, f);
    fclose(f);
    if (written != (size_t)done_buf.file_size) {
        perror("fwrite");
        exit(EXIT_FAILURE);
    }
    printf("recv: wrote %zu bytes to '%s'\n", written, out_path);

    clock_gettime(CLOCK_MONOTONIC, &t_xfer1);
    file_xfer_print_stats("[rdma server] xfer", written, &t_xfer0, &t_xfer1);

    /* 与注册顺序相反释放（习惯写法；同一 PD 内顺序一般无硬性要求） */
    ibv_dereg_mr(mr_done);
    ibv_dereg_mr(mr_info);
    ibv_dereg_mr(mr_buf);
    free(buf);
}

static void rdma_recver_cleanup(struct rdma_recver_ctx *ctx) {
    rdma_disconnect(ctx->id);
    if (ctx->qp)
        rdma_destroy_qp(ctx->id);
    if (ctx->cq)
        ibv_destroy_cq(ctx->cq);
    if (ctx->comp_chan)
        ibv_destroy_comp_channel(ctx->comp_chan);
    if (ctx->pd)
        ibv_dealloc_pd(ctx->pd);
    rdma_destroy_id(ctx->id);       /* 连接 id */
    rdma_destroy_id(ctx->listener); /* 监听 id */
    rdma_destroy_event_channel(ctx->ec);
}

int main(void) {
    struct rdma_recver_ctx ctx;

    rdma_recver_listen(&ctx, LISTEN_PORT); /* bind + 等 CONNECT_REQUEST */
    rdma_recver_build_qp(&ctx);          /* 在连接 id 上建 QP */
    rdma_recver_accept(&ctx);            /* 完成握手 */
    rdma_recver_expose_recv_file(&ctx, FILE_SAVE_AS); /* 收数据并写盘 */
    rdma_recver_cleanup(&ctx);

    printf("recv: exit.\n");
    return 0;
}
