#include "server.h"
#include "kvs_log.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>


#if ENABLE_IO_URING_AOF
/* io_uring AOF 异步写盘完成事件轮询接口，定义在 io_uring_aof.c 中 */
extern void aof_io_uring_poll_completions(void);
#endif

#define CONNECTION_SIZE                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                \
    1024                           // 1024 * 1024
                                   // ✅ 新增：限制每次最多接收 64KB
#define MAX_RECV_CHUNK (64 * 1024) // 64KB

#define MAX_PORTS 3

#define TIME_SUB_MS(tv1, tv2) ((tv1.tv_sec - tv2.tv_sec) * 1000 + (tv1.tv_usec - tv2.tv_usec) / 1000)

#ifndef ENABLE_REACTOR_ECHO
#define ENABLE_REACTOR_ECHO 0
#endif

int accept_cb(int fd);
int recv_cb(int fd);
int send_cb(int fd);

int epfd = 0;
struct timeval begin;

struct conn conn_list[CONNECTION_SIZE] = {0};
// fd
/* ================== 新增：reactor 运行控制 & 信号处理 ================== */
static volatile sig_atomic_t g_reactor_running = 1;

static void reactor_stop_signal_handler(int signo) {
    (void)signo;
    g_reactor_running = 0;
}
/* ============================================================= */

/* ================== 主从同步：从机静默处理判定 ==================
 * 变更原因：
 * - 现有实现通过 g_master_fd 标记“主机连接”，要求从机启动时额外反向连接主机；
 * - 你的规划是：同步/复制链路由主机侧（ebpf_replication 等）主动连接从机 2000 端口发起，
 *   从机不再主动连主机，也不需要维护该长连接；
 * - 为避免主机侧转发客户端不读取响应导致从机发送缓冲堆积，从机对“来自主机 IP 的连接”静默处理（不回话）。
 */
static int peer_is_master_ip(int fd) {
    struct sockaddr_in peer;
    socklen_t len = sizeof(peer);
    if (getpeername(fd, (struct sockaddr*)&peer, &len) != 0) {
        return 0;
    }
    if (peer.sin_family != AF_INET) {
        return 0;
    }
    struct in_addr master_addr;
    // if (inet_aton(MASTER_IP, &master_addr) == 0) {
    //     return 0;
    // }
    if (inet_aton(g_kvs_config.master_host, &master_addr) == 0) {
        return 0;
    }
    return peer.sin_addr.s_addr == master_addr.s_addr;
}
/* ============================================================= */

int set_event(int fd, int event, int flag) {

    if (flag) { // non-zero add

        struct epoll_event ev;
        ev.events = event;
        ev.data.fd = fd;
        epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);

    } else { // zero mod

        struct epoll_event ev;
        ev.events = event;
        ev.data.fd = fd;
        epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev);
    }
}

int event_register(int fd, int event) {

    if (fd < 0)
        return -1;
    struct conn* c = &conn_list[fd];

    c->fd = fd;
    c->ERR_protocol = 0;
    c->r_action.recv_callback = recv_cb;
    c->send_callback = send_cb;
    clean_conn_list(c);

    set_event(fd, event, 1);
}

// listenfd(sockfd) --> EPOLLIN --> accept_cb
int accept_cb(int fd) {

    struct sockaddr_in clientaddr;
    socklen_t len = sizeof(clientaddr);

    int clientfd = accept(fd, (struct sockaddr*)&clientaddr, &len);

    if (clientfd < 0) {
        KVS_LOGW_ERRNO("Reactor", "accept failed");
        return -1;
    }

    /* ✅ 获取并打印连接者的 IP 和 端口 */
    char* ip_str = inet_ntoa(clientaddr.sin_addr);
    unsigned short client_port = ntohs(clientaddr.sin_port);
    // printf("[Reactor] 收到新连接: %s:%d (分配 FD: %d)\n", ip_str, client_port, clientfd);

    event_register(clientfd, EPOLLIN); // | EPOLLET

    // 原有的性能统计逻辑
    if ((clientfd % 1000) == 0) {
        struct timeval current;
        gettimeofday(&current, NULL);
        int time_used = TIME_SUB_MS(current, begin);
        memcpy(&begin, &current, sizeof(struct timeval));
        KVS_LOGV("Reactor", "accept finished: %d, time_used: %d", clientfd, time_used);
    }

    return 0;
}

