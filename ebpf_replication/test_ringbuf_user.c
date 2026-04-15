#include "test_ringbuf.skel.h"
#include <arpa/inet.h>
#include <bpf/libbpf.h>
#include <errno.h>
#include <netinet/in.h>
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
        ssize_t n = send(fd, p + sent_total, len - sent_total, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent_total += (size_t)n;
    }
    return 0;
}

static void ensure_sync_connected_once(void) {
#if ENABLE_SYNC_FORWARD
    if (g_sync_fd >= 0) {
        return;
    }
    /* 注意：为了不影响抓包打印顺序，这里只尝试一次连接，不做循环重连。 */
    g_sync_fd = connect_sync_target();
    if (g_sync_fd >= 0) {
        printf("[sync] connected %s:%d\n", SYNC_SLAVE_IP, SYNC_SLAVE_PORT);
    }
#endif
}

// 只把每个 event 的 data 按顺序写入文件，不做转发/检查/打印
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

    // 这次没抓到数据或者读失败就直接跳过
    if (e->read_err != 0 || e->ret <= 0 || data_len == 0) {
        return 0;
    }
    
    // printf("%*s", (int)e->ret, e->data);

#if ENABLE_SYNC_FORWARD
    /* 先打印，再尝试连接/发送，保证 stdout 输出顺序不被网络逻辑打乱 */
    ensure_sync_connected_once();
    if (g_sync_fd >= 0) {
        if (send_all(g_sync_fd, e->data, data_len) != 0) {
            close(g_sync_fd);
            g_sync_fd = -1;
        }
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
    printf("捕获 kvstore 的 recvfrom payload（stdout 输出）\n");
#if ENABLE_SYNC_FORWARD
    printf("同步转发目标: %s:%d\n", SYNC_SLAVE_IP, SYNC_SLAVE_PORT);
#endif
    printf("按 Ctrl+C 退出。\n");
    printf("========================================\n");

#if ENABLE_SYNC_FORWARD
    /* 启动时先尝试连一次，失败就由 handle_event 里按需重连 */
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
        err = ring_buffer__poll(rb, 100);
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
    }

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
// #include "test_ringbuf.skel.h"
// #include <bpf/libbpf.h>
// #include <errno.h>
// #include <signal.h>
// #include <stdio.h>
// #include <stdlib.h>
// #include <string.h>
// #include <sys/time.h>
// #include <unistd.h>

// // ============================================================================
// // 配置宏：必须和 BPF 代码中的 MAX_DATA_SIZE 保持一致
// // ============================================================================
// #define MAX_DATA_SIZE (1024) // 和 test_ringbuf.bpf.c 中保持一致

// #define OUTPUT_FILENAME "recv_data.txt"  // 只往这个文件里写

// struct event {
//     int pid;
//     int uid;
//     int fd;
//     char comm[16];
//     long ret;
//     int read_err;
//     __u64 buf_ptr;
//     __u32 copy_len_used;
//     char data[MAX_DATA_SIZE];
// };

// static volatile bool exiting = false;

// static void sig_handler(int sig) {
//     (void)sig;
//     exiting = true;
// }

// static void print_escaped_fixed_len(const char *buf, size_t len) {
//     for (size_t i = 0; i < len; i++) {
//         unsigned char c = (unsigned char)buf[i];
//         if (c == '\r') {
//             fputs("\\r", stdout);
//         } else if (c == '\n') {
//             fputs("\\n", stdout);
//         } else if (c == '\\') {
//             fputs("\\\\", stdout);
//         } else if (c >= 32 && c < 127) {
//             fputc((int)c, stdout);
//         } else {
//             fprintf(stdout, "\\x%02x", c);
//         }
//     }
// }

// // 只把每个 event 的 data 按顺序写入文件，不做转发/检查/打印
// static int handle_event(void *ctx, void *data, size_t data_sz) {
//     (void)ctx;
//     (void)data_sz;

//     const struct event *e = data;
//     size_t data_len = 0;

//     if (e->copy_len_used > 0) {
//         data_len = e->copy_len_used;
//     } else if (e->ret > 0) {
//         data_len = (e->ret < MAX_DATA_SIZE) ? (size_t)e->ret : (size_t)MAX_DATA_SIZE;
//     }

//     // 这次没抓到数据或者读失败就直接跳过
//     if (e->read_err != 0 || e->ret <= 0 || data_len == 0) {
//         return 0;
//     }
    
//     printf("%*s", (int)e->ret, e->data);
//     // printf("ret=%ld copy_len=%u\n", e->ret, e->copy_len_used);
//     // fputs("[", stdout);
//     // print_escaped_fixed_len(e->data, data_len);
//     // fputs("]\n", stdout);

//     // // 第一次写用 wb 清空文件，之后用 ab 追加
//     // static int file_inited = 0;
//     // FILE *f = fopen(OUTPUT_FILENAME, file_inited ? "ab" : "wb");
//     // if (!f) {
//     //     perror("fopen recv_data.txt");
//     //     return 0;
//     // }
//     // file_inited = 1;

//     // fwrite(e->data, 1, data_len, f);
//     // fclose(f);

//     return 0;
// }

// int main(int argc, char **argv) {
//     (void)argc;
//     (void)argv;

//     struct test_ringbuf_bpf *skel = NULL;
//     struct ring_buffer *rb = NULL;
//     int err = 0;

//     signal(SIGINT, sig_handler);
//     signal(SIGTERM, sig_handler);

//     // printf("========================================\n");
//     // printf("加载 BPF 程序，捕获 kvstore 的 recvfrom 数据到文件: %s\n", OUTPUT_FILENAME);
//     // printf("按 Ctrl+C 退出。\n");
//     // printf("========================================\n");

//     skel = test_ringbuf_bpf__open_and_load();
//     if (!skel) {
//         fprintf(stderr, "加载BPF程序失败！\n");
//         return 1;
//     }

//     err = test_ringbuf_bpf__attach(skel);
//     if (err) {
//         fprintf(stderr, "挂载BPF程序失败: %d\n", err);
//         goto cleanup;
//     }

//     rb = ring_buffer__new(bpf_map__fd(skel->maps.rb), handle_event, NULL, NULL);
//     if (!rb) {
//         fprintf(stderr, "创建RingBuf失败！\n");
//         err = -1;
//         goto cleanup;
//     }

//     while (!exiting) {
//         err = ring_buffer__poll(rb, 100);
//         if (err == -EINTR) {
//             if (exiting)
//                 break;
//             err = 0;
//             continue;
//         }
//         if (err < 0) {
//             fprintf(stderr, "轮询RingBuf失败: %d\n", err);
//             break;
//         }
//     }

// cleanup:
//     if (rb) {
//         ring_buffer__free(rb);
//     }
//     if (skel) {
//         test_ringbuf_bpf__destroy(skel);
//     }

//     return err < 0 ? -err : 0;
// }