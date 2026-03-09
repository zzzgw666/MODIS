#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <stdint.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/time.h>

/* ================== 配置宏定义 ================== */
#define SERVER_IP           "127.0.0.1"
#define SERVER_PORT         2000

// 缓冲区大小
#define BUF_LEN_STR         16   // 长度字符串缓冲区（最大int约10位）
#define BUF_COUNT_STR       16   // 命令数量字符串缓冲区
#define BUF_CMD             256  // 单条命令构建缓冲区
#define BUF_PACKET          (BUF_CMD + 4)  // 发送包缓冲区（命令+4字节头）
#define BUF_KEY             32   // Key缓冲区
#define BUF_VALUE           32   // Value缓冲区

// 统计相关
#define REPORT_INTERVAL_COMMANDS  50000ULL   // 每 5 万条命令打印一次统计信息

/* ================== 工具函数 ================== */

// 可靠发送
void send_all(int sockfd, const char *buf, uint32_t len) {
    uint32_t total_sent = 0;
    while (total_sent < len) {
        int n = send(sockfd, buf + total_sent, len - total_sent, 0);
        if (n <= 0) {
            perror("[Error] Send failed");
            exit(1);
        }
        total_sent += n;
    }
}

// 构建 RESP 格式的块字符串：$<length>\r\n<content>\r\n
int build_resp_bulk_string(char *buf, const char *str, int str_len) {
    int offset = 0;
    buf[offset++] = '$';

    // 将长度转为字符串
    char len_str[BUF_LEN_STR];
    int len_str_len = sprintf(len_str, "%d", str_len);
    memcpy(buf + offset, len_str, len_str_len);
    offset += len_str_len;

    // 添加 \r\n
    buf[offset++] = '\r';
    buf[offset++] = '\n';

    // 添加内容
    memcpy(buf + offset, str, str_len);
    offset += str_len;

    // 添加结尾 \r\n
    buf[offset++] = '\r';
    buf[offset++] = '\n';

    return offset;
}

// 构建 RESP 格式的数组命令：*<count>\r\n$len\r\ncmd\r\n[$len\r\nkey\r\n][$len\r\nvalue\r\n]
int build_resp_command(char *buf, const char *cmd, const char *key, const char *value) {
    int offset = 0;

    // 计算参数个数
    int argc = 1;  // 至少包含命令本身
    if (key != NULL) argc++;
    if (value != NULL) argc++;

    // 构建数组头：*<count>\r\n
    buf[offset++] = '*';
    char count_str[BUF_COUNT_STR];
    int count_str_len = sprintf(count_str, "%d", argc);
    memcpy(buf + offset, count_str, count_str_len);
    offset += count_str_len;
    buf[offset++] = '\r';
    buf[offset++] = '\n';

    // 添加命令名
    int cmd_len = (int)strlen(cmd);
    offset += build_resp_bulk_string(buf + offset, cmd, cmd_len);

    // 添加 key（如果有）
    if (key != NULL) {
        int key_len = (int)strlen(key);
        offset += build_resp_bulk_string(buf + offset, key, key_len);
    }

    // 添加 value（如果有）
    if (value != NULL) {
        int value_len = (int)strlen(value);
        offset += build_resp_bulk_string(buf + offset, value, value_len);
    }

    return offset;
}

// 发送一条命令并完整接收响应，但不做解析，只是丢弃
int send_command_and_discard_resp(int sockfd,
                                  const char *cmd,
                                  const char *key,
                                  const char *value) {
    // 构建命令
    char cmd_buf[BUF_CMD];
    int cmd_len = build_resp_command(cmd_buf, cmd, key, value);

    // 构建发送包（4字节头 + 命令）
    char packet[BUF_PACKET];
    uint32_t total_len = (uint32_t)cmd_len;
    uint32_t net_len = htonl(total_len);
    memcpy(packet, &net_len, 4);
    memcpy(packet + 4, cmd_buf, cmd_len);

    // 发送
    send_all(sockfd, packet, 4 + cmd_len);

    // 接收响应头（4 字节长度）
    uint32_t resp_total_len = 0;
    int n = recv(sockfd, &resp_total_len, 4, 0);
    if (n != 4) {
        fprintf(stderr, "[Error] 接收响应头失败（返回值=%d）\n", n);
        return -1;
    }

    uint32_t resp_len = ntohl(resp_total_len);
    if (resp_len == 0) {
        // 空响应，直接返回
        return 0;
    }

    // 接收响应体并丢弃
    char *resp_buf = (char *)malloc(resp_len);
    if (!resp_buf) {
        fprintf(stderr, "[Error] 分配响应缓冲区失败（%u 字节）\n", resp_len);
        return -1;
    }

    uint32_t received = 0;
    while (received < resp_len) {
        n = recv(sockfd, resp_buf + received, resp_len - received, 0);
        if (n <= 0) {
            fprintf(stderr, "[Error] 接收响应数据失败（已收 %u / 期望 %u）\n",
                    received, resp_len);
            free(resp_buf);
            return -1;
        }
        received += (uint32_t)n;
    }

    free(resp_buf);
    return 0;
}

