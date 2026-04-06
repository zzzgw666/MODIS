// #include <stdio.h>
// #include <stdlib.h>
// #include <string.h>
// #include <unistd.h>
// #include <arpa/inet.h>
// #include <errno.h>
// #include <sys/socket.h>
// #include <netinet/in.h>
// #include <sys/time.h>
// #include <sys/select.h>
// #include <signal.h>

// #define SERVER_IP       "127.0.0.1"
// #define SERVER_PORT     2000
// #define RECV_BUF_SIZE   4096
// /* 每完成多少条 SET 打印一次进度（仅 SET，不含 SAVE） */
// #define PROGRESS_PRINT_EVERY 100000

// /* ========== 信号处理：优雅退出 ========== */
// static volatile sig_atomic_t gotsig = 0;

// static void sig_handler(int sig) {
//     (void)sig;
//     gotsig = 1;
// }

// /* ========== 调试：把将要发送的命令落盘（追加到单文件） ========== */
// /* 1=启用：所有即将发送的 RESP 命令按顺序追加到一个文件；0=禁用（不影响原功能） */
// #define DUMP_SENT_CMDS_TO_FILE 1
// #define DUMP_SENT_CMDS_FILE    "sent_cmds.resp"
// /* ============================================================ */

// #if DUMP_SENT_CMDS_TO_FILE
// static void dump_cmd_append(const char *cmd_buf, int cmd_len, int idx) {
//     (void)idx;
//     if (!cmd_buf || cmd_len <= 0) return;

//     /* 第一次写入时清空文件，之后再追加 */
//     static int dump_inited = 0;
//     FILE *f = fopen(DUMP_SENT_CMDS_FILE, dump_inited ? "ab" : "wb");
//     if (!f) {
//         int e = errno;
//         fprintf(stderr, "[Error] fopen(\"%s\", ...) for command dump failed: %s (%d)\n",
//                 DUMP_SENT_CMDS_FILE, strerror(e), e);
//         return;
//     }
//     dump_inited = 1;

//     (void)fwrite(cmd_buf, 1, (size_t)cmd_len, f);
//     fclose(f);
// }
// #endif

// /* ========== RESP 协议构建 ========== */

// int build_bulk_string(char *buf, const char *str) {
//     int len = strlen(str);
//     return sprintf(buf, "$%d\r\n%s\r\n", len, str);
// }

// int build_resp_cmd(char *buf, const char *cmd, const char *key, const char *value) {
//     int offset = 0;
//     int argc = (value != NULL) ? 3 : 2;

//     offset += sprintf(buf + offset, "*%d\r\n", argc);
//     offset += build_bulk_string(buf + offset, cmd);
//     offset += build_bulk_string(buf + offset, key);
//     if (value != NULL) {
//         offset += build_bulk_string(buf + offset, value);
//     }
//     return offset;
// }

// int build_save_cmd(char *buf) {
//     return sprintf(buf, "*1\r\n$4\r\nSAVE\r\n");
// }

// /* ========== 服务端回包：kvstore_build_resp_subString / kvs_build_response(..., "OK", 2) ==========
//  * 成功 SET 的整包为 Bulk String，长度固定 9 字节： */
// #define RESP_BULK_OK     "$2\r\nOK\r\n"
// #define RESP_BULK_OK_LEN 8 /* $ + "2" + \r\n + "OK" + \r\n */

// /* SAVE 成功（按 data_structure 不同，三选一） */
// static const char RESP_SAVE_ARR[] = "$12\r\nSAVE STARTED\r\n";
// #define RESP_SAVE_ARR_LEN 19
// static const char RESP_SAVE_RBT[] = "$13\r\nRSAVE STARTED\r\n";
// #define RESP_SAVE_RBT_LEN 20
// static const char RESP_SAVE_HSH[] = "$13\r\nHSAVE STARTED\r\n";
// #define RESP_SAVE_HSH_LEN 20

// typedef enum { EXPECT_SET_REPLY, EXPECT_SAVE_REPLY } resp_expect_t;

// /* recv_response 返回值：>0 已读字节数；0 超时；<0 见下 */
// #define RECV_ERR_SELECT  -1
// #define RECV_ERR_INTR    -2
// #define RECV_ERR_RECV    -3
// #define RECV_ERR_CLOSED  -4

