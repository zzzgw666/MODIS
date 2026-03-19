#include "test_ringbuf.skel.h"
#include <arpa/inet.h>
#include <bpf/libbpf.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

// ============================================================================
// 配置宏：必须和 BPF 代码中的 MAX_DATA_SIZE 保持一致
// ============================================================================
#define MAX_DATA_SIZE (65535) // 最大接收数据大小（字节），当前设置为 1MB
// 注意：这个值必须和 test_ringbuf.bpf.c 中的 MAX_DATA_SIZE 完全一致！

#define SLAVE_IP "192.168.150.148" // 从机 IP（固定）
#define DEFAULT_LISTEN_PORT 1997   // 默认监听端口
#define MAXDISPLAY 20
#define DISPLAY 0  // 0=关闭调试输出（只保留核心转发+错误/警告），1=完整调试输出

#define OUTPUT_FILENAME "recv_data.txt"  // 固定输出文件名

struct event {
    int pid;
    int uid;
    int fd;
    char comm[16];
    long ret;
    int read_err;
    __u64 buf_ptr;
    __u32 copy_len_used;
    char data[MAX_DATA_SIZE]; // 使用宏定义，必须和 BPF 代码一致
};

static volatile bool exiting = false;
static int slave_fd = -1; // 从机的 socket fd（-1 表示未连接）

static void sig_handler(int sig) {
    exiting = true;
    if (slave_fd >= 0) {
        close(slave_fd);
        slave_fd = -1;
    }
}

// ============================================================================
// 循环发送函数：确保完整发送所有数据
// ============================================================================
static ssize_t send_all(int fd, const void* buf, size_t len) {
    const char* ptr = (const char*)buf;
    size_t total_sent = 0;

    while (total_sent < len) {
        ssize_t sent = send(fd, ptr + total_sent, len - total_sent, 0);
        if (sent < 0) {
            if (errno == EINTR) {
                continue; // 被信号中断，重试
            }
            return -1; // 发送失败
        }
        if (sent == 0) {
            return total_sent; // 连接已关闭
        }
        total_sent += sent;
    }

    return total_sent;
}

// ============================================================================
// 等待从机连接（只检查 IP 地址）
// ============================================================================
static int wait_for_slave_connection(int listen_port) {
    int listen_fd;
    struct sockaddr_in server_addr, client_addr;
    socklen_t client_len = sizeof(client_addr);

    // 创建监听 socket
    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("创建监听 socket 失败");
        return -1;
    }

    // 设置 SO_REUSEADDR 选项
    int opt = 1;
    if (setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        perror("setsockopt 失败");
        close(listen_fd);
        return -1;
    }

    // 绑定地址
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(listen_port);

    if (bind(listen_fd, (struct sockaddr*)&server_addr, sizeof(server_addr)) < 0) {
        perror("绑定端口失败");
        close(listen_fd);
        return -1;
    }

    // 开始监听
    if (listen(listen_fd, 1) < 0) {
        perror("监听失败");
        close(listen_fd);
        return -1;
    }

    printf("[转发服务] 开始监听端口 %d，等待从机连接...\n", listen_port);
    printf("[转发服务] 只接受来自 %s 的连接\n", SLAVE_IP);

    // 等待连接（使用 select 定期检查 exiting 标志）
    while (!exiting) {
        fd_set read_fds;
        struct timeval timeout;
        
        FD_ZERO(&read_fds);
        FD_SET(listen_fd, &read_fds);
        
        // 设置超时为 1 秒，这样可以定期检查 exiting 标志
        timeout.tv_sec = 1;
        timeout.tv_usec = 0;
        
        int ret = select(listen_fd + 1, &read_fds, NULL, NULL, &timeout);
        
        if (ret < 0) {
            if (errno == EINTR) {
                // 被信号中断，检查是否要退出
                if (exiting) {
                    break;
                }
                continue;
            }
            perror("select 失败");
            break;
        }
        
        if (ret == 0) {
            // 超时，继续循环检查 exiting
            continue;
        }
        
        // 有连接到达
        if (FD_ISSET(listen_fd, &read_fds)) {
            int client_fd = accept(listen_fd, (struct sockaddr*)&client_addr, &client_len);
            if (client_fd < 0) {
                if (errno == EINTR) {
                    if (exiting) {
                        break;
                    }
                    continue;
                }
                perror("accept 失败");
                continue;
            }

            // 检查连接的 IP 地址
            char client_ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &client_addr.sin_addr, client_ip, sizeof(client_ip));
            int client_port = ntohs(client_addr.sin_port);

            printf("[转发服务] 收到连接: %s: %d\n", client_ip, client_port);

            // 只验证 IP 地址
            if (strcmp(client_ip, SLAVE_IP) != 0) {
                printf("[转发服务] 拒绝连接：IP 不匹配（期望 %s）\n", SLAVE_IP);
                close(client_fd);
                continue;
            }

            // 连接验证通过
            slave_fd = client_fd;
            printf("[转发服务] ✓ 从机已连接: %s:%d (fd=%d)\n", client_ip, client_port, slave_fd);
            close(listen_fd);
            return 0;
        }
    }

    close(listen_fd);
    return -1;
}

