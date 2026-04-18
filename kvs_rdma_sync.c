/*
 * kvs_rdma_sync.c
 * RDMA 主从同步实现。
 *
 * 新的连接方向（与 ReplicaSync/ 原始示例相反）：
 *   主机 = 发送方 = RDMA CLIENT（主动 connect 到从机）
 *   从机 = 接收方 = RDMA SERVER（监听，等待主机连接）
 *
 * 握手协议（四步）：
 *   Step A  主机读文件 → 得到 file_size
 *   Step B  主机 SEND file_size  →  从机 RECV file_size
 *   Step C  从机按 file_size 申请等量内存并注册 MR →  从机 SEND {addr,rkey,len}
 *   Step D  主机 RECV {addr,rkey,len} → RDMA WRITE → SEND DONE
 *           从机 RECV DONE → 落盘
 *
 * 从机只申请恰好等于 file_size 的内存，不做过量预分配。
 *
 * 代码结构参考 ReplicaSync/rdma_master_file.c 和 rdma_slave_file.c，
 * 连接建立方向对调，握手协议新增 file_size 通知步骤。
 */

#include "rdma_common.h" /* -I ./ReplicaSync 已在 Makefile FLAGS 中 */
#include "kvs_log.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
 
 /*
  * 握手第一帧：主机告知从机快照文件的精确字节数。
  * 从机收到后才申请等量内存并注册 MR，杜绝过量预分配。
  */
 struct rdma_filesize_msg {
     uint64_t file_size;
 } __attribute__((packed));
 
 /* ========================================================================
  * 内部辅助：轮询等待一个 CQ 完成（与 rdma_master_file.c 中相同策略）
  * ======================================================================== */
 static uint64_t rdma_sync_wait_completion(struct ibv_cq *cq) {
     struct ibv_wc wc;
     for (;;) {
         int n = ibv_poll_cq(cq, 1, &wc);
         if (n < 0)
             DIE("ibv_poll_cq");
         if (n == 0)
             continue;
        if (wc.status != IBV_WC_SUCCESS) {
            KVS_LOGW("rdma_sync", "RDMA completion error status=%d wr_id=%" PRIu64, (int)wc.status, wc.wr_id);
            exit(EXIT_FAILURE);
        }
         return wc.wr_id;
     }
 }
 
 /* ========================================================================
  * 主机侧 — RDMA CLIENT 发送端
  * 连接逻辑来自 rdma_slave_file.c（rdma_slave_connect / do_connect），
  * 发送逻辑来自 rdma_master_file.c（recv_remote_info / write_file_and_done）。
  * ======================================================================== */
 
 struct rdma_sender_ctx {
     struct rdma_event_channel *ec;
     struct rdma_cm_id         *id;
     struct ibv_pd             *pd;
     struct ibv_comp_channel   *comp_chan;
     struct ibv_cq             *cq;
     struct ibv_qp             *qp;
 };
 
 /* Step 1：resolve addr & route（对应 rdma_slave_connect） */
 static void rdma_sender_connect(struct rdma_sender_ctx *ctx,
                                  const char *slave_ip,
                                  const char *port) {
     memset(ctx, 0, sizeof(*ctx));
 
     ctx->ec = rdma_create_event_channel();
     if (!ctx->ec)
         DIE("rdma_create_event_channel");
 
     if (rdma_create_id(ctx->ec, &ctx->id, NULL, RDMA_PS_TCP))
         DIE("rdma_create_id");
 
     struct addrinfo hints, *res;
     memset(&hints, 0, sizeof(hints));
     hints.ai_family   = AF_INET;
     hints.ai_socktype = SOCK_STREAM;
 
    int ret = getaddrinfo(slave_ip, port, &hints, &res);
    if (ret) {
        KVS_LOGW("rdma_sync", "getaddrinfo: %s", gai_strerror(ret));
        exit(EXIT_FAILURE);
    }

    if (rdma_resolve_addr(ctx->id, NULL, res->ai_addr, 2000))
         DIE("rdma_resolve_addr");
     freeaddrinfo(res);
 
     struct rdma_cm_event *event;
     if (rdma_get_cm_event(ctx->ec, &event))
         DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_ADDR_RESOLVED) {
        KVS_LOGW("rdma_sync", "unexpected CM event %d (want ADDR_RESOLVED)", event->event);
        exit(EXIT_FAILURE);
    }
     rdma_ack_cm_event(event);
 
     if (rdma_resolve_route(ctx->id, 2000))
         DIE("rdma_resolve_route");
 
     if (rdma_get_cm_event(ctx->ec, &event))
         DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_ROUTE_RESOLVED) {
        KVS_LOGW("rdma_sync", "unexpected CM event %d (want ROUTE_RESOLVED)", event->event);
        exit(EXIT_FAILURE);
    }
     rdma_ack_cm_event(event);
 }
 
 /* Step 2：建 PD / CQ / QP */
 static void rdma_sender_build_qp(struct rdma_sender_ctx *ctx) {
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
     qp_attr.send_cq  = ctx->cq;
     qp_attr.recv_cq  = ctx->cq;
     qp_attr.qp_type  = IBV_QPT_RC;
     qp_attr.cap.max_send_wr  = 16;
     qp_attr.cap.max_recv_wr  = 16;
     qp_attr.cap.max_send_sge = 1;
     qp_attr.cap.max_recv_sge = 1;
 
     if (rdma_create_qp(ctx->id, ctx->pd, &qp_attr))
         DIE("rdma_create_qp");
 
     ctx->qp = ctx->id->qp;
 }
 
 /* Step 3：发起 connect（对应 rdma_slave_do_connect） */
 static void rdma_sender_do_connect(struct rdma_sender_ctx *ctx) {
     struct rdma_conn_param param;
     memset(&param, 0, sizeof(param));
     param.initiator_depth  = 1;
     param.responder_resources = 1;
     param.rnr_retry_count  = 7;
 
     if (rdma_connect(ctx->id, &param))
         DIE("rdma_connect");
 
     struct rdma_cm_event *event;
     if (rdma_get_cm_event(ctx->ec, &event))
         DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_ESTABLISHED) {
        KVS_LOGW("rdma_sync", "unexpected CM event %d (want ESTABLISHED)", event->event);
        exit(EXIT_FAILURE);
    }
    rdma_ack_cm_event(event);

    KVS_LOGN("rdma_sync", "master connected to slave");
}
 
 /*
  * Step 4：读文件 → 通知从机大小 → 收从机 {addr,rkey,len} → RDMA WRITE → SEND DONE。
  *
  * 握手顺序：
  *   [主机] 读文件，得到 file_size
  *   [主机] pre-post RECV for {addr,rkey,len}  (wr_id=1)
  *   [主机] SEND file_size                     (wr_id=2)
  *   [主机] 等 SEND file_size 完成             (wr_id=2)
  *   [主机] 等 RECV {addr,rkey,len} 完成       (wr_id=1)
  *   [主机] RDMA WRITE                         (wr_id=3)
  *   [主机] SEND DONE                          (wr_id=4)
  *   [主机] 等 WRITE + DONE 完成
  */
 static void rdma_sender_recv_info_write_done(struct rdma_sender_ctx *ctx,
                                               const char *file_path) {
     /* ---- Step A：读取快照文件，确定精确大小 ---- */
     FILE *f = fopen(file_path, "rb");
     if (!f)
         DIE("fopen snapshot");
 
     if (fseek(f, 0, SEEK_END) != 0)
         DIE("fseek end");
     long sz = ftell(f);
     if (sz < 0)
         DIE("ftell");
     if (fseek(f, 0, SEEK_SET) != 0)
         DIE("fseek begin");
 
     size_t file_size = (size_t)sz;
 
     /* 空文件时分配 1 字节避免 malloc(0) 未定义行为；RDMA WRITE 长度也用 1 */
     char *send_buf = malloc(file_size ? file_size : 1);
     if (!send_buf)
         DIE("malloc send_buf");
 
     if (file_size > 0) {
         size_t n = fread(send_buf, 1, file_size, f);
        if (n != file_size) {
            KVS_LOGW_ERRNO("rdma_sync", "fread snapshot");
            exit(EXIT_FAILURE);
        }
     }
     fclose(f);
     KVS_LOGD("rdma_sync", "snapshot file size = %zu bytes, announcing to slave", file_size);
 
     /* ---- Step B：pre-post RECV for {addr,rkey,len}，然后 SEND file_size ---- */
 
     /* pre-post RECV，等从机分配好内存后回发 remote_buf_info */
     struct remote_buf_info info;
     struct ibv_mr *mr_info = ibv_reg_mr(ctx->pd, &info, sizeof(info),
                                          IBV_ACCESS_LOCAL_WRITE);
     if (!mr_info)
         DIE("ibv_reg_mr info");
 
     struct ibv_sge sge_info_recv = {
         .addr   = (uint64_t)(uintptr_t)&info,
         .length = sizeof(info),
         .lkey   = mr_info->lkey,
     };
     struct ibv_recv_wr wr_info_recv = {0}, *bad_recv = NULL;
     wr_info_recv.wr_id   = 1;   /* RECV {addr,rkey,len} */
     wr_info_recv.sg_list = &sge_info_recv;
     wr_info_recv.num_sge = 1;
     if (ibv_post_recv(ctx->qp, &wr_info_recv, &bad_recv))
         DIE("ibv_post_recv info");
 
     /* SEND file_size 给从机 */
     struct rdma_filesize_msg fsmsg = { .file_size = (uint64_t)file_size };
     struct ibv_mr *mr_fs = ibv_reg_mr(ctx->pd, &fsmsg, sizeof(fsmsg),
                                        IBV_ACCESS_LOCAL_WRITE);
     if (!mr_fs)
         DIE("ibv_reg_mr fsmsg");
 
     struct ibv_sge sge_fs = {
         .addr   = (uint64_t)(uintptr_t)&fsmsg,
         .length = sizeof(fsmsg),
         .lkey   = mr_fs->lkey,
     };
     struct ibv_send_wr wr_fs = {0}, *bad_fs = NULL;
     wr_fs.wr_id     = 2;    /* SEND file_size */
     wr_fs.opcode    = IBV_WR_SEND;
     wr_fs.sg_list   = &sge_fs;
     wr_fs.num_sge   = 1;
     wr_fs.send_flags = IBV_SEND_SIGNALED;
     if (ibv_post_send(ctx->qp, &wr_fs, &bad_fs))
         DIE("ibv_post_send file_size");
 
     /* 等 SEND file_size 完成（wr_id=2），再等 RECV {addr,rkey,len} 完成（wr_id=1） */
     int fs_sent = 0, info_recvd = 0;
    while (!fs_sent || !info_recvd) {
        uint64_t wr_id = rdma_sync_wait_completion(ctx->cq);
        if (wr_id == 2)      fs_sent = 1;
        else if (wr_id == 1) info_recvd = 1;
        else {
            KVS_LOGW("rdma_sync", "unexpected wr_id %" PRIu64 " (expect 1 or 2)", wr_id);
            exit(EXIT_FAILURE);
        }
    }
     ibv_dereg_mr(mr_fs);
     ibv_dereg_mr(mr_info);
 
     KVS_LOGD("rdma_sync", "got slave buffer: addr=0x%016" PRIx64 " rkey=0x%08x len=%u", info.addr, info.rkey,
             info.length);
 
     /* ---- Step C：注册发送缓冲，准备 DONE 消息 ---- */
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
 
     /* ---- Step D：RDMA WRITE + SEND DONE ---- */
     struct ibv_send_wr *bad = NULL;
 
     /* (a) RDMA WRITE */
     struct ibv_sge sge_write = {
         .addr   = (uint64_t)(uintptr_t)send_buf,
         .length = (uint32_t)(file_size ? file_size : 1),
         .lkey   = mr_send->lkey,
     };
     struct ibv_send_wr wr_write = {0};
     wr_write.wr_id               = 3;
     wr_write.opcode              = IBV_WR_RDMA_WRITE;
     wr_write.sg_list             = &sge_write;
     wr_write.num_sge             = 1;
     wr_write.send_flags          = IBV_SEND_SIGNALED;
     wr_write.wr.rdma.remote_addr = info.addr;
     wr_write.wr.rdma.rkey        = info.rkey;
 
     if (ibv_post_send(ctx->qp, &wr_write, &bad))
         DIE("ibv_post_send WRITE");
 
     /* (b) SEND DONE */
     struct ibv_sge sge_done = {
         .addr   = (uint64_t)(uintptr_t)&done_buf,
         .length = sizeof(done_buf),
         .lkey   = mr_done->lkey,
     };
     struct ibv_send_wr wr_done = {0};
     wr_done.wr_id     = 4;
     wr_done.opcode    = IBV_WR_SEND;
     wr_done.sg_list   = &sge_done;
     wr_done.num_sge   = 1;
     wr_done.send_flags = IBV_SEND_SIGNALED;
 
     if (ibv_post_send(ctx->qp, &wr_done, &bad))
         DIE("ibv_post_send DONE");
 
     /* 等两个完成：RDMA WRITE (wr_id=3) + SEND DONE (wr_id=4) */
     uint64_t w1 = rdma_sync_wait_completion(ctx->cq);
     uint64_t w2 = rdma_sync_wait_completion(ctx->cq);
     KVS_LOGD("rdma_sync", "file sent (%zu bytes), completions wr_id=%" PRIu64 " and %" PRIu64, file_size, w1, w2);
 
     ibv_dereg_mr(mr_done);
     ibv_dereg_mr(mr_send);
     free(send_buf);
 }
 
 /* 收尾释放资源（不等 DISCONNECTED 事件，与 rdma_slave_cleanup 保持一致） */
 static void rdma_sender_cleanup(struct rdma_sender_ctx *ctx) {
     rdma_disconnect(ctx->id);
     if (ctx->qp)       rdma_destroy_qp(ctx->id);
     if (ctx->cq)       ibv_destroy_cq(ctx->cq);
     if (ctx->comp_chan) ibv_destroy_comp_channel(ctx->comp_chan);
     if (ctx->pd)       ibv_dealloc_pd(ctx->pd);
     rdma_destroy_id(ctx->id);
     rdma_destroy_event_channel(ctx->ec);
 }
 
 /*
  * 对外接口：主机作为 RDMA 客户端，连接到从机 slave_ip:port，发送 file_path。
  */
 int kvs_rdma_sync_send(const char *slave_ip, const char *port, const char *file_path) {
    if (!slave_ip || !port || !file_path) {
        KVS_LOGW("rdma_sync", "kvs_rdma_sync_send: invalid args");
        return -1;
    }
 
     struct rdma_sender_ctx ctx;
     rdma_sender_connect(&ctx, slave_ip, port);
     rdma_sender_build_qp(&ctx);
     rdma_sender_do_connect(&ctx);
     rdma_sender_recv_info_write_done(&ctx, file_path);
     rdma_sender_cleanup(&ctx);
     return 0;
 }
 
 /* ========================================================================
  * 从机侧 — RDMA SERVER 接收端
  * 监听逻辑来自 rdma_master_file.c（listen / build_qp / accept），
  * 接收逻辑来自 rdma_slave_file.c（expose buf / send info / recv done / write）。
  * ======================================================================== */
 
 struct rdma_recver_ctx {
     struct rdma_event_channel *ec;
     struct rdma_cm_id         *listener;
     struct rdma_cm_id         *id;
     struct ibv_pd             *pd;
     struct ibv_comp_channel   *comp_chan;
     struct ibv_cq             *cq;
     struct ibv_qp             *qp;
 };
 
 /* Step 1：绑定端口并监听，等待主机的 CONNECT_REQUEST */
 static void rdma_recver_listen(struct rdma_recver_ctx *ctx, const char *port) {
     memset(ctx, 0, sizeof(*ctx));
 
     ctx->ec = rdma_create_event_channel();
     if (!ctx->ec)
         DIE("rdma_create_event_channel");
 
     if (rdma_create_id(ctx->ec, &ctx->listener, NULL, RDMA_PS_TCP))
         DIE("rdma_create_id");
 
     struct addrinfo hints, *res;
     memset(&hints, 0, sizeof(hints));
     hints.ai_flags    = AI_PASSIVE;
     hints.ai_family   = AF_INET;
     hints.ai_socktype = SOCK_STREAM;
 
     int ret = getaddrinfo(NULL, port, &hints, &res);
    if (ret) {
        KVS_LOGW("rdma_sync", "getaddrinfo (listen): %s", gai_strerror(ret));
        exit(EXIT_FAILURE);
    }

    if (rdma_bind_addr(ctx->listener, res->ai_addr))
         DIE("rdma_bind_addr");
     freeaddrinfo(res);
 
     if (rdma_listen(ctx->listener, 1))
         DIE("rdma_listen");
 
     KVS_LOGN("rdma_sync", "slave listening on port %s ...", port);
 
     struct rdma_cm_event *event;
     if (rdma_get_cm_event(ctx->ec, &event))
         DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_CONNECT_REQUEST) {
        KVS_LOGW("rdma_sync", "unexpected CM event %d (want CONNECT_REQUEST)", event->event);
        exit(EXIT_FAILURE);
    }
     ctx->id = event->id;
     rdma_ack_cm_event(event);
 }
 
 /* Step 2：建 PD / CQ / QP */
 static void rdma_recver_build_qp(struct rdma_recver_ctx *ctx) {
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
     qp_attr.send_cq  = ctx->cq;
     qp_attr.recv_cq  = ctx->cq;
     qp_attr.qp_type  = IBV_QPT_RC;
     qp_attr.cap.max_send_wr  = 16;
     qp_attr.cap.max_recv_wr  = 16;
     qp_attr.cap.max_send_sge = 1;
     qp_attr.cap.max_recv_sge = 1;
 
     if (rdma_create_qp(ctx->id, ctx->pd, &qp_attr))
         DIE("rdma_create_qp");
 
     ctx->qp = ctx->id->qp;
 }
 
 /* Step 3：接受连接，等待 ESTABLISHED */
 static void rdma_recver_accept(struct rdma_recver_ctx *ctx) {
     struct rdma_conn_param param;
     memset(&param, 0, sizeof(param));
     param.initiator_depth     = 1;
     param.responder_resources = 1;
     param.rnr_retry_count     = 7;
 
     if (rdma_accept(ctx->id, &param))
         DIE("rdma_accept");
 
     struct rdma_cm_event *event;
     if (rdma_get_cm_event(ctx->ec, &event))
         DIE("rdma_get_cm_event");
    if (event->event != RDMA_CM_EVENT_ESTABLISHED) {
        KVS_LOGW("rdma_sync", "unexpected CM event %d (want ESTABLISHED)", event->event);
        exit(EXIT_FAILURE);
    }
    rdma_ack_cm_event(event);

    KVS_LOGN("rdma_sync", "slave connection ESTABLISHED, waiting for master RDMA WRITE");
}
 
 /*
  * Step 4：先收主机发来的 file_size，按需申请内存，暴露给主机 RDMA WRITE，等 DONE，落盘。
  *
  * 握手顺序：
  *   [从机] pre-post RECV for file_size          (wr_id=1)
  *   [从机] 等 RECV file_size 完成               (wr_id=1)
  *   [从机] 按 file_size 申请等量内存，注册 MR
  *   [从机] pre-post RECV for DONE               (wr_id=2)
  *   [从机] SEND {addr,rkey,len}                 (wr_id=3)
  *   [从机] 等 SEND {addr,rkey,len} 完成 (wr_id=3) 及 RECV DONE 完成 (wr_id=2)
  *   [从机] 落盘 file_size 字节
  */
 static void rdma_recver_expose_recv_file(struct rdma_recver_ctx *ctx,
                                           const char *out_path) {
     /* ---- Step B：RECV file_size ---- */
     struct rdma_filesize_msg fsmsg;
     struct ibv_mr *mr_fs = ibv_reg_mr(ctx->pd, &fsmsg, sizeof(fsmsg),
                                        IBV_ACCESS_LOCAL_WRITE);
     if (!mr_fs)
         DIE("ibv_reg_mr fsmsg");
 
     struct ibv_sge sge_fs_recv = {
         .addr   = (uint64_t)(uintptr_t)&fsmsg,
         .length = sizeof(fsmsg),
         .lkey   = mr_fs->lkey,
     };
     struct ibv_recv_wr wr_fs_recv = {0}, *bad_recv = NULL;
     wr_fs_recv.wr_id   = 1;    /* RECV file_size */
     wr_fs_recv.sg_list = &sge_fs_recv;
     wr_fs_recv.num_sge = 1;
     if (ibv_post_recv(ctx->qp, &wr_fs_recv, &bad_recv))
         DIE("ibv_post_recv file_size");
 
     /* 等主机发来 file_size */
     uint64_t wr_id = rdma_sync_wait_completion(ctx->cq);
    if (wr_id != 1) {
        KVS_LOGW("rdma_sync", "unexpected wr_id %" PRIu64 " (want 1)", wr_id);
        exit(EXIT_FAILURE);
    }
     ibv_dereg_mr(mr_fs);
 
     size_t file_size = (size_t)fsmsg.file_size;
     KVS_LOGN("rdma_sync", "slave got file_size = %zu bytes, allocating buffer", file_size);
 
     /* ---- Step C：按 file_size 精确申请，注册 MR ---- */
     /* 空文件时至少分配 1 字节，避免 malloc(0) 未定义行为；MR len 同步设为 1 */
     size_t alloc_size = file_size ? file_size : 1;
     char *buf = calloc(1, alloc_size);
     if (!buf)
         DIE("calloc buf");
 
     struct ibv_mr *mr_buf =
         ibv_reg_mr(ctx->pd, buf, alloc_size,
                    IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
     if (!mr_buf)
         DIE("ibv_reg_mr buf");
 
     struct remote_buf_info info;
     info.addr   = (uint64_t)(uintptr_t)buf;
     info.rkey   = mr_buf->rkey;
     info.length = (uint32_t)alloc_size;
 
     struct ibv_mr *mr_info =
         ibv_reg_mr(ctx->pd, &info, sizeof(info), IBV_ACCESS_LOCAL_WRITE);
     if (!mr_info)
         DIE("ibv_reg_mr info");
 
     /* ---- Step D：pre-post RECV DONE，SEND {addr,rkey,len} ---- */
 
     /* pre-post RECV for DONE（主机 RDMA WRITE 完成后会发 DONE） */
     struct rdma_done_msg done_buf;
     memset(&done_buf, 0, sizeof(done_buf));
     struct ibv_mr *mr_done =
         ibv_reg_mr(ctx->pd, &done_buf, sizeof(done_buf), IBV_ACCESS_LOCAL_WRITE);
     if (!mr_done)
         DIE("ibv_reg_mr done");
 
     struct ibv_sge sge_done_recv = {
         .addr   = (uint64_t)(uintptr_t)&done_buf,
         .length = sizeof(done_buf),
         .lkey   = mr_done->lkey,
     };
     struct ibv_recv_wr wr_done_recv = {0}, *bad_done_recv = NULL;
     wr_done_recv.wr_id   = 2;   /* RECV DONE */
     wr_done_recv.sg_list = &sge_done_recv;
     wr_done_recv.num_sge = 1;
     if (ibv_post_recv(ctx->qp, &wr_done_recv, &bad_done_recv))
         DIE("ibv_post_recv DONE");
 
     /* SEND {addr, rkey, len} 给主机，主机收到后开始 RDMA WRITE */
     struct ibv_sge sge_info_send = {
         .addr   = (uint64_t)(uintptr_t)&info,
         .length = sizeof(info),
         .lkey   = mr_info->lkey,
     };
     struct ibv_send_wr wr_info_send = {0}, *bad_send = NULL;
     wr_info_send.wr_id     = 3;     /* SEND {addr,rkey,len} */
     wr_info_send.opcode    = IBV_WR_SEND;
     wr_info_send.sg_list   = &sge_info_send;
     wr_info_send.num_sge   = 1;
     wr_info_send.send_flags = IBV_SEND_SIGNALED;
     if (ibv_post_send(ctx->qp, &wr_info_send, &bad_send))
         DIE("ibv_post_send info");
 
     /* 等两个完成：SEND {addr,rkey,len} (wr_id=3) 及 RECV DONE (wr_id=2) */
     int info_sent = 0, got_done = 0;
    while (!info_sent || !got_done) {
        wr_id = rdma_sync_wait_completion(ctx->cq);
        if (wr_id == 3)      info_sent = 1;
        else if (wr_id == 2) got_done  = 1;
        else {
            KVS_LOGW("rdma_sync", "unexpected wr_id %" PRIu64 " (expect 2 or 3)", wr_id);
            exit(EXIT_FAILURE);
        }
    }
 
     /* ---- 落盘：只写 file_size 字节 ---- */
     KVS_LOGN("rdma_sync", "RDMA WRITE complete (%" PRIu64 " bytes), writing to '%s'", done_buf.file_size, out_path);
 
     FILE *f = fopen(out_path, "wb");
     if (!f)
         DIE("fopen out_path");
 
     size_t written = fwrite(buf, 1, (size_t)done_buf.file_size, f);
     fclose(f);
 
    if (written != (size_t)done_buf.file_size) {
        KVS_LOGW_ERRNO("rdma_sync", "fwrite");
        exit(EXIT_FAILURE);
    }
    KVS_LOGN("rdma_sync", "wrote %zu bytes to '%s'", written, out_path);
 
     ibv_dereg_mr(mr_done);
     ibv_dereg_mr(mr_info);
     ibv_dereg_mr(mr_buf);
     free(buf);
 }
 
 /* 收尾释放资源 */
 static void rdma_recver_cleanup(struct rdma_recver_ctx *ctx) {
     rdma_disconnect(ctx->id);
     if (ctx->qp)        rdma_destroy_qp(ctx->id);
     if (ctx->cq)        ibv_destroy_cq(ctx->cq);
     if (ctx->comp_chan)  ibv_destroy_comp_channel(ctx->comp_chan);
     if (ctx->pd)        ibv_dealloc_pd(ctx->pd);
     rdma_destroy_id(ctx->id);
     rdma_destroy_id(ctx->listener);
     rdma_destroy_event_channel(ctx->ec);
 }
 
 /*
  * 对外接口：从机作为 RDMA 服务端，监听 port，接收文件写入 out_path。
  */
 int kvs_rdma_sync_recv(const char *port, const char *out_path) {
    if (!port || !out_path) {
        KVS_LOGW("rdma_sync", "kvs_rdma_sync_recv: invalid args");
        return -1;
    }
 
     struct rdma_recver_ctx ctx;
     rdma_recver_listen(&ctx, port);
     rdma_recver_build_qp(&ctx);
     rdma_recver_accept(&ctx);
     rdma_recver_expose_recv_file(&ctx, out_path);
     rdma_recver_cleanup(&ctx);
     return 0;
 }
 