// static void log_bad_reply(int idx, int sockfd, const char *what, const char *buf, int n) {
//     fprintf(stderr,
//             "[Error] cmd #%d (%s): fd=%d, got %d byte(s), expected exact server bulk from kvs_build_response.\n",
//             idx, what, sockfd, n);
//     fprintf(stderr, "  Raw (escaped, up to 512 bytes): ");
//     int maxb = n < 512 ? n : 512;
//     for (int i = 0; i < maxb; i++) {
//         unsigned char c = (unsigned char)buf[i];
//         if (c >= 32 && c < 127)
//             fputc(c, stderr);
//         else
//             fprintf(stderr, "\\x%02x", c);
//     }
//     if (n > maxb)
//         fprintf(stderr, " ...");
//     fprintf(stderr, "\n  Hex: ");
//     for (int i = 0; i < maxb; i++)
//         fprintf(stderr, "%02x ", (unsigned char)buf[i]);
//     fprintf(stderr, "\n");
// }

// static int recv_response(int sockfd, char *buf, int buf_size) {
//     fd_set rfds;
//     struct timeval tv;
//     FD_ZERO(&rfds);
//     FD_SET(sockfd, &rfds);
//     tv.tv_sec = 0;
//     tv.tv_usec = 100000; /* 100ms timeout */

//     int n = select(sockfd + 1, &rfds, NULL, NULL, &tv);
//     if (n < 0) {
//         int e = errno;
//         if (e == EINTR && gotsig)
//             return RECV_ERR_INTR;
//         errno = e;
//         return RECV_ERR_SELECT;
//     }
//     if (n == 0) {
//         /* timeout: 继续等待,但检查信号 */
//         if (gotsig)
//             return RECV_ERR_INTR;
//         return 0;
//     }
//     n = recv(sockfd, buf, buf_size - 1, 0);
//     if (n == 0) {
//         /* 对端 shutdown(SHUT_WR) 或关闭连接，无数据可读 */
//         return RECV_ERR_CLOSED;
//     }
//     if (n < 0) {
//         int e = errno;
//         if (e == EINTR && gotsig)
//             return RECV_ERR_INTR;
//         errno = e;
//         return RECV_ERR_RECV;
//     }
//     buf[n] = '\0';
//     return n;
// }

// /* 发一条收一条：单条回包很短，一次 recv 进缓冲区即可；超时则重试直到有数据或出错 */
// static int recv_one_reply_and_check(int sockfd, int idx, resp_expect_t expect, int verbose) {
//     char buf[RECV_BUF_SIZE];
//     int n = 0;

//     for (;;) {
//         n = recv_response(sockfd, buf, sizeof(buf));
//         if (n == RECV_ERR_INTR) {
//             fprintf(stderr, "[Error] cmd #%d: recv interrupted by signal (fd=%d)\n", idx, sockfd);
//             return -1;
//         }
//         if (n == RECV_ERR_SELECT) {
//             int e = errno;
//             fprintf(stderr, "[Error] cmd #%d: select(fd=%d) failed: %s (%d)\n", idx, sockfd, strerror(e), e);
//             return -1;
//         }
//         if (n == RECV_ERR_RECV) {
//             int e = errno;
//             fprintf(stderr, "[Error] cmd #%d: recv(fd=%d) failed: %s (%d)\n", idx, sockfd, strerror(e), e);
//             return -1;
//         }
//         if (n == RECV_ERR_CLOSED) {
//             fprintf(stderr,
//                     "[Error] cmd #%d: peer closed TCP (recv 0) before reply; fd=%d. "
//                     "Server exit, reset, or half-close.\n",
//                     idx, sockfd);
//             return -1;
//         }
//         if (n < 0) {
//             fprintf(stderr, "[Error] cmd #%d: recv_response returned %d\n", idx, n);
//             return -1;
//         }
//         if (n > 0)
//             break;
//         if (gotsig) {
//             fprintf(stderr, "[Error] cmd #%d: timeout waiting for reply (signal), fd=%d\n", idx, sockfd);
//             return -1;
//         }
//     }

//     if (expect == EXPECT_SET_REPLY) {
//         if (n != RESP_BULK_OK_LEN || memcmp(buf, RESP_BULK_OK, (size_t)RESP_BULK_OK_LEN) != 0) {
//             log_bad_reply(idx, sockfd, "SET expect kvs_build_response(\"OK\",2) => " RESP_BULK_OK, buf, n);
//             return -1;
//         }
//         if (verbose)
//             printf("[%04d] SET reply OK (%d-byte bulk)\n", idx, RESP_BULK_OK_LEN);
//     } else {
//         int ok_save = (n == RESP_SAVE_ARR_LEN && memcmp(buf, RESP_SAVE_ARR, (size_t)RESP_SAVE_ARR_LEN) == 0)
//             || (n == RESP_SAVE_RBT_LEN && memcmp(buf, RESP_SAVE_RBT, (size_t)RESP_SAVE_RBT_LEN) == 0)
//             || (n == RESP_SAVE_HSH_LEN && memcmp(buf, RESP_SAVE_HSH, (size_t)RESP_SAVE_HSH_LEN) == 0);
//         if (!ok_save) {
//             log_bad_reply(idx, sockfd,
//                           "SAVE expect SAVE STARTED / RSAVE STARTED / HSAVE STARTED (bulk)", buf, n);
//             return -1;
//         }
//         if (verbose)
//             printf("[%04d] save ok (%d bytes)\n", idx, n);
//     }
//     return 0;
// }