#if DISPLAY
static void print_hex(const char* data, size_t len, size_t max_print) {
    size_t print_len = len < max_print ? len : max_print;
    for (size_t i = 0; i < print_len; i++) {
        printf("%02x ", (unsigned char)data[i]);
        if ((i + 1) % 16 == 0)
            printf("\n");
    }
    if (print_len % 16 != 0)
        printf("\n");
    if (len > max_print)
        printf("... (truncated for display, total %zu bytes)\n", len);
}

// 检查实际有效数据长度
static size_t find_actual_data_len(const char* data, size_t max_len) {
    size_t last_nonzero = 0;
    size_t consecutive_zeros = 0;
    size_t max_consecutive_zeros = 0;

    for (size_t i = 0; i < max_len; i++) {
        if (data[i] != 0) {
            last_nonzero = i;
            consecutive_zeros = 0;
        } else {
            consecutive_zeros++;
            if (consecutive_zeros > max_consecutive_zeros) {
                max_consecutive_zeros = consecutive_zeros;
            }
        }
    }

    if (max_consecutive_zeros > 64 && last_nonzero > 0) {
        printf("  [检测到大量连续 0：%zu 个，最后非零位置：%zu]\n", max_consecutive_zeros, last_nonzero);
        return last_nonzero + 1;
    }

    if (max_len > 100) {
        size_t last_100_nonzero = 0;
        for (size_t i = max_len - 100; i < max_len; i++) {
            if (data[i] != 0) {
                last_100_nonzero = i;
            }
        }
        if (last_100_nonzero == 0) {
            printf("  [警告：最后 100 字节全是 0，可能数据不完整]\n");
        } else {
            printf("  [最后 100 字节中，最后非零位置：%zu]\n", last_100_nonzero);
        }
    }

    return max_len;
}

// 打印字符（可打印字符直接显示，不可打印字符显示转义）
static void print_chars(const char* data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)data[i];
        if (c >= 32 && c < 127) {
            printf("%c", c);
        } else if (c == '\n') {
            printf("\\n");
        } else if (c == '\r') {
            printf("\\r");
        } else if (c == '\t') {
            printf("\\t");
        } else {
            printf(".");
        }
    }
}
#endif

