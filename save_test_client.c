#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <sys/time.h>

#define SERVER_IP       "127.0.0.1"
#define SERVER_PORT     2000
#define RECV_BUF_SIZE   4096

#define MODE_INCREMENT  1
#define MODE_DECREMENT  2

/* ========== 调试：把将要发送的命令落盘（追加到单文件） ========== */
/* 1=启用：所有即将发送的 RESP 命令按顺序追加到一个文件；0=禁用（不影响原功能） */
#define DUMP_SENT_CMDS_TO_FILE 1
#define DUMP_SENT_CMDS_FILE    "sent_cmds.resp"
/* ============================================================ */

#if DUMP_SENT_CMDS_TO_FILE
static void dump_cmd_append(const char *cmd_buf, int cmd_len, int idx) {
    (void)idx;
    if (!cmd_buf || cmd_len <= 0) return;

    /* 第一次写入时清空文件，之后再追加 */
    static int dump_inited = 0;
    FILE *f = fopen(DUMP_SENT_CMDS_FILE, dump_inited ? "ab" : "wb");
    if (!f) {
        perror("[Error] fopen dump file");
        return;
    }
    dump_inited = 1;

    (void)fwrite(cmd_buf, 1, (size_t)cmd_len, f);
    fclose(f);
}
#endif

/* ========== RESP 协议构建 ========== */

int build_bulk_string(char *buf, const char *str) {
    int len = strlen(str);
    return sprintf(buf, "$%d\r\n%s\r\n", len, str);
}

int build_resp_cmd(char *buf, const char *cmd, const char *key, const char *value) {
    int offset = 0;
    int argc = (value != NULL) ? 3 : 2;

    offset += sprintf(buf + offset, "*%d\r\n", argc);
    offset += build_bulk_string(buf + offset, cmd);
    offset += build_bulk_string(buf + offset, key);
    if (value != NULL) {
        offset += build_bulk_string(buf + offset, value);
    }
    return offset;
}

int build_save_cmd(char *buf) {
    return sprintf(buf, "*1\r\n$4\r\nSAVE\r\n");
}

/* ========== 网络收发 ========== */

int send_all(int sockfd, const char *buf, int len) {
    int total = 0;
    while (total < len) {
        int n = send(sockfd, buf + total, len - total, 0);
        if (n <= 0) {
            perror("[Error] send");
            return -1;
        }
        total += n;
    }
    return 0;
}

int recv_response(int sockfd, char *buf, int buf_size) {
    int n = recv(sockfd, buf, buf_size - 1, 0);
    if (n <= 0) return -1;
    buf[n] = '\0';
    return n;
}

int send_one_cmd(int sockfd, const char *cmd_buf, int cmd_len, int idx, int verbose) {
#if DUMP_SENT_CMDS_TO_FILE
    dump_cmd_append(cmd_buf, cmd_len, idx);
#endif
    if (send_all(sockfd, cmd_buf, cmd_len) < 0) return -1;

    char resp[RECV_BUF_SIZE];
    int n = recv_response(sockfd, resp, sizeof(resp));
    if (n < 0) {
        printf("[%d] recv failed\n", idx);
        return -1;
    }
    if (verbose) {
        printf("[%04d] resp: %.*s", idx, n, resp);
        if (resp[n - 1] != '\n') printf("\n");
    }
    return 0;
}

/* ========== 帮助信息 ========== */

void print_usage(const char *prog) {
    printf("Usage: %s [options]\n\n", prog);
    printf("Options:\n");
    printf("  -m inc|dec   Mode: increment or decrement  [default: inc]\n");
    printf("  -c COUNT     Total commands, must be multiple of 5 [default: 25]\n");
    printf("  -p PORT      Server port                   [default: %d]\n", SERVER_PORT);
    printf("  -s INTERVAL  Send SAVE every N commands    [default: 0 = off]\n");
    printf("  -v           Verbose: print each response\n");
    printf("  -h           Show this help\n");
    printf("\n");
    printf("Increment group i (5 cmds):\n");
    printf("  SET zz{i} zzzgw{i}      SET zz{i+1} zzzgw{i+1}\n");
    printf("  MOD zz{i} yjx{i}        MOD zz{i+1} yjx{i+1}\n");
    printf("  DEL zz{i+1}\n");
    printf("\n");
    printf("Decrement group i (5 cmds):\n");
    printf("  MOD zz{i} yjx{i}        MOD zz{i+1} yjx{i+1}\n");
    printf("  DEL zz{i}               SET zz{i+1} zzzgw{i+1}\n");
    printf("  DEL zz{i+1}\n");
}

