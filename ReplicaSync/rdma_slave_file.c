// E:/kvstore/ReplicaSync/rdma_slave_file.c
// 从机：连接到主机 RDMA 端口，暴露一块缓冲区给主机 RDMA WRITE，
// 等主机发 DONE 后，把缓冲区内容写入本地的全量持久化文件。
// （假设文件大小不超过本地缓冲区大小）

#include "rdma_common.h"

struct rdma_slave_ctx {
    struct rdma_event_channel *ec;
    struct rdma_cm_id *id;
    struct ibv_pd *pd;
    struct ibv_comp_channel *comp_chan;
    struct ibv_cq *cq;
    struct ibv_qp *qp;
};

// 等待一个 completion，返回 wr_id
static uint64_t wait_one_completion(struct rdma_slave_ctx *ctx) {
    // 这里改成“纯轮询”，避免依赖 CQ event 通知时序导致偶发阻塞。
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

// 1) 从机端：resolve 地址 & 路由
static void rdma_slave_connect(struct rdma_slave_ctx *ctx,
                               const char *master_ip,
                               const char *port) {
    memset(ctx, 0, sizeof(*ctx));

    ctx->ec = rdma_create_event_channel();
    if (!ctx->ec)
        DIE("rdma_create_event_channel");

    if (rdma_create_id(ctx->ec, &ctx->id, NULL, RDMA_PS_TCP))
        DIE("rdma_create_id");

    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int ret = getaddrinfo(master_ip, port, &hints, &res);
    if (ret) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(ret));
        exit(EXIT_FAILURE);
    }

    if (rdma_resolve_addr(ctx->id, NULL, res->ai_addr, 2000))
        DIE("rdma_resolve_addr");
    freeaddrinfo(res);

    struct rdma_cm_event *event;
    if (rdma_get_cm_event(ctx->ec, &event))
        DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_ADDR_RESOLVED) {
        fprintf(stderr, "Unexpected event %d\n", event->event);
        exit(EXIT_FAILURE);
    }
    rdma_ack_cm_event(event);

    if (rdma_resolve_route(ctx->id, 2000))
        DIE("rdma_resolve_route");

    if (rdma_get_cm_event(ctx->ec, &event))
        DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_ROUTE_RESOLVED) {
        fprintf(stderr, "Unexpected event %d\n", event->event);
        exit(EXIT_FAILURE);
    }
    rdma_ack_cm_event(event);
}

// 2) 建 PD/CQ/QP
static void rdma_slave_build_qp(struct rdma_slave_ctx *ctx) {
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

// 3) 发起连接
static void rdma_slave_do_connect(struct rdma_slave_ctx *ctx) {
    struct rdma_conn_param param;
    memset(&param, 0, sizeof(param));
    param.initiator_depth = 1;
    param.responder_resources = 1;
    param.rnr_retry_count = 7;

    if (rdma_connect(ctx->id, &param))
        DIE("rdma_connect");

    struct rdma_cm_event *event;
    if (rdma_get_cm_event(ctx->ec, &event))
        DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_ESTABLISHED) {
        fprintf(stderr, "Unexpected event %d\n", event->event);
        exit(EXIT_FAILURE);
    }
    rdma_ack_cm_event(event);

    printf("RDMA slave connected to master.\n");
}

