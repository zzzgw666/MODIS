#ifndef __KV_STORE_H__
#define __KV_STORE_H__

#include<stddef.h>
#include<stdio.h>
#include<string.h>
#include <stdlib.h>
#include"Mem_pool.h"
#include <stdint.h>    // 必须！定义了 uint32_t
#include <arpa/inet.h>  // 必须！提供 htonl/ntohl
#include"kvs_config.h"


#define ENABLE_MEM_LEAK_CHECK 0




#define ENABLE_LONG_MESSAGE 1
#define MAX_MESSAGE_SIZE 10000000

#define NETWORK_REACTOR     0
#define NETWORK_PROACTOR    1
#define NETWORK_NTYCO       2


#define NETWORK_SELECT NETWORK_REACTOR


/* ================== 修改开始：主从角色配置 ================== */
#define ROLE_MASTER 1
#define ROLE_SLAVE 0

// ✅ 编译 Master 时改为 ROLE_MASTER，编译 Slave 时改为 ROLE_SLAVE
#define REPLICATION_ROLE ROLE_MASTER

#define SLAVE_IP "192.168.150.148"  // 从机IP
#define MASTER_IP "192.168.150.147" // 主机IP
#define MASTER_PORT 2000

static int g_slave_fd = -1;  // [主机用] 记录从机
static int g_master_fd = -1; // [从机用] 记录主机
/* ================== 修改结束 ================== */


/* 是否启用 io_uring 写全量快照（独立 ring：kvs_fp_*，与增量 AOF 无关）：
 *  - 0：关闭（快照沿用同步 fwrite）
 *  - 1：开启
 */
#define ENABLE_IO_URING_FULL_SNAPSHOT 0

/* 是否启用 io_uring 异步增量 AOF 写盘（server_commands 日志，独立 ring）：
 *  - 0：关闭（保持原有同步 fwrite / 写线程行为）
 *  - 1：开启
 */
#define ENABLE_IO_URING_AOF  0

#define ENABLE_FULL_SNAPSHOT 0

typedef int (*msg_handler)(char *msg, int *length, char **response);

extern int reactor_start(unsigned short port);
extern int proactor_start(unsigned short port);
extern int ntyco_start(unsigned short port);



#define KVS_FULL_PERSISTENCE 1

#if KVS_FULL_PERSISTENCE


typedef struct msg_buffer_s{
	char *msgs;
	int mLength;
} msg_buffer_t;

typedef struct kvobj_s {
    msg_buffer_t* str; // 我的真实数据
    long long expire;
} kvobj_t;

/* kv_key_t / kv_val_t：仅用于「持久存在于索引结构里的槽位」成员（见下方 struct）。
 * 协议 token、API 入参、kvs_sub_cmd_copy 返回值等流程中的量一律用 msg_buffer_t*，勿写 kv_*。 */
typedef msg_buffer_t kv_key_t;
typedef kvobj_t kv_val_t;




void destory_msg_buffer(msg_buffer_t* m);

long long kvs_wallclock_ms(void);
/* expire < 0 永久，不调系统时间；expire > 0 为绝对到期毫秒时间戳，已过期返回非 0 */
int kvs_expire_is_passed(long long expire);
void kvs_free_kv_val(kv_val_t *v);



typedef struct kvs_pair_s{
    kv_key_t *key;
    kv_val_t *value;
	struct kvs_pair_s *next;
} kvs_pair_t;


typedef struct kvs_pair_collection_s{
    kvs_pair_t *table;
    int count;
}kvs_collection_t;

int kvs_snapshot_save();
void load_kv_data();

size_t kvs_snapshot_kv_record_len(int klen, int vlen);
int kvs_snapshot_encode_kv_record(msg_buffer_t* key, msg_buffer_t* value, char* buf, size_t cap);
int kvs_snapshot_write_kv_record(FILE* file, msg_buffer_t* key, msg_buffer_t* value);
#if ENABLE_IO_URING_FULL_SNAPSHOT
int kvs_snapshot_append_one_kv_fp_uring(msg_buffer_t* key, msg_buffer_t* value);
#endif

#endif


#define ENABLE_ARRAY		1
#define ENABLE_RBTREE		2
#define ENABLE_HASH			3

#define USE_STRUCTURE ENABLE_RBTREE

#if ENABLE_ARRAY

typedef struct kvs_array_item_s{
    kv_key_t *key;
    kv_val_t *value;

} kvs_array_item_t;





#define KVS_ARRAY_SIZE 1024

