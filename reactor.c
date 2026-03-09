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

#include "server.h"

#if ENABLE_IO_URING_AOF
/* io_uring AOF 异步写盘完成事件轮询接口，定义在 io_uring_aof.c 中 */
extern void aof_io_uring_poll_completions(void);
#endif

#define CONNECTION_SIZE 1024       // 1024 * 1024
                                   // ✅ 新增：限制每次最多接收 64KB
#define MAX_RECV_CHUNK (64 * 1024) // 64KB

#define MAX_PORTS 20

/* ================== 修改开始：主从角色配置 ================== */
#define ROLE_MASTER 1
#define ROLE_SLAVE 0

// ✅ 编译 Master 时改为 ROLE_MASTER，编译 Slave 时改为 ROLE_SLAVE
#define REPLICATION_ROLE ROLE_MASTER

#define SLAVE_IP "192.168.150.148"  // 从机IP
#define MASTER_IP "192.168.150.147" // 主机IP
#define MASTER_PORT 1997

static int g_slave_fd = -1;  // [主机用] 记录从机
static int g_master_fd = -1; // [从机用] 记录主机
/* ================== 修改结束 ================== */

#define TIME_SUB_MS(tv1, tv2) ((tv1.tv_sec - tv2.tv_sec) * 1000 + (tv1.tv_usec - tv2.tv_usec) / 1000)

#if ENABLE_KVSTORE

typedef int (*msg_handler)(char* msg, int *length, char** response);

static msg_handler kvs_handler;

int kvs_request(struct conn* c, char* buffer, int recv_length) {

    // ✅ 修复bug6：初次调用时分配初始buffer
    if (c->rbuffer == NULL) {
        c->rbuffer = (char*)kvs_malloc(BUFFER_LENGTH);
        if (c->rbuffer == NULL) {
            return -1;
        }
        c->alloc_rlength = BUFFER_LENGTH;
        c->used_rlength = 0;
    }

    int free_length = c->alloc_rlength - c->used_rlength;
    
    // ✅ 修复bug2、bug3、bug5：正确的扩容和拼接逻辑
    if (free_length < recv_length) {
        // 空间不够，需要扩容
        int need_total_length = (c->used_rlength + recv_length) * 2;  // ✅ bug2修复
        char* new_buffer = (char*)kvs_malloc(need_total_length);
        if (new_buffer == NULL) {
            return -1;
        }
        // 拷贝旧数据
        memcpy(new_buffer, c->rbuffer, c->used_rlength);
        // 追加新数据
        memcpy(new_buffer + c->used_rlength, buffer, recv_length);
        
        // ✅ bug1修复：使用 kvs_free 而不是 free
        kvs_free(c->rbuffer);
        c->rbuffer = new_buffer;
        
        // ✅ bug3修复：更新容量和已用长度
        c->alloc_rlength = need_total_length;
        c->used_rlength += recv_length;
    } else {
        // 空间足够，直接追加（✅ bug5修复）
        memcpy(c->rbuffer + c->used_rlength, buffer, recv_length);
        c->used_rlength += recv_length;
    }

    // printf("c->rbuffer:\n%s\n..........\nc->used_rlength:\n%d\n..........\n\n\n", c->rbuffer, c->used_rlength);
    // ✅ bug4修复：第二个参数应该是指针，会被 kvs_protocol_batch_wrapper 修改
    c->wlength = kvs_handler(c->rbuffer, &c->used_rlength, &c->wbuffer);
    //  printf("c->wbuffer: %s\n", c->wbuffer);
    return c->wlength;
}

int kvs_response(struct conn* c) {}

#endif
static void clean_conn_list_recv(int fd);
static void clean_conn_list_send(int fd);
int accept_cb(int fd);
int recv_cb(int fd);
int send_cb(int fd);

int epfd = 0;
struct timeval begin;

struct conn conn_list[CONNECTION_SIZE] = {0};
// fd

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

#if ENABLE_LONG_MESSAGE

    clean_conn_list_recv(fd);
    clean_conn_list_send(fd);

