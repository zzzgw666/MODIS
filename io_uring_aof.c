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
    char*  buf;  /* 包含 4 字节长度头 + 完整 RESP 命令的连续缓冲区 */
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

    /* 1. 为写请求与数据缓冲区分配内存 */
    aof_write_req_t* req = (aof_write_req_t*)kvs_malloc(sizeof(aof_write_req_t));
    if (!req) {
        fprintf(stderr, "[io_uring_aof] kvs_malloc req failed, skip async AOF\n");
        return -1;
    }
    memset(req, 0, sizeof(aof_write_req_t));

    /* 4 字节长度头 + 实际 RESP 命令 */
    size_t total = 4 + len;
    req->buf     = (char*)kvs_malloc(total);
    if (!req->buf) {
        fprintf(stderr, "[io_uring_aof] kvs_malloc buf failed, skip async AOF\n");
        kvs_free(req);
        return -1;
    }
    req->len = total;

    /* 2. 构造 AOF 数据：先写 4 字节网络字节序长度头，再拷贝完整命令 */
    uint32_t net_len = htonl((uint32_t)len);
    memcpy(req->buf, &net_len, 4);
    memcpy(req->buf + 4, cmd, len);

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

void aof_io_uring_shutdown(void) {
}

#endif /* ENABLE_IO_URING_AOF */