typedef struct kvs_array_s{
    kvs_array_item_t *table;
    int idx;
    int total;
}kvs_array_t;

int kvs_array_creat(kvs_array_t *inst);
void kvs_array_destory(kvs_array_t *inst);

/* set_expire: -1 永久；>=0 为 TTL（毫秒），内部转为绝对到期时间。
 * 键已存在且未过期返回 1；过期则删槽再插入；不存在则插入。 */
int kvs_array_set(kvs_array_t *inst, const msg_buffer_t *key, const msg_buffer_t *value, int set_expire);
int kvs_array_mod(kvs_array_t *inst, msg_buffer_t *key, const msg_buffer_t *new_value);
msg_buffer_t *kvs_array_get(kvs_array_t *inst, msg_buffer_t *key);
int kvs_array_del(kvs_array_t *inst, msg_buffer_t *key);
int kvs_array_exsit(kvs_array_t *inst, msg_buffer_t *key);
kvs_collection_t* kvs_array_collect_data(kvs_array_t *inst);
int kvs_array_write_snapshot_to_file(kvs_array_t* inst, FILE* file);
#endif


#if ENABLE_RBTREE

#define RED				1
#define BLACK 			2


typedef struct _rbtree_node {
	unsigned char color;
	struct _rbtree_node *right;
	struct _rbtree_node *left;
	struct _rbtree_node *parent;
	kv_key_t *key;
	kv_val_t *value;
} rbtree_node;

typedef struct _rbtree {
	rbtree_node *root;
	rbtree_node *nil;
} rbtree;

typedef struct _rbtree kvs_rbtree_t;


int kvs_rbtree_create(kvs_rbtree_t *inst);


void kvs_rbtree_destory(kvs_rbtree_t *inst);

int kvs_rbtree_set(kvs_rbtree_t *inst, const msg_buffer_t *key, const msg_buffer_t *value, int set_expire);
int kvs_rbtree_mod(kvs_rbtree_t *inst, msg_buffer_t *key, const msg_buffer_t *new_value);

msg_buffer_t *kvs_rbtree_get(kvs_rbtree_t *inst, msg_buffer_t *key);


int kvs_rbtree_del(kvs_rbtree_t *inst, msg_buffer_t *key);

int kvs_rbtree_exsit(kvs_rbtree_t *inst, msg_buffer_t *key);
// int kvs_rbtree_load_in_file(rbtree* T);
kvs_collection_t* kvs_rbtree_collect_data(rbtree* T);
int kvs_rbtree_write_snapshot_to_file(rbtree* T, FILE* file);
#endif



#if ENABLE_HASH

#define MAX_TABLE_SIZE	4194304


typedef struct hashnode_s {
    kv_key_t *key;
    kv_val_t *value;
    struct hashnode_s *next;
} hashnode_t;


typedef struct hashtable_s {

	hashnode_t **nodes; //* change **, 

	int max_slots;
	int count;

} hashtable_t;

typedef struct hashtable_s kvs_hash_t;
kvs_collection_t* kvs_hash_collect_data(hashtable_t *hash);
int kvs_hash_write_snapshot_to_file(hashtable_t* hash, FILE* file);
// int kvs_hash_load_in_file(hashtable_t *hash);
int kvs_hash_set(hashtable_t* hash, const msg_buffer_t* key, const msg_buffer_t* value, int set_expire);
int kvs_hash_mod(hashtable_t* hash, msg_buffer_t* key, const msg_buffer_t* new_value);
msg_buffer_t *kvs_hash_get(hashtable_t* hash, msg_buffer_t* key);
int kvs_hash_count(hashtable_t* hash);
int kvs_hash_del(hashtable_t* hash, msg_buffer_t* key);
int kvs_hash_exist(hashtable_t* hash, msg_buffer_t* key);
void kvs_hash_destory(hashtable_t* hash);
int kvs_hash_create(hashtable_t* hash);

#endif


// #define MAX_MSG_BUFFER_LENGTH 1000000
#define MAX_MSG_BUFFER_LENGTH 102400


#define LOG_FILE "server_commands.txt"

/* 全量快照目录与命名规则：
 * - 目录：full_persistence/
 * - 文件：full_persistence/full_persistence_<seq>.txt  （seq 单调递增）
 */
#define KVS_FULL_PERSISTENCE_DIR "full_persistence"
#define KVS_FULL_PERSISTENCE_FILE_PREFIX "full_persistence_"
#define KVS_FULL_PERSISTENCE_FILE_SUFFIX ".txt"

