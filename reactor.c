#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <signal.h>
#include "server.h"

#if ENABLE_IO_URING_AOF
/* io_uring AOF 异步写盘完成事件轮询接口，定义在 io_uring_aof.c 中 */
extern void aof_io_uring_poll_completions(void);
#endif

#define CONNECTION_SIZE 1024                           // 1024 * 1024
                                   // ✅ 新增：限制每次最多接收 64KB
#define MAX_RECV_CHUNK (64 * 1024) // 64KB

#define MAX_PORTS 20

// /* ================== 修改开始：主从角色配置 ================== */
// #define ROLE_MASTER 1
// #define ROLE_SLAVE 0

// // ✅ 编译 Master 时改为 ROLE_MASTER，编译 Slave 时改为 ROLE_SLAVE
// #define REPLICATION_ROLE ROLE_MASTER

// #define SLAVE_IP "192.168.150.148"  // 从机IP
// #define MASTER_IP "192.168.150.147" // 主机IP
// #define MASTER_PORT 1997

// static int g_slave_fd = -1;  // [主机用] 记录从机
// static int g_master_fd = -1; // [从机用] 记录主机
// /* ================== 修改结束 ================== */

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

    conn_list[fd].fd = fd;
    conn_list[fd].r_action.recv_callback = recv_cb;
    conn_list[fd].send_callback = send_cb;

    clean_conn_list_recv(&conn_list[fd]);
    clean_conn_list_send(&conn_list[fd]);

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

char buffer[BUFFER_LENGTH];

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

int send_cb(int fd) {
    struct conn* c = &conn_list[fd];
    if (conn_list[fd].wbuffer == NULL || conn_list[fd].wlength == 0) {
        set_event(fd, EPOLLIN, 0); // 无效发送状态，退回接收模式
        return 0;
    }

    int count = 0;

    if (conn_list[fd].wlength != 0) {
        int need = conn_list[fd].wlength - conn_list[fd].send_length;
        // printf("conn_list[fd].wbuffer:\n[%s]\n",conn_list[fd].wbuffer);
        count = send(fd, conn_list[fd].wbuffer + conn_list[fd].send_length, need, 0);
        // ✅ 必须处理发送错误或连接断开
        if (count <= 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0;

            // 真正出错了或者对方断开了
            printf("send error or client closed: %d\n", fd);
            clean_conn_list_send(c); // ❗ 及时清理 wbuffer，防止泄漏
            close(fd);
            epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
            return -1;
        }

        conn_list[fd].send_length += count;
    }

    if (conn_list[fd].send_length < conn_list[fd].wlength) {
        // printf("send not over !!!!!! \n  send: %d (%d)\n", conn_list[fd].send_length, conn_list[fd].wlength);
        // fflush(stdout);
        return 0;
    }

    // printf("send over!!! last send count %d\n", count);
    fflush(stdout);
    clean_conn_list_send(c);
    set_event(fd, EPOLLIN, 0);


    return count;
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
