/**
 * io_uring_aof.c
 *
 * 增量 AOF 与全量快照各自使用独立的 io_uring ring，由不同宏分别控制：
 *  - ENABLE_IO_URING_AOF：增量持久化（server_commands 日志）
 *  - ENABLE_IO_URING_FULL_SNAPSHOT：全量快照写盘（kvs_fp_*，独立 ring）
 */

#include "kvs_alloc.h"
#include "kvstore.h"

#if ENABLE_IO_URING_FULL_SNAPSHOT || ENABLE_IO_URING_AOF

#include <liburing.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>

#endif /* ENABLE_IO_URING_FULL_SNAPSHOT || ENABLE_IO_URING_AOF */

#if ENABLE_IO_URING_FULL_SNAPSHOT

/* ---------- 全量持久化快照专用（与 AOF 完全隔离：独立 ring、独立 fd、前缀 kvs_fp_） ---------- */
#define KVS_FP_IO_URING_QUEUE_DEPTH 256

typedef struct kvs_fp_write_req_s {
    char*  buf;
    size_t len;
} kvs_fp_write_req_t;

static struct io_uring g_kvs_fp_ring;
static int             g_kvs_fp_ring_inited = 0;
static int             g_kvs_fp_fd          = -1;
static uint64_t        g_kvs_fp_next_off    = 0;
static unsigned        g_kvs_fp_pending     = 0;

static void kvs_fp_free_req(kvs_fp_write_req_t* req) {
    if (!req)
        return;
    if (req->buf) {
        kvs_free(req->buf);
        req->buf = NULL;
    }
    kvs_free(req);
}

