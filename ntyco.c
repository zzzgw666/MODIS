#include "nty_coroutine.h"
#include "server.h"
#include <arpa/inet.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

// #if (REPLICATION_ROLE == ROLE_SLAVE)
// // 从机模式下：记录“主机指令通道”的 fd
// static int g_master_fd = -1;
// #endif

// ============================================================================
// 协程发送函数：循环发送所有数据（协程里可以阻塞，所以写法简单）
// ============================================================================
static int ntyco_send_all(int fd, struct conn* c) {
    if (c->wbuffer == NULL || c->wlength <= 0) {
        return 0;
    }

    // 循环发送直到全部发送完成
    while (c->send_length < c->wlength) {
        int to_send = c->wlength - c->send_length;
        int ret = send(fd, c->wbuffer + c->send_length, to_send, 0);
        
        if (ret < 0) {
            if (errno == EINTR) {
                continue;  // 被信号中断，重试
            }
            // 发送失败
            return -1;
        }
        
        if (ret == 0) {
            // 连接关闭
            return -1;
        }
        
        c->send_length += ret;
    }

    // 全部发送完成，清理 wbuffer
    if (c->send_length >= c->wlength) {
        clean_conn_list_send(c);
        return 1;  // 发送完成
    }

    return 0;  // 理论上不会到这里
}

// ============================================================================
// 协程读取处理函数（每个连接一个协程）
// ============================================================================
void server_reader(void *arg) {
    int fd = *(int *)arg;
    free(arg);  // fd 独立分配，读完后立即释放

    // 每个协程自己在栈上维护一个 conn，简单直接
    struct conn c;
    memset(&c, 0, sizeof(struct conn));
    c.fd = fd;

    // printf("[NtyCo] conn start fd=%d\n", fd);
    
    char recv_buf[4096];  // 临时接收缓冲区
    
    while (1) {
        // 1. 接收数据到临时 buffer
        int ret = recv(fd, recv_buf, sizeof(recv_buf), 0);
        
        if (ret > 0) {
            // 2. 调用协议层处理（拼接、解析、生成响应）
            int wlen = kvs_request(&c, recv_buf, ret);
            
            if (wlen < 0) {
                // 协议处理失败
                printf("[NtyCo] Protocol error on fd %d\n", fd);
                break;
            }

#if (REPLICATION_ROLE == ROLE_SLAVE)
            // 如果是从机，并且这个 fd 是“主机 → 从机”的复制通道：
            // 只执行命令，同步数据，不回包给主机（参考 reactor.c 157-163）
            if (fd == g_master_fd) {
                clean_conn_list_send(&c);  // 销毁可能生成的回复 buffer
                wlen = 0;                  // 不触发下面的发送逻辑
            }
#endif
            
            if (wlen > 0) {
                // 3. 有响应需要发送（传输层负责）
                int send_ret = ntyco_send_all(fd, &c);
                if (send_ret < 0) {
                    printf("[NtyCo] Send failed on fd %d\n", fd);
                    break;
                }
            }
            // wlen == 0: 暂时没有完整响应，继续接收

            // 4. 处理完所有命令后（used_rlength == 0），检查是否需要缩容
            if (c.used_rlength == 0) {
                init_recv_buffer(&c);
            }
            
        } else if (ret == 0) {
            // 客户端关闭连接
            break;
        } else {
            // recv 错误
            if (errno == EINTR) {
                continue;  // 被信号中断，重试
            }
            // 其他错误
            printf("[NtyCo] Recv error on fd %d: %s\n", fd, strerror(errno));
            break;
        }
    }
    
    // 清理连接（协议层）
    clean_conn_list(&c);
    close(fd);

    // printf("[NtyCo] conn close fd=%d\n", fd);
}

// ============================================================================
// 协程服务器主循环
// ============================================================================
void server(void *arg) {
    unsigned short port = *(unsigned short *)arg;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        printf("[NtyCo] Socket creation failed\n");
        return;
    }

    // 设置 SO_REUSEADDR
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in local, remote;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_port = htons(port);
    local.sin_addr.s_addr = INADDR_ANY;
    
    if (bind(fd, (struct sockaddr*)&local, sizeof(struct sockaddr_in)) < 0) {
        printf("[NtyCo] Bind failed: %s\n", strerror(errno));
        close(fd);
        return;
    }

    if (listen(fd, 20) < 0) {
        printf("[NtyCo] Listen failed: %s\n", strerror(errno));
        close(fd);
        return;
    }
    
    printf("[NtyCo] Listening on port %d\n", port);

    while (1) {
        socklen_t len = sizeof(struct sockaddr_in);
        int cli_fd = accept(fd, (struct sockaddr*)&remote, &len);
        
        if (cli_fd < 0) {
            if (errno == EINTR) {
                continue;  // 被信号中断，重试
            }
            printf("[NtyCo] Accept failed: %s\n", strerror(errno));
            continue;
        }

        // 打印连接信息：客户端IP/端口/FD（调试用）
        {
            const char *ip_str = inet_ntoa(remote.sin_addr);
            unsigned short client_port = ntohs(remote.sin_port);
            // printf("[NtyCo] accept %s:%d -> fd=%d\n", ip_str, client_port, cli_fd);
        }

        // 为每个连接单独分配一个 fd，避免把同一个局部变量地址传给多个协程
        int *pfd = (int *)malloc(sizeof(int));
        if (pfd == NULL) {
            printf("[NtyCo] Malloc failed for new connection fd\n");
            close(cli_fd);
            continue;
        }
        *pfd = cli_fd;

        // 创建协程处理这个连接，struct conn 在 server_reader 里定义在栈上
        nty_coroutine *read_co;
        nty_coroutine_create(&read_co, server_reader, pfd);
        // printf("[NtyCo] coroutine created for fd=%d co=%p\n", cli_fd, (void*)read_co);
    }
}

#if (REPLICATION_ROLE == ROLE_SLAVE)
// ============================================================================
// 从机：启动时主动连接主机一次，建立“主 → 从 复制通道”
// ============================================================================
static void connect_master_once() {
    int m_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (m_fd < 0) {
        perror("slave socket");
        return;
    }

    struct sockaddr_in m_addr;
    memset(&m_addr, 0, sizeof(m_addr));
    m_addr.sin_family = AF_INET;
    m_addr.sin_port   = htons(MASTER_PORT);      // 和 reactor.c 使用同一组宏
    m_addr.sin_addr.s_addr = inet_addr(MASTER_IP);

    if (connect(m_fd, (struct sockaddr*)&m_addr, sizeof(m_addr)) == 0) {
        printf("[Slave] 已建立主从连接，开始同步。FD: %d\n", m_fd);
        g_master_fd = m_fd;

        // 交给协程读逻辑处理，就像普通客户端一样
        int *pfd = (int *)malloc(sizeof(int));
        if (!pfd) {
            printf("[Slave] Malloc failed for master fd\n");
            close(m_fd);
            g_master_fd = -1;
            return;
        }
        *pfd = m_fd;

        nty_coroutine *read_co;
        nty_coroutine_create(&read_co, server_reader, pfd);
    } else {
        printf("[Slave] 无法连接主机，将独立运行。\n");
        close(m_fd);
    }
}
#endif

// ============================================================================
// NtyCo 启动入口
// ============================================================================
int ntyco_start(unsigned short port) {
    nty_coroutine *co = NULL;
    nty_coroutine_create(&co, server, &port);

#if (REPLICATION_ROLE == ROLE_SLAVE)
    // 从机模式：启动协程服务器后，主动连一次主机，建立指令通道
    connect_master_once();
#endif

    nty_schedule_run();
    return 0;
}