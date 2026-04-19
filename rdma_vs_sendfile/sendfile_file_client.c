/*
 * =============================================================================
 * TCP + sendfile 发送端 — 与 rdma_file_client.c 对照，用于公平对比吞吐
 * =============================================================================
 *
 * 协议：connect 成功后先发 8 字节大端 file_size，再对本端已打开的文件 fd 调用
 * sendfile(socket, file_fd, ...)，把文件页直接映射进内核发送路径（典型零拷贝发送）。
 *
 * 计时：与 RDMA 版一致，统计「整次业务传输」耗时——从进入发送逻辑到 sendfile 结束
 *（不含 connect；connect 属于建连成本，可与传输分开看）。
 */

/*
 * 必须在任何 #include 之前：glibc 的 <unistd.h> 里 sendfile() 声明在 __USE_GNU 下，
 * 定义 _GNU_SOURCE 才会声明，否则会「隐式声明」告警。
 * （_DEFAULT_SOURCE 在部分版本上不会打开该声明。）
 */
#define _GNU_SOURCE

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
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* ========= 与 rdma_file_client.c 保持一致，便于同机对比 ========= */
#define RECV_HOST "192.168.150.148"
#define RECV_PORT "3000"
#define FILE_TO_SEND "send.txt"
/* ============================================================== */

static void die(const char *msg) {
    perror(msg);
    exit(EXIT_FAILURE);
}

static int tcp_connect(const char *host, const char *port) {
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int err = getaddrinfo(host, port, &hints, &res);
    if (err) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(err));
        exit(EXIT_FAILURE);
    }

    int sock = -1;
    for (struct addrinfo *p = res; p; p = p->ai_next) {
        sock = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (sock < 0)
            continue;
        if (connect(sock, p->ai_addr, p->ai_addrlen) == 0)
            break;
        close(sock);
        sock = -1;
    }
    freeaddrinfo(res);
    if (sock < 0)
        die("connect");
    return sock;
}

int main(void) {
    /* 建连：不计入「传输吞吐」计时，与 RDMA 端在 xfer 函数前后分段一致 */
    int sock = tcp_connect(RECV_HOST, RECV_PORT);

    int infd = open(FILE_TO_SEND, O_RDONLY);
    if (infd < 0)
        die("open FILE_TO_SEND");

    struct stat st;
    if (fstat(infd, &st) != 0)
        die("fstat");
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "FILE_TO_SEND must be a regular file\n");
        exit(EXIT_FAILURE);
    }
    size_t total_bytes = (size_t)st.st_size;
    uint64_t net_sz = htobe64((uint64_t)total_bytes);

    /*
     * 吞吐计时：从即将发出 8 字节长度头开始，到 sendfile 全部结束（与 RDMA 客户端
     * 「不含用户态 fread」的区间一致；长度头 + 内核 sendfile 都算在传输里）。
     */
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    if (send(sock, &net_sz, sizeof(net_sz), 0) != (ssize_t)sizeof(net_sz)) {
        fprintf(stderr, "send file_size short\n");
        exit(EXIT_FAILURE);
    }

    off_t off = 0;
    size_t remain = total_bytes;
    while (remain > 0) {
        /* sendfile 单次长度可按需限制；大文件分多次调用 */
        size_t chunk = remain > ((size_t)1 << 30) ? ((size_t)1 << 30) : remain;
        ssize_t n = sendfile(sock, infd, &off, chunk);
        if (n < 0)
            die("sendfile");
        if (n == 0) {
            fprintf(stderr, "sendfile: unexpected 0\n");
            exit(EXIT_FAILURE);
        }
        remain -= (size_t)n;
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);

    close(infd);
    close(sock);

    file_xfer_print_stats("[sendfile client] xfer", total_bytes, &t0, &t1);
    printf("sendfile: exit.\n");
    return 0;
}