// /* ========== 网络收发 ========== */

// int send_all(int sockfd, const char *buf, int len) {
//     int total = 0;
//     while (total < len) {
//         if (gotsig) {
//             fprintf(stderr, "[Error] send: interrupted by signal after %d/%d bytes (fd=%d)\n",
//                     total, len, sockfd);
//             return -1;
//         }
//         int n = send(sockfd, buf + total, len - total, 0);
//         if (n < 0) {
//             int e = errno;
//             if (e == EINTR && gotsig) {
//                 fprintf(stderr, "[Error] send: interrupted by signal after %d/%d bytes (fd=%d)\n",
//                         total, len, sockfd);
//                 return -1;
//             }
//             fprintf(stderr, "[Error] send failed after %d/%d bytes (fd=%d): %s (%d)\n",
//                     total, len, sockfd, strerror(e), e);
//             return -1;
//         }
//         if (n == 0) {
//             fprintf(stderr, "[Error] send returned 0 (no data accepted) after %d/%d bytes (fd=%d); "
//                     "peer may have closed the write side\n",
//                     total, len, sockfd);
//             return -1;
//         }
//         total += n;
//     }
//     return 0;
// }

// int send_one_cmd(int sockfd, const char *cmd_buf, int cmd_len, int idx, int verbose,
//                  resp_expect_t expect) {
// #if DUMP_SENT_CMDS_TO_FILE
//     dump_cmd_append(cmd_buf, cmd_len, idx);
// #endif
//     if (send_all(sockfd, cmd_buf, cmd_len) < 0) {
//         fprintf(stderr, "[Error] cmd #%d: send failed, cannot complete request (fd=%d, cmd_len=%d)\n",
//                 idx, sockfd, cmd_len);
//         return -1;
//     }

//     return recv_one_reply_and_check(sockfd, idx, expect, verbose);
// }

// /* ========== 帮助信息 ========== */

// void print_usage(const char *prog) {
//     printf("Usage: %s [options]\n\n", prog);
//     printf("Options:\n");
//     printf("  -c COUNT     Total SET commands            [default: 25]\n");
//     printf("  -p PORT      Server port                   [default: %d]\n", SERVER_PORT);
//     printf("  -s INTERVAL  Send SAVE every N SETs       [default: 0 = off]\n");
//     printf("  -v           Verbose: print each reply line\n");
//     printf("  -h           Show this help\n");
//     printf("\n");
//     printf("SET reply must match kvs_build_response(..., \"OK\", 2) => 8-byte bulk " RESP_BULK_OK ".\n");
//     printf("SAVE reply matches one of the three *SAVE STARTED bulk strings (see kvstore.c).\n");
//     printf("\n");
//     printf("Key-Value format:\n");
//     printf("  SET zz1 zzzgw1\n");
//     printf("  SET zz2 zzzgw2\n");
//     printf("  ...\n");
// }

// /* ========== main ========== */

// int main(int argc, char **argv) {

//     int count         = 25;
//     int port          = SERVER_PORT;
//     int verbose       = 0;
//     int save_interval = 0;

//     for (int i = 1; i < argc; i++) {
//         if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
//             print_usage(argv[0]);
//             return 0;
//         } else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
//             count = atoi(argv[++i]);
//             if (count <= 0) { fprintf(stderr, "Error: count must be > 0\n"); return 1; }
//         } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
//             port = atoi(argv[++i]);
//         } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
//             save_interval = atoi(argv[++i]);
//             if (save_interval < 0) { fprintf(stderr, "Error: save interval must be >= 0\n"); return 1; }
//         } else if (strcmp(argv[i], "-v") == 0) {
//             verbose = 1;
//         } else {
//             fprintf(stderr, "Error: unknown option '%s', use -h for help\n", argv[i]);
//             return 1;
//         }
//     }

//     printf("========================================\n");
//     printf("[Client] kvstore benchmark\n");
//     printf("  SET count: %d\n", count);
//     printf("  Server:    %s:%d\n", SERVER_IP, port);
//     printf("  SAVE:      %s\n", save_interval > 0 ? "enabled" : "off (only final)");
//     if (save_interval > 0)
//         printf("            every %d SETs\n", save_interval);

