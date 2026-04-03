#include "server.h"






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