/*
 * hiredis_client.c — 使用 hiredis 库操作 kvstore 服务端的客户端
 *
 * hiredis 是 Redis 官方的 C 语言客户端库，它帮你做了四件事：
 *
 *   1. 自动构建 RESP 协议
 *      你只需要写:  redisCommand(ctx, "SET %s %s", key, value);
 *      hiredis 帮你编码成: *3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nvalue\r\n
 *      不再需要手写 build_resp_cmd / build_bulk_string。
 *
 *   2. 自动解析响应
 *      服务端返回的 RESP 数据被解析成 redisReply 结构体:
 *        reply->type     — 响应类型 (STRING / ERROR / INTEGER / NIL / ARRAY 等)
 *        reply->str      — 字符串内容 (type == REDIS_REPLY_STRING 或 STATUS 或 ERROR 时)
 *        reply->integer  — 整数值     (type == REDIS_REPLY_INTEGER 时)
 *        reply->elements — 数组长度   (type == REDIS_REPLY_ARRAY 时)
 *        reply->element  — 子元素数组 (type == REDIS_REPLY_ARRAY 时)
 *      不再需要手写 resp_element_length / recv_response。
 *
 *   3. 管理 TCP 连接
 *      redisConnect(ip, port)  — 建立到服务器的 TCP 连接，返回 redisContext*
 *      redisFree(ctx)          — 关闭连接并释放所有资源
 *      连接出错时检查 ctx->err 和 ctx->errstr。
 *
 *   4. 支持 pipeline（批量发命令，减少 RTT）
 *      redisAppendCommand(ctx, "SET %s %s", k, v);  — 只塞进发送缓冲区，不等响应
 *      redisAppendCommand(ctx, "SET %s %s", k2, v2);
 *      redisGetReply(ctx, (void**)&reply);           — 按顺序取回每条响应
 *      redisGetReply(ctx, (void**)&reply);
 *      这样 N 条命令只需要 1 个 RTT，而不是 N 个。
 *
 * 安装 hiredis:
 *   sudo apt install libhiredis-dev          # Ubuntu/Debian
 *   # 或者源码编译:
 *   git clone https://github.com/redis/hiredis.git
 *   cd hiredis && make && sudo make install && sudo ldconfig
 *
 * 编译:
 *   gcc -o hiredis_client hiredis_client.c -lhiredis
 *
 * 用法:
 *   ./hiredis_client -m inc -c 50 -p 2000 -v
 *   ./hiredis_client -m dec -c 25 -p 2000
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <sys/time.h>
#include <hiredis/hiredis.h>   /* hiredis 唯一需要的头文件 */

#define SERVER_IP       "127.0.0.1"
#define SERVER_PORT     2000

#define MODE_INCREMENT  1
#define MODE_DECREMENT  2