/* ========== main ========== */

int main(int argc, char **argv) {

    int mode          = MODE_INCREMENT;
    int count         = 25;
    int port          = SERVER_PORT;
    int verbose       = 0;
    int save_interval = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "inc") == 0)       mode = MODE_INCREMENT;
            else if (strcmp(argv[i], "dec") == 0)   mode = MODE_DECREMENT;
            else {
                fprintf(stderr, "Error: unknown mode '%s', use inc or dec\n", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            count = atoi(argv[++i]);
            if (count <= 0) { fprintf(stderr, "Error: count must be > 0\n"); return 1; }
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            save_interval = atoi(argv[++i]);
            if (save_interval < 0) { fprintf(stderr, "Error: save interval must be >= 0\n"); return 1; }
        } else if (strcmp(argv[i], "-v") == 0) {
            verbose = 1;
        } else {
            fprintf(stderr, "Error: unknown option '%s', use -h for help\n", argv[i]);
            return 1;
        }
    }

    if (count % 5 != 0) {
        fprintf(stderr, "Error: count (%d) must be a multiple of 5\n", count);
        return 1;
    }

    int groups = count / 5;

    printf("========================================\n");
    printf("[Client] kvstore benchmark\n");
    printf("  Mode:   %s\n", mode == MODE_INCREMENT ? "INCREMENT (inc)" : "DECREMENT (dec)");
    printf("  Count:  %d commands (%d groups x 5)\n", count, groups);
    printf("  Server: %s:%d\n", SERVER_IP, port);
    printf("  SAVE:   %s\n", save_interval > 0 ? "every" : "off (only final)");
    if (save_interval > 0)
        printf("every %d commands\n", save_interval);

#if DUMP_SENT_CMDS_TO_FILE
    printf("DUMP_SENT_CMDS_FILE: %s\n", DUMP_SENT_CMDS_FILE);
