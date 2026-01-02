#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <stdint.h>
#include <sys/stat.h>
#include <errno.h>

/* ================== 配置常量 ================== */
#define SERVER_IP           "192.168.150.147"
#define SERVER_PORT         2000
#define MAX_PORTS           20       
#define MAX_CMD_INPUT       1024
#define DOWNLOAD_DIR        "./downloads"
#define BIG_RESP_LIMIT      1000     

/* ============================================= */

void mkdir_p(const char *path) {
    char tmp[MAX_CMD_INPUT];
    char *p = NULL;
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, S_IRWXU);
            *p = '/';
        }
    }
    mkdir(tmp, S_IRWXU);
}

void send_all(int sockfd, const char *buf, uint32_t len) {
    uint32_t total_sent = 0;
    while (total_sent < len) {
        int n = send(sockfd, buf + total_sent, len - total_sent, 0);
        if (n <= 0) { perror("\n[Error] 发送失败"); exit(1); }
        total_sent += n;
    }
}

void receive_and_parse_batch(int sockfd) {
    uint32_t net_total_L = 0;
    if (recv(sockfd, &net_total_L, 4, 0) <= 0) return;
    uint32_t total_L = ntohl(net_total_L);
    if (total_L == 0) return;

    char *buffer = malloc(total_L + 1);
    uint32_t received = 0;
    while (received < total_L) {
        int n = recv(sockfd, buffer + received, total_L - received, 0);
        if (n <= 0) break;
        received += n;
    }
    buffer[total_L] = '\0';

    uint32_t processed = 0;
    int idx = 1;
    printf("\n--- 收到回复 (共 %u 字节载荷) ---\n", total_L);
    while (processed < total_L) {
        if (processed + 4 > total_L) break;
        uint32_t sub_len;
        memcpy(&sub_len, buffer + processed, 4);
        sub_len = ntohl(sub_len);
        char *content = buffer + processed + 4;
        
        if (sub_len > BIG_RESP_LIMIT) {
            mkdir_p(DOWNLOAD_DIR);
            char path[256];
            snprintf(path, sizeof(path), "%s/resp_%d.txt", DOWNLOAD_DIR, idx);
            FILE *fp = fopen(path, "wb");
            if (fp) { fwrite(content, 1, sub_len, fp); fclose(fp); }
            printf(" [%02d] 长度:%u -> 💾 已存至 %s\n", idx++, sub_len, path);
        } else {
            printf(" [%02d] 长度:%u -> %.*s\n", idx++, sub_len, (int)sub_len, content);
        }
        processed += (4 + sub_len + 1);
    }
    printf("--------------------------------------------\n");
    free(buffer);
}

// ✅ 新增：退出前发送 RSAVE 命令
void send_rsave_and_exit(int sockfd) {
    printf("\n[System] 正在通知服务端执行 RSAVE 存档...\n");
    
    // 构造 RSAVE 子包: [4B len=5]["RSAVE"][\0] -> 共 10 字节
    char sub_packet[10];
    uint32_t sub_len = htonl(5);
    memcpy(sub_packet, &sub_len, 4);
    memcpy(sub_packet + 4, "RSAVE", 5);
    sub_packet[9] = '\0';

    // 构造大包头 L: [4B total_L=10]
    char final_pkt[14];
    uint32_t total_L = htonl(10);
    memcpy(final_pkt, &total_L, 4);
    memcpy(final_pkt + 4, sub_packet, 10);

    send_all(sockfd, final_pkt, 14);
    
    // 接收存档结果确认
    receive_and_parse_batch(sockfd);
    printf("[System] 存档指令已处理，客户端正在安全退出。\n");
}

