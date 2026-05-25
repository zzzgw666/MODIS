#include "server.h"
#include "kvs_alloc.h"

/* 主机侧记录：与从机的 TCP 长连接 fd（由 accept_cb 识别从机 IP 后赋值） */
int g_replica_slave_fd = -1;




/* 🟢 全局读缓冲：仅 server.c 定义，reactor 通过 recv_all/processInputBuffer 使用 */
recv_buffer_t* ReusableRecvBuffer = NULL;
struct conn conn_list[CONNECTION_SIZE] = {0};


void clean_conn_list_recv(struct conn* c) {

    if(c->rbuffer == NULL)
        return;

    if(c->rbuffer == ReusableRecvBuffer){
        //如果是公共的就直接归还
        c->rbuffer->used_length = 0;
        c->rbuffer = NULL;
    }else{
        free_recv_buffer(c->rbuffer);
        c->rbuffer = NULL;
    }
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

void responses_collection_append(responses_collection_t* responses, kvs_str_t* one) {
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

    responses->total_length += one->len;
}

void responses_collection_clear(responses_collection_t* responses) {
    if (!responses)
        return;

    response_node_t* p = responses->head;
    while (p) {
        response_node_t* nx = p->next;
        if (p->response_ptr) {
            if (p->response_ptr->buf)
                kvs_free(p->response_ptr->buf); // [修复] 统一 kvs_free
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
        kvs_str_t* m = p->response_ptr;
        if (!m || m->len <= 0 || !m->buf)
            continue;
        // printf("m->len: %d",m->len);
        memcpy(buf + off, m->buf, (size_t)m->len);
        // printf("buf: %s",buf);
        off += m->len;
    }

    c->wbuffer = buf;
    c->wlength = off;
    c->send_length = 0;

    responses_collection_clear(responses);
    return 0;
}

/* tokens 首址 + 数量：只把各 slot 的引用清零，不 free（msgs 指向复用读缓冲） */

void tokens_clear(kvs_str_t* tokens, int cmd_count) {
    if (tokens == NULL)
        return;
    if (cmd_count > 10)
        cmd_count = 10;
    for (int i = 0; i < cmd_count; i++) {
        tokens[i].buf = NULL;
        tokens[i].len = 0;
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
recv_buffer_t* alloc_recv_buffer(int alloc_size) {
    // 1. 分配 recv_buffer_t 结构体本身
    recv_buffer_t* buf = (recv_buffer_t*)kvs_malloc(sizeof(struct recv_buffer_s));

    // 2. 分配实际的缓冲区内存
    buf->buffer = (char*)kvs_malloc(alloc_size);

    // 3. 初始化结构体成员
    buf->actual_length = alloc_size; // 初始容量就是 RECV_CHUNK
    buf->used_length = 0;                         // 刚开始使用，已用长度为0
    buf->next_parsing_pos = buf->buffer;

    return buf; // 返回0表示成功
}

void free_recv_buffer(recv_buffer_t* buf) {
    if (buf == NULL)
        return;
    kvs_free(buf->buffer);
    kvs_free(buf);
}

recv_buffer_t* Borrow_ReusableRecvBuffer(){

    if(ReusableRecvBuffer == NULL){
        //发现公共缓冲用完了，被其他客户端私有化了，那就再申请个新的，初始长度用g_kvs_config.recv_length
        recv_buffer_t* buf = alloc_recv_buffer(g_kvs_config.recv_length);
        ReusableRecvBuffer = buf;
        return buf;
    }else{
        return ReusableRecvBuffer;
    }
}




// --- 补充的 recv_buffer_reallocate 扩容函数 ---
void recv_buffer_Expand(recv_buffer_t* msg) {

    // 用户原始的扩容触发条件：如果当前剩余可用空间大于 RECV_CHUNK，则无需扩容，直接返回。RECV_CHUNK是一次最多能接收的量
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
    // 确保最小容量至少为 recv_length（标准缓冲大小）
    if (new_capacity < g_kvs_config.recv_chunk) {
        new_capacity = g_kvs_config.recv_chunk;
    }

    // 分配新的缓冲区内存
    char* new_buffer = (char*)kvs_malloc(new_capacity);

    // 复制旧缓冲区中的现有数据到新缓冲区
    memcpy(new_buffer, msg->buffer, msg->used_length);

    // 释放旧缓冲区内存
    // ✅ 与 kvs_malloc 配对应使用 kvs_free，避免混用两套分配器导致未定义行为或统计错误
    kvs_free(msg->buffer);

    // 更新 msg 指针和容量
    msg->buffer = new_buffer;
    msg->actual_length = new_capacity; // 更新实际分配的容量
}

void resetReusableRecvBuf(struct conn* c) {
    if (c->rbuffer == ReusableRecvBuffer) {
        /* 当前用的是公共缓冲：判定是否需要私有化 */
        if (c->rbuffer->used_length != 0 || c->rbuffer->actual_length != g_kvs_config.recv_length) {
            /* 还有半包残留，或缓冲已被扩容 → 私有化 */
            printf("private:c->rbuffer->used_length: %d ,c->rbuffer->buffer: %.*s,c->rbuffer->actual_length: %d , g_kvs_config.recv_length: %d\n", c->rbuffer->used_length, (int)c->rbuffer->used_length, c->rbuffer->buffer, c->rbuffer->actual_length, g_kvs_config.recv_length);
            ReusableRecvBuffer = NULL;
        } else {
            /* 完整消费且尺寸未变 → 归还公共池 */
            c->rbuffer = NULL;
        }
    }
    /* 已经是私有缓冲：不做任何事，ReusableRecvBuffer 保持不变 */
}

static void echo_response(kvs_str_t** tokens, int count, kvs_str_t** presponse) {
    * presponse = kvs_malloc(sizeof(kvs_str_t));

}





/* 🟢 协议解析 + 调 kvs 业务（kvs_filter_protocol）；主从静默在下方网络层判断 */
int processInputBuffer(struct conn* c) {

    kvs_str_t tokens[10];

    responses_collection_t responses = {0};

    recv_buffer_t* recvBuf = c->rbuffer;

    if (recvBuf == NULL || recvBuf->used_length <= 0) {
        responses_collection_clear(&responses);
        return 0;
    }

      /* 纯回显模式：由 kvstore.conf 的 server-raw-echo（g_kvs_config.server_raw_echo）控制 */
    if (g_kvs_config.server_raw_echo) {
        clean_conn_list_send(c);

        int n = recvBuf->used_length;
        if (n > 0) {
            /* 原地回发复用读缓冲：这里直接 send 循环，尽量一次发完，避免任何拷贝 */
            int sent = 0;
            while (sent < n) {
                int need = n - sent;
                ssize_t wn = send(c->fd, recvBuf->buffer + sent, (size_t)need, 0);
                if (wn <= 0) {
                    if (errno == EINTR)
                        continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        /* 内核写缓冲满：把进度挂到 conn 上，交给 EPOLLOUT 续发 */
                        c->wbuffer = recvBuf->buffer;
                        c->wlength = n;
                        c->send_length = sent;
                        break;
                    }
                    KVS_LOGW_ERRNO("Server", "send error or client closed");
                    clean_conn_list_send(c);
                    return -1;
                }
                sent += (int)wn;
            }

            /* 若已发完（没有挂起续发），则此轮消费完复用读缓冲 */
            if (sent >= n) {
                recvBuf->used_length = 0;
            }
        }
        responses_collection_clear(&responses);
        tokens_clear(tokens, 10);
        return 0;
    }

    char* iter = recvBuf->buffer;

    int iter_length = 1;


// i = 迭代器指针/下标
// l = 当前长度
// max = 最大长度上限
// count = 本次要迭代的次数（新增）
#define ITER_CHECK(i, l, max, count)         \
    do {                                     \
        l += (count);                        \
        if (l > max) {                       \
            goto parsing_complete;           \
        }                                    \
        i += (count);                        \
    } while(0)

    recvBuf->next_parsing_pos = recvBuf->buffer;


    while (iter_length <= recvBuf->used_length) {

        if (*iter != '*') {
            //✅格式错误处理
            goto parsing_error;
        }

        int cmd_count = 0;
        while (1) {

            ITER_CHECK(iter, iter_length, recvBuf->used_length, 1);
            
            if (*iter >= '0' && *iter <= '9') {
                cmd_count = cmd_count * 10 + (*iter - '0');
            } else if (*iter == '\r') {
                 ITER_CHECK(iter, iter_length, recvBuf->used_length, 1);
                break;
            }else{
                //✅格式错误处理
                 goto parsing_error;
            }
        }

        if (cmd_count <= 0 || cmd_count > 10) {
            /* 超过 tokens[] 上限或非法参数数量：直接判协议错误 */
            goto parsing_error;
        }

        if (*iter != '\n') {
            //✅格式错误处理
             goto parsing_error;
        }

        for (int i = 0; i < cmd_count; i++) {
            /* ✅ *3\r\n 结束后 iter 指向 '\n'，必须先跳过才能到下一个 '$' */
            ITER_CHECK(iter, iter_length, recvBuf->used_length, 1);

            if (*iter != '$') {
                //✅格式错误处理
                goto parsing_error;
            }

            int str_len = 0;

            while (1) {
                ITER_CHECK(iter, iter_length, recvBuf->used_length, 1);

                if (*iter >= '0' && *iter <= '9') {
                    str_len = str_len * 10 + (*iter - '0');
                } else if (*iter == '\r') {
                    ITER_CHECK(iter, iter_length, recvBuf->used_length, 1);
                    break;
                }else{
                    //✅格式错误处理
                    goto parsing_error;
                }
            }

            /* 防 OOM/恶意长度（RESP bulk length 不允许超过上限） */
            if (str_len < 0 || str_len > g_kvs_config.max_msg_buffer_length) {
                goto parsing_error;
            }

            if (*iter != '\n') {
                //✅格式错误处理
                 goto parsing_error;
            }

            ITER_CHECK(iter, iter_length, recvBuf->used_length, 1);

            /*
             * 关键修复：半包时必须先判断 payload + "\r\n" 是否都在缓冲区里，
             * 否则 memcpy 会越界读（之前是 memcpy 后才 ITER_CHECK(str_len)）。
             */
            int avail = recvBuf->used_length - iter_length + 1;
            if (avail < str_len + 2) {
                goto parsing_complete;
            }

            tokens[i].len = str_len;
            tokens[i].buf = iter;

            ITER_CHECK(iter, iter_length, recvBuf->used_length, str_len);
            //此时在\r上

            if (*iter != '\r') {
                //✅格式错误处理
                 goto parsing_error;
            }

            ITER_CHECK(iter, iter_length, recvBuf->used_length, 1);

            if (*iter != '\n') {
                //✅格式错误处理
                 goto parsing_error;
            }
        }

        kvs_str_t* single_response = NULL;

        /*
         * 整条 RESP 命令字节区间：[next_parsing_pos, iter] 闭区间。
         * 进入 while 时 next_parsing_pos 指向本命令的 '*'；内层 for 结束后 iter 指向最后一个 bulk 的结尾 '\n'。
         * 长度 = iter - next_parsing_pos + 1，与 AOF/语义一致，勿改成 iter - start（会少 1 字节）。
         */
        kvs_str_t cmd_string;
        cmd_string.buf = recvBuf->next_parsing_pos;
        cmd_string.len = (int)(iter - recvBuf->next_parsing_pos) + 1;
        kvs_filter_protocol(tokens, cmd_count, &single_response, &cmd_string);
 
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

        //更新下一个最新需要解析命令的开始的位置
        recvBuf->next_parsing_pos = iter + 1;

        ITER_CHECK(iter, iter_length, recvBuf->used_length, 1);
    }

parsing_complete:

    /*******************🟢 主机：若已与从机建立 TCP 长连接，则把本次已成功解析的整段数据批量转发给从机******************************** */

    /* 🟢 主机：若已与从机建立 TCP 长连接，则把本次已成功解析的整段数据批量转发给从机
     * 发送区间：[recvBuf->buffer, recvBuf->next_parsing_pos)
     */
    if (g_kvs_config.rep_sync == KVS_REP_SYNC_TCP && g_kvs_config.replica_is_master && g_replica_slave_fd > 0) {
        char* send_start = recvBuf->buffer;
        int raw_len = (int)(recvBuf->next_parsing_pos - recvBuf->buffer);
        if (raw_len > 0) {
            int sent = 0;
            while (sent < raw_len) {
                ssize_t n = send(g_replica_slave_fd, send_start + sent, (size_t)(raw_len - sent), 0);
                if (n < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        /* 简化处理：遇到暂时不可写就先放弃本批次转发，避免阻塞主机 */
                        break;
                    }
                    /* 出错则认为与从机的连接失效，清空 fd */
                    KVS_LOGW_ERRNO("Master", "batch send to slave failed, close slave sync fd");
                    close(g_replica_slave_fd);
                    g_replica_slave_fd = -1;
                    break;
                }
                if (n == 0) {
                    break;
                }
                sent += (int)n;
            }
        }
    }

    /*******************🟢 主机：若已与从机建立 TCP 长连接，则把本次已成功解析的整段数据批量转发给从机******************************** */

    // 标签：随便起名，后面加冒号
    /* ✅ 已消费 [buffer, iter)，尾部半包挪到缓冲区首，避免下次重复解析/无限增长 */
    int consumed = (int)(recvBuf->next_parsing_pos - recvBuf->buffer);
    int remaining = recvBuf->used_length - consumed;
    if (remaining < 0)
        remaining = 0;
    if (remaining > 0 && consumed > 0 && iter > recvBuf->buffer)
        memmove(recvBuf->buffer, recvBuf->next_parsing_pos, (size_t)remaining);
    recvBuf->used_length = remaining;

    // if(remaining){
    //     KVS_LOGD("server.c processInputBuffer", "remaining: %d, %.*s\n", remaining, remaining, recvBuf->buffer);
    // }

    if (responses.total_length > 0) {
        responses_collection_pack(&responses, c);
    } else {
        responses_collection_clear(&responses);
    }
    tokens_clear(tokens, 10);
    return 0;

parsing_error:

    recvBuf->used_length = 0;
    recvBuf->next_parsing_pos = recvBuf->buffer;
    responses_collection_clear(&responses);
    tokens_clear(tokens, 10);
    return -1;
}

/* 🟢 收包写入公共 recvBuf（reactor / NtyCo 共用）
 * 返回值：>0 本次读到字节；0 本轮无可读（非阻塞/EAGAIN 等，连接仍有效）；
 *        -1 recv 错误或缓冲未初始化；-2 对端正常关连接（recv 返回 0）
 */
int recv_all(struct conn* c) {

    recv_buffer_t* buf = c->rbuffer;
    
    if (buf == NULL || c == NULL || c->fd < 0)
        return -1;

    int recv_len = 0;

    // if(buf->used_length){
    //     KVS_LOGD("recv_all", "used_length: %d , buf->buffer: %.*s\n", buf->used_length, buf->used_length, buf->buffer);
    // }
    for (;;) {
        if (!has_pending_data(c->fd))
            break;

        recv_buffer_Expand(buf);

        /* ✅ 必须 recv 到 buffer+used_length，否则每轮覆盖缓冲区开头，数据全错 */
        int space = buf->actual_length - buf->used_length;
        if (space <= 0)
            break;
        int ask = g_kvs_config.recv_chunk;
        if (ask > space)
            ask = space;

        char* dest = buf->buffer + buf->used_length;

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
        buf->used_length += (int)n;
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