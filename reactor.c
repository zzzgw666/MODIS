/* 🟢 reactor.c：仅 epoll 生命周期、accept/recv/send 回调注册与主循环；读缓冲与协议/业务在 server.c */
#include "server.h"


// extern struct conn conn_list[];

#if ENABLE_IO_URING_AOF
/* io_uring AOF 异步写盘完成事件轮询接口，定义在 io_uring_aof.c 中 */
extern void aof_io_uring_poll_completions(void);
#endif

#if ENABLE_IO_URING_FULL_SNAPSHOT
extern void kvs_fp_uring_poll_completions(void);
#endif


// 1024 * 1024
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

extern int g_replica_slave_fd;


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

    /********************************************************************************************************** */
    /* rep-sync tcp：主机记录从机长连接 fd，供 server 批量转发已解析命令 */
    if (g_kvs_config.rep_sync == KVS_REP_SYNC_TCP && g_kvs_config.replica_is_master) {
        if (ip_str && strcmp(ip_str, "192.168.150.148") == 0) {
            g_replica_slave_fd = clientfd;
            KVS_LOGN("Master", "检测到从机连接 %s:%d，记录 fd=%d 作为同步通道", ip_str, client_port, g_replica_slave_fd);
        }
    }
    /********************************************************************************************************** */

    
    event_register(clientfd, EPOLLIN); // | EPOLLET

    conn_list[clientfd].fd = clientfd;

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

// char buffer[BUFFER_LENGTH];
// 建议把这个通用的清理函数写成这样：
void epoll_clean_conn(int fd) {
    epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
    close(fd);
}

/* 🟢 收包 → server 层解析与 kvs；对端已关则不再解析 */
int recv_cb(int fd) {
    struct conn* c = &conn_list[fd];

    // if(ReusableRecvBuffer->used_length){
    //     printf("%.*s",ReusableRecvBuffer->used_length,ReusableRecvBuffer->buffer);
    // }
    if(c->rbuffer == NULL){
        c->rbuffer = Borrow_ReusableRecvBuffer();
    }

    int recv_len = recv_all(c);

    if (recv_len <= 0) {
        clean_conn_list(c);
        epoll_clean_conn(fd);
        return recv_len;
    }

    /* 协议解析失败：按约定上层直接清理并断开连接 */
    if (processInputBuffer(c) < 0) {
        clean_conn_list(c);
        epoll_clean_conn(fd);
        return -1;
    }

    resetReusableRecvBuf(c);

    if (c->wbuffer != NULL && c->wlength > 0 && c->send_length < c->wlength) {
        // set_event(fd, EPOLLIN | EPOLLOUT, 0);
        set_event(fd, EPOLLOUT, 0);
    } else {
        set_event(fd, EPOLLIN, 0);
    }
    return recv_len;
}

/* 🟢 未发完(EAGAIN)时须保持 EPOLLOUT，否则无法续传 */
int send_cb(int fd) {
    struct conn* c = &conn_list[fd];
    int n = send_all(c);

    if (n < 0) {
        epoll_clean_conn(fd);
        return n;
    }

    set_event(fd, EPOLLIN, 0);
    return n;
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

    // listen第二个参数内核中已完成握手、等待程序处理的连接队列长度
    // listen(sockfd, 10);
     listen(sockfd, SOMAXCONN);
    // printf("listen finshed: %d\n", sockfd); // 3

    return sockfd;
}

int reactor_start(unsigned short port) {

    // unsigned short port = 2000;

    epfd = epoll_create(1);

    int i = 0;

    for (i = 0; i < MAX_PORTS; i++) {

        int sockfd = init_server(port + i);

        if (sockfd < 0) {
            KVS_LOGW("Reactor", "init_server failed for port offset %d", i);
            continue;
        }
        
        conn_list[sockfd].fd = sockfd;
        conn_list[sockfd].r_action.recv_callback = accept_cb;

        set_event(sockfd, EPOLLIN, 1);
    }





/*******************************************************从机建立实时通讯的连接***************************************************************** */
    /* 从机角色：在进入主循环前，主动 connect 主机并把 fd 加入 epoll，
     * 用于接收主机批量转发过来的已解析命令（增量同步）。
     */
    /* rep-sync tcp：从机在进入主循环前 connect 主机，把增量通道 fd 加入 epoll */
    if (g_kvs_config.rep_sync == KVS_REP_SYNC_TCP && !g_kvs_config.replica_is_master) {
        int slavefd = socket(AF_INET, SOCK_STREAM, 0);
        if (slavefd < 0) {
            KVS_LOGW_ERRNO("Slave", "socket for incremental sync");
            return -1;
        }

        struct sockaddr_in master_addr;
        memset(&master_addr, 0, sizeof(master_addr));
        master_addr.sin_family = AF_INET;
        master_addr.sin_port = htons((unsigned short)g_kvs_config.master_port);
        master_addr.sin_addr.s_addr = inet_addr(g_kvs_config.master_host);

        while (connect(slavefd, (struct sockaddr*)&master_addr, sizeof(master_addr)) < 0) {
            KVS_LOGN("Slave", "无法连接主机 %s:%d（增量通道），200ms 后重试...", g_kvs_config.master_host, g_kvs_config.master_port);
            close(slavefd);
            usleep(20 * 1000);
            slavefd = socket(AF_INET, SOCK_STREAM, 0);
            if (slavefd < 0) {
                KVS_LOGW_ERRNO("Slave", "socket for incremental sync");
                return -1;
            }
        }

        conn_list[slavefd].fd = slavefd;
        conn_list[slavefd].r_action.recv_callback = recv_cb;
        set_event(slavefd, EPOLLIN, 1);
        KVS_LOGN("Slave", "增量同步通道已建立并加入 epoll，fd=%d", slavefd);
    }
/*******************************************************从机建立实时通讯的连接***************************************************************** */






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

#if ENABLE_IO_URING_FULL_SNAPSHOT
        kvs_fp_uring_poll_completions();
#endif

    }
    free_recv_buffer(ReusableRecvBuffer);
    KVS_LOGN("Reactor", "Reactor 正在关闭...");

    return 0;
}