char* wrap_sub_packet(const char* input, int file_mode, uint32_t *out_full_size) {
    char *temp = strdup(input);
    char *tokens[3] = {NULL};
    int count = 0;
    char *p = strtok(temp, " ");
    while(p && count < 3) { tokens[count++] = p; p = strtok(NULL, " "); }

    char *buf = NULL;
    uint32_t body_len = 0;

    if (file_mode && count == 3 && (strcmp(tokens[0], "RSET")==0 || strcmp(tokens[0], "RMOD")==0)) {
        FILE *f = fopen(tokens[2], "rb");
        if (!f) { printf("❌ 找不到文件: %s\n", tokens[2]); free(temp); return NULL; }
        fseek(f, 0, SEEK_END);
        uint32_t f_size = ftell(f);
        fseek(f, 0, SEEK_SET);

        uint32_t head_len = strlen(tokens[0]) + 1 + strlen(tokens[1]) + 1;
        body_len = head_len + f_size;
        buf = malloc(4 + body_len + 1);
        uint32_t nl = htonl(body_len);
        memcpy(buf, &nl, 4);
        sprintf(buf + 4, "%s %s ", tokens[0], tokens[1]);
        fread(buf + 4 + head_len, 1, f_size, f);
        buf[4 + body_len] = '\0';
        fclose(f);
    } else {
        body_len = strlen(input);
        buf = malloc(4 + body_len + 1);
        uint32_t nl = htonl(body_len);
        memcpy(buf, &nl, 4);
        memcpy(buf + 4, input, body_len);
        buf[4 + body_len] = '\0';
    }
    free(temp);
    *out_full_size = 4 + body_len + 1;
    return buf;
}

int main() {
    int sockfd = -1;
    struct sockaddr_in addr;
    int connected = 0;

    for (int i = 0; i < MAX_PORTS; i++) {
        sockfd = socket(AF_INET, SOCK_STREAM, 0);
        addr.sin_family = AF_INET;
        addr.sin_port = htons(SERVER_PORT + i);
        addr.sin_addr.s_addr = inet_addr(SERVER_IP);
        if (connect(sockfd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            printf("✅ 成功连接至端口: %d\n", SERVER_PORT + i);
            connected = 1; break;
        }
        close(sockfd);
    }
    if (!connected) return -1;

    printf("\n模式选择: [0]200万字节压测 [1]简单打包 [2]大文件打包\n选择 >> ");
    int mode; 
    if (scanf("%d", &mode) != 1) mode = -1;
    getchar();

    if (mode == 0) {
        uint32_t stress_body = 2000000;
        char *data = malloc(stress_body + 4 + 1 + 4);
        uint32_t L = htonl(stress_body); 
        uint32_t total_L = htonl(stress_body + 4 + 1);
        memcpy(data, &total_L, 4);
        memcpy(data + 4, &L, 4);
        memset(data + 8, 'A', stress_body);
        data[8 + stress_body] = '\0';
        send_all(sockfd, data, stress_body + 9);
        free(data);
        receive_and_parse_batch(sockfd);
    } else if (mode == 1 || mode == 2) {
        while (1) {
            int n;
            printf("\n输入打包数量 (0存档并退出) >> ");
            if (scanf("%d", &n) != 1 || n <= 0) break;
            getchar();

            char **sub_packets = malloc(sizeof(char*) * n);
            uint32_t *sub_sizes = malloc(sizeof(uint32_t) * n);
            uint32_t total_payload_L = 0;

            for (int i = 0; i < n; i++) {
                char input[MAX_CMD_INPUT];
                printf("  命令 [%d] >> ", i + 1);
                fgets(input, MAX_CMD_INPUT, stdin);
                input[strcspn(input, "\n")] = 0;
                sub_packets[i] = wrap_sub_packet(input, (mode == 2), &sub_sizes[i]);
                if (sub_packets[i]) total_payload_L += sub_sizes[i];
            }

            if (total_payload_L > 0) {
                char *final_pkt = malloc(4 + total_payload_L);
                uint32_t net_total_L = htonl(total_payload_L);
                memcpy(final_pkt, &net_total_L, 4);
                uint32_t offset = 4;
                for (int i = 0; i < n; i++) {
                    if (sub_packets[i]) {
                        memcpy(final_pkt + offset, sub_packets[i], sub_sizes[i]);
                        offset += sub_sizes[i];
                        free(sub_packets[i]);
                    }
                }
                send_all(sockfd, final_pkt, 4 + total_payload_L);
                free(final_pkt);
                receive_and_parse_batch(sockfd);
            }
            free(sub_packets); free(sub_sizes);
        }
    }

    // ✅ 核心触发：正常循环结束后，发送 RSAVE 指令
    send_rsave_and_exit(sockfd);

    close(sockfd);
    return 0;
}