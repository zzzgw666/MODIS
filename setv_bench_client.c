#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/time.h>
#include <time.h>

#define SERVER_IP       "127.0.0.1"
#define SERVER_PORT     2000
#define RECV_BUF_SIZE   4096
#define KEY_MAX_LEN     32
#define VAL_MAX_LEN     256

static char g_charset[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
static int  g_cs_len = 0;

/* ---- RESP 协议构建 ---- */
static int build_bulk_string(char *buf, const char *str) {
    int len = (int)strlen(str);
    return sprintf(buf, "$%d\r\n%s\r\n", len, str);
}

static int build_resp_cmd(char *buf, const char *cmd, const char *key, const char *value) {
    int offset = 0;
    offset += sprintf(buf + offset, "*3\r\n");
    offset += build_bulk_string(buf + offset, cmd);
    offset += build_bulk_string(buf + offset, key);
    offset += build_bulk_string(buf + offset, value);
    return offset;
}

/* ---- 随机串 ---- */
static void rand_str(char *buf, int len) {
    int mod = g_cs_len;
    for (int i = 0; i < len; i++)
        buf[i] = g_charset[rand() % mod];
    buf[len] = '\0';
}

/* ---- 网络 ---- */
static int send_all(int fd, const char *buf, int len) {
    int total = 0;
    while (total < len) {
        int n = send(fd, buf + total, len - total, 0);
        if (n <= 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        total += n;
    }
    return 0;
}

static int recv_response(int fd, char *buf, int size) {
    int n = recv(fd, buf, size - 1, 0);
    if (n <= 0) return -1;
    buf[n] = '\0';
    return n;
}

/* ---- 帮助 ---- */
static void usage(const char *prog) {
    printf("Usage: %s -n COUNT [-p PORT] [-v]\n\n", prog);
    printf("  -n COUNT   Number of SETV commands to send  (required)\n");
    printf("  -p PORT    Server port                      [default: %d]\n", SERVER_PORT);
    printf("  -v         Verbose: print each response\n");
    printf("  -h         Show this help\n");
}

int main(int argc, char **argv) {
    int count   = 0;
    int port    = SERVER_PORT;
    int verbose = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            count = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-v") == 0) {
            verbose = 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "unknown option: %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }

    if (count <= 0) {
        fprintf(stderr, "Error: -n COUNT is required and must be > 0\n");
        usage(argv[0]);
        return 1;
    }

    g_cs_len = (int)strlen(g_charset);
    srand((unsigned)time(NULL));

    printf("========================================\n");
    printf("[SETV Benchmark]\n");
    printf("  Count:  %d\n", count);
    printf("  Server: %s:%d\n", SERVER_IP, port);
    printf("========================================\n\n");

    /* 建立连接 */
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return 1; }

    struct sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    inet_pton(AF_INET, SERVER_IP, &addr.sin_addr);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        close(fd);
        return 1;
    }
    printf("[Connected] %s:%d\n\n", SERVER_IP, port);

    char cmd_buf[1024];
    char key[KEY_MAX_LEN + 1];
    char val[VAL_MAX_LEN + 1];
    char resp[RECV_BUF_SIZE];
    int errors = 0;

    struct timeval t0, t1;
    gettimeofday(&t0, NULL);

    for (int i = 0; i < count; i++) {
        /* 随机 key(8~32) + value(16~256) */
        rand_str(key, 8 + rand() % 25);
        rand_str(val, 16 + rand() % 241);

        int cmd_len = build_resp_cmd(cmd_buf, "SETV", key, val);

        if (send_all(fd, cmd_buf, cmd_len) < 0) {
            fprintf(stderr, "[%d] send failed\n", i);
            errors++;
            break;
        }

        int n = recv_response(fd, resp, sizeof(resp));
        if (n < 0) {
            fprintf(stderr, "[%d] recv failed\n", i);
            errors++;
            break;
        }

        if (verbose)
            printf("[%d] resp: %.*s", i, n, resp[n - 1] != '\n' ? "" : resp);

        /* 简单校验：非 +OK 就算错 */
        if (n < 5 || resp[0] != '+') {
            errors++;
            if (verbose) printf("  ← unexpected\n");
        }
    }

    gettimeofday(&t1, NULL);
    long elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000L
                    + (t1.tv_usec - t0.tv_usec) / 1000L;
    if (elapsed_ms <= 0) elapsed_ms = 1;

    int sent = count - errors;
    double qps = (double)sent * 1000.0 / (double)elapsed_ms;

    printf("\n========================================\n");
    printf("[Result]\n");
    printf("  Sent:    %d / %d\n", sent, count);
    printf("  Errors:  %d\n", errors);
    printf("  Time:    %ld ms (%.3f s)\n", elapsed_ms, elapsed_ms / 1000.0);
    printf("  Avg:     %.4f ms/cmd\n", errors < count ? (double)elapsed_ms / (double)sent : 0);
    printf("  QPS:     %.2f\n", qps);
    printf("========================================\n");

    close(fd);
    return 0;
}
