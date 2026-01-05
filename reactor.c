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

#define CONNECTION_SIZE 1024 // 1024 * 1024

#define MAX_PORTS 20

/* ================== 修改开始：主从角色配置 ================== */
#define ROLE_MASTER    1
#define ROLE_SLAVE     0

// ✅ 编译 Master 时改为 ROLE_MASTER，编译 Slave 时改为 ROLE_SLAVE
#define REPLICATION_ROLE  ROLE_MASTER 

#define SLAVE_IP    "192.168.150.148" // 从机IP
#define MASTER_IP   "192.168.150.147" // 主机IP
#define MASTER_PORT 2000

static int g_slave_fd = -1;  // [主机用] 记录从机
static int g_master_fd = -1; // [从机用] 记录主机
/* ================== 修改结束 ================== */



#define TIME_SUB_MS(tv1, tv2) ((tv1.tv_sec - tv2.tv_sec) * 1000 + (tv1.tv_usec - tv2.tv_usec) / 1000)

#if ENABLE_KVSTORE

typedef int (*msg_handler)(char* msg, int length, char** response);

static msg_handler kvs_handler;

int kvs_request(struct conn* c) {
    // fflush(stdout);

    // printf("\n\n****************************************************\n");
    // printf("[DEBUG] 业务层收包验证开始！ FD: %d\n", c->fd);
    // if (c->rbuffer == NULL || c->rlength <= 0) {
    //     printf("  ❌ 错误：接收缓冲区为空\n");
    //     return -1;
    // }

    // // printf("\n[内容]:\n%.*s\n", 100, c->rbuffer + 4);

    // printf("****************************************************\n\n");                  
    
    // fflush(stdout);

    // c->wlength = c->rlength;
    // c->wbuffer = (char *)kvs_malloc(c->wlength + 5);
    // memcpy(c->wbuffer, c->rbuffer, c->rlength + 4);


    c->wlength = kvs_handler(c->rbuffer, c->rlength, &c->wbuffer);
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
    printf("[Reactor] 收到新连接: %s:%d (分配 FD: %d)\n", ip_str, client_port, clientfd);

    /* ================== 修改开始：识别从机身份 ================== */
#if (REPLICATION_ROLE == ROLE_MASTER)
    // 这里直接复用上面已经转好的 ip_str
    if (strcmp(ip_str, SLAVE_IP) == 0) {
        g_slave_fd = clientfd;
        printf("[Master] ⚡ 识别到备份从机连入，锁定同步通道 FD: %d\n", g_slave_fd);
    }
#endif
    /* ================== 修改结束 ================== */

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


#if ENABLE_LONG_MESSAGE

static void clean_conn_list_recv(int fd) {
    if (conn_list[fd].rbuffer != NULL) {
        kvs_free(conn_list[fd].rbuffer);
        conn_list[fd].rbuffer = NULL;
    }
    memset(conn_list[fd].header_buf, 0, 4);
    conn_list[fd].total_len = 0;
    conn_list[fd].header_received_length = 0;
    conn_list[fd].recv_state = STATE_RECV_HEADER;
    conn_list[fd].rlength = 0;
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

int recv_cb(int fd) {

    struct conn* c = &conn_list[fd];
    int count;

    // ========== 阶段1：接收4字节长度头 ==========
    if (c->recv_state == STATE_RECV_HEADER) {
        // 使用临时缓冲区接收长度头（不能直接写入 int 变量）
        //某些嵌入式 CPU 架构（如老款 ARM）要求 4 字节的 int 必须存储在起始地址能被 4 整除的内存位置。
        // char 数组没有这个限制，它可以在任何地方起始。
        int need = 4 - c->header_received_length;

        count = recv(fd, c->header_buf + c->header_received_length, need, 0);

        if (count == 0) {
            // 客户端断开连接
            printf("client disconnect: %d\n", fd);
            clean_conn_list_recv(fd);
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
            clean_conn_list_recv(fd);
            close(fd);
            epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
            return -1;
        }

        c->header_received_length += count;

        // 检查是否已收够4字节长度头
        if (c->header_received_length < 4) {
            // 还没收够，继续等待（LT模式会继续触发 EPOLLIN）
            return count;
        }

        //  已经收到完整的4字节长度头，解析长度
        uint32_t msg_len;
        // 这是因为在 C 语言的底层逻辑中：内存里只有 0 和 1，类型只是我们解读内存的方式。
        // memcpy 的含义是：“不管这些字节是什么东西，直接把这 4 个字节的 0 和 1 从 A 处原样搬到 B 处。
        memcpy(&msg_len, c->header_buf, 4);
        //为屏蔽客户端服务端大小端的差异统一制定的协议，多字节的存储类型统一在发送前转化为小端，接收数据后转化为大端
        msg_len = ntohl(msg_len); // 网络字节序转主机字节序

        // 验证长度头（防止恶意或错误数据）
        if (msg_len <= 0 || msg_len > MAX_MESSAGE_SIZE) {
            printf("Invalid length header: %u (max: %d)\n", msg_len, MAX_MESSAGE_SIZE);
            clean_conn_list_recv(fd);
            close(fd);
            epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
            return -1;
        }

        // 保存长度并立即分配缓冲区（只分配数据部分，不包含长度头）
        c->total_len = (int)msg_len;
        c->rbuffer = (char*)kvs_malloc(c->total_len + 5);

        if (c->rbuffer == NULL) {
            printf("Failed to allocate buffer: %d bytes\n", c->total_len);
            clean_conn_list_recv(fd);
            close(fd);
            epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
            return -1;
        }
        memcpy(c->rbuffer, c->header_buf, 4);
        // 切换到接收数据状态
        c->recv_state = STATE_RECV_BODY;
        c->rlength = 0; // 重置已接收数据长度

        // 继续接收数据（如果当前 recv 调用已经包含了部分数据，会在下面的分支处理）
        // 但通常第一次 recv 只包含长度头，所以这里直接返回
        return count;
    }

    // ========== 阶段2：接收数据部分 ==========
    else if (c->recv_state == STATE_RECV_BODY) {
        // 计算还需要接收多少字节
        int need = c->total_len - c->rlength;

        count = recv(fd, c->rbuffer + 4 + c->rlength, need, 0);

        if (count == 0) {
            // 客户端断开连接
            printf("client disconnect: %d\n", fd);
            clean_conn_list_recv(fd);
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
            clean_conn_list_recv(fd);
            close(fd);
            epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
            return -1;
        }

        c->rlength += count;

        // 检查是否收完整
        if (c->rlength >= c->total_len) {
            //  收完了！处理消息
            c->rlength = c->total_len; // 确保长度正确

#if 0 // echo
            conn_list[fd].wlength = conn_list[fd].rlength;
            memcpy(conn_list[fd].wbuffer, conn_list[fd].rbuffer, conn_list[fd].wlength);
            printf("[%d]RECV: %s\n", conn_list[fd].rlength, conn_list[fd].rbuffer);

#elif ENABLE_HTTP
            http_request(&conn_list[fd]);

#elif ENABLE_WEBSOCKET
            ws_request(&conn_list[fd]);

#elif ENABLE_KVSTORE
            int ret = kvs_request(&conn_list[fd]);
#endif

            /* ================== 修改开始：主从异步同步逻辑 ================== */
#if (REPLICATION_ROLE == ROLE_MASTER)
            // 1. 如果我是主机，且发件人不是从机，则将请求镜像给从机
            if (fd != g_slave_fd && g_slave_fd != -1) {
                struct conn* s_conn = &conn_list[g_slave_fd];
                int full_len = c->total_len + 4;

                // 为从机申请独立的发送缓存 wbuffer
                char* slave_copy = (char*)kvs_malloc(full_len + 1);
                if (slave_copy) {
                    memcpy(slave_copy, c->rbuffer, full_len);
                    slave_copy[full_len] = '\0';

                    // 挂载到从机的 wbuffer
                    if (s_conn->wbuffer)
                        kvs_free(s_conn->wbuffer);

                    s_conn->wbuffer = slave_copy;
                    s_conn->wlength = full_len;
                    s_conn->send_length = 0;

                    // 注册从机的写事件，由 Reactor 的 send_cb 异步发走
                    set_event(g_slave_fd, EPOLLOUT, 0);
                }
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

            // 清理接收状态，准备接收下一条消息
            clean_conn_list_recv(fd);

            if(ret > 0)
            // 切换到发送状态
            set_event(fd, EPOLLOUT, 0);

            return count;
        } else {
            // 还没收够，继续等待（LT模式会继续触发 EPOLLIN）
            // printf("recv not over %d\n\n\n\n\n\n", c->rlength);
            return count;
        }
    } else {
        // 无效的状态
        printf("Invalid recv_state: %d\n", c->recv_state);
        clean_conn_list_recv(fd);
        return -1;
    }
}

#else


int recv_cb(int fd) {

    memset(conn_list[fd].rbuffer, 0, BUFFER_LENGTH);
    int count = recv(fd, conn_list[fd].rbuffer, BUFFER_LENGTH, 0);
    if (count == 0) { // disconnect
        printf("client disconnect: %d\n", fd);
        close(fd);

        epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL); // unfinished

        return 0;
    } else if (count < 0) { //

        printf("count: %d, errno: %d, %s\n", count, errno, strerror(errno));
        close(fd);
        epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);

        return 0;
    }

    conn_list[fd].rlength = count;
    // printf("RECV: %s\n", conn_list[fd].rbuffer);

#if 0 // echo

	conn_list[fd].wlength = conn_list[fd].rlength;
	memcpy(conn_list[fd].wbuffer, conn_list[fd].rbuffer, conn_list[fd].wlength);

	printf("[%d]RECV: %s\n", conn_list[fd].rlength, conn_list[fd].rbuffer);

#elif ENABLE_HTTP //如果三者要兼容，可以考虑设计模式，比如观察者模式，过滤器模式

    http_request(&conn_list[fd]);

#elif ENABLE_WEBSOCKET

    ws_request(&conn_list[fd]);

#elif ENABLE_KVSTORE

    kvs_request(&conn_list[fd]);

#endif

    set_event(fd, EPOLLOUT, 0);

    return count;
}

#endif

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
    }
}
