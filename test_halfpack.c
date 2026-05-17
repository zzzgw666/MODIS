/* ==================================================================
 * 半包/粘包极端测试：模拟 RESP 命令被 TCP 分片到达
 *
 * 编译: make（已加入 Makefile），或手动 gcc -o test_halfpack test_halfpack.c
 * 用法: ./test_halfpack -p 2000
 *
 * ==================================================================
 * 测试背景
 * ==================================================================
 * TCP 是字节流协议，没有消息边界。一条完整的 RESP 命令可能被拆成
 * 多个 TCP 段到达（半包），也可能多个命令合在一个 TCP 段里到达（粘包）。
 * 服务器的 recv_all() + processInputBuffer() 必须正确处理这些情况：
 *   - 收到不完整的命令 → 保留在缓冲区，等后续数据到达再拼接
 *   - 此时缓冲从"共享"变为"私有"（resetReusableRecvBuf 私有化）
 *   - 后续数据续传后，拼接完整，正确解析并返回响应
 *
 * ==================================================================
 * 测试命令格式
 * ==================================================================
 * 本测试发送的是 RESP 协议的 SET 命令：
 *
 *   *3\r\n$3\r\nSET\r\n$<klen>\r\n<key>\r\n$<vlen>\r\n<value>\r\n
 *
 * 例如 SET k0 v0 的完整字节序列（共 30 字节）：
 *
 *   *3\r\n$3\r\nSET\r\n$2\r\nk0\r\n$2\r\nv0\r\n
 *
 * ==================================================================
 * 测试 A — 单连接，各分割点逐一测试
 * ==================================================================
 * 一条连接、一个命令，在不同的字节位置切断，分两次 send()：
 *
 *   分割点 1（仅 '*'）：
 *     前半: "*"              （1 字节，连命令个数都没发完）
 *     后半: "3\r\n$3\r\n..." （剩余全部）
 *
 *   分割点 2（仅 '*3'）：
 *     前半: "*3"             （命令个数没发完，缺 \r\n）
 *     后半: "\r\n$3\r\n..."
 *
 *   分割点 3（'*3\r'）：
 *     前半: "*3\r"           （\r\n 被截断，只剩 \r）
 *     后半: "\n$3\r\n..."
 *
 *   分割点 4（正好 '*3\r\n'）：
 *     前半: "*3\r\n"         （数组头刚好完整，但 $3 还没到）
 *     后半: "$3\r\n..."
 *
 *   分割点 7（'*3\r\n$3'）：
 *     前半: "*3\r\n$3"       （命令名长度声明中间截断）
 *     后半: "\r\nSET\r\n..."
 *
 *   分割点 11（命令名之前）：
 *     前半: "*3\r\n$3\r\n"   （长度声明完整，但 SET 还没发）
 *     后半: "SET\r\n..."
 *
 *   分割点 14（命令名中间 "SE"）：
 *     前半: "*3\r\n$3\r\nSE" （命令名被截断，只剩 SE）
 *     后半: "T\r\n..."
 *
 *   分割点 18（key 长度声明后）：
 *     前半: "*3\r\n$3\r\nSET\r\n$2" （key 长度声明截断）
 *     后半: "\r\nk0\r\n..."
 *
 *   分割点 22（key 中间）：
 *     前半: "*3\r\n$3\r\nSET\r\n$2\r\nk" （key 值被截断）
 *     后半: "0\r\n$2\r\nv0\r\n"
 *
 * 每种情况中间 sleep 5ms，确保服务器先处理前半（触发半包路径），
 * 再收到后半完成拼接。
 *
 * ==================================================================
 * 测试 B — 多连接并发交错半包
 * ==================================================================
 * 20 个并发连接，每个连接发送 SET 命令（不同 key/value）。
 * 5 轮循环，每轮：
 *   1. 所有 20 个连接先发前半（中间切断）
 *   2. sleep 10ms 让服务器处理
 *   3. 所有 20 个连接再发后半
 *   4. 校验所有连接收到 +OK\r\n
 *
 * 目的是给共享缓冲池（ReusableRecvBuffer）施压：
 *   - 并发半包导致大量私有化（ReusableRecvBuffer 频繁变为 NULL）
 *   - 后续 Borrow_ReusableRecvBuffer 必须正确分配新共享缓冲
 *   - 验证 resetReusableRecvBuf / clean_conn_list_recv 无泄漏、无 crash
 *
 * ==================================================================
 * 测试 C — 1 字节逐片发送（极限碎片）
 * ==================================================================
 * 一条 SET 命令，每个字节单独 send()，每字节间隔 1ms。
 * 模拟极端 TCP 分片：一个完整 RESP 命令被拆成 ~30 个 1 字节段。
 *
 * 验证：逐字节累积到缓冲区，直到形成完整 RESP 命令后才解析，
 * 解析成功后私有化归还逻辑依然正确。
 *
 * ==================================================================
 * 预期结果
 * ==================================================================
 * 全部 PASS 则说明：
 *   1. 半包留存在缓冲区 → 下次数据到达正确拼接 → 解析成功
 *   2. 私有化逻辑正确，共享缓冲借还在并发下无泄漏
 *   3. 极端碎片不会导致协议解析错误或连接断开
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* 构造 RESP SET 命令: *3\r\n$3\r\nSET\r\n$<klen>\r\n<key>\r\n$<vlen>\r\n<value>\r\n */
static int build_set(char *buf, int sz, const char *key, const char *val) {
    int klen = (int)strlen(key);
    int vlen = (int)strlen(val);
    return snprintf(buf, (size_t)sz,
                    "*3\r\n$3\r\nSET\r\n$%d\r\n%s\r\n$%d\r\n%s\r\n",
                    klen, key, vlen, val);
}