// #if DUMP_SENT_CMDS_TO_FILE
//     printf("DUMP:        %s\n", DUMP_SENT_CMDS_FILE);
// #endif
//     printf("Progress:    every %d completed SETs\n", PROGRESS_PRINT_EVERY);
//     printf("========================================\n\n");

//     /* ---- 建立连接 ---- */
//     int sockfd = socket(AF_INET, SOCK_STREAM, 0);
//     if (sockfd < 0) {
//         int e = errno;
//         fprintf(stderr, "[Error] socket(AF_INET, SOCK_STREAM, 0) failed: %s (%d)\n", strerror(e), e);
//         return 1;
//     }

//     struct sockaddr_in addr;
//     memset(&addr, 0, sizeof(addr));
//     addr.sin_family = AF_INET;
//     addr.sin_port   = htons(port);
//     if (inet_pton(AF_INET, SERVER_IP, &addr.sin_addr) != 1) {
//         fprintf(stderr, "[Error] inet_pton failed for SERVER_IP \"%s\" (invalid address)\n", SERVER_IP);
//         close(sockfd);
//         return 1;
//     }

//     if (connect(sockfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
//         int e = errno;
//         fprintf(stderr,
//                 "[Error] connect to %s:%d failed (fd=%d): %s (%d). "
//                 "Check that the server is listening, the port matches (-p), and no firewall blocks it.\n",
//                 SERVER_IP, port, sockfd, strerror(e), e);
//         close(sockfd);
//         return 1;
//     }
//     printf("[Connected] %s:%d\n\n", SERVER_IP, port);

//     /* ---- 安装信号处理器 ---- */
//     signal(SIGINT, sig_handler);
//     signal(SIGTERM, sig_handler);

//     /* ---- 发送命令 ---- */
//     char cmd_buf[512];
//     char key[32], val[32];
//     int cmd_len;
//     int idx           = 0;
//     int errors        = 0;
//     int since_save    = 0;
//     int save_count    = 0;

//     struct timeval t_start, t_end;
//     gettimeofday(&t_start, NULL);

//     for (int i = 1; i <= count; i++) {
//         if (gotsig) break;
//         snprintf(key, sizeof(key), "zz%d", i);
//         snprintf(val, sizeof(val), "zzzgw%d", i);

//         cmd_len = build_resp_cmd(cmd_buf, "SET", key, val);
//         if (send_one_cmd(sockfd, cmd_buf, cmd_len, i, verbose, EXPECT_SET_REPLY) < 0) {
//             errors++;
//             break;
//         }
//         idx++;
//         if (PROGRESS_PRINT_EVERY > 0 && (idx % PROGRESS_PRINT_EVERY) == 0)
//             printf("[Progress] %d / %d SETs completed (ok replies)\n", idx, count);
//         since_save++;

//         /* 周期性 SAVE */
//         if (save_interval > 0 && since_save >= save_interval) {
//             cmd_len = build_save_cmd(cmd_buf);
//             if (verbose) printf("[SAVE] after %d SETs (total sent: %d)\n", since_save, i);
//             if (send_one_cmd(sockfd, cmd_buf, cmd_len, i, verbose, EXPECT_SAVE_REPLY) < 0) {
//                 errors++;
//                 break;
//             }
//             since_save = 0;
//             save_count++;
//         }
//     }

//     /* 收尾 SAVE：只要最后还有未 SAVE 的命令就补一次 */
//     if (since_save > 0 && errors == 0) {
//         cmd_len = build_save_cmd(cmd_buf);
//         if (verbose) printf("[SAVE] final (%d SETs since last save)\n", since_save);
//         if (send_one_cmd(sockfd, cmd_buf, cmd_len, idx, verbose, EXPECT_SAVE_REPLY) < 0) {
//             errors++;
//         }
//         save_count++;
//     }

//     gettimeofday(&t_end, NULL);
//     long elapsed_ms = (t_end.tv_sec - t_start.tv_sec) * 1000L
//                     + (t_end.tv_usec - t_start.tv_usec) / 1000L;
//     if (elapsed_ms <= 0) elapsed_ms = 1;
//     double qps = (idx > 0) ? ((double)idx * 1000.0 / (double)elapsed_ms) : 0.0;