/******************************************************************************************************************************************** */
// char buffer[BUFFER_LENGTH];
// 建议把这个通用的清理函数写成这样：
void clean_conn(int fd) {
    epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
    close(fd);
}

/* recv 字节：>0=本次读到字节，0=对端关，-1=错误，-2=EAGAIN */
static int recv_n(int fd, char* msg, int max_need) {
    int recv_len = 0;

    while (recv_len < max_need) {
        // [修复] 这里只能读剩余需要的字节，不能固定 BUFFER_LENGTH
        // int limit = BUFFER_LENGTH < (max_need - recv_len) ? BUFFER_LENGTH : (max_need - recv_len);
        int limit = g_kvs_config.recv_chunk < (max_need - recv_len) ? g_kvs_config.recv_chunk : (max_need - recv_len);
        ssize_t ret = recv(fd, msg + recv_len, limit, 0);

        if (ret == 0)
            return 0;
        if (ret < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return -2;
            KVS_LOGW_ERRNO("Reactor", "recv error");
            return -1;
        }

        // [修复] 累加已读长度（原来是 -=，会错）
        recv_len += (int)ret;
    }

    // [约定] 成功读满 max_need 返回 max_need
    return recv_len;
}

void responses_collection_append(responses_collection_t* responses, msg_buffer_t* one) {
    if (!responses || !one)
        return;

    response_node_t* n = (response_node_t*)kvs_malloc(sizeof(response_node_t));
    if (!n)
        return;

    n->response_ptr = one;
    n->next = NULL;

    if (!responses->head) {
        responses->head = n;
        responses->tail = n;
    } else {
        responses->tail->next = n;
        responses->tail = n;
    }

    responses->total_length += one->mLength;
}

void responses_collection_clear(responses_collection_t* responses) {
    if (!responses)
        return;

    response_node_t* p = responses->head;
    while (p) {
        response_node_t* nx = p->next;
        if (p->response_ptr) {
            if (p->response_ptr->msgs)
                kvs_free(p->response_ptr->msgs); // [修复] 统一 kvs_free
            kvs_free(p->response_ptr);
        }
        kvs_free(p);
        p = nx;
    }

    responses->head = NULL;
    responses->tail = NULL;
    responses->total_length = 0;
}

/* 打包到 c->wbuffer */
int responses_collection_pack(responses_collection_t* responses, struct conn* c) {
    if (!responses || !c)
        return -1;

    if (responses->total_length <= 0) {
        responses_collection_clear(responses);
        return 0;
    }

    // [修复] 防止覆盖旧发送缓冲导致泄漏
    clean_conn_list_send(c);

    char* buf = (char*)kvs_malloc((size_t)responses->total_length);
    // printf("responses->total_length %d\n", responses->total_length);
    if (!buf)
        return -1;

    int off = 0;
    for (response_node_t* p = responses->head; p; p = p->next) {
        msg_buffer_t* m = p->response_ptr;
        if (!m || m->mLength <= 0 || !m->msgs)
            continue;
        // printf("m->mLength: %d",m->mLength);
        memcpy(buf + off, m->msgs, (size_t)m->mLength);
        // printf("buf: %s",buf);
        off += m->mLength;
    }

    c->wbuffer = buf;
    c->wlength = off;
    c->send_length = 0;

    responses_collection_clear(responses);
    return 0;
}

/*
 * 约定：
 * - tokens[i] != NULL：说明还未被托管，需在这里深度释放
 * - tokens[i] == NULL：说明已被 kvs_filter_protocol 托管并置空，这里不再管
 */