int kvs_fp_uring_begin(const char* snapshot_path) {
    if (!snapshot_path)
        return -1;
    if (g_kvs_fp_ring_inited) {
        fprintf(stderr, "[kvs_fp_uring] nested begin\n");
        return -1;
    }

    g_kvs_fp_fd = open(snapshot_path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (g_kvs_fp_fd < 0) {
        perror("[kvs_fp_uring] open snapshot file failed");
        return -1;
    }

    int qret = io_uring_queue_init(KVS_FP_IO_URING_QUEUE_DEPTH, &g_kvs_fp_ring, 0);
    if (qret < 0) {
        fprintf(stderr, "[kvs_fp_uring] io_uring_queue_init failed: %s\n", strerror(-qret));
        close(g_kvs_fp_fd);
        g_kvs_fp_fd = -1;
        return -1;
    }

    g_kvs_fp_next_off    = 0;
    g_kvs_fp_pending     = 0;
    g_kvs_fp_ring_inited = 1;
    return 0;
}

void kvs_fp_uring_poll_completions(void) {
    if (!g_kvs_fp_ring_inited)
        return;

    struct io_uring_cqe* cqe = NULL;
    int                  ret;
    while ((ret = io_uring_peek_cqe(&g_kvs_fp_ring, &cqe)) == 0 && cqe != NULL) {
        kvs_fp_write_req_t* req = (kvs_fp_write_req_t*)io_uring_cqe_get_data(cqe);
        if (cqe->res < 0)
            fprintf(stderr, "[kvs_fp_uring] write failed: %s\n", strerror(-cqe->res));
        if (g_kvs_fp_pending > 0)
            g_kvs_fp_pending--;
        kvs_fp_free_req(req);
        io_uring_cqe_seen(&g_kvs_fp_ring, cqe);
        cqe = NULL;
    }
}

int kvs_fp_uring_submit_append(const char* data, size_t len) {
    if (!g_kvs_fp_ring_inited)
        return -1;
    if (len == 0)
        return 0;
    if (data == NULL)
        return -1;

    kvs_fp_write_req_t* req = (kvs_fp_write_req_t*)kvs_malloc(sizeof(kvs_fp_write_req_t));
    if (!req) {
        fprintf(stderr, "[kvs_fp_uring] kvs_malloc req failed\n");
        return -1;
    }
    memset(req, 0, sizeof(kvs_fp_write_req_t));
    req->buf = (char*)kvs_malloc(len);
    if (!req->buf) {
        kvs_free(req);
        return -1;
    }
    memcpy(req->buf, data, len);
    req->len = len;

    uint64_t off = g_kvs_fp_next_off;

    struct io_uring_sqe* sqe = io_uring_get_sqe(&g_kvs_fp_ring);
    if (!sqe) {
        (void)io_uring_submit(&g_kvs_fp_ring);
        sqe = io_uring_get_sqe(&g_kvs_fp_ring);
        if (!sqe) {
            fprintf(stderr, "[kvs_fp_uring] no SQE\n");
            kvs_fp_free_req(req);
            return -1;
        }
    }

    io_uring_prep_write(sqe, g_kvs_fp_fd, req->buf, req->len, off);
    io_uring_sqe_set_data(sqe, req);

    int sret = io_uring_submit(&g_kvs_fp_ring);
    if (sret < 0) {
        fprintf(stderr, "[kvs_fp_uring] submit failed: %s\n", strerror(-sret));
        kvs_fp_free_req(req);
        return -1;
    }

    g_kvs_fp_next_off += len;
    g_kvs_fp_pending++;

    kvs_fp_uring_poll_completions();
    return 0;
}

void kvs_fp_uring_wait_all_completions(void) {
    if (!g_kvs_fp_ring_inited)
        return;

    while (g_kvs_fp_pending > 0) {
        struct io_uring_cqe* cqe = NULL;
        int ret = io_uring_wait_cqe(&g_kvs_fp_ring, &cqe);
        if (ret < 0) {
            fprintf(stderr, "[kvs_fp_uring] wait_cqe failed: %s\n", strerror(-ret));
            break;
        }
        if (cqe) {
            kvs_fp_write_req_t* req = (kvs_fp_write_req_t*)io_uring_cqe_get_data(cqe);
            if (cqe->res < 0)
                fprintf(stderr, "[kvs_fp_uring] write failed: %s\n", strerror(-cqe->res));
            if (g_kvs_fp_pending > 0)
                g_kvs_fp_pending--;
            kvs_fp_free_req(req);
            io_uring_cqe_seen(&g_kvs_fp_ring, cqe);
        }
    }
    /* 再 peek 一次，避免残留 */
    kvs_fp_uring_poll_completions();
}

int kvs_fp_uring_end(void) {
    if (!g_kvs_fp_ring_inited)
        return 0;

    kvs_fp_uring_wait_all_completions();

    io_uring_queue_exit(&g_kvs_fp_ring);
    memset(&g_kvs_fp_ring, 0, sizeof(g_kvs_fp_ring));
    g_kvs_fp_ring_inited = 0;
    g_kvs_fp_next_off    = 0;
    g_kvs_fp_pending     = 0;

    if (g_kvs_fp_fd >= 0) {
        close(g_kvs_fp_fd);
        g_kvs_fp_fd = -1;
    }
    return 0;
}

#endif /* ENABLE_IO_URING_FULL_SNAPSHOT */

#if ENABLE_IO_URING_AOF

/* 单次提交的最大全局 SQE 数量，可以根据压力调整 */
#define AOF_IO_URING_QUEUE_DEPTH 128

typedef struct aof_write_req_s {
    char*  buf;  /* 完整 RESP 命令的连续缓冲区 */
    size_t len;  /* 总长度 */
} aof_write_req_t;

/* 全局 io_uring 环与 AOF 日志 fd，仅在 ENABLE_IO_URING_AOF 为 1 时存在 */
static struct io_uring g_aof_ring;
static int             g_aof_fd     = -1;
static int             g_aof_inited = 0;

/* 内部辅助：释放单个写请求占用的内存（必须使用 kvs_free 与外部保持一致） */
static void aof_free_req(aof_write_req_t* req) {
    if (!req) {
        return;
    }
    if (req->buf) {
        kvs_free(req->buf);
        req->buf = NULL;
    }
    kvs_free(req);
}

int aof_io_uring_init(const char* log_path) {
    if (g_aof_inited) {
        return 0;
    }

    if (!log_path) {
        fprintf(stderr, "[io_uring_aof] invalid log_path\n");
        return -1;
    }

    /* 以 O_APPEND 打开，保证多次 write 的原子追加语义 */
    g_aof_fd = open(log_path, O_CREAT | O_APPEND | O_WRONLY | O_CLOEXEC, 0644);
    if (g_aof_fd < 0) {
        perror("[io_uring_aof] open log file failed");
        return -1;
    }

    int ret = io_uring_queue_init(AOF_IO_URING_QUEUE_DEPTH, &g_aof_ring, 0);
    if (ret < 0) {
        fprintf(stderr, "[io_uring_aof] io_uring_queue_init failed: %s\n", strerror(-ret));
        close(g_aof_fd);
        g_aof_fd = -1;
        return -1;
    }

    g_aof_inited = 1;
    printf("[io_uring_aof] io_uring AOF subsystem initialized (queue depth=%d)\n",
           AOF_IO_URING_QUEUE_DEPTH);
    return 0;
}

/* 轮询已完成的 I/O，并负责释放对应的内存，防止泄漏 */
void aof_io_uring_poll_completions(void) {
    if (!g_aof_inited) {
        return;
    }

    struct io_uring_cqe* cqe = NULL;
    int                  ret;

    /* 使用 peek 模式，非阻塞地把当前 ring 中的完成事件全部取干净 */
    while ((ret = io_uring_peek_cqe(&g_aof_ring, &cqe)) == 0 && cqe != NULL) {
        aof_write_req_t* req = (aof_write_req_t*)io_uring_cqe_get_data(cqe);

        if (cqe->res < 0) {
            /* 写失败，这里只做简单打印，必要时可以考虑同步 fallback */
            fprintf(stderr, "[io_uring_aof] write failed: %s\n", strerror(-cqe->res));
        }

        /* 不论成功失败，都必须释放对应的内存，避免泄漏 */
        aof_free_req(req);
        //告诉内核 “这个完成队列的位空了，可以再放新的东西了
        io_uring_cqe_seen(&g_aof_ring, cqe);
        cqe = NULL;
    }
}

int aof_io_uring_submit(const char* cmd, size_t len) {
    if (!g_aof_inited) {
        /* 未初始化就调用，直接返回错误 */
        return -1;
    }
    if (cmd == NULL || len == 0) {
        return 0;
    }

    aof_write_req_t* req = (aof_write_req_t*)kvs_malloc(sizeof(aof_write_req_t));
    if (!req) {
        fprintf(stderr, "[io_uring_aof] kvs_malloc req failed, skip async AOF\n");
        return -1;
    }
    memset(req, 0, sizeof(aof_write_req_t));

    req->buf = (char*)kvs_malloc(len);
    if (!req->buf) {
        fprintf(stderr, "[io_uring_aof] kvs_malloc buf failed, skip async AOF\n");
        kvs_free(req);
        return -1;
    }
    req->len = len;

    memcpy(req->buf, cmd, len);

    /* 3. 从 SQ 获取一个条目，准备 write 请求 */
    struct io_uring_sqe* sqe = io_uring_get_sqe(&g_aof_ring);

    if (!sqe) {
        /* 队列满，尝试提交一次再试 */
        (void)io_uring_submit(&g_aof_ring);
        sqe = io_uring_get_sqe(&g_aof_ring);
        if (!sqe) {
            fprintf(stderr, "[io_uring_aof] no available SQE, drop this AOF write\n");
            aof_free_req(req);
            return -1;
        }
    }

    /* 使用 O_APPEND 打开文件，因此 offset 可以直接给 0，由内核负责追加偏移 */
    io_uring_prep_write(sqe, g_aof_fd, req->buf, req->len, 0);

// 它会把一个指针（这里是 req）存到 SQE 里的一个专用字段里。
// 等内核处理完这个 I/O 请求，生成 CQE（完成队列条目）时，会把这个指针原封不动地复制到 CQE 里。
// 你在处理 CQE 时（就是之前那段 aof_io_uring_poll_completions 代码里），可以用 io_uring_cqe_get_data(cqe) 把这个指针拿回来，从而找到对应的 req，然后释放它的内存（aof_free_req(req)）。
    io_uring_sqe_set_data(sqe, req);

    int ret = io_uring_submit(&g_aof_ring);
    if (ret < 0) {
        fprintf(stderr, "[io_uring_aof] io_uring_submit failed: %s\n", strerror(-ret));
        aof_free_req(req);
        return -1;
    }

    return 0;
}


void aof_io_uring_shutdown(void) {
    if (!g_aof_inited) {
        return;
    }

    /* 先尽可能把 ring 中残留的完成事件处理掉，释放内存 */
    aof_io_uring_poll_completions();

    if (g_aof_fd >= 0) {
        close(g_aof_fd);
        g_aof_fd = -1;
    }

    io_uring_queue_exit(&g_aof_ring);
    memset(&g_aof_ring, 0, sizeof(g_aof_ring));

    g_aof_inited = 0;
    printf("[io_uring_aof] io_uring AOF subsystem shutdown complete\n");
}

#endif /* ENABLE_IO_URING_AOF */

#if !(ENABLE_IO_URING_FULL_SNAPSHOT || ENABLE_IO_URING_AOF)

/* 两者皆关：提供空实现以防误用 */

int aof_io_uring_init(const char* log_path) {
    (void)log_path;
    return 0;
}

void aof_io_uring_poll_completions(void) {
}

int aof_io_uring_submit(const char* cmd, size_t len) {
    (void)cmd;
    (void)len;
    return 0;
}

int aof_io_uring_submit_full_snapshot(const char* snapshot_path, const char* data, size_t len) {
    (void)snapshot_path;
    (void)data;
    (void)len;
    return 0;
}

int kvs_fp_uring_begin(const char* snapshot_path) {
    (void)snapshot_path;
    return 0;
}

void kvs_fp_uring_poll_completions(void) {
}

int kvs_fp_uring_submit_append(const char* data, size_t len) {
    (void)data;
    (void)len;
    return 0;
}

void kvs_fp_uring_wait_all_completions(void) {
}

int kvs_fp_uring_end(void) {
    return 0;
}

void aof_io_uring_shutdown(void) {
}

#else /*至少开启其一：为未开启的一侧提供空实现 */

#if !ENABLE_IO_URING_FULL_SNAPSHOT

int kvs_fp_uring_begin(const char* snapshot_path) {
    (void)snapshot_path;
    return 0;
}

void kvs_fp_uring_poll_completions(void) {
}

int kvs_fp_uring_submit_append(const char* data, size_t len) {
    (void)data;
    (void)len;
    return 0;
}

void kvs_fp_uring_wait_all_completions(void) {
}

int kvs_fp_uring_end(void) {
    return 0;
}

#endif /* !ENABLE_IO_URING_FULL_SNAPSHOT */

#if !ENABLE_IO_URING_AOF

int aof_io_uring_init(const char* log_path) {
    (void)log_path;
    return 0;
}

void aof_io_uring_poll_completions(void) {
}

int aof_io_uring_submit(const char* cmd, size_t len) {
    (void)cmd;
    (void)len;
    return 0;
}

int aof_io_uring_submit_full_snapshot(const char* snapshot_path, const char* data, size_t len) {
    (void)snapshot_path;
    (void)data;
    (void)len;
    return 0;
}

void aof_io_uring_shutdown(void) {
}

#endif /* !ENABLE_IO_URING_AOF */

#endif /* !(ENABLE_IO_URING_FULL_SNAPSHOT || ENABLE_IO_URING_AOF) */