//     printf("\n========================================\n");
//     printf("[Result]\n");
//     printf("  Sent:    %d / %d SETs\n", idx, count);
//     printf("  SAVEs:   %d\n", save_count);
//     printf("  Errors:  %d\n", errors);
//     printf("  Time:    %ld ms (%.3f s)\n", elapsed_ms, elapsed_ms / 1000.0);
//     if (idx > 0)
//         printf("  Avg:     %.4f ms/SET\n", (double)elapsed_ms / (double)idx);
//     else
//         printf("  Avg:     n/a (no SET completed)\n");
//     printf("  QPS:     %.2f (SETs/s)\n", qps);
//     printf("========================================\n");

//     close(sockfd);
//     return 0;
// }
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
#include <sys/select.h>
#include <signal.h>

#define SERVER_IP       "127.0.0.1"
#define SERVER_PORT     2000
#define RECV_BUF_SIZE   4096
/* 每完成多少条 SET 打印一次进度（仅 SET，不含 SAVE） */
#define PROGRESS_PRINT_EVERY 100000

/* ========== 信号处理：优雅退出 ========== */
static volatile sig_atomic_t gotsig = 0;

static void sig_handler(int sig) {
    (void)sig;
    gotsig = 1;
}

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
        int e = errno;
        fprintf(stderr, "[Error] fopen(\"%s\", ...) for command dump failed: %s (%d)\n",
                DUMP_SENT_CMDS_FILE, strerror(e), e);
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

/* ========== 服务端 RESP：兼容 Bulk String（$）、Simple String（+，如 Redis +OK\\r\\n）========== */

typedef enum {
    EXPECT_SET_REPLY, /* 成功：响应中含子串 "OK"（兼容 $2\\r\\nOK\\r\\n 与 +OK\\r\\n） */
    EXPECT_SAVE_REPLY /* kvstore：*STARTED；Redis SAVE 常为 +OK */
} resp_expect_t;

/* Simple String: +payload\r\n */
static int try_parse_one_simple(const char *raw, int nraw, int *payload_off, int *payload_len, int *total_len) {
    if (nraw < 3)
        return 0;
    if (raw[0] != '+')
        return -1;
    for (int i = 1; i < nraw; i++) {
        if (raw[i] == '\r' && i + 1 < nraw && raw[i + 1] == '\n') {
            *payload_off = 1;
            *payload_len = i - 1;
            *total_len   = i + 2;
            return 1;
        }
    }
    return 0;
}

/* 尝试从 raw[0..nraw) 解析一条完整 RESP Bulk String；1=成功，0=数据不够，-1=格式非法 */
static int try_parse_one_bulk(const char *raw, int nraw, int *payload_off, int *payload_len, int *total_len) {
    if (nraw < 4)
        return 0;
    if (raw[0] != '$')
        return -1;

    char *end = NULL;
    long blen = strtol(raw + 1, &end, 10);
    if (end == raw + 1 || blen < 0 || blen > 10000000)
        return -1;
    if (end >= raw + nraw || *end != '\r')
        return 0;
    if (end + 1 >= raw + nraw || end[1] != '\n')
        return 0;

    int hdr = (int)(end - raw) + 2; /* ...\r\n */
    int need = hdr + (int)blen + 2; /* payload + \r\n */
    if (nraw < need)
        return 0;
    if (raw[hdr + (int)blen] != '\r' || raw[hdr + (int)blen + 1] != '\n')
        return -1;

    *payload_off = hdr;
    *payload_len = (int)blen;
    *total_len = need;
    return 1;
}

/* 一条完整 RESP：'+' Simple String 或 '$' Bulk String；1=成功，0=不够，-1=非法 */
static int try_parse_one_resp(const char *raw, int nraw, int *payload_off, int *payload_len, int *total_len) {
    if (nraw < 1)
        return 0;
    if (raw[0] == '+')
        return try_parse_one_simple(raw, nraw, payload_off, payload_len, total_len);
    if (raw[0] == '$')
        return try_parse_one_bulk(raw, nraw, payload_off, payload_len, total_len);
    return -1;
}

static void fprint_resp_preview(FILE *fp, const char *raw, int nraw) {
    fprintf(fp, "%d byte(s): ", nraw);
    int maxp = nraw < 200 ? nraw : 200;
    for (int i = 0; i < maxp; i++) {
        unsigned char c = (unsigned char)raw[i];
        if (c >= 32 && c < 127)
            fputc(c, fp);
        else
            fprintf(fp, "\\x%02x", c);
    }
    if (nraw > maxp)
        fprintf(fp, "...");
    fputc('\n', fp);
}

/* recv_response 返回值：>0 已读字节数；0 超时；<0 见下（须在 recv_one_resp_and_check 之前定义） */
#define RECV_ERR_SELECT  -1 /* errno 有效：select 失败 */
#define RECV_ERR_INTR    -2 /* 被信号打断（gotsig） */
#define RECV_ERR_RECV    -3 /* errno 有效：recv 失败 */
#define RECV_ERR_CLOSED  -4 /* 对端正常关闭 TCP（recv 返回 0） */

