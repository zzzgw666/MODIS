#ifndef KVS_CONFIG_H
#define KVS_CONFIG_H

#include <stdarg.h>
#include <stdio.h>

/* =============================================================================
 * kvs_config：从 kvstore.conf 加载的运行时配置，集中描述“进程行为”。
 *
 * 解析：kvs_config.c；语法：每行 directive 与参数，'#' 为注释。
 * 与 kvstore.h 中宏的关系：宏是编译期默认；此处是运行期可改镜像，需业务代码改为
 * 读 g_kvs_config 后，文件里的值才会真正覆盖编译期行为。
 * ============================================================================= */

/* loglevel：控制 kvs_log() 打印多少。
 * 级别越高越安静；实现上仅当 (消息级别 >= 配置的 loglevel) 时输出（与 Redis 习惯一致）。 */
typedef enum {
    KVS_LOG_DEBUG = 0,
    KVS_LOG_VERBOSE,
    KVS_LOG_NOTICE,
    KVS_LOG_WARNING,
} kvs_loglevel_t;

/* network_mode：选择 TCP 服务用哪种 I/O 框架跑起来（三种实现互斥选一）。 */
typedef enum {
    KVS_NETWORK_REACTOR = 0,  /* epoll + 非阻塞，reactor.c */
    KVS_NETWORK_PROACTOR = 1, /* io_uring，proactor.c */
    KVS_NETWORK_NTYCO = 2,    /* 协程调度，ntyco.c */
} kvs_network_mode_t;

/* data_structure：KV 数据在内存里挂在哪种索引结构上（影响增删查复杂度与代码路径）。 */
typedef enum {
    KVS_DS_ARRAY = 1,  /* 顺序表 */
    KVS_DS_RBTREE = 2, /* 红黑树 */
    KVS_DS_HASH = 3,   /* 哈希表 */
} kvs_data_structure_t;

/* rep-sync：主从增量同步路径（配置文件指令 rep-sync）。
 * ebpf：沿用原有默认（eBPF/既有路径，不启用下面 TCP 直连转发块）。
 * tcp：主机把已解析命令批量经 TCP 转给从机（reactor/server 中相关代码）。 */
typedef enum {
    KVS_REP_SYNC_EBPF = 0,
    KVS_REP_SYNC_TCP = 1,
} kvs_rep_sync_t;

typedef struct kvs_config {
    /* bind：服务端 listen 绑定的本地 IPv4 地址；决定“从哪些网卡接收连接”。 */
    char bind[64];
    /* port：服务端 listen 的 TCP 端口；客户端连接的目标端口。 */
    int port;

    /* loglevel：全局日志门限，只作用于 kvs_log()，不自动约束 printf。 */
    kvs_loglevel_t loglevel;

    /* appendonly：是否把写命令追加到 AOF 文件（log_file），用于增量持久化/重放。 */
    int appendonly;

    /* aof_async_queue：appendonly 开启时，是否启用后台写线程 + 无锁环异步刷盘（非 io_uring AOF 路径）。
     * 为 no 时每条命令在提交路径上同步 flush_buffer_to_file。 */
    int aof_async_queue;
    /* log_file：AOF 增量日志文件名，写命令追加的目标路径。 */
    char log_file[256];
    /* log_file_full_persistence：全量快照主文件路径，用于启动加载或全量恢复（历史上 LOG_FILE_FULL_PERSISTENCE）。 */
    char log_file_full_persistence[256];

    /* mem_leak_check：是否启用自定义 malloc/free 钩子做泄漏检测（历史上 ENABLE_MEM_LEAK_CHECK）。 */
    int mem_leak_check;
    /* mem_pool：kvs_malloc/kvs_free 是否优先走内存池（历史上 ENABLE_MEM_POOL）。 */
    int mem_pool;
    /* max_message_size：协议层允许的单条命令/消息最大字节数，防止 OOM（历史上 MAX_MESSAGE_SIZE）。 */
    int max_message_size;

    /* max_msg_buffer_length：单条消息拼装或 msg_buffer 的上限（历史上 MAX_MSG_BUFFER_LENGTH）。 */
    int max_msg_buffer_length;

    /* data_structure：KV 引擎使用 array / rbtree / hash 哪一种（历史上 USE_STRUCTURE）。 */
    kvs_data_structure_t data_structure;

    /* network_mode：进程入口选用 reactor / proactor / ntyco 哪套网络主循环（历史上 NETWORK_SELECT）。 */
    kvs_network_mode_t network_mode;

    /* replica_is_master：1=本机为 master，0=本机为 replica（从 replicaof 解析）。 */
    int replica_is_master;
    /* master_host / master_port：当本机为 replica 时，上游主机的地址与端口，用于连接同步、判定等。 */
    char master_host[64];
    int master_port;
    /* replica_announce_ip：主机向从机推送快照时，从机侧对外 IP（历史上 SLAVE_IP，RDMA 等场景的目标地址）。 */
    char replica_announce_ip[64];

    /* rep_sync：主从增量同步方式，见 kvs_rep_sync_t；配置项 rep-sync ebpf|tcp */
    kvs_rep_sync_t rep_sync;

    int recv_chunk;
    /* recv_length：连接默认收发缓冲、分片大小等常用基准（历史上 BUFFER_LENGTH），
     * 用于新缓冲分配初始长度、重置判断等。 */
    int recv_length;
    /* server_raw_echo：仅用于 server.c 的”纯回显模式”（绕过协议解析/业务处理）。 */
    int server_raw_echo;
} kvs_config_t;

extern kvs_config_t g_kvs_config;

int kvs_config_load(const char *path);
void kvs_config_dump(FILE *fp);

void kvs_log(kvs_loglevel_t level, const char *fmt, ...);

static inline int kvs_is_slave(void) {
    return !g_kvs_config.replica_is_master;
}

#endif
