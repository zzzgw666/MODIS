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
#define MAX_PORTS           20       // 服务端开启的最大端口范围

#define MAX_CMD_INPUT       1024

/* 模式 0 (压测) 相关配置 */
#define STRESS_SIZE         2000000
#define STRESS_SEND_FILE    "stress_send.txt"
#define STRESS_RECV_FILE    "stress_recv.txt"

/* 接收与保存相关配置 */
#define DOWNLOAD_DIR        "./downloads"
#define SAVE_FILE_PATH      "./downloads/last_response.txt"
#define PREVIEW_LIMIT       10000    // 简单模式下长文本预览上限
#define SAVE_THRESHOLD      500     // 文件模式下保存至本地的阈值

/* ============================================= */

// --- 工具：递归创建目录 ---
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

// --- 核心：可靠发送 (物理长度驱动) ---
void send_dynamic_packet(int sockfd, const char *buf, uint32_t total_len) {
    uint32_t total_sent = 0;
    while (total_sent < total_len) {
        int n = send(sockfd, buf + total_sent, total_len - total_sent, 0);
        if (n <= 0) { perror("\n[Error] 发送失败或连接断开"); exit(1); }
        total_sent += n;
    }
}

// --- 核心：动态内存接收 (包头长度驱动) ---
char* receive_dynamic_packet(int sockfd, uint32_t *out_len) {
    uint32_t net_len = 0;
    uint32_t h_received = 0;
    
    while (h_received < 4) {
        int n = recv(sockfd, (char*)&net_len + h_received, 4 - h_received, 0);
        if (n <= 0) return NULL;
        h_received += n;
    }
    
    uint32_t body_len = ntohl(net_len);
    *out_len = body_len;

    char *buffer = (char *)malloc(body_len + 1);
    if (!buffer) return NULL;

    uint32_t b_received = 0;
    while (b_received < body_len) {
        int n = recv(sockfd, buffer + b_received, body_len - b_received, 0);
        if (n <= 0) { free(buffer); return NULL; }
        b_received += n;
    }
    buffer[body_len] = '\0';
    return buffer;
}

/* ---------------- 模式 0: 自动压测 ---------------- */
void do_stress_test(int sockfd) {
    printf("\n[Mode 0] 开始生成并发送 %d 字节数据...\n", STRESS_SIZE);
    
    FILE *fp = fopen(STRESS_SEND_FILE, "wb");
    char *dat = "DATA_CHUNK_";
    for(uint32_t i=0; i < STRESS_SIZE/11; i++) fwrite(dat, 1, 11, fp);
    fclose(fp);

    FILE *fs = fopen(STRESS_SEND_FILE, "rb");
    char *pkt = malloc(STRESS_SIZE + 4);
    uint32_t nl = htonl(STRESS_SIZE);
    memcpy(pkt, &nl, 4);
    fread(pkt + 4, 1, STRESS_SIZE, fs);
    fclose(fs);

    send_dynamic_packet(sockfd, pkt, STRESS_SIZE + 4);
    free(pkt);

    uint32_t rl;
    char *res = receive_dynamic_packet(sockfd, &rl);
    if (res) {
        FILE *fr = fopen(STRESS_RECV_FILE, "wb");
        fwrite(res, 1, rl, fr);
        fclose(fr);
        free(res);
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "diff %s %s", STRESS_SEND_FILE, STRESS_RECV_FILE);
        if (system(cmd) == 0) printf("✅ 压测成功: 200万字节 100%% 一致\n");
    }
}

