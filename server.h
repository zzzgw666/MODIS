#ifndef __SERVER_H__
#define __SERVER_H__

#include "kvstore.h"


#define BUFFER_LENGTH		1024

#define ENABLE_HTTP 	 	0
#define ENABLE_WEBSOCKET    0
#define ENABLE_KVSTORE		1




typedef int (*RCALLBACK)(int fd);



#if ENABLE_LONG_MESSAGE


enum {
	STATE_RECV_HEADER = 0,
	STATE_RECV_BODY,
};


struct conn {
	int fd;

    char* rbuffer;
    char header_buf[5];
    int total_len;
	int header_received_length;
	int recv_state;
	int rlength;

    char* wbuffer;
	int send_length;
    int wlength;

	RCALLBACK send_callback;

	union {
		RCALLBACK recv_callback;
		RCALLBACK accept_callback;
	} r_action;

	int status;
#if 1 // websocket
	char *payload;
	char mask[4];
#endif
};

#else

struct conn {
	int fd;

	char rbuffer[BUFFER_LENGTH];
	int rlength;

	char wbuffer[BUFFER_LENGTH];
	int wlength;

	RCALLBACK send_callback;

	union {
		RCALLBACK recv_callback;
		RCALLBACK accept_callback;
	} r_action;

	int status;
#if 1 // websocket
	char *payload;
	char mask[4];
#endif
};




#endif





#if ENABLE_HTTP
int http_request(struct conn *c);
int http_response(struct conn *c);
#endif

#if ENABLE_WEBSOCKET
int ws_request(struct conn *c);
int ws_response(struct conn *c);
#endif

#if ENABLE_KVSTORE
int kvs_request(struct conn *c);
int kvs_response(struct conn *c);
#endif

// int reactor_entry(unsigned short port, kvs_handler handler);
#endif


