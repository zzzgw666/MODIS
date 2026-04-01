// E:/kvstore/ReplicaSync/rdma_master_file.c
// 主机：监听 RDMA 端口，收到从机 {addr,rkey,len} 后，
// 把指定文件一次性读入内存，通过 RDMA WRITE 写到从机内存，再发 DONE。
// （假设文件大小不超过从机暴露的 buffer 大小）

#include "rdma_common.h"

// 把 RDMA 那堆“仪式感”封装进一个上下文里
struct rdma_master_ctx {
    struct rdma_event_channel *ec;
    struct rdma_cm_id *listener;
    struct rdma_cm_id *id;
    struct ibv_pd *pd;
    struct ibv_comp_channel *comp_chan;
    struct ibv_cq *cq;
    struct ibv_qp *qp;
};

// 简单的等待一个 completion，返回 wr_id
static uint64_t wait_one_completion(struct rdma_master_ctx *ctx) {
    // 这里改成“纯轮询”，避免依赖 CQ event 通知时序导致偶发阻塞。
    // 我们的 WR 都设置了 IBV_SEND_SIGNALED，所以只要轮询到 wc 就一定能推进。
    struct ibv_wc wc;
    while (1) {
        int n = ibv_poll_cq(ctx->cq, 1, &wc);
        if (n < 0)
            DIE("ibv_poll_cq");
        if (n == 0)
            continue;
        if (wc.status != IBV_WC_SUCCESS) {
            fprintf(stderr, "completion error, status=%d wr_id=%" PRIu64 "\n",
                    wc.status, wc.wr_id);
            exit(EXIT_FAILURE);
        }
        return wc.wr_id;
    }
}

// 1) 主机端：创建 listener，等待从机连上来
static void rdma_master_listen(struct rdma_master_ctx *ctx, const char *port) {
    memset(ctx, 0, sizeof(*ctx));

    ctx->ec = rdma_create_event_channel();
    if (!ctx->ec)
        DIE("rdma_create_event_channel");

    if (rdma_create_id(ctx->ec, &ctx->listener, NULL, RDMA_PS_TCP))
        DIE("rdma_create_id");

    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_flags = AI_PASSIVE;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int ret = getaddrinfo(NULL, port, &hints, &res);
    if (ret) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(ret));
        exit(EXIT_FAILURE);
    }

    if (rdma_bind_addr(ctx->listener, res->ai_addr))
        DIE("rdma_bind_addr");
    freeaddrinfo(res);

    if (rdma_listen(ctx->listener, 1))
        DIE("rdma_listen");

    printf("RDMA master listening on port %s ...\n", port);

    // 等待从机的 CONNECT_REQUEST
    struct rdma_cm_event *event;
    if (rdma_get_cm_event(ctx->ec, &event))
        DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_CONNECT_REQUEST) {
        fprintf(stderr, "Unexpected event %d\n", event->event);
        exit(EXIT_FAILURE);
    }
    ctx->id = event->id;
    rdma_ack_cm_event(event);
}

// 2) 为这条连接建 PD/CQ/QP
static void rdma_master_build_qp(struct rdma_master_ctx *ctx) {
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

    ctx->qp = ctx->id->qp;
}

// 3) 接受连接（rdma_accept）并等待 ESTABLISHED
static void rdma_master_accept(struct rdma_master_ctx *ctx) {
    struct rdma_conn_param param;
    memset(&param, 0, sizeof(param));
    param.initiator_depth = 1;
    param.responder_resources = 1;
    param.rnr_retry_count = 7;

    if (rdma_accept(ctx->id, &param))
        DIE("rdma_accept");

    struct rdma_cm_event *event;
    if (rdma_get_cm_event(ctx->ec, &event))
        DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_ESTABLISHED) {
        fprintf(stderr, "Unexpected event %d\n", event->event);
        exit(EXIT_FAILURE);
    }
    rdma_ack_cm_event(event);

    printf("RDMA connection ESTABLISHED. Waiting for slave's buffer info...\n");
}

// 4) 等从机发来的 {addr,rkey,len}
static void rdma_master_recv_remote_info(struct rdma_master_ctx *ctx,
                                         struct remote_buf_info *info,
                                         struct ibv_mr **mr_info) {
    *mr_info = ibv_reg_mr(ctx->pd, info, sizeof(*info), IBV_ACCESS_LOCAL_WRITE);
    if (!*mr_info)
        DIE("ibv_reg_mr remote_info");

    struct ibv_sge sge = {
        .addr = (uint64_t)(uintptr_t)info,
        .length = sizeof(*info),
        .lkey = (*mr_info)->lkey,
    };
    struct ibv_recv_wr wr = {0}, *bad = NULL;
    wr.wr_id = 1; // RECV remote info
    wr.sg_list = &sge;
    wr.num_sge = 1;

    if (ibv_post_recv(ctx->qp, &wr, &bad))
        DIE("ibv_post_recv remote_info");

    // 等 wr_id=1 的 completion
    uint64_t wr_id = wait_one_completion(ctx);
    if (wr_id != 1) {
        fprintf(stderr, "Unexpected wr_id %" PRIu64 "\n", wr_id);
        exit(EXIT_FAILURE);
    }

    printf("Got slave buffer info: addr=0x%016" PRIx64
           ", rkey=0x%08x, len=%u\n",
           info->addr, info->rkey, info->length);
}