/* ================== 主压测逻辑 ================== */

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    printf("========================================\n");
    printf("[Client-RSET-RDEL-Loop] 交替 RSET/RDEL 压测客户端\n");
    printf("服务器: %s:%d\n", SERVER_IP, SERVER_PORT);
    printf("模式: 无限循环，RSET 一条随后 RDEL 一条，数据量基本保持稳定\n");
    printf("统计: 每 %llu 条命令打印一次 QPS 和总耗时\n",
           (unsigned long long)REPORT_INTERVAL_COMMANDS);
    printf("========================================\n\n");

    // 创建 socket
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        perror("[Error] Socket creation failed");
        return -1;
    }

    // 连接服务器
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(SERVER_PORT);
    if (inet_pton(AF_INET, SERVER_IP, &addr.sin_addr) <= 0) {
        perror("[Error] Invalid address");
        close(sockfd);
        return -1;
    }

    if (connect(sockfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("[Error] Connection failed");
        close(sockfd);
        return -1;
    }

    printf("[Client] 已连接到服务器 %s:%d\n\n", SERVER_IP, SERVER_PORT);

    // 统计信息
    uint64_t total_commands = 0;      // 命令总数（RSET + RDEL 都计入）
    uint64_t key_index = 0;           // 用于生成 key/value 的递增编号
    struct timeval start_time;
    gettimeofday(&start_time, NULL);

    // 主循环：无限交替 RSET / RDEL
    while (1) {
        char key[BUF_KEY];
        char value[BUF_VALUE];

        // 每一轮使用新的 key，先 RSET 再 RDEL
        key_index++;
        snprintf(key, sizeof(key), "benchkey_%llu",
                 (unsigned long long)key_index);
        snprintf(value, sizeof(value), "benchval_%llu",
                 (unsigned long long)key_index);

        // ========== 发送 RSET ==========
        if (send_command_and_discard_resp(sockfd, "RSET", key, value) != 0) {
            fprintf(stderr, "[Error] RSET 命令失败，key=%s\n", key);
            break;
        }
        total_commands++;

        // ========== 发送 RDEL ==========
        if (send_command_and_discard_resp(sockfd, "RDEL", key, NULL) != 0) {
            fprintf(stderr, "[Error] RDEL 命令失败，key=%s\n", key);
            break;
        }
        total_commands++;

        // ========== 统计输出 ==========
        if (total_commands % REPORT_INTERVAL_COMMANDS == 0) {
            struct timeval now;
            gettimeofday(&now, NULL);
            
            // *** 修复：用有符号整数计算时间差，避免负数溢出 ***
            int64_t elapsed_ms =
                (int64_t)(now.tv_sec - start_time.tv_sec) * 1000LL +
                (int64_t)(now.tv_usec - start_time.tv_usec) / 1000LL;

            if (elapsed_ms <= 0) {
                elapsed_ms = 1; // 避免除零或负数
            }

            double qps = (double)total_commands * 1000.0 / (double)elapsed_ms;

            printf("[统计] 总命令数: %llu, 总耗时: %lld ms, QPS: %.2f\n",
                   (unsigned long long)total_commands,
                   (long long)elapsed_ms,
                   qps);
            fflush(stdout);
        }
    }

    printf("\n[Client] 结束（出现错误或被中断）\n");
    close(sockfd);
    return 0;
}