/* ---------------- 模式 1 & 2: 交互模式 ---------------- */
void do_interactive(int sockfd, int file_mode) {
    char input[MAX_CMD_INPUT];
    printf("\n>>> 进入交互模式 (%s) <<<\n", file_mode ? "文件Value" : "简单命令");

    while (1) {
        printf("\nKVStore >> ");
        if (!fgets(input, MAX_CMD_INPUT, stdin)) break;
        input[strcspn(input, "\n")] = 0;
        if (strcmp(input, "exit") == 0) break;

        char *temp = strdup(input);
        char *tokens[3] = {NULL};
        int count = 0;
        char *p = strtok(temp, " ");
        while(p && count < 3) { tokens[count++] = p; p = strtok(NULL, " "); }

        if (file_mode && count == 3 && (strcmp(tokens[0], "RSET")==0 || strcmp(tokens[0], "RMOD")==0)) {
            FILE *f = fopen(tokens[2], "rb");
            if (!f) { printf("❌ 找不到文件: %s\n", tokens[2]); free(temp); continue; }
            fseek(f, 0, SEEK_END);
            uint32_t f_size = ftell(f);
            fseek(f, 0, SEEK_SET);

            uint32_t head_len = strlen(tokens[0]) + 1 + strlen(tokens[1]) + 1;
            uint32_t total_p = head_len + f_size;
            char *buf = malloc(total_p + 4);
            uint32_t nl = htonl(total_p);
            memcpy(buf, &nl, 4);
            sprintf(buf + 4, "%s %s ", tokens[0], tokens[1]);
            fread(buf + 4 + head_len, 1, f_size, f);
            fclose(f);

            printf("[System] 读取文件成功，正在发送 %u 字节...\n", f_size);
            send_dynamic_packet(sockfd, buf, total_p + 4);
            free(buf);
        } else {
            uint32_t n = strlen(input);
            char *buf = malloc(n + 4);
            uint32_t nl = htonl(n);
            memcpy(buf, &nl, 4);
            memcpy(buf + 4, input, n);
            send_dynamic_packet(sockfd, buf, n + 4);
            free(buf);
        }
        free(temp);

        uint32_t rl;
        char *res = receive_dynamic_packet(sockfd, &rl);
        if (res) {
            if (file_mode && rl > SAVE_THRESHOLD) {
                mkdir_p(DOWNLOAD_DIR);
                FILE *df = fopen(SAVE_FILE_PATH, "wb");
                if (df) { fwrite(res, 1, rl, df); fclose(df); }
                printf("✅ 收到大文件(%u 字节)，已保存至 %s\n", rl, SAVE_FILE_PATH);
            } else if (!file_mode && rl > PREVIEW_LIMIT) {
                printf("Server (预览前%d字) >> %.*s\n", PREVIEW_LIMIT, PREVIEW_LIMIT, res);
                printf("... [剩余 %u 字节已省略] ...\n", rl - PREVIEW_LIMIT);
            } else {
                printf("Server >> %s\n", res);
            }
            free(res);
        }
    }
}

int main() {
    int sockfd = -1;
    int connected = 0;
    struct sockaddr_in addr;

    printf("[System] 正在尝试连接服务器端口范围 %d ~ %d...\n", SERVER_PORT, SERVER_PORT + MAX_PORTS - 1);

    // ✅ 核心改动：端口轮询逻辑
    for (int i = 0; i < MAX_PORTS; i++) {
        int current_port = SERVER_PORT + i;
        
        sockfd = socket(AF_INET, SOCK_STREAM, 0);
        if (sockfd == -1) {
            perror("Socket 创建失败");
            return -1;
        }

        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(current_port);
        addr.sin_addr.s_addr = inet_addr(SERVER_IP);

        if (connect(sockfd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            printf("✅ 成功连接至端口: %d\n", current_port);
            connected = 1;
            break;
        } else {
            // 连接失败，关闭当前 socket 并尝试下一个端口
            close(sockfd);
            sockfd = -1;
        }
    }

    if (!connected) {
        fprintf(stderr, "❌ 错误: 无法连接至服务器端口范围内的任何端口。\n");
        return -1;
    }

    printf("\n请选择模式: [0]压测 [1]简单交互 [2]文件Value交互\n选择 >> ");
    int m; 
    if(scanf("%d", &m) != 1) {
        close(sockfd);
        return 0;
    }
    getchar(); // 吞掉缓冲区回车

    if (m == 0) do_stress_test(sockfd);
    else if (m == 1) do_interactive(sockfd, 0);
    else if (m == 2) do_interactive(sockfd, 1);

    close(sockfd);
    return 0;
}