#else
    memset(conn_list[fd].rbuffer, 0, BUFFER_LENGTH);
    // conn_list[fd].recv_state = STATE_RECV_HEADER;
    conn_list[fd].rlength = 0;

    memset(conn_list[fd].wbuffer, 0, BUFFER_LENGTH);
    conn_list[fd].wlength = 0;
#endif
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

// ✅ 优化：当处理完所有命令后，如果 buffer 过大，缩回到 BUFFER_LENGTH
int init_recv_buffer(int fd) {
    struct conn* c = &conn_list[fd];

    // 只在已用长度为0（已处理完所有命令）时才考虑缩容
    if (c->used_rlength == 0) {
        // 如果 buffer 比标准大小大很多（比如超过 4 倍），就缩回去
        if (c->rbuffer != NULL && c->alloc_rlength > BUFFER_LENGTH * 4) {
            kvs_free(c->rbuffer);
            c->rbuffer = (char*)kvs_malloc(BUFFER_LENGTH);
            if (c->rbuffer == NULL) {
                return -1;
            }
            c->alloc_rlength = BUFFER_LENGTH;
        }
        // 如果 rbuffer 为 NULL（初始状态），在 kvs_request 里会自动分配
    }
    return 0;
}

static void clean_conn_list_recv(int fd) {
    struct conn* c = &conn_list[fd];
    if (c->rbuffer != NULL) {
        kvs_free(c->rbuffer);
        c->rbuffer = NULL;
    }
    c->alloc_rlength = 0;
    c->used_rlength = 0;
}

static void clean_conn_list_send(int fd) {
    if (conn_list[fd].wbuffer != NULL) {
        kvs_free(conn_list[fd].wbuffer);
        conn_list[fd].wbuffer = NULL;
    }

    conn_list[fd].wlength = 0;
    conn_list[fd].send_length = 0;
}

// 建议把这个通用的清理函数写成这样：
static void clean_conn_list(int fd) {
    // 1. 清理接收相关的内存和状态
    clean_conn_list_recv(fd);

    // 2. 清理发送相关的内存和状态（这一步最容易被漏掉！）
    clean_conn_list_send(fd);
}

char buffer[BUFFER_LENGTH];



int recv_cb(int fd) {

    struct conn* c = &conn_list[fd];
    int count;
    count = recv(fd, buffer, BUFFER_LENGTH, 0); // 改为使用 actual_need

    if (count == 0) {
        // 客户端断开连接
        // printf("client disconnect: %d\n", fd);
        clean_conn_list(fd);  // ✅ 修复bug9：清理所有资源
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
        clean_conn_list(fd);  // ✅ 修复bug9：清理所有资源
        close(fd);
        epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
        return -1;
    }

#if 0 // echo
            conn_list[fd].wlength = conn_list[fd].rlength;
            memcpy(conn_list[fd].wbuffer, conn_list[fd].rbuffer, conn_list[fd].wlength);
            printf("[%d]RECV: %s\n", conn_list[fd].rlength, conn_list[fd].rbuffer);

#elif ENABLE_HTTP
    http_request(&conn_list[fd]);

#elif ENABLE_WEBSOCKET
    ws_request(&conn_list[fd]);

#elif ENABLE_KVSTORE
    int ret = kvs_request(&conn_list[fd], buffer, count);
    
    // ✅ 修复bug7：如果处理失败（返回-1），应该清理并关闭连接
    if (ret < 0) {
        printf("[Reactor] kvs_request failed for fd=%d, closing connection\n", fd);
        clean_conn_list(fd);  // 清理收发buffer
        close(fd);
        epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
        return -1;
    }
#endif

#if (REPLICATION_ROLE == ROLE_SLAVE)
    // 2. 如果我是从机，收到主机的指令后，静默处理（不回话）
    if (fd == g_master_fd) {
        clean_conn_list_send(fd); // 销毁 kvs_request 产生的回复内存
        ret = 0;                  // 设为0，防止下面触发回信给主机
    }
#endif
    /* ================== 修改结束 ================== */
    // ✅ 处理完所有命令后（used_rlength == 0），检查是否需要缩容
    if(c->used_rlength == 0){
        init_recv_buffer(fd);
    }

    if (ret > 0)
        // 切换到发送状态
        set_event(fd, EPOLLOUT, 0);
    return count;
}