static int recv_response(int sockfd, char *buf, int buf_size) {
    fd_set rfds;
    struct timeval tv;
    FD_ZERO(&rfds);
    FD_SET(sockfd, &rfds);
    tv.tv_sec = 0;
    tv.tv_usec = 100000; /* 100ms timeout */

    int n = select(sockfd + 1, &rfds, NULL, NULL, &tv);
    if (n < 0) {
        int e = errno;
        if (e == EINTR && gotsig)
            return RECV_ERR_INTR;
        errno = e;
        return RECV_ERR_SELECT;
    }
    if (n == 0) {
        /* timeout: 继续等待,但检查信号 */
        if (gotsig)
            return RECV_ERR_INTR;
        return 0;
    }
    n = recv(sockfd, buf, buf_size - 1, 0);
    if (n == 0) {
        /* 对端 shutdown(SHUT_WR) 或关闭连接，无数据可读 */
        return RECV_ERR_CLOSED;
    }
    if (n < 0) {
        int e = errno;
        if (e == EINTR && gotsig)
            return RECV_ERR_INTR;
        errno = e;
        return RECV_ERR_RECV;
    }
    buf[n] = '\0';
    return n;
}

static int raw_contains(const char *raw, int nraw, const char *needle, size_t needle_len) {
    if (!needle || needle_len == 0 || nraw < (int)needle_len)
        return 0;
    for (int i = 0; i + (int)needle_len <= nraw; i++) {
        if (memcmp(raw + i, needle, needle_len) == 0)
            return 1;
    }
    return 0;
}

/* 读满一条 RESP（+ 或 $），校验 SET/SAVE；失败打印 raw 预览 */
static int recv_one_resp_and_check(int sockfd, int idx, resp_expect_t expect, int verbose) {
    char raw[RECV_BUF_SIZE];
    int nraw = 0;
    int poff = 0, plen = 0, tlen = 0;

    for (;;) {
        int pr = try_parse_one_resp(raw, nraw, &poff, &plen, &tlen);
        if (pr == 1)
            break;
        if (pr == -1) {
            fprintf(stderr,
                    "[Error] cmd #%d: invalid RESP (expected +simple or $bulk) (fd=%d). Raw preview:\n",
                    idx, sockfd);
            fprint_resp_preview(stderr, raw, nraw);
            return -1;
        }
        /* pr == 0 need more */
        if (nraw >= (int)sizeof(raw) - 1) {
            fprintf(stderr, "[Error] cmd #%d: response exceeds client buffer (%zu bytes)\n", idx, sizeof(raw));
            return -1;
        }

        /* recv_response 内部 recv 长度为 buf_size-1，若要读满剩余空间需传入 remaining+1 */
        int room = (int)sizeof(raw) - nraw;
        int n = recv_response(sockfd, raw + nraw, room + 1);
        if (n == RECV_ERR_INTR) {
            fprintf(stderr, "[Error] cmd #%d: waiting for response interrupted by signal (fd=%d)\n", idx, sockfd);
            return -1;
        }
        if (n == RECV_ERR_SELECT) {
            int e = errno;
            fprintf(stderr, "[Error] cmd #%d: select(fd=%d) failed while reading response: %s (%d)\n",
                    idx, sockfd, strerror(e), e);
            return -1;
        }
        if (n == RECV_ERR_RECV) {
            int e = errno;
            fprintf(stderr, "[Error] cmd #%d: recv(fd=%d) failed while reading response: %s (%d)\n",
                    idx, sockfd, strerror(e), e);
            return -1;
        }
        if (n == RECV_ERR_CLOSED) {
            fprintf(stderr,
                    "[Error] cmd #%d: server closed connection while response incomplete "
                    "(got %d byte(s), fd=%d). Raw so far:\n",
                    idx, nraw, sockfd);
            fprint_resp_preview(stderr, raw, nraw);
            return -1;
        }
        if (n < 0) {
            fprintf(stderr, "[Error] cmd #%d: unexpected recv_response code %d\n", idx, n);
            return -1;
        }
        if (n == 0) {
            if (gotsig) {
                fprintf(stderr, "[Error] cmd #%d: timeout waiting for response (signal)\n", idx);
                return -1;
            }
            continue;
        }
        nraw += n;
    }

    (void)tlen;
    const char *payload = raw + poff;
    int ok = 0;
    const char *expect_str = NULL;

    if (expect == EXPECT_SET_REPLY) {
        /* 与 Redis 等兼容：整段响应里出现 "OK" 即视为成功（含 +OK\\r\\n 与 $...\\r\\nOK\\r\\n） */
        expect_str = "substring \"OK\" in reply";
        ok         = raw_contains(raw, nraw, "OK", 2);
    } else {
        /* kvstore：*STARTED；Redis SAVE 常为整段含 OK */
        expect_str = "\"STARTED\" or \"OK\" in reply";
        ok         = raw_contains(raw, nraw, "STARTED", 7) || raw_contains(raw, nraw, "OK", 2);
    }

    if (!ok) {
        fprintf(stderr,
                "[Error] cmd #%d: unexpected server reply (expected %s for %s). "
                "Parsed payload (%d byte(s)): ",
                idx, expect_str, expect == EXPECT_SET_REPLY ? "SET" : "SAVE", plen);
        for (int i = 0; i < plen && i < 256; i++) {
            unsigned char c = (unsigned char)payload[i];
            if (c >= 32 && c < 127)
                fputc(c, stderr);
            else
                fprintf(stderr, "\\x%02x", c);
        }
        if (plen > 256)
            fprintf(stderr, "...");
        fprintf(stderr, "\nFull RESP preview:\n");
        fprint_resp_preview(stderr, raw, nraw);
        return -1;
    }

    if (verbose) {
        printf("[%04d] resp ok (%s): ", idx, expect == EXPECT_SET_REPLY ? "SET" : "SAVE");
        fwrite(payload, 1, (size_t)plen, stdout);
        printf("\n");
    }
    return 0;
}