void tokens_clear(msg_buffer_t* tokens[10]) {
    for (int i = 0; i < 10; i++) {
        // printf("i: %d\n",i);
        if (!tokens[i])
            continue;

        if (tokens[i]->msgs) {
            kvs_free(tokens[i]->msgs);
            tokens[i]->msgs = NULL;
        }
        tokens[i]->mLength = 0;
        kvs_free(tokens[i]); // [修复] 本体也要释放
        tokens[i] = NULL;
    }
}

void Format_Error_Handling(int fd, responses_collection_t* responses) {
    if (!responses)
        return;

    static const char err_line[] = "-ERR protocol error\r\n";
    int len = (int)(sizeof(err_line) - 1);

    msg_buffer_t* m = (msg_buffer_t*)kvs_malloc(sizeof(msg_buffer_t));
    if (!m)
        return;

    m->msgs = (char*)kvs_malloc((size_t)len + 1);
    if (!m->msgs) {
        kvs_free(m); // [修复] 统一 kvs_free
        return;
    }

    memcpy(m->msgs, err_line, (size_t)len);
    m->msgs[len] = '\0';
    m->mLength = len;

    responses_collection_append(responses, m);

    struct conn* c = &conn_list[fd];
    c->ERR_protocol = 1;
}

/*
 * 读前探测：只用 poll(0ms)，不再 ioctl(FIONREAD)，逻辑尽量短。
 *
 * 职责划分（避免和 poll 较劲）：
 * - 这里只回答：「现在去 recv 会不会立刻有结果？」——无数据则返回 0，本轮先不 recv。
 * - 「对端是不是已经关掉」的可靠依据仍是后面 recv_n：返回 0 = EOF，或真正的 recv 错误；
 *   poll 里的 POLLHUP 等只是辅助提示，不是唯一真理。
 *
 * EINTR：fork 子进程退出 → SIGCHLD → 可能打断本次 poll。errno==EINTR 必须重试本次 poll，
 * 不能当断连（否则误 clean_conn）。专门用 while/重试处理 EINTR 即可。
 *
 * 先 POLLIN 再 HUP：半关闭时可能仍有数据在缓冲区内。
 *
 * 若不想在业务进程里处理 SIGCHLD：可改为同步 SAVE（不 fork）、或独立进程落盘用管道/套接字汇报、
 * 或主循环里周期性 waitpid(WNOHANG) 代替信号处理函数——各有代价，与 reactor 探测无关。
 */
static int has_pending_data(int fd) {
    struct pollfd pfd;
    memset(&pfd, 0, sizeof(pfd));
    pfd.fd = fd;
    pfd.events = POLLIN | POLLHUP | POLLERR;

    int pret;
    //排除外界信号干扰
    do {
        pret = poll(&pfd, 1, 0);
    } while (pret < 0 && errno == EINTR);

    if (pret < 0)
        return -1;

    if (pfd.revents & POLLIN)
        return 1;
    if (pfd.revents & POLLNVAL)
        return -1;
    if (pfd.revents & POLLERR)
        return -1;
    if (pfd.revents & POLLHUP)
        return -1;
    return 0;
}

msg_buffer_t* tokens[10];

responses_collection_t responses = {0};

int recv_cb(int fd) {
    struct conn* c = &conn_list[fd];
    int count = 0;
    c->ERR_protocol = 0;

#if ENABLE_REACTOR_ECHO
    /* 临时 echo 模式：客户端保证单次消息 <= 1024，收到啥回啥。 */
    {
        char buf[BUFFER_LENGTH];
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n == 0) {
            clean_conn(fd);
            return -1;
        }
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0;
            KVS_LOGW_ERRNO("Reactor", "echo recv failed");
            clean_conn(fd);
            return -1;
        }

        clean_conn_list_send(c);
        c->wbuffer = (char*)kvs_malloc((size_t)n);
        if (c->wbuffer == NULL) {
            KVS_LOGW("Reactor", "echo malloc failed, n=%d", (int)n);
            clean_conn(fd);
            return -1;
        }
        memcpy(c->wbuffer, buf, (size_t)n);
        c->wlength = (int)n;
        c->send_length = 0;

        set_event(fd, EPOLLOUT, 0);
        return (int)n;
    }
