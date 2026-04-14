#include "server.h"

/* 🟢 全局读缓冲：仅 server.c 定义，reactor 通过 recv_all/processInputBuffer 使用 */
recv_buffer_t* ReusableRecvBuffer;
struct conn conn_list[CONNECTION_SIZE] = {0};

void clean_conn_list_recv(struct conn* c) {
    // struct conn* c = &conn_list[fd];
    if (c->rbuffer != NULL) {
        kvs_free(c->rbuffer);
        c->rbuffer = NULL;
    }
    c->alloc_rlength = 0;
    c->used_rlength = 0;
}

void clean_conn_list_send(struct conn* c) {
    if (c->wbuffer != NULL) {
        kvs_free(c->wbuffer);
        c->wbuffer = NULL;
    }

    c->wlength = 0;
    c->send_length = 0;
}

// 建议把这个通用的清理函数写成这样：
void clean_conn_list(struct conn* c) {
    // 1. 清理接收相关的内存和状态
    clean_conn_list_recv(c);

    // 2. 清理发送相关的内存和状态（这一步最容易被漏掉！）
    clean_conn_list_send(c);
}

/******************************************************************************************************************************************** */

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
    if (cmd_count > 10)
        cmd_count = 10;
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
int has_pending_data(int fd) {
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

// --- 补充和修正的 init_recv_buffer 函数 ---
/* 🟢 无参数；与 reactor_start 中调用一致 */
int init_recv_buffer(void) {
    if (ReusableRecvBuffer != NULL)
        return 0;
    // 1. 分配 recv_buffer_t 结构体本身
    ReusableRecvBuffer = (recv_buffer_t*)kvs_malloc(sizeof(struct recv_buffer_s));
    // 注意：根据你的要求，这里不添加 kvs_malloc 失败的检查和 panic 逻辑。

    // 2. 分配实际的缓冲区内存
    ReusableRecvBuffer->buffer = (char*)kvs_malloc(g_kvs_config.recv_chunk);
    // 注意：同样，这里不添加 kvs_malloc 失败的检查和 panic 逻辑。

    // 3. 初始化结构体成员
    ReusableRecvBuffer->actual_length = g_kvs_config.recv_chunk; // 初始容量就是 RECV_CHUNK
    ReusableRecvBuffer->used_length = 0;                         // 刚开始使用，已用长度为0

    return 0; // 返回0表示成功
}

// --- 补充的 recv_buffer_reallocate 扩容函数 ---
void recv_buffer_Expand(recv_buffer_t* msg) {

    // 用户原始的扩容触发条件：如果当前剩余可用空间大于 RECV_CHUNK，则无需扩容，直接返回。
    // 这意味着只有当 `msg->actual_length - msg->used_length <= RECV_CHUNK` 时，才进行扩容。
    if (msg->actual_length - msg->used_length > g_kvs_config.recv_chunk) {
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
    char* new_buffer = (char*)kvs_malloc(new_capacity);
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

    char* current_iter = *start_iter_p;

    //判断长度是否够判断第一个字符
    if (current_iter > cmd_tail) {
        return -1;
    }

    //判断第一个不是数字直接不合法（必须有数字）
    if (!((*current_iter) >= '0' && (*current_iter) <= '9')) {
        return -2;
    }

    int cmd_count = 0;
    //最后两个字符留下判断"\r\n"
    while (current_iter < cmd_tail - 1) {

        if ((*current_iter) >= '0' && (*current_iter) <= '9') {
            cmd_count = cmd_count * 10 + ((*current_iter) - '0');

            if (cmd_count >= MAX_MESSAGE_SIZE) {
                printf("cmd_count >= MAX_MESSAGE_SIZE\n");
                return -2;
            }
        } else {
            break;
        }
        current_iter++;
    }
    if ((*current_iter) >= '0' && (*current_iter) <= '9') {
        //说明信息还不够
        return -1;
    } else if (current_iter + 1 <= cmd_tail && *current_iter == '\r' && *(current_iter + 1) == '\n') {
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

    if (*cmd_current != '*')
        return -1;

    cmd_current++;

    int cmd_count = get_substring_number(&cmd_current, cmd_tail);

    if (cmd_count == -1)
        return 0;
    if (cmd_count == -2)
        return -1;

    if (cmd_count > 3) {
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
        else if (!(*cmd_current == '\r' && *(cmd_current + 1) == '\n')) {
            return -1;
        }
        cmd_current += 2;
    }

    //返回这个完整版命令的长度（相对起始地址*cmd_head_p）
    return (cmd_current - *cmd_head_p);
}

static void echo_response(msg_buffer_t** tokens, int count, msg_buffer_t** presponse) {
    * presponse = kvs_malloc(sizeof(msg_buffer_t));

}

/* 🟢 协议解析 + 调 kvs 业务（kvs_filter_protocol）；主从静默在下方网络层判断 */
int processInputBuffer(struct conn* c) {

    msg_buffer_t* tokens[10];
    for (int i = 0; i < 10; i++) {
        tokens[i] = NULL;
    }

    responses_collection_t responses = {0};

    if (ReusableRecvBuffer == NULL || ReusableRecvBuffer->used_length <= 0) {
        responses_collection_clear(&responses);
        return 0;
    }

#ifndef ENABLE_SERVER_RAW_ECHO
#define ENABLE_SERVER_RAW_ECHO 0
#endif

#if ENABLE_SERVER_RAW_ECHO
    /* ✅ 纯回显模式：不做任何协议解析/业务处理，把接收缓冲原封不动回写到 wbuffer */
    clean_conn_list_send(c);

    int n = ReusableRecvBuffer->used_length;
    char* buf = (char*)kvs_malloc((size_t)n);
    if (buf && n > 0) {
        memcpy(buf, ReusableRecvBuffer->buffer, (size_t)n);
        c->wbuffer = buf;
        c->wlength = n;
        c->send_length = 0;
    } else {
        if (buf)
            kvs_free(buf);
        c->wbuffer = NULL;
        c->wlength = 0;
        c->send_length = 0;
    }

    /* 本次已全量消费 */
    ReusableRecvBuffer->used_length = 0;
    responses_collection_clear(&responses);
    tokens_clear(tokens, 10);
    return 0;
#endif

    char* iter = ReusableRecvBuffer->buffer;
    /* ✅ 与 Judgment_complete 一致：cmd_tail 为缓冲区最后一个有效字节（含） */
    char* usedEnd = ReusableRecvBuffer->buffer + ReusableRecvBuffer->used_length - 1;

    //批量拆解并执行每一条命令
    /* ✅ 原 while(iter < usedEnd) 在 used_length==1 时漏掉唯一字节；改为 <= */
    while (iter <= usedEnd) {

        int ret = Judgment_complete(&iter, usedEnd);

        if (ret <= 0) {
            KVS_LOGD("Server", "Judgment not complete!!!!\n");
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

#define ECHO_TEST 0
#if ECHO_TEST
        kvs_build_response(&single_response, "OK", 2);
#else
        kvs_filter_protocol(tokens, cmd_count, &single_response);
#endif

        tokens_clear(tokens, cmd_count);

        /* 🟢 网络层主从之三：从机 + 连接来自 master_host → 本包响应不入队（与 kv 层无关） */
        int Silent = 0;
        if (!g_kvs_config.replica_is_master) {
            if (peer_is_master_ip(c->fd)) {
                Silent = 1;
            }
        }

        if (single_response && !Silent) {
            responses_collection_append(&responses, single_response);
        }
    }

    /* ✅ 已消费 [buffer, iter)，尾部半包挪到缓冲区首，避免下次重复解析/无限增长 */
    {
        int consumed = (int)(iter - ReusableRecvBuffer->buffer);
        int remaining = ReusableRecvBuffer->used_length - consumed;
        if (remaining < 0)
            remaining = 0;
        if (remaining > 0 && consumed > 0 && iter > ReusableRecvBuffer->buffer)
            memmove(ReusableRecvBuffer->buffer, iter, (size_t)remaining);
        ReusableRecvBuffer->used_length = remaining;
    }

    if (responses.total_length > 0) {
        responses_collection_pack(&responses, c);
    } else {
        responses_collection_clear(&responses);
    }

    tokens_clear(tokens, 10);
    return 0;
}

/* 🟢 收包写入公共 ReusableRecvBuffer（reactor / NtyCo 共用）
 * 返回值：>0 本次读到字节；0 本轮无可读（非阻塞/EAGAIN 等，连接仍有效）；
 *        -1 recv 错误或缓冲未初始化；-2 对端正常关连接（recv 返回 0）
 */
int recv_all(struct conn* c) {
    if (ReusableRecvBuffer == NULL || c == NULL || c->fd < 0)
        return -1;

    int recv_len = 0;
    for (;;) {
        if (!has_pending_data(c->fd))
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

        ssize_t n = recv(c->fd, dest, (size_t)ask, 0);

        if (n == 0) {
            return 0;
        }
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            KVS_LOGW_ERRNO("Server", "recv error");
            return -1;
        }
        ReusableRecvBuffer->used_length += (int)n;
        recv_len += (int)n;
    }
    return recv_len;
}

/* 🟢 将 c->wbuffer 写出；非阻塞下 EAGAIN 时返回 0 且保留未发完数据，由 reactor 续 EPOLLOUT */
int send_all(struct conn* c) {
    if (c->wbuffer == NULL || c->wlength == 0) {
        return 0;
    }

    int last_count = 0;

    /* 非阻塞 socket：在单次 EPOLLOUT 回调里尽量多 send，直到发完或内核缓冲区满(EAGAIN) */
    while (c->send_length < c->wlength) {

        int need = c->wlength - c->send_length;
        ssize_t n = send(c->fd, c->wbuffer + c->send_length, (size_t)need, 0);
        if (n <= 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0; /* 本轮已尽力，等下次 EPOLLOUT */
            KVS_LOGW_ERRNO("Server", "send error or client closed");
            clean_conn_list_send(c);
            return -1;
        }
        last_count = (int)n;
        c->send_length += last_count;
    }

    clean_conn_list_send(c);
    return last_count;
}

/* ================== 🟢 网络层主从：判定「对端是否为主机 IP」（仅此一处实现） ==================
 * 供 processInputBuffer / ntyco 等网络路径共用；业务层 kvstore 未动。
 */
int peer_is_master_ip(int fd) {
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