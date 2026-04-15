
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/time.h>
#include <limits.h>
#include <fcntl.h>

#define SERVER_IP       "127.0.0.1"
#define SERVER_PORT     2000
#define MAXLENGTH       10000000

/* ====== 可选：dump 客户端发送的原始字节流（用于和 server dump 对比） ====== */
#define CLIENT_DUMP_DIR   "./"
#define CLIENT_DUMP_FILE  "recv_demo/batch_send_client_sent.bin"
#define CLIENT_DUMP_PATH  CLIENT_DUMP_DIR CLIENT_DUMP_FILE
static int g_dump_send_enabled = 0;
static int g_dump_send_fd = -1;

static int dump_send_open_if_needed(void) {
    if (!g_dump_send_enabled) return 0;
    if (g_dump_send_fd >= 0) return 0;
    /* 每次运行都覆盖，保证对比干净 */
    g_dump_send_fd = open(CLIENT_DUMP_PATH, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (g_dump_send_fd < 0) {
        perror("[Error] open dump file");
        return -1;
    }
    return 0;
}

static int dump_send_append(const void *buf, int len) {
    if (!g_dump_send_enabled) return 0;
    if (!buf || len <= 0) return 0;
    if (dump_send_open_if_needed() != 0) return -1;

    const char *p = (const char *)buf;
    int left = len;
    while (left > 0) {
        ssize_t n = write(g_dump_send_fd, p, (size_t)left);
        if (n <= 0) {
            perror("[Error] write dump file");
            return -1;
        }
        p += (int)n;
        left -= (int)n;
    }
    return 0;
}

#define MODE_INCREMENT  1
#define MODE_DECREMENT  2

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

/* ========== RESP 响应解析 ========== */

int resp_element_length(const char *buf, int len) {
    if (len <= 0) return 0;

    if (buf[0] == '$') {
        int i = 1;
        if (i < len && buf[i] == '-') {
            i++;
            while (i < len && buf[i] >= '0' && buf[i] <= '9') i++;
            if (i + 1 >= len) return 0;
            return (buf[i] == '\r' && buf[i + 1] == '\n') ? i + 2 : 0;
        }
        int num = 0;
        while (i < len && buf[i] >= '0' && buf[i] <= '9') {
            num = num * 10 + (buf[i] - '0');
            i++;
        }
        if (i + 1 >= len || buf[i] != '\r' || buf[i + 1] != '\n') return 0;
        i += 2;
        if (i + num + 2 > len) return 0;
        return i + num + 2;
    }

    if (buf[0] == '-' || buf[0] == '+' || buf[0] == ':') {
        for (int i = 1; i + 1 <= len; i++) {
            if (buf[i] == '\r' && buf[i + 1] == '\n')
                return i + 2;
        }
        return 0;
    }

    if (buf[0] == '*') {
        int i = 1;
        int num = 0;
        while (i < len && buf[i] >= '0' && buf[i] <= '9') {
            num = num * 10 + (buf[i] - '0');
            i++;
        }
        if (i + 1 >= len || buf[i] != '\r' || buf[i + 1] != '\n') return 0;
        i += 2;
        for (int j = 0; j < num; j++) {
            int el = resp_element_length(buf + i, len - i);
            if (el == 0) return 0;
            i += el;
        }
        return i;
    }

    return 0;
}

/* ========== 发送整批并接收全部响应 ========== */

int flush_batch(int sockfd, char *batch_buf, int batch_len, int cmd_count, int verbose, int echo_mode) {
    if (batch_len <= 0 || cmd_count <= 0) return 0;

    if (dump_send_append(batch_buf, batch_len) < 0) return -1;
    if (send_all(sockfd, batch_buf, batch_len) < 0) return -1;

    if (echo_mode) {
        /* echo 测试：不解析任何 RESP，只累计接收字节数，直到 == 本批发送字节数 */
        char *recv_buf = (char *)malloc((size_t)batch_len);
        if (!recv_buf) { perror("malloc recv"); return -1; }

        int recv_total = 0;
        while (recv_total < batch_len) {
            int need = batch_len - recv_total;
            int n = recv(sockfd, recv_buf + recv_total, (size_t)need, 0);
            if (n <= 0) {
                printf("[Error] recv failed (echo mode, got %d/%d bytes)\n", recv_total, batch_len);
                free(recv_buf);
                return -1;
            }
            recv_total += n;
        }

        if (verbose) {
            printf("[Batch] echo sent %d cmds (%d bytes) -> received %d bytes\n",
                   cmd_count, batch_len, recv_total);
        }

        free(recv_buf);
        return cmd_count;
    }

    int recv_cap = MAXLENGTH;
    char *recv_buf = (char *)malloc(recv_cap);
    if (!recv_buf) { perror("malloc recv"); return -1; }

    int recv_total = 0;
    int resp_count = 0;
    int parsed_pos = 0;

    while (resp_count < cmd_count) {
        if (recv_total >= recv_cap - 1) {
            recv_cap *= 2;
            char *tmp = (char *)realloc(recv_buf, recv_cap);
            if (!tmp) { free(recv_buf); return -1; }
            recv_buf = tmp;
        }

        int n = recv(sockfd, recv_buf + recv_total, recv_cap - recv_total - 1, 0);
        if (n <= 0) {
            printf("[Error] recv failed (%d/%d responses)\n", resp_count, cmd_count);
            free(recv_buf);
            return -1;
        }
        recv_total += n;

        while (parsed_pos < recv_total) {
            int el = resp_element_length(recv_buf + parsed_pos, recv_total - parsed_pos);
            if (el == 0) break;
            resp_count++;
            parsed_pos += el;
        }
    }

    if (verbose) {
        printf("[Batch] sent %d cmds (%d bytes) -> received %d responses (%d bytes)\n",
               cmd_count, batch_len, resp_count, recv_total);
    }

    free(recv_buf);
    return resp_count;
}

/* ========== 帮助信息 ========== */

void print_usage(const char *prog) {
    printf("Usage: %s [options]\n\n", prog);
    printf("Options:\n");
    printf("  -m inc|dec   Mode: increment or decrement  [default: inc]\n");
    printf("  -c COUNT     Total commands, must be multiple of 5 [default: 25]\n");
    printf("  -p PORT      Server port                   [default: %d]\n", SERVER_PORT);
    printf("  -pip N       Target commands per batch     [default: unlimited, capped by buf]\n");
    printf("  -v           Verbose: print each batch send (cmd count, bytes, responses)\n");
    printf("  -d           Dump bytes sent by client     [default: off, path: %s]\n", CLIENT_DUMP_PATH);
    printf("  -echo        Echo test: require recv bytes == sent bytes per batch\n");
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

    int mode     = MODE_INCREMENT;
    int count    = 25;
    int port     = SERVER_PORT;
    int verbose  = 0;
    int pack_max = INT_MAX;
    int echo_mode = 0;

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
        } else if (strcmp(argv[i], "-pip") == 0 && i + 1 < argc) {
            pack_max = atoi(argv[++i]);
            if (pack_max <= 0) {
                fprintf(stderr, "Error: -pip must be > 0\n");
                return 1;
            }
        } else if (strcmp(argv[i], "-d") == 0) {
            g_dump_send_enabled = 1;
        } else if (strcmp(argv[i], "-echo") == 0) {
            echo_mode = 1;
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
    printf("[Client] kvstore BATCH benchmark\n");
    printf("  Mode:      %s\n", mode == MODE_INCREMENT ? "INCREMENT" : "DECREMENT");
    printf("  Count:     %d commands (%d groups x 5)\n", count, groups);
    printf("  Server:    %s:%d\n", SERVER_IP, port);
    if (pack_max == INT_MAX)
        printf("  Pack:      -pip unlimited (only MAXLENGTH %d caps each send)\n", MAXLENGTH);
    else
        printf("  Pack:      up to %d commands per batch (MAXLENGTH %d per send)\n", pack_max, MAXLENGTH);
    printf("  BatchBuf:  %d bytes\n", MAXLENGTH);
    if (g_dump_send_enabled)
        printf("  DumpSent:  ON  (%s)\n", CLIENT_DUMP_PATH);
    else
        printf("  DumpSent:  OFF\n");
    printf("  EchoMode:  %s\n", echo_mode ? "ON" : "OFF");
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

    /* ---- 分配打包缓冲区 ---- */
    char *big_buf = (char *)malloc(MAXLENGTH);
    if (!big_buf) { perror("malloc"); close(sockfd); return 1; }

    int offset        = 0;
    int cmds_in_batch = 0;
    int total_sent    = 0;
    int batch_count   = 0;
    int errors        = 0;

    struct timeval t_start, t_end;
    gettimeofday(&t_start, NULL);

    int stop = 0;
    for (int g = 1; g <= groups && !stop; g++) {

        char key1[32], key2[32], val[32];
        char tmp[5][256];
        int  tmp_len[5];

        snprintf(key1, sizeof(key1), "zz%d", g);
        snprintf(key2, sizeof(key2), "zz%d", g + 1);

        if (mode == MODE_INCREMENT) {
            snprintf(val, sizeof(val), "zzzgw%d", g);
            tmp_len[0] = build_resp_cmd(tmp[0], "SET", key1, val);

            snprintf(val, sizeof(val), "zzzgw%d", g + 1);
            tmp_len[1] = build_resp_cmd(tmp[1], "SET", key2, val);

            snprintf(val, sizeof(val), "yjx%d", g);
            tmp_len[2] = build_resp_cmd(tmp[2], "MOD", key1, val);

            snprintf(val, sizeof(val), "yjx%d", g + 1);
            tmp_len[3] = build_resp_cmd(tmp[3], "MOD", key2, val);

            tmp_len[4] = build_resp_cmd(tmp[4], "DEL", key2, NULL);
        } else {
            snprintf(val, sizeof(val), "yjx%d", g);
            tmp_len[0] = build_resp_cmd(tmp[0], "MOD", key1, val);

            snprintf(val, sizeof(val), "yjx%d", g + 1);
            tmp_len[1] = build_resp_cmd(tmp[1], "MOD", key2, val);

            tmp_len[2] = build_resp_cmd(tmp[2], "DEL", key1, NULL);

            snprintf(val, sizeof(val), "zzzgw%d", g + 1);
            tmp_len[3] = build_resp_cmd(tmp[3], "SET", key2, val);

            tmp_len[4] = build_resp_cmd(tmp[4], "DEL", key2, NULL);
        }

        for (int k = 0; k < 5 && !stop; k++) {
            int cmd_len = tmp_len[k];

            if (cmds_in_batch > 0 &&
                (cmds_in_batch >= pack_max || offset + cmd_len > MAXLENGTH)) {
                // printf("pack_max: %d, cmds_in_batch: %d, offset + cmd_len: %d\n", pack_max, cmds_in_batch, offset + cmd_len);
                batch_count++;
                int ret = flush_batch(sockfd, big_buf, offset, cmds_in_batch, verbose, echo_mode);
                if (ret < 0) {
                    errors++;
                    stop = 1;
                    break;
                }
                total_sent += cmds_in_batch;
                offset = 0;
                cmds_in_batch = 0;
            }

            if (offset == 0 && cmd_len > MAXLENGTH) {
                batch_count++;
                int ret = flush_batch(sockfd, tmp[k], cmd_len, 1, verbose, echo_mode);
                if (ret < 0) {
                    errors++;
                    stop = 1;
                    break;
                }
                total_sent += 1;
                continue;
            }

            memcpy(big_buf + offset, tmp[k], cmd_len);
            offset += cmd_len;
            cmds_in_batch++;
        }
    }

    /* ---- 刷出剩余的命令 ---- */
    if (offset > 0 && cmds_in_batch > 0 && errors == 0) {
        batch_count++;
        int ret = flush_batch(sockfd, big_buf, offset, cmds_in_batch, verbose, echo_mode);
        if (ret < 0) errors++;
        else total_sent += cmds_in_batch;
    }

    gettimeofday(&t_end, NULL);
    long elapsed_ms = (t_end.tv_sec - t_start.tv_sec) * 1000L
                    + (t_end.tv_usec - t_start.tv_usec) / 1000L;
    if (elapsed_ms <= 0) elapsed_ms = 1;
    double qps = (total_sent > 0) ? (double)total_sent * 1000.0 / (double)elapsed_ms : 0;

    printf("\n========================================\n");
    printf("[Result]\n");
    printf("  Sent:     %d / %d commands\n", total_sent, count);
    printf("  Batches:  %d (buf size: %d)\n", batch_count, MAXLENGTH);
    printf("  Errors:   %d\n", errors);
    printf("  Time:     %ld ms (%.3f s)\n", elapsed_ms, elapsed_ms / 1000.0);
    if (total_sent > 0)
        printf("  Avg:      %.4f ms/cmd\n", (double)elapsed_ms / (double)total_sent);
    printf("  QPS:      %.2f\n", qps);
    printf("========================================\n");

    free(big_buf);
    if (g_dump_send_fd >= 0) close(g_dump_send_fd);
    close(sockfd);
    return 0;
}