#endif

    for (int i = 0; i < 10; i++) {
        tokens[i] = NULL;
    }

    while (1) {
        char tmp[2] = {0};

        /* 先做一次快速探测，避免直接阻塞在第一个 recv 上 */
        int probe = has_pending_data(fd);
        if (probe == 0) {
            break; // 当前没有新数据，结束本轮
        }
        if (probe < 0) {
            tokens_clear(tokens);
            responses_collection_clear(&responses);
            clean_conn(fd);
            return -1;
        }

        count = recv_n(fd, tmp, 1);
        if (count <= 0) {
            // [注释] 连接关闭/错误/EAGAIN 都先退出本轮接收
            if (count == 0 || count == -1) {
                tokens_clear(tokens); // 错误时及时清理
                responses_collection_clear(&responses);
                clean_conn(fd);
                return -1;
            }
            break; // -2: 当前无更多可读
        }

        if (tmp[0] == '*') {
            int cmd_count = 0;

            while (1) {
                count = recv_n(fd, tmp, 1);
                if (count <= 0) {
                    if (count == 0 || count == -1) {
                        tokens_clear(tokens); // 错误时及时清理
                        responses_collection_clear(&responses);
                        clean_conn(fd);
                        return -1;
                    }
                    break; // -2
                }

                if (tmp[0] >= '0' && tmp[0] <= '9') {
                    cmd_count = cmd_count * 10 + (tmp[0] - '0');
                } else if (tmp[0] == '\r') {
                    count = recv_n(fd, tmp + 1, 1);
                    if (count <= 0 || tmp[1] != '\n') {
                        Format_Error_Handling(fd, &responses);
                    }
                    break;
                } else {
                    Format_Error_Handling(fd, &responses);
                    break;
                }
            }

            if (c->ERR_protocol)
                break;
            if (count == -2)
                break;

            if (cmd_count <= 0 || cmd_count > 10) {
                Format_Error_Handling(fd, &responses);
                break;
            }

            for (int i = 0; i < cmd_count; i++) {
                int str_len = 0;

                count = recv_n(fd, tmp, 1);
                if (count <= 0) {
                    if (count == 0 || count == -1) {
                        tokens_clear(tokens); // 错误时及时清理
                        responses_collection_clear(&responses);
                        clean_conn(fd);
                        return -1;
                    }
                    break; // -2
                }

                if (tmp[0] == '$') {
                    while (1) {
                        count = recv_n(fd, tmp, 1);
                        if (count <= 0) {
                            if (count == 0 || count == -1) {
                                tokens_clear(tokens); // 错误时及时清理
                                responses_collection_clear(&responses);
                                clean_conn(fd);
                                return -1;
                            }
                            break; // -2
                        }

                        if (tmp[0] >= '0' && tmp[0] <= '9') {
                            str_len = str_len * 10 + (tmp[0] - '0');
                        } else if (tmp[0] == '\r') {
                            count = recv_n(fd, tmp + 1, 1);
                            if (count <= 0 || tmp[1] != '\n') {
                                Format_Error_Handling(fd, &responses);
                            }
                            break;
                        } else {
                            Format_Error_Handling(fd, &responses);
                            break;
                        }
                    }

                    if (c->ERR_protocol || count == -2)
                        break;

                    // [修复] 类型应是 msg_buffer_t*
                    tokens[i] = (msg_buffer_t*)kvs_malloc(sizeof(msg_buffer_t));
                    if (!tokens[i]) {
                        // [修复] 分配失败立即清理已分配内容
                        for (int j = 0; j < i; j++) {
                            if (tokens[j]) {
                                if (tokens[j]->msgs)
                                    kvs_free(tokens[j]->msgs);
                                kvs_free(tokens[j]);
                                tokens[j] = NULL;
                            }
                        }
                        clean_conn(fd);
                        return -1;
                    }

                    tokens[i]->msgs = NULL;
                    tokens[i]->mLength = 0;

                    // [修复] +1 方便补 '\0'
                    tokens[i]->msgs = (char*)kvs_malloc((size_t)str_len + 1);

                    if (!tokens[i]->msgs) {
                        tokens_clear(tokens); // 错误时及时清理
                        responses_collection_clear(&responses);
                        clean_conn(fd);
                        return -1;
                    }
                    tokens[i]->mLength = str_len;

                    // [修复] 目标应是 tokens[i]->msgs，不是 tokens[i]
                    count = recv_n(fd, tokens[i]->msgs, str_len);
                    if (count <= 0) {
                        if (count == 0 || count == -1) {
                            tokens_clear(tokens); // 错误时及时清理
                            responses_collection_clear(&responses);
                            clean_conn(fd);
                            return -1;
                        }
                        break; // -2
                    }
                    tokens[i]->msgs[str_len] = '\0';

                    count = recv_n(fd, tmp, 2);
                    if (count <= 0) {
                        if (count == 0 || count == -1) {
                            tokens_clear(tokens); // 错误时及时清理
                            responses_collection_clear(&responses);
                            clean_conn(fd);
                            return -1;
                        }
                        break; // -2
                    }

                    if (tmp[0] != '\r' || tmp[1] != '\n') {
                        Format_Error_Handling(fd, &responses);
                        break;
                    }
                } else {
                    Format_Error_Handling(fd, &responses);
                    break;
                }
            }

            if (c->ERR_protocol)
                break;

            // [约定] kvs_filter_protocol 若接管某个 token，需要把 tokens[i] 置 NULL
            // printf("count: %d\n", cmd_count);
            // for (int i = 0; i < cmd_count; i++) {
            //     printf("token:[%d]:\n[%s]\n", i, tokens[i]->msgs);
            // }
            // printf("**********************************************\n");
            msg_buffer_t* single_response = NULL;
            kvs_filter_protocol(tokens, cmd_count, &single_response);

            if (single_response) {
                // printf("single_response: %s\n", single_response->msgs);
                responses_collection_append(&responses, single_response);
            }
            // break;

        } else {
            Format_Error_Handling(fd, &responses);
            break;
        }
    }

    // printf("responses.total_length %d\n",responses.total_length);
    // fflush(stdout);
    // [注释] 只要有收集到响应（正常或错误），就打包到发送缓冲
    if (responses.total_length > 0) {
        responses_collection_pack(&responses, c);
    } else {
        responses_collection_clear(&responses);
    }


    if (!g_kvs_config.replica_is_master) {
        /* 从机：对“来自主机 IP 的复制/同步连接”静默处理（不回话）。
         * 变更原因：不再要求从机启动时反向连接主机来建立/维持 g_master_fd。
         */
        if (peer_is_master_ip(fd)) {
            clean_conn_list_send(c); // 销毁 kvs_request 产生的回复内存
        }
    }

    // [修复] 指针判断不能用 >0
    if (c->wbuffer != NULL && c->wlength > 0) {
        // printf("c->wbuffer %s\n", c->wbuffer);
        set_event(fd, EPOLLOUT, 0);
        // printf("set_event\n");
        fflush(stdout);
    }

    // [按你约定] 末尾再清一次，NULL 的视为已托管，不会重复释放
    tokens_clear(tokens);
    // printf("tokens_clear\n");
    fflush(stdout);
    return count;
}

