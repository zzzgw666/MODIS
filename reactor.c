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

void tokens_clear(msg_buffer_t* tokens[10], int cmd_count) {
    if(cmd_count > 10) cmd_count = 10;
    for (int i = 0; i < cmd_count; i++) {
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

/*********************************************************************************************************** */




typedef struct recv_buffer_s {
    int actual_length;
    int used_length;
    char* buffer;
} recv_buffer_t;

recv_buffer_t* ReusableRecvBuffer;

// --- 补充和修正的 init_recv_buffer 函数 ---
int init_recv_buffer() {
    // 1. 分配 recv_buffer_t 结构体本身
    ReusableRecvBuffer = (recv_buffer_t*)kvs_malloc(sizeof(struct recv_buffer_s));
    // 注意：根据你的要求，这里不添加 kvs_malloc 失败的检查和 panic 逻辑。

    // 2. 分配实际的缓冲区内存
    ReusableRecvBuffer->buffer = (char*)kvs_malloc(g_kvs_config.recv_chunk);
    // 注意：同样，这里不添加 kvs_malloc 失败的检查和 panic 逻辑。

    // 3. 初始化结构体成员
    ReusableRecvBuffer->actual_length = g_kvs_config.recv_chunk; // 初始容量就是 RECV_CHUNK
    ReusableRecvBuffer->used_length = 0;            // 刚开始使用，已用长度为0

    return 0; // 返回0表示成功
}

// --- 补充的 recv_buffer_reallocate 扩容函数 ---
void recv_buffer_Expand(recv_buffer_t * msg){
    
    // 用户原始的扩容触发条件：如果当前剩余可用空间大于 RECV_CHUNK，则无需扩容，直接返回。
    // 这意味着只有当 `msg->actual_length - msg->used_length <= RECV_CHUNK` 时，才进行扩容。
    if(msg->actual_length - msg->used_length > g_kvs_config.recv_chunk) {
        return;
    }

    // --- 扩容逻辑开始 ---
    // 计算新的缓冲区容量。按照你提供的 `msg->actual_length * 2` 作为主要策略。
    int new_capacity = msg->actual_length * 2;

    // 确保新的容量至少能够容纳当前已用数据，并且至少有 RECV_CHUNK 的额外空间
    // (min_needed_for_future_reads + 1) 是为了确保 new_capacity 严格大于 old_capacity + RECV_CHUNK，
    // 以便下次进入此函数时能通过 `if(remaining_space > RECV_CHUNK)` 条件。
    int min_needed_for_future_reads = msg->used_length + g_kvs_config.recv_chunk + 1;
    if (new_capacity < min_needed_for_future_reads) {
        new_capacity = min_needed_for_future_reads;
    }

    // 防止因 `actual_length` 初始值或特殊情况导致 `new_capacity` 过小
    // 确保最小容量至少为 RECV_CHUNK
    if (new_capacity < g_kvs_config.recv_chunk) {
        new_capacity = g_kvs_config.recv_chunk;
    }

    // 分配新的缓冲区内存
    char *new_buffer = (char *)kvs_malloc(new_capacity);
    // 注意：这里不添加 kvs_malloc 失败的检查和 panic 逻辑。

    // 复制旧缓冲区中的现有数据到新缓冲区
    memcpy(new_buffer, msg->buffer, msg->used_length);

    // 释放旧缓冲区内存
    // ✅ 与 kvs_malloc 配对应使用 kvs_free，避免混用两套分配器导致未定义行为或统计错误
    kvs_free(msg->buffer);

    // 更新 msg 指针和容量
    msg->buffer = new_buffer;
    msg->actual_length = new_capacity; // 更新实际分配的容量
}



/**
 获取一条命令里面元素个数（就是获取*号后面的数字的大小）
 @param cmd_head: 当前要解析的命令的首地址
 返回：
 -1代表消息不全
 -2代表格式错误
 */
int get_substring_number(char** start_iter_p, char* cmd_tail) {
    //读取数字
    
    char *current_iter = *start_iter_p;

    //判断长度是否够判断第一个字符
    if(current_iter > cmd_tail){
        return -1;
    }

    //判断第一个不是数字直接不合法（必须有数字）
    if(!((*current_iter) >= '0' && (*current_iter) <= '9')){
        return -2;
    }

    int cmd_count = 0;
    //最后两个字符留下判断"\r\n"
    while(current_iter < cmd_tail - 1) {
    
        if ((*current_iter) >= '0' && (*current_iter) <= '9') {
            cmd_count = cmd_count * 10 + ((*current_iter) - '0');
            
            if (cmd_count >= MAX_MESSAGE_SIZE) {
                printf("cmd_count >= MAX_MESSAGE_SIZE\n");
                return -2;
            }
        } else{
            break;
        }
        current_iter++;
    }
    if((*current_iter) >= '0' && (*current_iter) <= '9'){
        //说明信息还不够
        return -1;
    }else if(current_iter + 1 <= cmd_tail && *current_iter == '\r' && *(current_iter + 1) == '\n') {
        // ✅ 修复：访问 current_iter+1 前先检查边界
        *start_iter_p = current_iter + 2;
        //提取数据成功并且掉过"\r\n",返回提取数值大小
        return cmd_count;
    } else {
        //检测出非法字符
        return -2;
    }
}


/*
返回0表示消息不全暂时无法提取，返回-1代表有错误
*/
int Judgment_complete(char** cmd_head_p, char* cmd_tail) {

    if (cmd_tail - *cmd_head_p <= 4)
        return 0;

    char* cmd_current = *cmd_head_p;

    if (*cmd_current != '*') return -1;

    cmd_current++;

    int cmd_count = get_substring_number(&cmd_current, cmd_tail);

    if(cmd_count == -1) return 0;
    if(cmd_count == -2) return -1;

    if(cmd_count > 3){
        //命令数组不能太多
        return -1;
    }

    for (int i = 0; i < cmd_count; i++) {
        //判断是否够判断第一个字符$
        if (cmd_current > cmd_tail)
            return 0;
        if (*cmd_current != '$') {
            return -1;
        }
        cmd_current++;
        int len = get_substring_number(&cmd_current, cmd_tail);
        if (len == -1)
            return 0;
        if (len == -2)
            return -1;
        //直接跳过字符内容
        cmd_current += len;
        if (cmd_current > cmd_tail - 1)
            return 0;
        else if(!(*cmd_current == '\r' && *(cmd_current + 1) == '\n')){
            return -1;
        }
        cmd_current += 2;
    }

    //返回这个完整版命令的长度（相对起始地址*cmd_head_p）
    return (cmd_current - *cmd_head_p);
}




int processInputBuffer(recv_buffer_t* msg, struct conn* c) {

    msg_buffer_t* tokens[10];
    for (int i = 0; i < 10; i++) {
        tokens[i] = NULL;
    }

    responses_collection_t responses = {0};

    if (msg->used_length <= 0) {
        responses_collection_clear(&responses);
        return 0;
    }

    char* iter = msg->buffer;
    /* ✅ 与 Judgment_complete 一致：cmd_tail 为缓冲区最后一个有效字节（含） */
    char* usedEnd = msg->buffer + msg->used_length - 1;

    //批量拆解并执行每一条命令
    /* ✅ 原 while(iter < usedEnd) 在 used_length==1 时漏掉唯一字节；改为 <= */
    while (iter <= usedEnd) {

        int ret = Judgment_complete(&iter, usedEnd);

        if (ret <= 0) {
            KVS_LOGD("Reactor","Judgment not complete!!!!\n");
            break;
        }

        int cmd_count = 0;
        /* ✅ 此时 *iter 为 '*'，与下面解析一致 */
        while (1) {
            iter++;
            if (*iter >= '0' && *iter <= '9') {
                cmd_count = cmd_count * 10 + (*iter - '0');
            } else if (*iter == '\r') {
                iter++;
                break;
            }
        }
        /* ✅ *3\r\n 结束后 iter 指向 '\n'，必须先跳过才能到下一个 '$' */
        if (iter <= usedEnd && *iter == '\n')
            iter++;

        for (int i = 0; i < cmd_count; i++) {
            int str_len = 0;

            while (1) {
                iter++;
                if (*iter >= '0' && *iter <= '9') {
                    str_len = str_len * 10 + (*iter - '0');
                } else if (*iter == '\r') {
                    iter++;
                    break;
                }
            }
            /* ✅ $len\r\n 之后 iter 指向 '\n'，再前进一字节才是 bulk string 正文起点 */
            if (iter <= usedEnd && *iter == '\n')
                iter++;

            tokens[i] = (msg_buffer_t*)kvs_malloc(sizeof(msg_buffer_t));

            // [修复] +1 方便补 '\0'
            tokens[i]->msgs = (char*)kvs_malloc((size_t)str_len + 1);

            memcpy(tokens[i]->msgs, iter, str_len);

            tokens[i]->mLength = str_len;

            tokens[i]->msgs[str_len] = '\0';

            iter += str_len;
            iter += 2;
        }

        msg_buffer_t* single_response = NULL;
        kvs_filter_protocol(tokens, cmd_count, &single_response);

        tokens_clear(tokens, cmd_count);

        if (single_response) {
            responses_collection_append(&responses, single_response);
        }
    }

    /* ✅ 已消费 [buffer, iter)，尾部半包挪到缓冲区首，避免下次重复解析/无限增长 */
    {
        int consumed = (int)(iter - msg->buffer);
        int remaining = msg->used_length - consumed;
        if (remaining < 0)
            remaining = 0;
        if (remaining > 0 && consumed > 0 && iter > msg->buffer)
            memmove(msg->buffer, iter, (size_t)remaining);
        msg->used_length = remaining;
    }

    if (responses.total_length > 0) {
        responses_collection_pack(&responses, c);
    } else {
        responses_collection_clear(&responses);
    }

    tokens_clear(tokens, 10);
    return 0;
}

int recv_cb(int fd) {

    struct conn* c = &conn_list[fd];

    int recv_len = 0;
    for (;;) {
        if (!has_pending_data(fd))
            break;

        recv_buffer_Expand(ReusableRecvBuffer);

        /* ✅ 必须 recv 到 buffer+used_length，否则每轮覆盖缓冲区开头，数据全错 */
        int space = ReusableRecvBuffer->actual_length - ReusableRecvBuffer->used_length;
        if (space <= 0)
            break;
        int ask = g_kvs_config.recv_chunk;
        if (ask > space)
            ask = space;

        char* dest = ReusableRecvBuffer->buffer + ReusableRecvBuffer->used_length;

        ssize_t n = recv(fd, dest, (size_t)ask, 0);

        if (n == 0) {
            /* ✅ 对端关闭应释放连接；返回 0 时上层未 clean，会导致半开 fd */
            clean_conn(fd);
            return -1;
        }
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            KVS_LOGW_ERRNO("Reactor", "recv error");
            clean_conn(fd);
            return -1;
        }
        ReusableRecvBuffer->used_length += (int)n;
        recv_len += (int)n;
    }

    processInputBuffer(ReusableRecvBuffer, c);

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
    }

    return recv_len;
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
    /* 可复用读缓冲：主循环前初始化一次，避免在 recv_cb 里首次访问时再分配 */
    if (init_recv_buffer(NULL) != 0) {
        KVS_LOGW("Reactor", "init_recv_buffer failed");
        return -1;
    }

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