/* ========== 网络收发 ========== */

int send_all(int sockfd, const char *buf, int len) {
    int total = 0;
    while (total < len) {
        if (gotsig) {
            fprintf(stderr, "[Error] send: interrupted by signal after %d/%d bytes (fd=%d)\n",
                    total, len, sockfd);
            return -1;
        }
        int n = send(sockfd, buf + total, len - total, 0);
        if (n < 0) {
            int e = errno;
            if (e == EINTR && gotsig) {
                fprintf(stderr, "[Error] send: interrupted by signal after %d/%d bytes (fd=%d)\n",
                        total, len, sockfd);
                return -1;
            }
            fprintf(stderr, "[Error] send failed after %d/%d bytes (fd=%d): %s (%d)\n",
                    total, len, sockfd, strerror(e), e);
            return -1;
        }
        if (n == 0) {
            fprintf(stderr, "[Error] send returned 0 (no data accepted) after %d/%d bytes (fd=%d); "
                    "peer may have closed the write side\n",
                    total, len, sockfd);
            return -1;
        }
        total += n;
    }
    return 0;
}

int send_one_cmd(int sockfd, const char *cmd_buf, int cmd_len, int idx, int verbose,
                 resp_expect_t expect) {
#if DUMP_SENT_CMDS_TO_FILE
    dump_cmd_append(cmd_buf, cmd_len, idx);
#endif
    if (send_all(sockfd, cmd_buf, cmd_len) < 0) {
        fprintf(stderr, "[Error] cmd #%d: send failed, cannot complete request (fd=%d, cmd_len=%d)\n",
                idx, sockfd, cmd_len);
        return -1;
    }

    return recv_one_resp_and_check(sockfd, idx, expect, verbose);
}

/* ========== 帮助信息 ========== */

void print_usage(const char *prog) {
    printf("Usage: %s [options]\n\n", prog);
    printf("Options:\n");
    printf("  -c COUNT     Total SET commands            [default: 25]\n");
    printf("  -p PORT      Server port                   [default: %d]\n", SERVER_PORT);
    printf("  -s INTERVAL  Send SAVE every N SETs       [default: 0 = off]\n");
    printf("  -v           Verbose: print each verified reply payload\n");
    printf("  -h           Show this help\n");
    printf("\n");
    printf("Reply checks (kvstore + Redis-friendly): SET succeeds if response contains \"OK\".\n");
    printf("SAVE succeeds if response contains \"STARTED\" (kvstore) or \"OK\" (e.g. Redis).\n");
    printf("On mismatch the client stops and prints the final summary.\n");
    printf("\n");
    printf("Key-Value format:\n");
    printf("  SET zz1 zzzgw1\n");
    printf("  SET zz2 zzzgw2\n");
    printf("  ...\n");
}

/* ========== main ========== */

