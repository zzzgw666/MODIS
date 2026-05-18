#include "test_ringbuf.skel.h"
#include <arpa/inet.h>
#include <bpf/libbpf.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

// ============================================================================
// 配置宏：必须和 BPF 代码中的 MAX_DATA_SIZE 保持一致
// ============================================================================
#define MAX_DATA_SIZE (1024) // 和 test_ringbuf.bpf.c 中保持一致

#define OUTPUT_FILENAME "recv_data.txt"  // 只往这个文件里写

/* eBPF replication：作为从机客户端，把抓到的内容同步发给从机 */
#define ENABLE_SYNC_FORWARD 1
#define SYNC_SLAVE_IP   "192.168.150.148"
#define SYNC_SLAVE_PORT 2000

/* 批量发送缓冲：把多个 event 的数据合并后再一次 send，减少 syscall 次数 */
#define BATCH_BUF_SIZE        (64 * 1024)
#define BATCH_FLUSH_THRESHOLD (32 * 1024)

struct event {
    int pid;
    int uid;
    int fd;
    char comm[16];
    long ret;
    int read_err;
    __u64 buf_ptr;
    __u32 copy_len_used;
    char data[MAX_DATA_SIZE];
};

static volatile bool exiting = false;
static int g_sync_fd = -1;

/* 批量发送缓冲 */
static char  g_batch_buf[BATCH_BUF_SIZE];
static size_t g_batch_len = 0;

static void sig_handler(int sig) {
    (void)sig;
    exiting = true;
    if (g_sync_fd >= 0) {
        close(g_sync_fd);
        g_sync_fd = -1;
    }
}

static int connect_sync_target(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)SYNC_SLAVE_PORT);
    if (inet_pton(AF_INET, SYNC_SLAVE_IP, &addr.sin_addr) != 1) {
        printf("inet_pton failed for %s\n", SYNC_SLAVE_IP);
        close(fd);
        return -1;
    }

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        close(fd);
        return -1;
    }
    return fd;
}

static int send_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    size_t sent_total = 0;
    while (sent_total < len) {
        ssize_t n = send(fd, p + sent_total, len - sent_total, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent_total += (size_t)n;
    }
    return 0;
}

static int flush_batch(void) {
    if (g_batch_len == 0 || g_sync_fd < 0) {
        g_batch_len = 0;
        return 0;
    }
    if (send_all(g_sync_fd, g_batch_buf, g_batch_len) != 0) {
        close(g_sync_fd);
        g_sync_fd = -1;
        g_batch_len = 0;
        return -1;
    }
    g_batch_len = 0;
    return 0;
}

static void ensure_sync_connected_once(void) {
#if ENABLE_SYNC_FORWARD
    if (g_sync_fd >= 0) {
        return;
    }
    g_sync_fd = connect_sync_target();
    if (g_sync_fd >= 0) {
        printf("[sync] connected %s:%d\n", SYNC_SLAVE_IP, SYNC_SLAVE_PORT);
    }
#endif
}

static int handle_event(void *ctx, void *data, size_t data_sz) {
    (void)ctx;
    (void)data_sz;

    const struct event *e = data;
    size_t data_len = 0;

    if (e->copy_len_used > 0) {
        data_len = e->copy_len_used;
    } else if (e->ret > 0) {
        data_len = (e->ret < MAX_DATA_SIZE) ? (size_t)e->ret : (size_t)MAX_DATA_SIZE;
    }

    if (e->read_err != 0 || e->ret <= 0 || data_len == 0) {
        return 0;
    }

#if ENABLE_SYNC_FORWARD
    ensure_sync_connected_once();
    if (g_sync_fd >= 0) {
        /* 如果当前 event 放不进积累缓冲，先 flush 再积累 */
        if (g_batch_len + data_len > BATCH_BUF_SIZE) {
            flush_batch();
        }
        memcpy(g_batch_buf + g_batch_len, e->data, data_len);
        g_batch_len += data_len;
    }
#endif

    return 0;
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    struct test_ringbuf_bpf *skel = NULL;
    struct ring_buffer *rb = NULL;
    int err = 0;

    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    printf("========================================\n");
    printf("eBPF 抓包转发（批量模式，batch=%dKB, threshold=%dKB）\n",
           BATCH_BUF_SIZE / 1024, BATCH_FLUSH_THRESHOLD / 1024);
#if ENABLE_SYNC_FORWARD
    printf("同步转发目标: %s:%d\n", SYNC_SLAVE_IP, SYNC_SLAVE_PORT);
#endif
    printf("按 Ctrl+C 退出。\n");
    printf("========================================\n");

#if ENABLE_SYNC_FORWARD
    g_sync_fd = connect_sync_target();
    if (g_sync_fd >= 0) {
        printf("[sync] connected %s:%d\n", SYNC_SLAVE_IP, SYNC_SLAVE_PORT);
    } else {
        printf("[sync] connect failed, will retry\n");
    }
#endif

    skel = test_ringbuf_bpf__open_and_load();
    if (!skel) {
        printf("加载BPF程序失败！\n");
        return 1;
    }

    err = test_ringbuf_bpf__attach(skel);
    if (err) {
        printf("挂载BPF程序失败: %d\n", err);
        goto cleanup;
    }

    rb = ring_buffer__new(bpf_map__fd(skel->maps.rb), handle_event, NULL, NULL);
    if (!rb) {
        printf("创建RingBuf失败！\n");
        err = -1;
        goto cleanup;
    }

    while (!exiting) {
        err = ring_buffer__poll(rb, 10);
        if (err == -EINTR) {
            if (exiting)
                break;
            err = 0;
            continue;
        }
        if (err < 0) {
            printf("轮询RingBuf失败: %d\n", err);
            break;
        }

        /* poll 返回后检查积累缓冲：
         * - 超过阈值：立即 flush，高吞吐下防止无限积压
         * - poll 超时（err==0）且有数据：低负载时及时发送
         */
        if (g_batch_len >= BATCH_FLUSH_THRESHOLD) {
            flush_batch();
        } else if (err == 0 && g_batch_len > 0) {
            flush_batch();
        }
    }

    /* 退出前 flush 残留数据 */
    flush_batch();

cleanup:
    if (rb) {
        ring_buffer__free(rb);
    }
    if (skel) {
        test_ringbuf_bpf__destroy(skel);
    }
    if (g_sync_fd >= 0) {
        close(g_sync_fd);
        g_sync_fd = -1;
    }

    return err < 0 ? -err : 0;
}