/* 兼容旧宏名：如无特殊需要，代码请优先使用上面的 DIR/PREFIX/SUFFIX */



#define LOG_FILE_FULL_PERSISTENCE "full_persistence/full_persistence.txt"

/* 是否启用 mmap 方式加载增量持久化日志：
 *  - 0：关闭，使用原有 fread 逐条读取逻辑
 *  - 1：开启，使用 mmap 一次性映射并顺序解析
 *
 *  注意：你可以在这里把值改成 1 来启用 mmap 加载；
 *       当改回 0 时，会完全回退到原来的 fread 实现。
 */
#define ENABLE_MMAP_REPLAY 1






/* ======================= io_uring 增量 AOF（ENABLE_IO_URING_AOF） ======================= */
#if ENABLE_IO_URING_AOF
/* 初始化 io_uring AOF 子系统，通常在 init_kvengine 中调用 */
int aof_io_uring_init(const char* log_path);
/* 轮询并处理已完成的 AOF I/O 任务，通常在 reactor 主循环中周期性调用 */
void aof_io_uring_poll_completions(void);
/* 提交一条完整 RESP 命令进行异步 AOF 写盘，接口内部会拷贝数据 */
int aof_io_uring_submit(const char* cmd, size_t len);
/* 关闭 io_uring AOF 子系统，在 dest_kvengine 中调用，确保资源释放干净 */
void aof_io_uring_shutdown(void);
#endif

/* ======================= io_uring 全量快照（ENABLE_IO_URING_FULL_SNAPSHOT） ======================= */
#if ENABLE_IO_URING_FULL_SNAPSHOT
int kvs_fp_uring_begin(const char* snapshot_path);
int kvs_fp_uring_begin_fd(int fd);
void kvs_fp_uring_poll_completions(void);
int kvs_fp_uring_submit_append(const char* data, size_t len);
void kvs_fp_uring_wait_all_completions(void);
int kvs_fp_uring_end(void);
#endif

void kvs_filter_protocol(msg_buffer_t* tokens, int count, msg_buffer_t** presponse, msg_buffer_t* cmd_resp);
int kvs_build_response(msg_buffer_t** response_ptr, char* content, int content_len);

/* ============== Redis 标准回复字面量（RESP2） ==============
 * 用于把固定的简单字符串/空 bulk/空数组直接拷给客户端。
 * 配合下方 kvs_build_response_const + KVS_REPLY_CONST 使用，
 * 不走 kvs_build_resp_subString 包装，避免无谓的 $len\r\n...\r\n 计算。
 */
#define REDIS_REPLY_OK          "+OK\r\n"
#define REDIS_REPLY_PONG        "+PONG\r\n"
#define REDIS_REPLY_NIL         "$-1\r\n"
#define REDIS_REPLY_EMPTY_ARRAY "*0\r\n"

/* 直接把已经符合 RESP 协议的字面量原样拷贝到 *response_ptr，
 * 不做任何包装。返回写入字节数（即 literal_len），失败返回 -1。 */
int kvs_build_response_const(msg_buffer_t** response_ptr, const char* literal, int literal_len);

/* 调用方便宏：编译期算长度，杜绝传错长度。
 * 用法：length = KVS_REPLY_CONST(presponse, REDIS_REPLY_OK); */
#define KVS_REPLY_CONST(presp, lit) \
    kvs_build_response_const((presp), (lit), (int)(sizeof(lit) - 1))
int kvs_protocol_Execute(msg_buffer_t* tokens, int count, msg_buffer_t** response);
void flush_buffer_to_file(msg_buffer_t *msg_buffer);
int kvs_protocol_incremental_persistence(char* msg, int length, char** response);
int kvs_protocol_batch_wrapper(char* msg, int *length, char** response);
int load_and_replay_commands();

void *kvs_malloc(size_t size);
void kvs_free(void* ptr);
int kvs_strcmp(const msg_buffer_t *a, const msg_buffer_t *b);
/* 与 kvs_strcmp 规则相同，字节不区分大小写（仅用于命令名） */
int kvs_strcasecmp(const msg_buffer_t *a, const msg_buffer_t *b);
msg_buffer_t* kvs_sub_cmd_copy(const char* string, int length);

int get_sub_string_totalLength(char* string_head);
int get_sub_cmd(char** sub_cmd_head, int* sub_cmd_length);
int get_cmd_subString_count(char** cmd_head);
int get_length_of_cmd(char* cmd_head);



#endif