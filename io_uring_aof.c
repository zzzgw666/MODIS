/**
 * io_uring_aof.c
 *
 * 专门负责 AOF 日志的 io_uring 异步写盘逻辑。
 * 所有接口都通过 kvstore.h 中的声明暴露给外部，并由 ENABLE_IO_URING_AOF 宏控制是否启用。
 */

#include "kvstore.h"

#if ENABLE_IO_URING_AOF

#include <liburing.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>

/* 单次提交的最大全局 SQE 数量，可以根据压力调整 */
#define AOF_IO_URING_QUEUE_DEPTH 128

typedef struct aof_write_req_s {
    char*  buf;  /* 完整 RESP 命令的连续缓冲区 */
    size_t len;  /* 总长度 */
} aof_write_req_t;

/* 全局 io_uring 环与 AOF 日志 fd，仅在 ENABLE_IO_URING_AOF 为 1 时存在 */
static struct io_uring g_aof_ring;
static int             g_aof_fd     = -1;
static int             g_full_snapshot_fd = -1;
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

int aof_io_uring_submit_full_snapshot(const char* snapshot_path, const char* data, size_t len) {
    if (!g_aof_inited) {
        return -1;
    }
    if (snapshot_path == NULL) {
        return -1;
    }

    /*
     * 全量快照是“覆盖写”语义：
     * 1) 每次提交前先把文件截断为 0，防止新快照更短时留下旧尾巴。
     * 2) 为了与增量 AOF 的 io_uring 完全隔离，这里为每次快照单独创建一个 io_uring ring，
     *    并且同步等待本次写入完成后再返回。
     */
    if (g_full_snapshot_fd < 0) {
        g_full_snapshot_fd = open(snapshot_path, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
        if (g_full_snapshot_fd < 0) {
            perror("[io_uring_aof] open full snapshot file failed");
            return -1;
        }
    }

    if (ftruncate(g_full_snapshot_fd, 0) < 0) {
        perror("[io_uring_aof] truncate full snapshot file failed");
        return -1;
    }

    if (len == 0) {
        return 0;
    }
    if (data == NULL) {
        return -1;
    }

    aof_write_req_t* req = (aof_write_req_t*)kvs_malloc(sizeof(aof_write_req_t));
    if (!req) {
        fprintf(stderr, "[io_uring_aof] kvs_malloc snapshot req failed\n");
        return -1;
    }
    memset(req, 0, sizeof(aof_write_req_t));

    req->buf = (char*)kvs_malloc(len);
    if (!req->buf) {
        fprintf(stderr, "[io_uring_aof] kvs_malloc snapshot buf failed\n");
        kvs_free(req);
        return -1;
    }
    req->len = len;
    memcpy(req->buf, data, len);

    struct io_uring snapshot_ring;
    memset(&snapshot_ring, 0, sizeof(snapshot_ring));

    int qret = io_uring_queue_init(1, &snapshot_ring, 0);
    if (qret < 0) {
        fprintf(stderr, "[io_uring_aof] io_uring_queue_init for full snapshot failed: %s\n",
                strerror(-qret));
        aof_free_req(req);
        return -1;
    }

    struct io_uring_sqe* sqe = io_uring_get_sqe(&snapshot_ring);
    if (!sqe) {
        fprintf(stderr, "[io_uring_aof] no SQE for full snapshot write\n");
        io_uring_queue_exit(&snapshot_ring);
        aof_free_req(req);
        return -1;
    }

    io_uring_prep_write(sqe, g_full_snapshot_fd, req->buf, req->len, 0);
    io_uring_sqe_set_data(sqe, req);

    int ret = io_uring_submit(&snapshot_ring);
    if (ret < 0) {
        fprintf(stderr, "[io_uring_aof] submit full snapshot write failed: %s\n", strerror(-ret));
        io_uring_queue_exit(&snapshot_ring);
        aof_free_req(req);
        return -1;
    }

    /* 同步等待本次快照写入完成 */
    struct io_uring_cqe* cqe = NULL;
    ret = io_uring_wait_cqe(&snapshot_ring, &cqe);
    if (ret < 0) {
        fprintf(stderr, "[io_uring_aof] wait_cqe for full snapshot failed: %s\n", strerror(-ret));
        io_uring_queue_exit(&snapshot_ring);
        aof_free_req(req);
        return -1;
    }

    if (cqe) {
        if (cqe->res < 0) {
            fprintf(stderr, "[io_uring_aof] full snapshot write failed: %s\n", strerror(-cqe->res));
            io_uring_cqe_seen(&snapshot_ring, cqe);
            io_uring_queue_exit(&snapshot_ring);
            aof_free_req(req);
            return -1;
        }
        io_uring_cqe_seen(&snapshot_ring, cqe);
    }

    io_uring_queue_exit(&snapshot_ring);
    aof_free_req(req);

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
    if (g_full_snapshot_fd >= 0) {
        close(g_full_snapshot_fd);
        g_full_snapshot_fd = -1;
    }

    io_uring_queue_exit(&g_aof_ring);
    memset(&g_aof_ring, 0, sizeof(g_aof_ring));

    g_aof_inited = 0;
    printf("[io_uring_aof] io_uring AOF subsystem shutdown complete\n");
}

#else  /* !ENABLE_IO_URING_AOF */

/* 关闭宏时，提供空实现以防误用，这些函数不会改变任何行为 */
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

#endif /* ENABLE_IO_URING_AOF */