#endif
    printf("========================================\n\n");

    /* ---- 建立连接 ---- */
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) { perror("socket"); return 1; }

    struct sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    inet_pton(AF_INET, SERVER_IP, &addr.sin_addr);

    if (connect(sockfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        close(sockfd);
        return 1;
    }
    printf("[Connected] %s:%d\n\n", SERVER_IP, port);

    /* ---- 发送命令 ---- */
    char cmd_buf[512];
    char key1[32], key2[32], val[32];
    int cmd_len;
    int idx           = 0;
    int errors        = 0;
    int since_save    = 0;
    int save_count    = 0;

    struct timeval t_start, t_end;
    gettimeofday(&t_start, NULL);

    for (int g = 1; g <= groups; g++) {

        snprintf(key1, sizeof(key1), "zz%d", g);
        snprintf(key2, sizeof(key2), "zz%d", g + 1);

        if (mode == MODE_INCREMENT) {
            snprintf(val, sizeof(val), "zzzgw%d", g);
            cmd_len = build_resp_cmd(cmd_buf, "SET", key1, val);
            if (send_one_cmd(sockfd, cmd_buf, cmd_len, ++idx, verbose) < 0) { errors++; break; }
            since_save++;

            snprintf(val, sizeof(val), "zzzgw%d", g + 1);
            cmd_len = build_resp_cmd(cmd_buf, "SET", key2, val);
            if (send_one_cmd(sockfd, cmd_buf, cmd_len, ++idx, verbose) < 0) { errors++; break; }
            since_save++;

            snprintf(val, sizeof(val), "yjx%d", g);
            cmd_len = build_resp_cmd(cmd_buf, "MOD", key1, val);
            if (send_one_cmd(sockfd, cmd_buf, cmd_len, ++idx, verbose) < 0) { errors++; break; }
            since_save++;

            snprintf(val, sizeof(val), "yjx%d", g + 1);
            cmd_len = build_resp_cmd(cmd_buf, "MOD", key2, val);
            if (send_one_cmd(sockfd, cmd_buf, cmd_len, ++idx, verbose) < 0) { errors++; break; }
            since_save++;

            cmd_len = build_resp_cmd(cmd_buf, "DEL", key2, NULL);
            if (send_one_cmd(sockfd, cmd_buf, cmd_len, ++idx, verbose) < 0) { errors++; break; }
            since_save++;

        } else {
            snprintf(val, sizeof(val), "yjx%d", g);
            cmd_len = build_resp_cmd(cmd_buf, "MOD", key1, val);
            if (send_one_cmd(sockfd, cmd_buf, cmd_len, ++idx, verbose) < 0) { errors++; break; }
            since_save++;

            snprintf(val, sizeof(val), "yjx%d", g + 1);
            cmd_len = build_resp_cmd(cmd_buf, "MOD", key2, val);
            if (send_one_cmd(sockfd, cmd_buf, cmd_len, ++idx, verbose) < 0) { errors++; break; }
            since_save++;

            cmd_len = build_resp_cmd(cmd_buf, "DEL", key1, NULL);
            if (send_one_cmd(sockfd, cmd_buf, cmd_len, ++idx, verbose) < 0) { errors++; break; }
            since_save++;

            snprintf(val, sizeof(val), "zzzgw%d", g + 1);
            cmd_len = build_resp_cmd(cmd_buf, "SET", key2, val);
            if (send_one_cmd(sockfd, cmd_buf, cmd_len, ++idx, verbose) < 0) { errors++; break; }
            since_save++;

            cmd_len = build_resp_cmd(cmd_buf, "DEL", key2, NULL);
            if (send_one_cmd(sockfd, cmd_buf, cmd_len, ++idx, verbose) < 0) { errors++; break; }
            since_save++;
        }

        /* 周期性 SAVE */
        if (save_interval > 0 && since_save >= save_interval) {
            cmd_len = build_save_cmd(cmd_buf);
            if (verbose) printf("[SAVE] after %d commands (total sent: %d)\n", since_save, idx);
            if (send_one_cmd(sockfd, cmd_buf, cmd_len, idx, verbose) < 0) { errors++; break; }
            since_save = 0;
            save_count++;
        }
    }

    /* 收尾 SAVE：只要最后还有未 SAVE 的命令就补一次 */
    if (since_save > 0 && errors == 0) {
        cmd_len = build_save_cmd(cmd_buf);
        if (verbose) printf("[SAVE] final (%d commands since last save)\n", since_save);
        if (send_one_cmd(sockfd, cmd_buf, cmd_len, idx, verbose) < 0) { errors++; }
        save_count++;
    }

    gettimeofday(&t_end, NULL);
    long elapsed_ms = (t_end.tv_sec - t_start.tv_sec) * 1000L
                    + (t_end.tv_usec - t_start.tv_usec) / 1000L;
    if (elapsed_ms <= 0) elapsed_ms = 1;
    double qps = (double)idx * 1000.0 / (double)elapsed_ms;

    printf("\n========================================\n");
    printf("[Result]\n");
    printf("  Sent:    %d / %d commands\n", idx, count);
    printf("  SAVEs:   %d\n", save_count);
    printf("  Errors:  %d\n", errors);
    printf("  Time:    %ld ms (%.3f s)\n", elapsed_ms, elapsed_ms / 1000.0);
    printf("  Avg:     %.4f ms/cmd\n", (double)elapsed_ms / (double)idx);
    printf("  QPS:     %.2f\n", qps);
    printf("========================================\n");

    close(sockfd);
    return 0;
}