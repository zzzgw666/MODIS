#include "server.h"
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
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

#define MAX_PORTS 20


#define TIME_SUB_MS(tv1, tv2) ((tv1.tv_sec - tv2.tv_sec) * 1000 + (tv1.tv_usec - tv2.tv_usec) / 1000)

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
        printf("accept errno: %d --> %s\n", errno, strerror(errno));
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
        printf("accept finished: %d, time_used: %d\n", clientfd, time_used);
    }

    return 0;
}

/******************************************************************************************************************************************** */
// char buffer[BUFFER_LENGTH];
// 建议把这个通用的清理函数写成这样：
void clean_conn(int fd) {
    close(fd);
    epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
}

/* recv 字节：>0=本次读到字节，0=对端关，-1=错误，-2=EAGAIN */
static int recv_n(int fd, char* msg, int max_need) {
    int recv_len = 0;

    while (recv_len < max_need) {
        // [修复] 这里只能读剩余需要的字节，不能固定 BUFFER_LENGTH
        int limit = BUFFER_LENGTH < (max_need - recv_len) ? BUFFER_LENGTH : (max_need - recv_len);
        ssize_t ret = recv(fd, msg + recv_len, limit, 0);

        if (ret == 0)
            return 0;
        if (ret < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return -2;
            printf("recv error: ret=%zd, errno=%d, %s\n", ret, errno, strerror(errno));
            return -1;
        }

        // [修复] 累加已读长度（原来是 -=，会错）
        recv_len += (int)ret;
    }

    // [约定] 成功读满 max_need 返回 max_need
    return recv_len;
}