int send_cb(int fd) {
    struct conn* c = &conn_list[fd];
    if (conn_list[fd].wbuffer == NULL || conn_list[fd].wlength == 0) {
        set_event(fd, EPOLLIN, 0); // 无效发送状态，退回接收模式
        return 0;
    }

    int last_count = 0;

    /* 非阻塞 socket：在单次 EPOLLOUT 回调里尽量多 send，直到发完或内核缓冲区满(EAGAIN) */
    while (conn_list[fd].send_length < conn_list[fd].wlength) {
        int need = conn_list[fd].wlength - conn_list[fd].send_length;
        ssize_t n = send(fd, conn_list[fd].wbuffer + conn_list[fd].send_length, (size_t)need, 0);
        if (n <= 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0; /* 本轮已尽力，等下次 EPOLLOUT */

            KVS_LOGW_ERRNO("Reactor", "send error or client closed");
            clean_conn_list_send(c);
            close(fd);
            epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
            return -1;
        }

        last_count = (int)n;
        conn_list[fd].send_length += last_count;
    }

    if (c->ERR_protocol) {
        clean_conn(fd);
    }

    fflush(stdout);
    clean_conn_list_send(c);
    set_event(fd, EPOLLIN, 0);

    return last_count;
}

int init_server(unsigned short port) {

    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        KVS_LOGW_ERRNO("Reactor", "socket failed");
        return -1;
    }

    struct sockaddr_in servaddr;
    servaddr.sin_family = AF_INET;
    // servaddr.sin_addr.s_addr = htonl(INADDR_ANY); // 0.0.0.0
    // servaddr.sin_port = htons(port);              // 0-1023,
    if (inet_aton(g_kvs_config.bind, &servaddr.sin_addr) == 0) {
        KVS_LOGW("Reactor", "invalid bind address: %s", g_kvs_config.bind);
        close(sockfd);
        return -1;
    }
    servaddr.sin_port = htons(port);

    if (-1 == bind(sockfd, (struct sockaddr*)&servaddr, sizeof(struct sockaddr))) {
        KVS_LOGW_ERRNO("Reactor", "bind failed");
        close(sockfd);
        return -1;
    }

    //listen第二个参数内核中已完成握手、等待程序处理的连接队列长度
    listen(sockfd, 10);
    // printf("listen finshed: %d\n", sockfd); // 3

    return sockfd;
}

