#include "nty_coroutine.h"
#include "server.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* NtyCo：accept 经 libc hook 多为非阻塞，收包在 ntyco_recv_into_buffer 单独实现，不调用 server.c recv_all。
 * 业务仍用 processInputBuffer / send_all（与 reactor 一致）。
 * 原版 nty_coroutine_create(..., &cli_fd) 会在下一轮 accept 覆盖栈上 cli_fd，这里仍用 malloc 拷一份 fd。 */

/* 本轮无数据（EAGAIN）且非 EOF，上层应 yield 而非关连接 */
#define NTYCO_RECV_AGAIN (-2)

static int ntyco_recv_into_buffer(struct conn* c) {
    if (c == NULL || c->fd < 0)
        return -1;

    if (c->rbuffer == NULL)
        c->rbuffer = Borrow_ReusableRecvBuffer();

    recv_buffer_t* buf = c->rbuffer;

    int fl = fcntl(c->fd, F_GETFL, 0);
    int nonblock = (fl >= 0) && (fl & O_NONBLOCK);

    int total = 0;
    for (;;) {
        /* 非阻塞：仅当已读过数据且内核暂无可读时停；首包未到 poll 常 false，不可提前 break */
        if (nonblock && !has_pending_data(c->fd) && total > 0)
            break;

        recv_buffer_Expand(buf);

        int space = buf->actual_length - buf->used_length;
        if (space <= 0)
            break;
        int ask = g_kvs_config.recv_chunk;
        if (ask > space)
            ask = space;

        char* dest = buf->buffer + buf->used_length;

        ssize_t n = recv(c->fd, dest, (size_t)ask, 0);

        if (n == 0)
            return 0;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (total > 0)
                    return total;
                return NTYCO_RECV_AGAIN;
            }
            KVS_LOGW_ERRNO("NtyCo", "recv");
            return -1;
        }
        buf->used_length += (int)n;
        total += (int)n;
    }
    return total;
}

void server_reader(void* arg) {
    int fd = *(int*)arg;
    free(arg);

    if (fd < 0 || fd >= CONNECTION_SIZE) {
        KVS_LOGD("NtyCo", "server_reader bad fd=%d", fd);
        return;
    }

    struct conn* c = &conn_list[fd];
    c->fd = fd;
    clean_conn_list(c);

    KVS_LOGD("NtyCo", "server_reader conn open fd=%d (conn_list slot)", fd);

    nty_schedule* sched = nty_coroutine_get_sched();

    for (;;) {
        int ret = ntyco_recv_into_buffer(c);
        KVS_LOGD("NtyCo", "fd=%d ntyco_recv_into_buffer ret=%d (-2=EAGAIN yield)", fd, ret);

        if (ret > 0) {

            /* 协议解析失败：按约定清理并断开连接 */
            if (processInputBuffer(c) < 0) {
                KVS_LOGD("NtyCo", "fd=%d protocol error, closing", fd);
                clean_conn_list(c);
                close(fd);
                break;
            }

            resetReusableRecvBuf(c);

            KVS_LOGD("NtyCo", "fd=%d processInputBuffer wlength=%d send_length=%d", fd, c->wlength, c->send_length);
            if (c->wbuffer != NULL && c->wlength > 0) {
                ret = send_all(c);
                KVS_LOGD("NtyCo", "fd=%d send_all ret=%d (last chunk / 0=EAGAIN)", fd, ret);
                if (ret < 0) {
                    KVS_LOGD("NtyCo", "fd=%d send_all failed, closing", fd);
                    clean_conn_list(c);
                    close(fd);
                    break;
                }
            }
        } else if (ret == NTYCO_RECV_AGAIN) {
            if (sched != NULL && sched->curr_thread != NULL)
                nty_coroutine_yield(sched->curr_thread);
            continue;
        } else if (ret == 0) {
            KVS_LOGD("NtyCo", "fd=%d recv EOF (peer closed write)", fd);
            clean_conn_list(c);
            close(fd);
            break;
        } else {
            KVS_LOGD("NtyCo", "fd=%d ntyco_recv_into_buffer error ret=%d", fd, ret);
            clean_conn_list(c);
            close(fd);
            break;
        }
    }
    KVS_LOGD("NtyCo", "server_reader exit fd=%d", fd);
}

void server(void* arg) {
    unsigned short port = *(unsigned short*)arg;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return;

    struct sockaddr_in local, remote;
    local.sin_family = AF_INET;
    local.sin_port = htons(port);
    local.sin_addr.s_addr = INADDR_ANY;
    bind(fd, (struct sockaddr*)&local, sizeof(struct sockaddr_in));

    listen(fd, 20);
    printf("listen port : %d\n", port);

    for (;;) {
        socklen_t len = sizeof(struct sockaddr_in);
        int cli_fd = accept(fd, (struct sockaddr*)&remote, &len);
        if (cli_fd < 0) {
            if (errno == EINTR)
                continue;
            KVS_LOGD("NtyCo", "accept errno=%d", errno);
            continue;
        }

        KVS_LOGD("NtyCo", "accept new cli_fd=%d peer=%s:%hu", cli_fd, inet_ntoa(remote.sin_addr),
                 ntohs(remote.sin_port));

        int* pfd = (int*)malloc(sizeof(int));
        if (pfd == NULL) {
            close(cli_fd);
            continue;
        }
        *pfd = cli_fd;

        nty_coroutine* read_co = NULL;
        if (nty_coroutine_create(&read_co, server_reader, pfd) != 0) {
            KVS_LOGD("NtyCo", "nty_coroutine_create failed for cli_fd=%d", cli_fd);
            free(pfd);
            close(cli_fd);
            continue;
        }
        KVS_LOGD("NtyCo", "nty_coroutine_create ok read_co=%p cli_fd=%d", (void*)read_co, cli_fd);
    }
}

int ntyco_start(unsigned short port) {
    // if (init_recv_buffer() != 0) {
    //     fprintf(stderr, "[NtyCo] init_recv_buffer failed\n");
    //     return -1;
    // }
    nty_coroutine* co = NULL;
    nty_coroutine_create(&co, server, &port);
    nty_schedule_run();
    return 0;
}
