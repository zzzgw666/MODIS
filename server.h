#ifndef __SERVER_H__
#define __SERVER_H__

#include "kvs_log.h"
#include "kvstore.h"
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

#define CONNECTION_SIZE 1024000
#define BUFFER_LENGTH 1024

typedef int (*RCALLBACK)(int fd);

// 定义响应链表节点结构
typedef struct response_node {
    kvs_str_t* response_ptr;
    struct response_node* next;
} response_node_t;

// 定义响应集合
typedef struct responses_collection {
    response_node_t* head;
    response_node_t* tail;
    int total_length;
} responses_collection_t;



typedef struct recv_buffer_s {
    int actual_length;
    int used_length;
    char* buffer;
    char* next_parsing_pos;
} recv_buffer_t;

struct conn {
    int fd;

    recv_buffer_t* rbuffer;

    char* wbuffer;
    int send_length;
    int wlength;
    int ERR_protocol;

    RCALLBACK send_callback;

    union {
        RCALLBACK recv_callback;
        RCALLBACK accept_callback;
    } r_action;

    int status;
};

extern struct conn conn_list[];



recv_buffer_t* alloc_recv_buffer(int alloc_size);
void free_recv_buffer(recv_buffer_t * buf);
recv_buffer_t* Borrow_ReusableRecvBuffer();
void resetReusableRecvBuf(struct conn* c);
void clean_conn_list_recv(struct conn* c);
void clean_conn_list_send(struct conn* c);
void clean_conn_list(struct conn* c);
int kvs_request(struct conn* c, char* buffer, int recv_length);

/* 🟢 网络层主从：对端是否为主机 IP（实现见 server.c，供 reactor/ntyco 共用，避免重复定义） */
int peer_is_master_ip(int fd);

void responses_collection_append(responses_collection_t* responses, kvs_str_t* one);
void responses_collection_clear(responses_collection_t* responses);
int responses_collection_pack(responses_collection_t* responses, struct conn* c);
void tokens_clear(kvs_str_t* tokens, int cmd_count);
int has_pending_data(int fd);
/* 🟢 全局可读缓冲，定义在 server.c；解析与收包逻辑在同文件 */
extern recv_buffer_t* ReusableRecvBuffer;
void recv_buffer_Expand(recv_buffer_t* msg);
int get_substring_number(char** start_iter_p, char* cmd_tail);
int Judgment_complete(char** cmd_head_p, char* cmd_tail);
int processInputBuffer(struct conn* c);
int send_all(struct conn* c);
int recv_all(struct conn* c);
#endif