// 5) 业务逻辑：读取文件 → RDMA WRITE 到从机内存 → 发送 DONE
static void rdma_master_write_file_and_done(struct rdma_master_ctx *ctx,
                                            const struct remote_buf_info *info,
                                            const char *file_path) {
    printf("Master: start RDMA write from file '%s' (remote_len=%u)\n",
           file_path, info->length);

    FILE *f = fopen(file_path, "rb");
    if (!f)
        DIE("fopen file");

    if (fseek(f, 0, SEEK_END) != 0)
        DIE("fseek end");
    long sz = ftell(f);
    if (sz < 0)
        DIE("ftell");
    if (fseek(f, 0, SEEK_SET) != 0)
        DIE("fseek begin");

    if ((uint32_t)sz > info->length) {
        fprintf(stderr,
                "file too large (%ld bytes) for remote buffer (%u bytes)\n",
                sz, info->length);
        fclose(f);
        exit(EXIT_FAILURE);
    }

    size_t msg_len = (size_t)sz;
    printf("Master: file size=%zu bytes, start posting WRITE/DONE\n",
           msg_len);
    char *send_buf = malloc(msg_len);
    if (!send_buf)
        DIE("malloc send_buf");

    size_t n = fread(send_buf, 1, msg_len, f);
    fclose(f);
    if (n != msg_len) {
        fprintf(stderr, "fread short: %zu/%zu\n", n, msg_len);
        exit(EXIT_FAILURE);
    }

    struct ibv_mr *mr_send =
        ibv_reg_mr(ctx->pd, send_buf, msg_len,
                   IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    if (!mr_send)
        DIE("ibv_reg_mr send_buf");

    // DONE 消息：带上实际文件大小，slave 收到后只落盘该大小，避免写出大量 '\0'
    struct rdma_done_msg done_buf;
    memset(&done_buf, 0, sizeof(done_buf));
    memcpy(done_buf.magic, "DONEv1", 6);
    done_buf.file_size = (uint64_t)msg_len;

    struct ibv_mr *mr_done =
        ibv_reg_mr(ctx->pd, &done_buf, sizeof(done_buf),
                   IBV_ACCESS_LOCAL_WRITE);
    if (!mr_done)
        DIE("ibv_reg_mr done_buf");

    // (a) RDMA WRITE
    struct ibv_sge sge_write = {
        .addr = (uint64_t)(uintptr_t)send_buf,
        .length = msg_len,
        .lkey = mr_send->lkey,
    };
    struct ibv_send_wr wr_write = {0}, *bad = NULL;
    wr_write.wr_id = 2;
    wr_write.opcode = IBV_WR_RDMA_WRITE;
    wr_write.sg_list = &sge_write;
    wr_write.num_sge = 1;
    wr_write.send_flags = IBV_SEND_SIGNALED;
    wr_write.wr.rdma.remote_addr = info->addr;
    wr_write.wr.rdma.rkey = info->rkey;

    if (ibv_post_send(ctx->qp, &wr_write, &bad))
        DIE("ibv_post_send WRITE");
    printf("Master: posted RDMA_WRITE wr_id=2\n");

    // (b) SEND DONE
    struct ibv_sge sge_done = {
        .addr = (uint64_t)(uintptr_t)&done_buf,
        .length = sizeof(done_buf),
        .lkey = mr_done->lkey,
    };
    struct ibv_send_wr wr_done = {0};
    wr_done.wr_id = 3;
    wr_done.opcode = IBV_WR_SEND;
    wr_done.sg_list = &sge_done;
    wr_done.num_sge = 1;
    wr_done.send_flags = IBV_SEND_SIGNALED;

    if (ibv_post_send(ctx->qp, &wr_done, &bad))
        DIE("ibv_post_send DONE");
    printf("Master: posted SEND DONE wr_id=3\n");

    // 等两个 completion
    uint64_t w1 = wait_one_completion(ctx);
    uint64_t w2 = wait_one_completion(ctx);
    printf("Master: completions received wr_id=%" PRIu64 " and wr_id=%" PRIu64 "\n",
           w1, w2);

    printf("Master: RDMA WRITE file + DONE sent successfully.\n");

    ibv_dereg_mr(mr_done);
    ibv_dereg_mr(mr_send);
    free(send_buf);
}

// 收尾：释放资源
static void rdma_master_cleanup(struct rdma_master_ctx *ctx) {
    rdma_disconnect(ctx->id);

    // 把最后一个 DISCONNECTED 事件吃掉（如果有）
    struct rdma_cm_event *event;
    if (rdma_get_cm_event(ctx->ec, &event) == 0)
        rdma_ack_cm_event(event);

    if (ctx->qp)
        rdma_destroy_qp(ctx->id);
    if (ctx->cq)
        ibv_destroy_cq(ctx->cq);
    if (ctx->comp_chan)
        ibv_destroy_comp_channel(ctx->comp_chan);
    if (ctx->pd)
        ibv_dealloc_pd(ctx->pd);

    rdma_destroy_id(ctx->id);
    rdma_destroy_id(ctx->listener);
    rdma_destroy_event_channel(ctx->ec);
}

// 对外导出的简单接口：只负责“监听 + 发送指定文件”
int rdma_master_send_file(const char *port, const char *file_path) {
    struct rdma_master_ctx ctx;
    struct remote_buf_info info;
    struct ibv_mr *mr_info = NULL;

    if (!port || !file_path) {
        fprintf(stderr, "rdma_master_send_file: invalid args\n");
        return -1;
    }

    rdma_master_listen(&ctx, port);
    rdma_master_build_qp(&ctx);
    rdma_master_accept(&ctx);
    rdma_master_recv_remote_info(&ctx, &info, &mr_info);
    ibv_dereg_mr(mr_info);

    rdma_master_write_file_and_done(&ctx, &info, file_path);
    rdma_master_cleanup(&ctx);

    return 0;
}