int main(int argc, char **argv) {

    int count         = 25;
    int port          = SERVER_PORT;
    int verbose       = 0;
    int save_interval = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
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

    printf("========================================\n");
    printf("[Client] kvstore benchmark\n");
    printf("  SET count: %d\n", count);
    printf("  Server:    %s:%d\n", SERVER_IP, port);
    printf("  SAVE:      %s\n", save_interval > 0 ? "enabled" : "off (only final)");
    if (save_interval > 0)
        printf("            every %d SETs\n", save_interval);

#if DUMP_SENT_CMDS_TO_FILE
    printf("DUMP:        %s\n", DUMP_SENT_CMDS_FILE);
#endif
    printf("Progress:    every %d completed SETs\n", PROGRESS_PRINT_EVERY);
    printf("========================================\n\n");

    /* ---- 建立连接 ---- */
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        int e = errno;
        fprintf(stderr, "[Error] socket(AF_INET, SOCK_STREAM, 0) failed: %s (%d)\n", strerror(e), e);
        return 1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    if (inet_pton(AF_INET, SERVER_IP, &addr.sin_addr) != 1) {
        fprintf(stderr, "[Error] inet_pton failed for SERVER_IP \"%s\" (invalid address)\n", SERVER_IP);
        close(sockfd);
        return 1;
    }

    if (connect(sockfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int e = errno;
        fprintf(stderr,
                "[Error] connect to %s:%d failed (fd=%d): %s (%d). "
                "Check that the server is listening, the port matches (-p), and no firewall blocks it.\n",
                SERVER_IP, port, sockfd, strerror(e), e);
        close(sockfd);
        return 1;
    }
    printf("[Connected] %s:%d\n\n", SERVER_IP, port);

    /* ---- 安装信号处理器 ---- */
    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    /* ---- 发送命令 ---- */
    char cmd_buf[512];
    char key[32], val[32];
    int cmd_len;
    int idx           = 0;
    int errors        = 0;
    int since_save    = 0;
    int save_count    = 0;

    struct timeval t_start, t_end;
    gettimeofday(&t_start, NULL);

    for (int i = 1; i <= count; i++) {
        if (gotsig) break;
        snprintf(key, sizeof(key), "zz%d", i);
        snprintf(val, sizeof(val), "zzzgw%d", i);

        cmd_len = build_resp_cmd(cmd_buf, "SET", key, val);
        if (send_one_cmd(sockfd, cmd_buf, cmd_len, i, verbose, EXPECT_SET_REPLY) < 0) {
            errors++;
            break;
        }
        idx++;
        if (PROGRESS_PRINT_EVERY > 0 && (idx % PROGRESS_PRINT_EVERY) == 0)
            printf("[Progress] %d / %d SETs completed (ok replies)\n", idx, count);
        since_save++;

        /* 周期性 SAVE */
        if (save_interval > 0 && since_save >= save_interval) {
            cmd_len = build_save_cmd(cmd_buf);
            if (verbose) printf("[SAVE] after %d SETs (total sent: %d)\n", since_save, i);
            if (send_one_cmd(sockfd, cmd_buf, cmd_len, i, verbose, EXPECT_SAVE_REPLY) < 0) {
                errors++;
                break;
            }
            since_save = 0;
            save_count++;
        }
    }

    /* 收尾 SAVE：无论是否刚好对齐 save_interval，都再 SAVE 一次，确保最后状态落盘 */
    if (errors == 0) {
        cmd_len = build_save_cmd(cmd_buf);
        if (verbose) printf("[SAVE] final (%d SETs since last save)\n", since_save);
        if (send_one_cmd(sockfd, cmd_buf, cmd_len, idx + 1, verbose, EXPECT_SAVE_REPLY) < 0) {
            errors++;
        } else {
            save_count++;
        }
    }

    gettimeofday(&t_end, NULL);
    long elapsed_ms = (t_end.tv_sec - t_start.tv_sec) * 1000L
                    + (t_end.tv_usec - t_start.tv_usec) / 1000L;
    if (elapsed_ms <= 0) elapsed_ms = 1;
    double qps = (idx > 0) ? ((double)idx * 1000.0 / (double)elapsed_ms) : 0.0;

    printf("\n========================================\n");
    printf("[Result]\n");
    printf("  Sent:    %d / %d SETs\n", idx, count);
    printf("  SAVEs:   %d\n", save_count);
    printf("  Errors:  %d\n", errors);
    printf("  Time:    %ld ms (%.3f s)\n", elapsed_ms, elapsed_ms / 1000.0);
    if (idx > 0)
        printf("  Avg:     %.4f ms/SET\n", (double)elapsed_ms / (double)idx);
    else
        printf("  Avg:     n/a (no SET completed)\n");
    printf("  QPS:     %.2f (SETs/s)\n", qps);
    printf("========================================\n");

    close(sockfd);
    return 0;
}
