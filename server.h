#ifndef __SERVER_H__
#define __SERVER_H__

#include "kvstore.h"


#define BUFFER_LENGTH		1024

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

typedef int (*RCALLBACK)(int fd);


struct conn {
	int fd;

    char* rbuffer;
    int alloc_rlength;
	int used_rlength;

    char* wbuffer;
    int send_length;
    int wlength;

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