int reactor_start(unsigned short port) {

    // unsigned short port = 2000;

    epfd = epoll_create(1);

    int i = 0;

    for (i = 0; i < MAX_PORTS; i++) {

        int sockfd = init_server(port + i);

        conn_list[sockfd].fd = sockfd;
        conn_list[sockfd].r_action.recv_callback = accept_cb;

        set_event(sockfd, EPOLLIN, 1);
    }

    gettimeofday(&begin, NULL);

    /* ================== 新增：注册停止信号处理 ================== */
    signal(SIGINT, reactor_stop_signal_handler);
    signal(SIGTERM, reactor_stop_signal_handler);
    /* ============================================================= */

    while (g_reactor_running) { // mainloop

        struct epoll_event events[1024] = {0};
        int nready = epoll_wait(epfd, events, 1024, -1);

        if (nready < 0) {
            if (errno == EINTR) {
                /* epoll_wait 被信号中断，检查运行标志后继续/退出 */
                continue;
            }
            /* 其他错误暂时打印一下，后续有需要可以做更细致处理 */
            KVS_LOGW_ERRNO("Reactor", "epoll_wait error");
            break;
        }

        int i = 0;
        for (i = 0; i < nready; i++) {

            int connfd = events[i].data.fd;

            if (events[i].events & EPOLLIN) {
                conn_list[connfd].r_action.recv_callback(connfd);
            }

            if (events[i].events & EPOLLOUT) {
                conn_list[connfd].send_callback(connfd);
            }
        }

#if ENABLE_IO_URING_AOF
        /* 每轮 epoll 事件处理完之后，顺便处理一下所有已完成的 AOF 异步写任务
         * 这样可以确保 io_uring 队列中的资源及时回收，避免内存泄漏。
         */
        aof_io_uring_poll_completions();
#endif
    }
    KVS_LOGN("Reactor", "Reactor 正在关闭...");

    return 0;
}