static int handle_event(void* ctx, void* data, size_t data_sz) {
    const struct event* e = data;
    size_t data_len = 0;

    if (e->copy_len_used > 0) {
        data_len = e->copy_len_used;
    } else if (e->ret > 0) {
        data_len = (e->ret < MAX_DATA_SIZE) ? e->ret : MAX_DATA_SIZE;
    }

#if DISPLAY
    size_t actual_data_len = 0;
    size_t max_display = MAXDISPLAY;
    
    if (data_len > 0) {
        actual_data_len = find_actual_data_len(e->data, data_len);
    }

    printf("PID: %-6d UID: %-6d FD: %-4d COMM: %-16s BYTES: %ld buf_ptr=0x%llx",
           e->pid, e->uid, e->fd, e->comm, e->ret, e->buf_ptr);

    printf(" copy_len_used=%u", e->copy_len_used);

    if (actual_data_len < data_len) {
        printf(" actual_data_len=%zu (可能有 %zu 字节的 0)", actual_data_len, data_len - actual_data_len);
    }
#endif

    // 错误和警告信息始终打印
    if (e->ret > MAX_DATA_SIZE) {
        printf("e->ret: %ld (only first %d bytes captured)\n", e->ret, MAX_DATA_SIZE);
    }

    if (e->read_err != 0) {
        printf(" [READ ERROR: %d]\n", e->read_err);
    }

    if (e->read_err != 0 || e->ret <= 0 || data_len == 0) {
        if (e->read_err != 0)
            printf("  Failed to read data from user space (error: %d)\n", e->read_err);
#if DISPLAY
        printf("---\n");
#endif
        return 0;
    }

#if DISPLAY
    size_t display_len = actual_data_len > 0 ? actual_data_len : data_len;
    printf("\n");
    printf("DATA (%zu bytes captured, %ld bytes total, copy_len_used=%u, actual_data_len=%zu):\n",
           display_len, e->ret, e->copy_len_used, actual_data_len);

    // 打印前100个字符
    printf("  [数据开头 100 字符]: ");
    size_t first_100 = data_len < 100 ? data_len : 100;
    print_chars(e->data, first_100);
    printf("\n");

    // 打印后100个字符（如果数据长度大于100字符）
    if (data_len > 100) {
        printf("  [数据结尾 100 字符]: ");
        size_t last_100 = data_len < 200 ? data_len - first_100 : 100;
        print_chars(e->data + data_len - last_100, last_100);
        printf("\n");
    }
#endif

    // ============================================================================
    // 转发数据到从机
    // ============================================================================
    if (slave_fd >= 0) {
        // 从机已连接，原封不动转发数据
        ssize_t sent = send_all(slave_fd, e->data, data_len);
        if (sent < 0) {
            printf("  [转发失败: %s，关闭从机连接]\n", strerror(errno));
            close(slave_fd);
            slave_fd = -1;
        } else if ((size_t)sent != data_len) {
            printf("  [转发警告: 部分发送 %zd/%zu 字节]\n", sent, data_len);
        } else {
#if DISPLAY
            printf("  [已转发 %zu 字节到从机]\n", data_len);
#endif
        }
    }

#if DISPLAY
    // 保存完整数据到文件（追加模式）
    FILE* f = fopen(OUTPUT_FILENAME, "ab");  // "ab" = append binary mode
    if (f) {
        fwrite(e->data, 1, data_len, f);
        fclose(f);
        printf("  [数据已追加到文件: %s (%zu 字节)]\n", OUTPUT_FILENAME, data_len);
    } else {
        printf("  [警告：无法打开文件 %s: %s]\n", OUTPUT_FILENAME, strerror(errno));
    }

    // 尝试按"看上去是不是文本"简单判断
    int is_text = 1;
    size_t check_len = display_len < 32 ? display_len : 32;
    for (size_t i = 0; i < check_len; i++) {
        unsigned char c = (unsigned char)e->data[i];
        if (c != '\0' && c != '\r' && c != '\n' && (c < 32 || c >= 127)) {
            is_text = 0;
            break;
        }
    }

    if (is_text) {
        printf("  Text (first %zu bytes): [", display_len < max_display ? display_len : max_display);
        size_t limit = display_len < max_display ? display_len : max_display;
        for (size_t i = 0; i < limit; i++) {
            unsigned char c = (unsigned char)e->data[i];
            if (c >= 32 && c < 127) {
                printf("%c", c);
            } else if (c == '\n') {
                printf("\\n");
            } else if (c == '\r') {
                printf("\\r");
            } else {
                printf(".");
            }
        }
        printf("]\n");
        if (display_len > max_display)
            printf("  ... (还有 %zu 字节未显示，完整数据已保存到文件 %s)\n",
                   display_len - max_display, OUTPUT_FILENAME);
    }

    printf("---------------------------------------------------------------------------------------------------------\n");
#endif
    return 0;
}

