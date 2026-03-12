#include "server.h"

// typedef int (*msg_handler)(char* msg, int *length, char** response);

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
    c->wlength = kvs_protocol_batch_wrapper(c->rbuffer, &c->used_rlength, &c->wbuffer);
    //  printf("c->wbuffer: %s\n", c->wbuffer);
    return c->wlength;
}


// ✅ 优化：当处理完所有命令后，如果 buffer 过大，缩回到 BUFFER_LENGTH
int init_recv_buffer(struct conn* c) {
    // struct conn* c = &conn_list[fd];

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
void clean_conn_list(struct conn *c) {
    // 1. 清理接收相关的内存和状态
    clean_conn_list_recv(c);

    // 2. 清理发送相关的内存和状态（这一步最容易被漏掉！）
    clean_conn_list_send(c);
}