// 4) 暴露 BUF，发送 {addr,rkey,len}，等待 DONE，然后落盘
static void rdma_slave_recv_file_and_save(struct rdma_slave_ctx *ctx,
                                          const char *out_path) {
    const size_t BUF_SIZE = 16 * 1024 * 1024; // 16MB，按需调整

    // (1) malloc + ibv_reg_mr 暴露 BUF
    char *buf = calloc(1, BUF_SIZE);
    if (!buf)
        DIE("calloc buf");

    struct ibv_mr *mr_buf =
        ibv_reg_mr(ctx->pd, buf, BUF_SIZE,
                   IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    if (!mr_buf)
        DIE("ibv_reg_mr buf");

    // (2) 准备 {addr,rkey,len}，注册成 MR
    struct remote_buf_info info;
    info.addr = (uint64_t)(uintptr_t)buf;
    info.rkey = mr_buf->rkey;
    info.length = (uint32_t)BUF_SIZE;

    struct ibv_mr *mr_info =
        ibv_reg_mr(ctx->pd, &info, sizeof(info), IBV_ACCESS_LOCAL_WRITE);
    if (!mr_info)
        DIE("ibv_reg_mr info");

    // (3) 先贴一个 RECV，用来收 master 的 DONE
    struct rdma_done_msg done_buf;
    memset(&done_buf, 0, sizeof(done_buf));
    struct ibv_mr *mr_done =
        ibv_reg_mr(ctx->pd, &done_buf, sizeof(done_buf),
                   IBV_ACCESS_LOCAL_WRITE);
    if (!mr_done)
        DIE("ibv_reg_mr done");

    struct ibv_sge sge_recv = {
        .addr = (uint64_t)(uintptr_t)&done_buf,
        .length = sizeof(done_buf),
        .lkey = mr_done->lkey,
    };
    struct ibv_recv_wr wr_recv = {0}, *bad_recv = NULL;
    wr_recv.wr_id = 1; // RECV DONE
    wr_recv.sg_list = &sge_recv;
    wr_recv.num_sge = 1;

    if (ibv_post_recv(ctx->qp, &wr_recv, &bad_recv))
        DIE("ibv_post_recv DONE");

    // (4) SEND 一次，把 {addr,rkey,len} 发给 master
    struct ibv_sge sge_send = {
        .addr = (uint64_t)(uintptr_t)&info,
        .length = sizeof(info),
        .lkey = mr_info->lkey,
    };
    struct ibv_send_wr wr_send = {0}, *bad_send = NULL;
    wr_send.wr_id = 2; // SEND my_info
    wr_send.opcode = IBV_WR_SEND;
    wr_send.sg_list = &sge_send;
    wr_send.num_sge = 1;
    wr_send.send_flags = IBV_SEND_SIGNALED;

    if (ibv_post_send(ctx->qp, &wr_send, &bad_send))
        DIE("ibv_post_send info");

    // (5) 等两个 completion：SEND 完成 & RECV DONE
    int info_sent = 0, got_done = 0;
    while (!info_sent || !got_done) {
        uint64_t wr_id = wait_one_completion(ctx);
        if (wr_id == 2)
            info_sent = 1;
        else if (wr_id == 1)
            got_done = 1;
        else {
            fprintf(stderr, "Unexpected wr_id %" PRIu64 "\n", wr_id);
            exit(EXIT_FAILURE);
        }
    }

    printf("Slave: got DONE (file_size=%" PRIu64 "), write buffer to file '%s'...\n",
           done_buf.file_size, out_path);

    // 只写出 master 实际发送的 file_size，避免尾部出现大量 '\0'
    FILE *f = fopen(out_path, "wb");
    if (!f)
        DIE("fopen out_path");

    uint64_t file_size = done_buf.file_size;
    if (file_size > BUF_SIZE) {
        fprintf(stderr, "RDMA done file_size too large: %" PRIu64 "\n",
                file_size);
        fclose(f);
        exit(EXIT_FAILURE);
    }

    size_t written = fwrite(buf, 1, (size_t)file_size, f);
    if (written != (size_t)file_size) {
        perror("fwrite");
        fclose(f);
        exit(EXIT_FAILURE);
    }
    fclose(f);

    printf("Slave: wrote %zu bytes to '%s'.\n", written, out_path);

    ibv_dereg_mr(mr_done);
    ibv_dereg_mr(mr_info);
    ibv_dereg_mr(mr_buf);
    free(buf);
}

// 收尾
static void rdma_slave_cleanup(struct rdma_slave_ctx *ctx) {
    rdma_disconnect(ctx->id);

    // 注意：rdma_get_cm_event() 是阻塞式的。
    // 在某些情况下（对端主动断开/事件未投递等），从机可能收不到 DISCONNECTED
    // 导致这里一直卡住，进而让 kvstore 的 init_kvengine() 永远执行不到。
    // 因此此处不再等待 DISCONNECTED 事件，直接继续释放资源。

    if (ctx->qp)
        rdma_destroy_qp(ctx->id);
    if (ctx->cq)
        ibv_destroy_cq(ctx->cq);
    if (ctx->comp_chan)
        ibv_destroy_comp_channel(ctx->comp_chan);
    if (ctx->pd)
        ibv_dealloc_pd(ctx->pd);

    rdma_destroy_id(ctx->id);
    rdma_destroy_event_channel(ctx->ec);
}

// 对外导出的接口：从机连接主机，接收文件并写到 out_path
int rdma_slave_recv_file(const char *master_ip,
                         const char *port,
                         const char *out_path) {
    struct rdma_slave_ctx ctx;

    if (!master_ip || !port || !out_path) {
        fprintf(stderr, "rdma_slave_recv_file: invalid args\n");
        return -1;
    }

    rdma_slave_connect(&ctx, master_ip, port);
    rdma_slave_build_qp(&ctx);
    rdma_slave_do_connect(&ctx);

    rdma_slave_recv_file_and_save(&ctx, out_path);
    rdma_slave_cleanup(&ctx);

    return 0;
}

