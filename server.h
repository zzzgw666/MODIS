#ifndef __SERVER_H__
#define __SERVER_H__

#include "kvstore.h"


#define BUFFER_LENGTH		1024



typedef int (*RCALLBACK)(int fd);

// 定义响应链表节点结构
typedef struct response_node {
    msg_buffer_t* response_ptr;
    struct response_node* next;
} response_node_t;

// 定义响应集合
typedef struct responses_collection {
    response_node_t* head;
    response_node_t* tail;
    int total_length;
} responses_collection_t;

struct conn {
	int fd;
	
    char* rbuffer;
    int alloc_rlength;
	int used_rlength;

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






int init_recv_buffer(struct conn *c);
void clean_conn_list_recv(struct conn *c);
void clean_conn_list_send(struct conn *c);
void clean_conn_list(struct conn *c);
int kvs_request(struct conn *c, char *buffer, int recv_length);

#endif


