#ifndef __KV_STORE_H__
#define __KV_STORE_H__

#include<stddef.h>
#include<stdio.h>
#include<string.h>
#include <stdlib.h>
#include"Mem_pool.h"
#include <stdint.h>    // 必须！定义了 uint32_t
#include <arpa/inet.h>  // 必须！提供 htonl/ntohl


#define REPLICATION_MASTER  1
#define REPLICATION_SLAVE   0


#define ENABLE_MEM_POOL 0
#define ENABLE_LONG_MESSAGE 1
#define MAX_MESSAGE_SIZE 10000000

#define NETWORK_REACTOR     0
#define NETWORK_PROACTOR    1
#define NETWORK_NTYCO       2


#define NETWORK_SELECT NETWORK_REACTOR

typedef int (*msg_handler)(char *msg, int length, char **response);

extern int reactor_start(unsigned short port, msg_handler handler);
extern int proactor_start(unsigned short port, msg_handler handler);
extern int ntyco_start(unsigned short port, msg_handler handler);


#define ENABLE_ARRAY		1
#define ENABLE_RBTREE		1
#define ENABLE_HASH			1

#if ENABLE_ARRAY

typedef struct kvs_array_item_s{
    char *key;
    char *value;

} kvs_array_item_t;

#define KVS_ARRAY_SIZE 1024

typedef struct kvs_array_s{
    kvs_array_item_t *table;
    int idx;
    int total;
}kvs_array_t;

int kvs_array_creat(kvs_array_t *inst);
void kvs_array_destory(kvs_array_t *inst);
int kvs_array_set(kvs_array_t *inst, char *key, char *value);
char *kvs_array_get(kvs_array_t *inst, char *key);
int kvs_array_del(kvs_array_t *inst, char *key);
int kvs_array_mod(kvs_array_t *inst, char *key, char *value);
int kvs_array_exsit(kvs_array_t *inst,char *key);

#endif


#if ENABLE_RBTREE

#define RED				1
#define BLACK 			2

#define ENABLE_KEY_CHAR	1

#if ENABLE_KEY_CHAR
typedef char* KEY_TYPE;
#else
typedef int KEY_TYPE;
#endif

typedef struct _rbtree_node {
	unsigned char color;
	struct _rbtree_node *right;
	struct _rbtree_node *left;
	struct _rbtree_node *parent;
	KEY_TYPE key;
	void *value;
} rbtree_node;

typedef struct _rbtree {
	rbtree_node *root;
	rbtree_node *nil;
} rbtree;

typedef struct _rbtree kvs_rbtree_t;


int kvs_rbtree_create(kvs_rbtree_t *inst);


void kvs_rbtree_destory(kvs_rbtree_t *inst);

int kvs_rbtree_set(kvs_rbtree_t *inst, char *key, char *value, int value_length);

char* kvs_rbtree_get(kvs_rbtree_t *inst, char *key);


int kvs_rbtree_del(kvs_rbtree_t *inst, char *key);


int kvs_rbtree_mod(kvs_rbtree_t *inst, char *key, char *value, int value_length);

int kvs_rbtree_exsit(kvs_rbtree_t *inst,char *key);

#endif



#if ENABLE_HASH

#define MAX_KEY_LEN	128
#define MAX_VALUE_LEN	512
#define MAX_TABLE_SIZE	1024

#define ENABLE_KEY_POINTER 1
 


typedef struct hashnode_s {
#if ENABLE_KEY_POINTER
    char* key;
    char* value;
#else
	char key[MAX_KEY_LEN];
	char value[MAX_VALUE_LEN];
#endif
    struct hashnode_s *next;
	
} hashnode_t;


typedef struct hashtable_s {

	hashnode_t **nodes; //* change **, 

	int max_slots;
	int count;


} hashtable_t;

typedef struct hashtable_s kvs_hash_t;

int kvs_hash_set(hashtable_t* hash, char* key, char* value);
char* kvs_hash_get(hashtable_t* hash, char* key);
int kvs_hash_mod(hashtable_t* hash, char* key, char* value);
int kvs_hash_count(hashtable_t* hash);
int kvs_hash_del(hashtable_t* hash, char* key);
int kvs_hash_exist(hashtable_t* hash, char* key);
void kvs_hash_destory(hashtable_t* hash);
int kvs_hash_create(hashtable_t* hash);

#endif


// #define MAX_MSG_BUFFER_LENGTH 1000000
#define MAX_MSG_BUFFER_LENGTH 102400


#define LOG_FILE "server_commands.txt"

#define LOG_FILE_FULL_PERSISTENCE "full_persistence.txt"

typedef struct msg_buffer_s{
	char *msgs;
	int mLength;
} msg_buffer_t;


#define KVS_FULL_PERSISTENCE 1

#if KVS_FULL_PERSISTENCE

typedef struct kvs_pair_s{
    char *key;
    char *value;
	struct kvs_pair_s *next;
} kvs_pair_t;


typedef struct kvs_pair_collection_s{
    kvs_pair_t *table;
    int count;
}kvs_collection_t;

int kvs_rbtree_load_in_file(rbtree* T);
void load_kv_data();

#endif


void flush_buffer_to_file(char *msg_buffer);
int kvs_protocol_incremental_persistence(char* msg, int length, char** response);
int kvs_protocol_batch_wrapper(char* msg, int length, char** response);
void load_and_replay_commands();

void *kvs_malloc(size_t size);
void kvs_free(void *ptr);
int kvs_strcmp(char *a, char *b);
char* kvs_sub_cmd_copy(char* subString);

int get_sub_string_totalLength(char* string_head);
int get_sub_cmd(char** sub_cmd_head, int* sub_cmd_length);
int get_cmd_subString_count(char** cmd_head);
int get_length_of_cmd(char* cmd_head);



#endif