int send_cb(int fd) {
    if (conn_list[fd].wbuffer == NULL || conn_list[fd].wlength == 0) {
        set_event(fd, EPOLLIN, 0); // 无效发送状态，退回接收模式
        return 0;
    }
#if ENABLE_HTTP

    http_response(&conn_list[fd]);

#elif ENABLE_WEBSOCKET

    ws_response(&conn_list[fd]);

#elif ENABLE_KVSTORE

    kvs_response(&conn_list[fd]);

#endif

    int count = 0;

#if 0
	if (conn_list[fd].status == 1) {
		//printf("SEND: %s\n", conn_list[fd].wbuffer);
		count = send(fd, conn_list[fd].wbuffer, conn_list[fd].wlength, 0);
		set_event(fd, EPOLLOUT, 0);
	} else if (conn_list[fd].status == 2) {
		set_event(fd, EPOLLOUT, 0);
	} else if (conn_list[fd].status == 0) {

		if (conn_list[fd].wlength != 0) {
			count = send(fd, conn_list[fd].wbuffer, conn_list[fd].wlength, 0);
		}
		
		set_event(fd, EPOLLIN, 0);
	}
#else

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
            clean_conn_list_send(fd); // ❗ 及时清理 wbuffer，防止泄漏
            close(fd);
            epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
            return -1;
        }

        conn_list[fd].send_length += count;
    }

    if (conn_list[fd].send_length < conn_list[fd].wlength) {
        // printf("send not over !!!!!! \n  send: %d (%d)\n", conn_list[fd].send_length, conn_list[fd].wlength);
        fflush(stdout);
        return 0;
    }

    // printf("send over!!! last send count %d\n", count);
    fflush(stdout);
    clean_conn_list_send(fd);
    set_event(fd, EPOLLIN, 0);

#endif
    // set_event(fd, EPOLLOUT, 0);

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

int reactor_start(unsigned short port, msg_handler handler) {

    // unsigned short port = 2000;

    kvs_handler = handler;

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
    int m_fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in m_addr;
    memset(&m_addr, 0, sizeof(m_addr));
    m_addr.sin_family = AF_INET;
    m_addr.sin_port = htons(MASTER_PORT);
    m_addr.sin_addr.s_addr = inet_addr(MASTER_IP);

    if (connect(m_fd, (struct sockaddr*)&m_addr, sizeof(m_addr)) == 0) {
        printf("[Slave] 已建立主从连接，开始同步。FD: %d\n", m_fd);
        g_master_fd = m_fd;
        event_register(m_fd, EPOLLIN); // 加入 Reactor 监听
    } else {
        printf("[Slave] 无法连接主机，将独立运行。\n");
        close(m_fd);
    }
#endif
    /* ================== 修改结束 ================== */

    while (1) { // mainloop

        struct epoll_event events[1024] = {0};
        int nready = epoll_wait(epfd, events, 1024, -1);

        int i = 0;
        for (i = 0; i < nready; i++) {

            int connfd = events[i].data.fd;

#if 0
			if (events[i].events & EPOLLIN) {
				conn_list[connfd].r_action.recv_callback(connfd);
			} else if (events[i].events & EPOLLOUT) {
				conn_list[connfd].send_callback(connfd);
			}

#else
            if (events[i].events & EPOLLIN) {
                conn_list[connfd].r_action.recv_callback(connfd);
            }

            if (events[i].events & EPOLLOUT) {
                conn_list[connfd].send_callback(connfd);
            }
#endif
        }

#if ENABLE_IO_URING_AOF
        /* 每轮 epoll 事件处理完之后，顺便处理一下所有已完成的 AOF 异步写任务
         * 这样可以确保 io_uring 队列中的资源及时回收，避免内存泄漏。
         */
        aof_io_uring_poll_completions();
#endif
    }
}