int main(int argc, char** argv) {
    struct test_ringbuf_bpf* skel;
    struct ring_buffer* rb = NULL;
    int err;
    int listen_port = DEFAULT_LISTEN_PORT;  // 默认端口

    // ============================================================================
    // 解析命令行参数：第一个参数直接是端口号
    // ============================================================================
    if (argc >= 2) {
        listen_port = atoi(argv[1]);
        if (listen_port <= 0 || listen_port > 65535) {
            fprintf(stderr, "错误：端口号必须在 1-65535 之间\n");
            return 1;
        }
    }

    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    // ============================================================================
    // 第一步：等待从机连接（必须先连接，再启动 BPF）
    // ============================================================================
    printf("========================================\n");
    printf("等待从机连接（监听端口: %d）...\n", listen_port);
    if (wait_for_slave_connection(listen_port) < 0) {
        fprintf(stderr, "等待从机连接失败或程序退出\n");
        return 1;
    }

    printf("\n");
    printf("========================================\n");
    printf("从机已连接，开始加载 BPF 程序...\n");
    printf("========================================\n");

    // ============================================================================
    // 第二步：从机连接成功后，加载并启动 BPF 程序
    // ============================================================================
    skel = test_ringbuf_bpf__open_and_load();
    if (!skel) {
        fprintf(stderr, "加载BPF程序失败！\n");
        if (slave_fd >= 0) {
            close(slave_fd);
            slave_fd = -1;
        }
        return 1;
    }

    err = test_ringbuf_bpf__attach(skel);
    if (err) {
        fprintf(stderr, "挂载BPF程序失败: %d\n", err);
        if (slave_fd >= 0) {
            close(slave_fd);
            slave_fd = -1;
        }
        goto cleanup;
    }

    rb = ring_buffer__new(bpf_map__fd(skel->maps.rb), handle_event, NULL, NULL);
    if (!rb) {
        fprintf(stderr, "创建RingBuf失败！\n");
        err = -1;
        if (slave_fd >= 0) {
            close(slave_fd);
            slave_fd = -1;
        }
        goto cleanup;
    }

    printf("开始监听kvstore进程的recvfrom调用（每次直接打印一条 event，按Ctrl+C退出）...\n");
    printf("数据将自动追加到文件: %s\n", OUTPUT_FILENAME);
    printf("数据将自动转发到从机 %s\n", SLAVE_IP);
    printf("最大接收范围：%d 字节 (%.2f KB)\n", MAX_DATA_SIZE, MAX_DATA_SIZE / 1024.0);
    printf("========================================\n");

    // ============================================================================
    // 第三步：主循环，处理 BPF 事件并转发
    // ============================================================================
    while (!exiting) {
        // 检查从机连接是否断开
        if (slave_fd >= 0) {
            char dummy;
            if (recv(slave_fd, &dummy, 1, MSG_PEEK | MSG_DONTWAIT) == 0) {
                printf("[转发服务] 从机连接已断开\n");
                close(slave_fd);
                slave_fd = -1;
            }
        }

        err = ring_buffer__poll(rb, 100);
        if (err == -EINTR) {
            // 被信号打断（比如 Ctrl+C），如果已经标记退出，就直接跳出循环
            if (exiting) {
                break;
            }
            err = 0;
            continue;
        }
        if (err < 0) {
            fprintf(stderr, "轮询RingBuf失败: %d\n", err);
            break;
        }
    }

cleanup:
    ring_buffer__free(rb);
    test_ringbuf_bpf__destroy(skel);

    if (slave_fd >= 0) {
        close(slave_fd);
        slave_fd = -1;
    }

    return err < 0 ? -err : 0;
}