void responses_collection_append(responses_collection_t *responses, msg_buffer_t *one)
{
    if (!responses || !one)
        return;

    response_node_t *n = (response_node_t *)kvs_malloc(sizeof(response_node_t));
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

void responses_collection_clear(responses_collection_t *responses)
{
    if (!responses)
        return;

    response_node_t *p = responses->head;
    while (p) {
        response_node_t *nx = p->next;
        if (p->response_ptr) {
            if (p->response_ptr->msgs)
                kvs_free(p->response_ptr->msgs);   // [修复] 统一 kvs_free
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
int responses_collection_pack(responses_collection_t *responses, struct conn* c)
{
    if (!responses || !c)
        return -1;

    if (responses->total_length <= 0) {
        responses_collection_clear(responses);
        return 0;
    }

    // [修复] 防止覆盖旧发送缓冲导致泄漏
    clean_conn_list_send(c);

    char *buf = (char *)kvs_malloc((size_t)responses->total_length);
    // printf("responses->total_length %d\n", responses->total_length);
    if (!buf)
        return -1;

    int off = 0;
    for (response_node_t *p = responses->head; p; p = p->next) {
        msg_buffer_t *m = p->response_ptr;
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

void tokens_clear(msg_buffer_t *tokens[10])
{
    for (int i = 0; i < 10; i++) {
        // printf("i: %d\n",i);
        if (!tokens[i])
            continue;

        if (tokens[i]->msgs) {
            kvs_free(tokens[i]->msgs);
            tokens[i]->msgs = NULL;
        }
        tokens[i]->mLength = 0;
        kvs_free(tokens[i]);      // [修复] 本体也要释放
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


/* 在真正 recv 前做一次无阻塞探测：
 * - 1: 有数据可读
 * - 0: 当前无数据（EAGAIN/EWOULDBLOCK）
 * - -1: 对端关闭或错误
 */
static int has_pending_data(int fd) {
    char peek = 0;
    ssize_t ret = recv(fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
    if (ret > 0) {
        return 1;
    }
    if (ret == 0) {
        return -1;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return 0;
    }
    return -1;
}


msg_buffer_t* tokens[10];

responses_collection_t responses = {0};

int recv_cb(int fd) {
    struct conn* c = &conn_list[fd];
    int count = 0;
    c->ERR_protocol = 0;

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
                tokens_clear(tokens);               // 错误时及时清理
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
                        tokens_clear(tokens);       // 错误时及时清理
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

            if (c->ERR_protocol) break;
            if (count == -2) break;

            if (cmd_count <= 0 || cmd_count > 10) {
                Format_Error_Handling(fd, &responses);
                break;
            }

            for (int i = 0; i < cmd_count; i++) {
                int str_len = 0;

                count = recv_n(fd, tmp, 1);
                if (count <= 0) {
                    if (count == 0 || count == -1) {
                        tokens_clear(tokens);       // 错误时及时清理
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
                                tokens_clear(tokens);   // 错误时及时清理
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

                    if (c->ERR_protocol || count == -2) break;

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
                        tokens_clear(tokens);       // 错误时及时清理
                        responses_collection_clear(&responses);
                        clean_conn(fd);
                        return -1;
                    }
                    tokens[i]->mLength = str_len;
                    
                    // [修复] 目标应是 tokens[i]->msgs，不是 tokens[i]
                    count = recv_n(fd, tokens[i]->msgs, str_len);
                    if (count <= 0) {
                        if (count == 0 || count == -1) {
                            tokens_clear(tokens);   // 错误时及时清理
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
                            tokens_clear(tokens);   // 错误时及时清理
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

            if (c->ERR_protocol) break;

            // [约定] kvs_filter_protocol 若接管某个 token，需要把 tokens[i] 置 NULL
            // printf("count: %d\n", cmd_count);
            // for (int i = 0; i < cmd_count; i++) {
            //     printf("token:[%d]:\n[%s]\n", i, tokens[i]->msgs);
            // }
            // printf("**********************************************\n");
            msg_buffer_t* single_response = NULL;
            kvs_protocol_Execute(tokens, cmd_count, &single_response);

            if(single_response){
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

#if (REPLICATION_ROLE == ROLE_SLAVE)
    // 2. 如果我是从机，收到主机的指令后，静默处理（不回话）
    if (fd == g_master_fd) {
        clean_conn_list_send(c); // 销毁 kvs_request 产生的回复内存
        ret = 0;                 // 设为0，防止下面触发回信给主机
    }
#endif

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

/******************************************************************************************************************************************** */

#if 0
int recv_cb(int fd) {

    struct conn* c = &conn_list[fd];
    int count;
    count = recv(fd, buffer, BUFFER_LENGTH, 0); // 改为使用 actual_need
    // printf("buffer: %.*s\n", count, buffer);
    
    if (count == 0) {
        // 客户端断开连接
        // printf("client disconnect: %d\n", fd);
        clean_conn_list(c); // ✅ 修复bug9：清理所有资源
        close(fd);
        epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
        return 0;
    } else if (count < 0) {
        // 处理非阻塞 I/O 的临时错误
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0; // 稍后重试
        }
        // 其他错误
        printf("recv error: count=%d, errno=%d, %s\n", count, errno, strerror(errno));
        clean_conn_list(c); // ✅ 修复bug9：清理所有资源
        close(fd);
        epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
        return -1;
    }

    int ret = kvs_request(&conn_list[fd], buffer, count);

    // ✅ 修复bug7：如果处理失败（返回-1），应该清理并关闭连接
    if (ret < 0) {
        printf("[Reactor] kvs_request failed for fd=%d, closing connection\n", fd);
        clean_conn_list(c); // 清理收发buffer
        close(fd);
        epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
        return -1;
    }

#if (REPLICATION_ROLE == ROLE_SLAVE)
    // 2. 如果我是从机，收到主机的指令后，静默处理（不回话）
    if (fd == g_master_fd) {
        clean_conn_list_send(c); // 销毁 kvs_request 产生的回复内存
        ret = 0;                  // 设为0，防止下面触发回信给主机
    }
#endif
    /* ================== 修改结束 ================== */
    // ✅ 处理完所有命令后（used_rlength == 0），检查是否需要缩容
    if (c->used_rlength == 0) {
        init_recv_buffer(&conn_list[fd]);
    }

    if (ret > 0)
        // 切换到发送状态
        set_event(fd, EPOLLOUT, 0);
    return count;
}
#endif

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

            printf("send error or client closed: %d\n", fd);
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

    struct sockaddr_in servaddr;
    servaddr.sin_family = AF_INET;
    servaddr.sin_addr.s_addr = htonl(INADDR_ANY); // 0.0.0.0
    servaddr.sin_port = htons(port);              // 0-1023,

    if (-1 == bind(sockfd, (struct sockaddr*)&servaddr, sizeof(struct sockaddr))) {
        printf("bind failed: %s\n", strerror(errno));
    }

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

    /* ================== 修改开始：从机连接主机逻辑 ================== */
#if (REPLICATION_ROLE == ROLE_SLAVE)
    // 主从 TCP 连接可能会因为主机还没 listen 而失败。
    // 这里改成“连接失败就一直重试”，直到连接成功，保证 RDMA 发完后再开始同步不会丢。
    struct sockaddr_in m_addr;
    memset(&m_addr, 0, sizeof(m_addr));
    m_addr.sin_family = AF_INET;
    m_addr.sin_port = htons(MASTER_PORT);
    m_addr.sin_addr.s_addr = inet_addr(MASTER_IP);

    int m_fd = -1;
    while (1) {
        m_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (m_fd < 0) {
            printf("[Slave] socket 创建失败，errno=%d，稍后重试。\n", errno);
            usleep(200 * 1000); // 200ms
            continue;
        }

        if (connect(m_fd, (struct sockaddr*)&m_addr, sizeof(m_addr)) == 0) {
            printf("[Slave] 已建立主从连接，开始同步。FD: %d\n", m_fd);
            g_master_fd = m_fd;
            event_register(m_fd, EPOLLIN); // 加入 Reactor 监听
            break;
        }

        printf("[Slave] 无法连接主机，稍后重试。errno=%d\n", errno);
        close(m_fd);
        usleep(200 * 1000); // 200ms
    }
#endif
    /* ================== 修改结束 ================== */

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
            printf("epoll_wait error: %d -> %s\n", errno, strerror(errno));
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
    printf("Reactor 正在关闭...\n");

    return 0;
}
