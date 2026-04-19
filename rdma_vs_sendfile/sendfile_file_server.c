/*
 * =============================================================================
 * TCP 接收端 — 与 rdma_file_server.c 对照（公平对比用）
 * =============================================================================
 *
 * 协议：先收 8 字节大端 file_size，再收恰好 file_size 字节写入 FILE_SAVE_AS。
 * 接收路径使用 recv + write（TCP 上没有「recvfile」；零拷贝接收常用 splice，本 demo
 * 保持简单可读）。计时区间与 RDMA 接收端一致：从「开始收 payload」到落盘结束。
 */

#define _DEFAULT_SOURCE

#include "file_transfer_timing.h"
#include <arpa/inet.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

/* ========= 与 rdma_file_server.c 保持一致 ========= */
#define LISTEN_PORT "3000"
#define FILE_SAVE_AS "received.txt"
/* ============================================== */

#define RECV_BUF (256u * 1024u) /* 每次 recv 最多拉多少字节 */

static void die(const char *msg) {
    perror(msg);
    exit(EXIT_FAILURE);
}

/* 收满 len 字节或失败/对端关闭 */
static int recv_exact(int fd, void *buf, size_t len) {
    unsigned char *p = (unsigned char *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n < 0)
            return -1;
        if (n == 0)
            return -1; /* EOF before complete */
        got += (size_t)n;
    }
    return 0;
}

int main(void) {
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_flags = AI_PASSIVE;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int err = getaddrinfo(NULL, LISTEN_PORT, &hints, &res);
    if (err) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(err));
        exit(EXIT_FAILURE);
    }

    int listenfd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (listenfd < 0)
        die("socket");

    int yes = 1;
    if (setsockopt(listenfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) != 0)
        die("setsockopt SO_REUSEADDR");

    if (bind(listenfd, res->ai_addr, res->ai_addrlen) != 0)
        die("bind");
    freeaddrinfo(res);

    if (listen(listenfd, 1) != 0)
        die("listen");

    printf("sendfile-recv: listening on port %s, save to '%s' ...\n", LISTEN_PORT,
           FILE_SAVE_AS);

    int connfd = accept(listenfd, NULL, NULL);
    if (connfd < 0)
        die("accept");
    close(listenfd);

    uint64_t net_sz;
    if (recv_exact(connfd, &net_sz, sizeof(net_sz)) != 0) {
        fprintf(stderr, "recv file_size failed\n");
        exit(EXIT_FAILURE);
    }
    uint64_t file_size_u = be64toh(net_sz);
    size_t remain = (size_t)file_size_u;

    int outfd = open(FILE_SAVE_AS, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (outfd < 0)
        die("open FILE_SAVE_AS");

    unsigned char *buf = malloc(RECV_BUF);
    if (!buf)
        die("malloc");

    /*
     * 与 RDMA 接收端 rdma_recver_expose_recv_file 对齐：从「开始处理文件字节」计时，
     * 到全部写入磁盘为止（不含 accept / open）。
     */
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    size_t total_written = 0;
    while (remain > 0) {
        size_t want = remain > RECV_BUF ? RECV_BUF : remain;
        if (recv_exact(connfd, buf, want) != 0) {
            fprintf(stderr, "recv payload short\n");
            exit(EXIT_FAILURE);
        }
        ssize_t w = write(outfd, buf, want);
        if (w < 0)
            die("write");
        if ((size_t)w != want) {
            fprintf(stderr, "write short\n");
            exit(EXIT_FAILURE);
        }
        total_written += (size_t)w;
        remain -= want;
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);

    free(buf);
    close(outfd);
    close(connfd);

    file_xfer_print_stats("[sendfile server] xfer", total_written, &t0, &t1);
    printf("sendfile-recv: wrote %zu bytes to '%s', exit.\n", total_written, FILE_SAVE_AS);
    return 0;
}