/* 发送指定长度，处理部分写 */
static int send_full(int fd, const char *p, int len) {
    int sent = 0;
    while (sent < len) {
        int n = (int)send(fd, p + sent, (size_t)(len - sent), 0);
        if (n <= 0) return -1;
        sent += n;
    }
    return sent;
}

/* 接收直到读到指定字节数或超时 (2s) */
static int recv_full(int fd, char *buf, int want) {
    int got = 0;
    struct timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    while (got < want) {
        int n = (int)recv(fd, buf + got, (size_t)(want - got), 0);
        if (n <= 0) return got > 0 ? got : n;
        got += n;
    }
    return got;
}

static int connect_server(const char *ip, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return -1; }
    struct sockaddr_in a;
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    inet_aton(ip, &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        perror("connect"); close(fd); return -1;
    }
    return fd;
}

typedef struct {
    int  split_at;    /* 在第几个字节处分割 */
    const char *desc; /* 可读描述 */
} split_point_t;

int main(int argc, char **argv) {
    const char *ip = "127.0.0.1";
    int port = 2000;
    if (argc > 2 && strcmp(argv[1], "-p") == 0) port = atoi(argv[2]);

    /* 定义各种分割点 (RESP SET key1 val1 总长约 34 字节) */
    split_point_t splits[] = {
        { 1,  "仅 '*'" },
        { 2,  "仅 '*3'" },
        { 3,  "'*3\\r'" },
        { 4,  "正好 '*3\\r\\n'" },
        { 7,  "'*3\\r\\n$3'" },
        { 11, "命令名之前" },
        { 14, "命令名中间 (SE)" },
        { 18, "key 长度声明后" },
        { 22, "key 中间" },
        { 0,  NULL },
    };

    int passed = 0, failed = 0;

    printf("=== 半包测试 === 服务器 %s:%d\n\n", ip, port);

    /* ----- A: 单连接逐 split 点 ----- */
    printf("--- A: 单连接，各分割点测试 ---\n");
    char cmd[256], key[64], val[64];
    char rbuf[256];

    for (int si = 0; splits[si].desc; si++) {
        int fd = connect_server(ip, port);
        if (fd < 0) { failed++; continue; }

        snprintf(key, sizeof(key), "k%d", si);
        snprintf(val, sizeof(val), "v%d", si);
        int total = build_set(cmd, sizeof(cmd), key, val);

        if (splits[si].split_at > total) {
            printf("  [%d] SKIP split=%d > len=%d\n", si, splits[si].split_at, total);
            close(fd);
            continue;
        }

        /* 发前半 */
        if (send_full(fd, cmd, splits[si].split_at) < 0) {
            printf("  [%d] FAIL send part1 (%s)\n", si, splits[si].desc);
            failed++; close(fd); continue;
        }
        usleep(5000); /* 5ms 确保服务器先处理半包 */

        /* 发后半 */
        if (send_full(fd, cmd + splits[si].split_at,
                      total - splits[si].split_at) < 0) {
            printf("  [%d] FAIL send part2 (%s)\n", si, splits[si].desc);
            failed++; close(fd); continue;
        }

        /* 接收响应: +OK\r\n (5 bytes) */
        int n = recv_full(fd, rbuf, 5);
        if (n == 5 && memcmp(rbuf, "+OK\r\n", 5) == 0) {
            printf("  [%d] PASS split=%d (%s)\n", si, splits[si].split_at, splits[si].desc);
            passed++;
        } else {
            printf("  [%d] FAIL split=%d (%s): resp=%.*s\n",
                   si, splits[si].split_at, splits[si].desc, n > 0 ? n : 0, rbuf);
            failed++;
        }
        close(fd);
    }

    /* ----- B: 多连接并发交错半包 ----- */
    printf("\n--- B: 多连接并发交错半包 (共享缓冲池压力测试) ---\n");
#define CONC 20
#define ROUNDS 5
    int fds[CONC];
    int totals[CONC];
    char cmds[CONC][256];

    /* 建立所有连接 */
    for (int i = 0; i < CONC; i++) {
        fds[i] = connect_server(ip, port);
        if (fds[i] < 0) {
            printf("  connect %d failed\n", i);
            fds[i] = -1;
        }
        snprintf(key, sizeof(key), "ck%d", i);
        snprintf(val, sizeof(val), "cv%d", i);
        totals[i] = build_set(cmds[i], sizeof(cmds[i]), key, val);
    }

    for (int r = 0; r < ROUNDS; r++) {
        /* 所有连接先发前半 */
        for (int i = 0; i < CONC; i++) {
            if (fds[i] < 0) continue;
            int split = totals[i] / 2; /* 中间切 */
            if (send_full(fds[i], cmds[i], split) < 0) {
                printf("  round=%d conn=%d send part1 FAIL\n", r, i);
            }
        }
        usleep(10000); /* 10ms */

        /* 所有连接再发后半 */
        for (int i = 0; i < CONC; i++) {
            if (fds[i] < 0) continue;
            int split = totals[i] / 2;
            if (send_full(fds[i], cmds[i] + split, totals[i] - split) < 0) {
                printf("  round=%d conn=%d send part2 FAIL\n", r, i);
            }
        }

        /* 收所有响应 */
        for (int i = 0; i < CONC; i++) {
            if (fds[i] < 0) continue;
            int n = recv_full(fds[i], rbuf, 5);
            if (n == 5 && memcmp(rbuf, "+OK\r\n", 5) == 0) {
                /* ok */
            } else {
                printf("  round=%d conn=%d FAIL resp=%.*s\n", r, i,
                       n > 0 ? n : 0, rbuf);
                failed++;
                goto done_concurrent;
            }
            /* 构造下一轮命令 */
            snprintf(key, sizeof(key), "ck%d_r%d", i, r);
            snprintf(val, sizeof(val), "cv%d_r%d", i, r);
            totals[i] = build_set(cmds[i], sizeof(cmds[i]), key, val);
        }
        if (r == ROUNDS - 1) passed += CONC * ROUNDS;
    }
done_concurrent:

    for (int i = 0; i < CONC; i++) {
        if (fds[i] >= 0) close(fds[i]);
    }

    /* ----- C: 极小块 (1 字节片) ----- */
    printf("\n--- C: 1 字节逐片发送 (极限碎片) ---\n");
    {
        int fd = connect_server(ip, port);
        if (fd < 0) {
            printf("  connect FAIL\n");
            failed++;
        } else {
            int total = build_set(cmd, sizeof(cmd), "tiny", "tval");
            int ok = 1;
            for (int i = 0; i < total && ok; i++) {
                if (send_full(fd, cmd + i, 1) < 0) {
                    printf("  FAIL at byte %d\n", i);
                    failed++; ok = 0;
                }
                usleep(1000); /* 1ms per byte */
            }
            if (ok) {
                int n = recv_full(fd, rbuf, 5);
                if (n == 5 && memcmp(rbuf, "+OK\r\n", 5) == 0) {
                    printf("  PASS (1-byte fragments)\n");
                    passed++;
                } else {
                    printf("  FAIL resp=%.*s\n", n > 0 ? n : 0, rbuf);
                    failed++;
                }
            }
            close(fd);
        }
    }

    printf("\n=== 结果: %d passed, %d failed ===\n", passed, failed);
    return failed > 0 ? 1 : 0;
}
