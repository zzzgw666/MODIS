#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/time.h>

#define SERVER_IP       "127.0.0.1"
#define SERVER_PORT     2000
#define RECV_BUF_SIZE   4096

/* ========== RESP 协议构建 ========== */

int build_bulk_string(char *buf, const char *str) {
    int len = strlen(str);
    return sprintf(buf, "$%d\r\n%s\r\n", len, str);
}

int build_resp_cmd(char *buf, const char *cmd, const char *key, const char *value) {
    int offset = 0;
    int argc = 1;
    if (key != NULL) argc++;
    if (value != NULL) argc++;

    offset += sprintf(buf + offset, "*%d\r\n", argc);
    offset += build_bulk_string(buf + offset, cmd);
    if (key != NULL)
        offset += build_bulk_string(buf + offset, key);
    if (value != NULL)
        offset += build_bulk_string(buf + offset, value);
    return offset;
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
    printf("  -n TOTAL       Total SET commands to send          [default: 100]\n");
    printf("  -s INTERVAL    Send SAVE every INTERVAL SETs       [default: 0 = no SAVE]\n");
    printf("  -p PORT        Server port                         [default: %d]\n", SERVER_PORT);
    printf("  -v             Verbose: print each response\n");
    printf("  -h             Show this help\n");
    printf("\n");
    printf("Example:\n");
    printf("  %s -n 100 -s 20 -p 2000\n", prog);
    printf("    Send 100 SETs, trigger SAVE every 20 SETs (5 SAVEs total)\n");
    printf("\n");
    printf("  %s -n 100 -s 0 -p 2000\n", prog);
    printf("    Send 100 SETs, no SAVE at all (baseline performance)\n");
}

/* ========== main ========== */

int main(int argc, char **argv) {

    int total    = 100;
    int interval = 0;
    int port     = SERVER_PORT;
    int verbose  = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            total = atoi(argv[++i]);
            if (total <= 0) { fprintf(stderr, "Error: total must be > 0\n"); return 1; }
        } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            interval = atoi(argv[++i]);
            if (interval < 0) { fprintf(stderr, "Error: interval must be >= 0\n"); return 1; }
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-v") == 0) {
            verbose = 1;
        } else {
            fprintf(stderr, "Error: unknown option '%s', use -h for help\n", argv[i]);
            return 1;
        }
    }

    int save_count = (interval > 0) ? (total / interval) + (total % interval != 0 ? 1 : 0) : 0;
    int total_cmds = total + save_count;

    printf("========================================\n");
    printf("[Client] SAVE performance test\n");
    printf("  SET count:     %d\n", total);
    printf("  SAVE interval: %s\n", interval > 0 ? "" : "disabled (no SAVE)");
    if (interval > 0)
        printf("                 every %d SETs (expect %d SAVEs)\n", interval, save_count);
    printf("  Total cmds:    %d\n", total_cmds);
    printf("  Server:        %s:%d\n", SERVER_IP, port);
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
    char key[32], val[32];
    int cmd_len;
    int idx         = 0;
    int set_count   = 0;
    int actual_save = 0;
    int errors      = 0;

    long total_set_us  = 0;
    long total_save_us = 0;

    struct timeval t_start, t_end, cmd_start, cmd_end;
    gettimeofday(&t_start, NULL);

    for (int i = 1; i <= total; i++) {

        snprintf(key, sizeof(key), "zz%d", i);
        snprintf(val, sizeof(val), "zzzgw%d", i);

        /* ---- 发送 SET ---- */
        gettimeofday(&cmd_start, NULL);
        cmd_len = build_resp_cmd(cmd_buf, "SET", key, val);
        if (send_one_cmd(sockfd, cmd_buf, cmd_len, ++idx, verbose) < 0) { errors++; break; }
        gettimeofday(&cmd_end, NULL);

        total_set_us += (cmd_end.tv_sec - cmd_start.tv_sec) * 1000000L
                      + (cmd_end.tv_usec - cmd_start.tv_usec);
        set_count++;

        /* ---- 每 interval 条 SET 后发一次 SAVE ---- */
        if (interval > 0 && i % interval == 0) {
            gettimeofday(&cmd_start, NULL);
            cmd_len = build_resp_cmd(cmd_buf, "SAVE", NULL, NULL);
            if (send_one_cmd(sockfd, cmd_buf, cmd_len, ++idx, verbose) < 0) { errors++; break; }
            gettimeofday(&cmd_end, NULL);

            long save_us = (cmd_end.tv_sec - cmd_start.tv_sec) * 1000000L
                         + (cmd_end.tv_usec - cmd_start.tv_usec);
            total_save_us += save_us;
            actual_save++;

            if (verbose)
                printf("  >> SAVE #%d after SET %d (took %ld us)\n", actual_save, i, save_us);
        }
    }

    /* ---- 最后一批不满 interval 的，也补一次 SAVE ---- */
    if (interval > 0 && errors == 0 && total % interval != 0) {
        gettimeofday(&cmd_start, NULL);
        cmd_len = build_resp_cmd(cmd_buf, "SAVE", NULL, NULL);
        if (send_one_cmd(sockfd, cmd_buf, cmd_len, ++idx, verbose) < 0) { errors++; }
        gettimeofday(&cmd_end, NULL);

        long save_us = (cmd_end.tv_sec - cmd_start.tv_sec) * 1000000L
                     + (cmd_end.tv_usec - cmd_start.tv_usec);
        total_save_us += save_us;
        actual_save++;

        if (verbose)
            printf("  >> SAVE #%d (final, took %ld us)\n", actual_save, save_us);
    }

    gettimeofday(&t_end, NULL);
    long elapsed_us = (t_end.tv_sec - t_start.tv_sec) * 1000000L
                    + (t_end.tv_usec - t_start.tv_usec);
    long elapsed_ms = elapsed_us / 1000;
    if (elapsed_ms <= 0) elapsed_ms = 1;

    double set_qps = (set_count > 0) ? (double)set_count * 1000000.0 / (double)elapsed_us : 0;

    printf("\n========================================\n");
    printf("[Result]\n");
    printf("  SET sent:      %d\n", set_count);
    printf("  SAVE sent:     %d\n", actual_save);
    printf("  Errors:        %d\n", errors);
    printf("----------------------------------------\n");
    printf("  Total time:    %ld ms (%.3f s)\n", elapsed_ms, elapsed_us / 1000000.0);
    printf("----------------------------------------\n");
    printf("  SET total:     %ld us (%.3f ms)\n", total_set_us, total_set_us / 1000.0);
    if (set_count > 0)
        printf("  SET avg:       %.2f us/cmd\n", (double)total_set_us / set_count);
    printf("----------------------------------------\n");
    if (actual_save > 0) {
        printf("  SAVE total:    %ld us (%.3f ms)\n", total_save_us, total_save_us / 1000.0);
        printf("  SAVE avg:      %.2f us/cmd\n", (double)total_save_us / actual_save);
        printf("  SAVE overhead: %.1f%%\n", (double)total_save_us / (double)elapsed_us * 100.0);
    } else {
        printf("  SAVE:          disabled\n");
    }
    printf("----------------------------------------\n");
    printf("  SET QPS:       %.2f (including SAVE wait time)\n", set_qps);
    printf("========================================\n");

    close(sockfd);
    return 0;
}