void print_usage(const char *prog) {
    printf("Usage: %s [options]\n\n", prog);
    printf("Options:\n");
    printf("  -m inc|dec   Mode: increment or decrement  [default: inc]\n");
    printf("  -c COUNT     Total commands, must be multiple of 5 [default: 25]\n");
    printf("  -p PORT      Server port                   [default: %d]\n", SERVER_PORT);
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

/*
 * do_cmd — 发送一条命令并处理响应
 *
 * 内部调用 redisvCommand()，它做了三件事:
 *   1) 按 printf 风格把参数格式化成 RESP 协议二进制数据
 *   2) 通过 TCP 发送给服务端
 *   3) 阻塞等待并解析服务端的 RESP 响应，返回 redisReply*
 *
 * 返回的 reply 用完必须调用 freeReplyObject(reply) 释放内存。
 */
int do_cmd(redisContext *ctx, int idx, int verbose, const char *fmt, ...) {

    va_list ap;
    va_start(ap, fmt);

    /*
     * redisvCommand(ctx, fmt, ap)
     *   — 这是 redisCommand 的 va_list 版本
     *   — fmt 例如 "SET %s %s"，ap 里是 key 和 value
     *   — hiredis 会自动把它编码成:
     *       *3\r\n$3\r\nSET\r\n$<keylen>\r\n<key>\r\n$<vallen>\r\n<val>\r\n
     *   — 然后 send() 给服务端，recv() 响应，解析成 redisReply 返回
     */
    redisReply *reply = redisvCommand(ctx, fmt, ap);
    va_end(ap);

    /* reply == NULL 说明连接断了或发送/接收失败 */
    if (reply == NULL) {
        printf("[%04d] Error: %s\n", idx, ctx->errstr);
        return -1;
    }

    if (verbose) {
        /*
         * reply->type 决定了响应的类型，常见的有:
         *
         * REDIS_REPLY_STRING  (1) — 批量字符串，内容在 reply->str
         *   例: 服务端返回 "$2\r\nOK\r\n"  →  reply->str = "OK"
         *
         * REDIS_REPLY_STATUS  (5) — 简单状态字符串，内容在 reply->str
         *   例: 服务端返回 "+OK\r\n"  →  reply->str = "OK"
         *
         * REDIS_REPLY_ERROR   (6) — 错误字符串，内容在 reply->str
         *   例: 服务端返回 "-ERR unknown command\r\n"  →  reply->str = "ERR unknown command"
         *
         * REDIS_REPLY_INTEGER (3) — 整数，值在 reply->integer
         *   例: 服务端返回 ":1\r\n"  →  reply->integer = 1
         *
         * REDIS_REPLY_NIL     (4) — 空值 (key 不存在时)
         *   例: 服务端返回 "$-1\r\n"  →  reply->type = REDIS_REPLY_NIL
         *
         * REDIS_REPLY_ARRAY   (2) — 数组，子元素在 reply->element[0..n-1]
         *   例: 服务端返回 "*2\r\n$4\r\nsave\r\n$0\r\n\r\n"
         */
        switch (reply->type) {
            case REDIS_REPLY_STRING:
            case REDIS_REPLY_STATUS:
                printf("[%04d] %s\n", idx, reply->str);
                break;
            case REDIS_REPLY_ERROR:
                printf("[%04d] ERR: %s\n", idx, reply->str);
                break;
            case REDIS_REPLY_INTEGER:
                printf("[%04d] %lld\n", idx, reply->integer);
                break;
            case REDIS_REPLY_NIL:
                printf("[%04d] (nil)\n", idx);
                break;
            default:
                printf("[%04d] (type=%d)\n", idx, reply->type);
                break;
        }
    }

    /* 每个 reply 用完必须释放，否则内存泄漏 */
    freeReplyObject(reply);
    return 0;
}

int main(int argc, char **argv) {

    int mode    = MODE_INCREMENT;
    int count   = 25;
    int port    = SERVER_PORT;
    int verbose = 0;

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
    printf("[Client] kvstore hiredis client\n");
    printf("  Mode:   %s\n", mode == MODE_INCREMENT ? "INCREMENT" : "DECREMENT");
    printf("  Count:  %d commands (%d groups x 5)\n", count, groups);
    printf("  Server: %s:%d\n", SERVER_IP, port);
    printf("========================================\n\n");

    /* ============================================================
     * 1) 建立连接 — redisConnect(ip, port)
     *
     *    返回 redisContext*，代表一条到服务端的 TCP 连接。
     *    内部做了: socket() → connect()
     *    出错时 ctx->err != 0，错误信息在 ctx->errstr
     * ============================================================ */
    redisContext *ctx = redisConnect(SERVER_IP, port);
    if (ctx == NULL || ctx->err) {
        if (ctx) {
            fprintf(stderr, "Connection error: %s\n", ctx->errstr);
            redisFree(ctx);
        } else {
            fprintf(stderr, "Can't allocate redis context\n");
        }
        return 1;
    }
    printf("[Connected] %s:%d\n\n", SERVER_IP, port);

    /* ============================================================
     * 2) 逐条发送命令 — redisCommand(ctx, fmt, ...)
     *
     *    等价于: 构建RESP → send() → recv() → 解析响应
     *    你写:   redisCommand(ctx, "SET %s %s", "zz1", "zzzgw1");
     *    hiredis 自动编码成:
     *      *3\r\n$3\r\nSET\r\n$3\r\nzz1\r\n$6\r\nzzzgw1\r\n
     *    发给服务端，等响应，解析后返回 redisReply*。
     * ============================================================ */
    char key1[32], key2[32], val[32];
    int idx    = 0;
    int errors = 0;

    struct timeval t_start, t_end;
    gettimeofday(&t_start, NULL);

    for (int g = 1; g <= groups; g++) {

        snprintf(key1, sizeof(key1), "zz%d", g);
        snprintf(key2, sizeof(key2), "zz%d", g + 1);

        if (mode == MODE_INCREMENT) {
            snprintf(val, sizeof(val), "zzzgw%d", g);
            if (do_cmd(ctx, ++idx, verbose, "SET %s %s", key1, val) < 0) { errors++; break; }

            snprintf(val, sizeof(val), "zzzgw%d", g + 1);
            if (do_cmd(ctx, ++idx, verbose, "SET %s %s", key2, val) < 0) { errors++; break; }

            snprintf(val, sizeof(val), "yjx%d", g);
            if (do_cmd(ctx, ++idx, verbose, "MOD %s %s", key1, val) < 0) { errors++; break; }

            snprintf(val, sizeof(val), "yjx%d", g + 1);
            if (do_cmd(ctx, ++idx, verbose, "MOD %s %s", key2, val) < 0) { errors++; break; }

            if (do_cmd(ctx, ++idx, verbose, "DEL %s", key2) < 0) { errors++; break; }

        } else {
            snprintf(val, sizeof(val), "yjx%d", g);
            if (do_cmd(ctx, ++idx, verbose, "MOD %s %s", key1, val) < 0) { errors++; break; }

            snprintf(val, sizeof(val), "yjx%d", g + 1);
            if (do_cmd(ctx, ++idx, verbose, "MOD %s %s", key2, val) < 0) { errors++; break; }

            if (do_cmd(ctx, ++idx, verbose, "DEL %s", key1) < 0) { errors++; break; }

            snprintf(val, sizeof(val), "zzzgw%d", g + 1);
            if (do_cmd(ctx, ++idx, verbose, "SET %s %s", key2, val) < 0) { errors++; break; }

            if (do_cmd(ctx, ++idx, verbose, "DEL %s", key2) < 0) { errors++; break; }
        }
    }

    gettimeofday(&t_end, NULL);
    long elapsed_ms = (t_end.tv_sec - t_start.tv_sec) * 1000L
                    + (t_end.tv_usec - t_start.tv_usec) / 1000L;
    if (elapsed_ms <= 0) elapsed_ms = 1;
    double qps = (double)idx * 1000.0 / (double)elapsed_ms;

    printf("\n========================================\n");
    printf("[Result]\n");
    printf("  Sent:    %d / %d commands\n", idx, count);
    printf("  Errors:  %d\n", errors);
    printf("  Time:    %ld ms (%.3f s)\n", elapsed_ms, elapsed_ms / 1000.0);
    if (idx > 0)
        printf("  Avg:     %.4f ms/cmd\n", (double)elapsed_ms / (double)idx);
    printf("  QPS:     %.2f\n", qps);
    printf("========================================\n");

    /* ============================================================
     * 3) 关闭连接 — redisFree(ctx)
     *
     *    内部做了: close(fd) + 释放 redisContext 的所有内存
     *    调用后 ctx 指针失效，不能再使用。
     * ============================================================ */
    redisFree(ctx);
    return 0;
}

/*
 * ============================================================
 * 补充说明: hiredis pipeline 用法（本客户端未使用，仅供参考）
 * ============================================================
 *
 * pipeline 的作用是把多条命令攒在发送缓冲区里一次性发出去，
 * 然后再逐条取回响应，这样 N 条命令只需要 1 个 RTT。
 *
 * 示例:
 *
 *   // 第一步: 塞命令进缓冲区（不发送、不等响应）
 *   redisAppendCommand(ctx, "SET %s %s", "zz1", "zzzgw1");
 *   redisAppendCommand(ctx, "SET %s %s", "zz2", "zzzgw2");
 *   redisAppendCommand(ctx, "MOD %s %s", "zz1", "yjx1");
 *
 *   // 第二步: 按顺序逐条取回响应（此时才真正 send + recv）
 *   redisReply *reply;
 *
 *   redisGetReply(ctx, (void**)&reply);   // 对应第1条 SET
 *   printf("SET zz1: %s\n", reply->str);  // "OK"
 *   freeReplyObject(reply);
 *
 *   redisGetReply(ctx, (void**)&reply);   // 对应第2条 SET
 *   printf("SET zz2: %s\n", reply->str);  // "OK"
 *   freeReplyObject(reply);
 *
 *   redisGetReply(ctx, (void**)&reply);   // 对应第3条 MOD
 *   printf("MOD zz1: %s\n", reply->str);  // "OK"
 *   freeReplyObject(reply);
 *
 * 注意:
 *   - redisAppendCommand 的调用次数必须和 redisGetReply 的次数一致
 *   - 每个 reply 都必须 freeReplyObject 释放
 *   - pipeline 适合批量写入场景，性能接近 batch_send_client
 */
