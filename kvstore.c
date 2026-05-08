// #include "server.h"
#include "kvs_log.h"
#include "kvs_rdma_sync.h"
#include "kvstore.h"
#include <assert.h>
#include <limits.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#if KVS_FULL_PERSISTENCE
#include <time.h>
#endif
#if ENABLE_MMAP_REPLAY
/* mmap 版本的增量日志重放需要的头文件，仅在启用宏时参与编译 */
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef USE_JEMALLOC
#include <jemalloc/jemalloc.h>
#endif


#if ENABLE_ARRAY
extern kvs_array_t global_array;
#endif

#if ENABLE_RBTREE
extern kvs_rbtree_t global_rbtree;
#endif

#if ENABLE_HASH
extern kvs_hash_t global_hash;
#endif

/**
 * msg: request message
 * length: length of request message
 * response: need to send
 * @return length of response
 */
static mp_pool_t g_kvs_pool;
static int g_kvs_pool_inited = 0;

/* 懒初始化一次内存池 */
static void kvs_pool_init_once(void) {
    if (!g_kvs_pool_inited) {
        /* 例如 4096 一页，你也可以根据项目需要调 */
        int ret = mp_create(&g_kvs_pool, MP_MAX_ALLOC_FROM_POOL);
        if (ret != 0) {
            /* 这里你可以选择直接 fallback 到 malloc，或者直接报错退出 */
            KVS_LOGW("mem-pool", "mp_create for kvs failed, fallback to malloc");
            g_kvs_pool_inited = -1; // 标记失败
            return;
        }
        g_kvs_pool_inited = 1;
    }
}

void* kvs_malloc(size_t size) {
    /* 内存池开关改为运行时配置 mem-pool（替代 ENABLE_MEM_POOL 宏）。 */
    if (!g_kvs_config.mem_pool) {
        return malloc(size);
    }

    kvs_pool_init_once();

    /* 如果内存池创建失败，就退回到系统 malloc */
    if (g_kvs_pool_inited != 1) {
        return malloc(size);
    }
    return mp_calloc(&g_kvs_pool, size);
}

void kvs_free(void* ptr) {

    if (ptr == NULL)
        return;

    /* 内存池开关改为运行时配置 mem-pool（替代 ENABLE_MEM_POOL 宏）。 */
    if (!g_kvs_config.mem_pool) {
        free(ptr);
        return;
    }

    mp_free_large(&g_kvs_pool, ptr);
}

void destory_msg_buffer(msg_buffer_t* m) {
    if (!m)
        return;
    if (m->msgs)
        kvs_free(m->msgs);
    kvs_free(m);
}

#include <string.h>
// 假设你的自定义长度函数声明（无需实现）
int get_sub_string_totalLength(char* s);

#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/types.h>
#include <unistd.h>

/*
 * SAVE/SYNC 采用 fork 后台落盘后，父进程不再 waitpid。
 * 对 SIGCHLD 置 SIG_IGN：子进程退出时由内核直接回收，不产生僵尸，也无需在应用里轮询 waitpid。
 * （POSIX.1-2001 起允许忽略 SIGCHLD；Linux 上忽略后子进程不会留僵尸。）
 */
static void kvs_install_sigchld_ignore_once(void) {
    static int installed = 0;
    if (installed)
        return;
    installed = 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGCHLD, &sa, NULL);
}

/* 全量快照序号：父进程在 fork 前递增，子进程继承该值（COW）用于命名快照文件 */
static unsigned long g_snapshot_seq = 0;
/* @return 0: fork 成功（父进程立即返回，不跟踪子进程；子进程自行落盘并 _exit）
 *        -1: fork 失败
 */

#ifndef ENABLEFORK
#define ENABLEFORK 0
#endif

static int kvs_snapshot_save_fork_async(void) {
#if ENABLEFORK
    kvs_install_sigchld_ignore_once();
#endif

    g_snapshot_seq++;

#if ENABLEFORK
    {
        pid_t pid = fork();
        if (pid < 0)
            return -1;
        if (pid > 0)
            return 0;
    }
#endif

    int ret = kvs_snapshot_save();
    if (ret != 0) {
#if ENABLEFORK
        _exit(1);
#else
        return -1;
#endif
    }

    char snapshot_path[512];
    int n = snprintf(snapshot_path, sizeof(snapshot_path), "%s.%lu", g_kvs_config.log_file_full_persistence, g_snapshot_seq);
    if (n < 0 || (size_t)n >= sizeof(snapshot_path)) {
#if ENABLEFORK
        _exit(1);
#else
        return -1;
#endif
    }

    ret = rename(snapshot_path, g_kvs_config.log_file_full_persistence);
#if ENABLEFORK
    _exit((ret == 0) ? 0 : 1);
#else
    if (ret != 0) {
        KVS_LOGW_ERRNO("SAVE", "rename snapshot (SAVE)");
        return -1;
    }
    return 0;
#endif
}

/*
 * 主从同步专用 fork：子进程先全量落盘，再通过 RDMA 把快照文件发给从机。
 * 与 kvs_snapshot_save_fork_async 分开，业务 SAVE 指令不走这里。
 * 主机作为 RDMA 客户端，连接到已在 SYNC_RDMA_PORT 监听的从机。
 */

static int kvs_replication_sync_fork(void) {
    kvs_install_sigchld_ignore_once();

    g_snapshot_seq++;

    pid_t pid = fork();
    if (pid < 0)
        return -1;

    if (pid == 0) {
        /* 子进程：Step 1 全量持久化 */
        int ret = kvs_snapshot_save();
        if (ret != 0)
            _exit(1);

        /* 计算本次快照文件路径（与 kvs_snapshot_save 内部命名一致） */
        char snapshot_path[512];
        {
            int n = snprintf(snapshot_path, sizeof(snapshot_path), "%s.%lu", g_kvs_config.log_file_full_persistence, g_snapshot_seq);
            if (n < 0 || (size_t)n >= sizeof(snapshot_path)) {
                _exit(1);
            }
        }

        char rdma_port[16];
        snprintf(rdma_port, sizeof(rdma_port), "%d", g_kvs_config.port);
        ret = kvs_rdma_sync_send(g_kvs_config.replica_announce_ip, rdma_port, snapshot_path);
        if (ret != 0) {
            _exit(1);
        }

        /* Step 3：发送成功后删除本次快照文件（不做全量持久化文件提升） */
        ret = remove(snapshot_path);
        _exit((ret == 0) ? 0 : 1);
    }

    return 0;
}

#if KVS_FULL_PERSISTENCE

long long kvs_wallclock_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
        return 0;
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

int kvs_expire_is_passed(long long expire) {
    if (expire < 0)
        return 0;
    if (expire > 0)
        return kvs_wallclock_ms() >= expire;
    return 0;
}

void kvs_free_kv_val(kv_val_t *v) {
    if (v == NULL)
        return;
    if (v->str)
        destory_msg_buffer(v->str);
    kvs_free(v);
}

#endif /* KVS_FULL_PERSISTENCE */

int kvs_strcmp(const msg_buffer_t* a, const msg_buffer_t* b) {

    if (a == NULL || b == NULL) {
        return -2;
    }

    // 2. 获取自定义长度（此时a/b均非NULL，可安全调用）
    int lengtha = a->mLength;
    int lengthb = b->mLength;

    // 3. 修复类型不匹配：转size_t，适配strncmp的参数要求，同时防御负数
    // 额外防御：如果长度为负，强制设为0，避免越界
    size_t len_a = (lengtha < 0) ? 0 : (size_t)lengtha;
    size_t len_b = (lengthb < 0) ? 0 : (size_t)lengthb;
    size_t compare_len = (len_a <= len_b) ? len_a : len_b;

    // 4. 你的核心比对逻辑（完全保留，不做任何改动）
    // int res = strncmp(a, b, compare_len);
    int res = strncmp(a->msgs, b->msgs, compare_len);
    if (res == 0) {
        if (lengtha < lengthb)
            res = -1;
        else if (lengtha > lengthb)
            res = 1;
        else
            res = 0;
    }

    return res;
}

int kvs_strcasecmp(const msg_buffer_t *a, const msg_buffer_t *b) {
    if (a == NULL || b == NULL || a->msgs == NULL || b->msgs == NULL)
        return -2;
    int lengtha = a->mLength;
    int lengthb = b->mLength;
    size_t len_a = (lengtha < 0) ? 0 : (size_t)lengtha;
    size_t len_b = (lengthb < 0) ? 0 : (size_t)lengthb;
    size_t compare_len = (len_a <= len_b) ? len_a : len_b;
    int res = strncasecmp(a->msgs, b->msgs, compare_len);
    if (res != 0)
        return res;
    if (lengtha < lengthb)
        return -1;
    if (lengtha > lengthb)
        return 1;
    return 0;
}

msg_buffer_t* kvs_sub_cmd_copy(const char* string, int length) {
    if (string == NULL) {
        return NULL;
    }

    // 防护2：长度负数防御，避免kvs_malloc传入负数（转成超大无符号数导致内存溢出）
    if (length <= 0) {
        return NULL;
    }
    msg_buffer_t* res = (msg_buffer_t*)kvs_malloc(sizeof(msg_buffer_t));

    if (!res)
        return NULL;

    res->msgs = (char*)kvs_malloc(length);

    if (!res->msgs) {
        kvs_free(res);
        return NULL;
    }

    res->mLength = length;
    strncpy(res->msgs, string, length);
    return res;
}

// const char* command[] = {"SET",  "GET",  "DEL",  "MOD",  "EXIST",  "SAVE",
//                          "RSET", "RGET", "RDEL", "RMOD", "REXIST", "RSAVE",
//                          "HSET", "HGET", "HDEL", "HMOD", "HEXIST", "HSAVE"};

msg_buffer_t command_table[] = {{"SET", 3}, {"GET", 3}, {"DEL", 3}, {"MOD", 3}, {"EXIST", 5}, {"SAVE", 4}, {"SETEX", 5},
                                {"RSET", 4}, {"RGET", 4}, {"RDEL", 4}, {"RMOD", 4}, {"REXIST", 6}, {"RSAVE", 5}, {"RSETEX", 5},
                                {"HSET", 4}, {"HGET", 4}, {"HDEL", 4}, {"HMOD", 4}, {"HEXIST", 6}, {"HSAVE", 5}, {"HSETEX", 5},
                                {"SYNC", 4}};

enum {

    KVS_CMD_START = 0,
    /* 每种结构 7 条：SET … SETEX */
    KVS_CMD_SET = KVS_CMD_START,
    KVS_CMD_GET,
    KVS_CMD_DEL,
    KVS_CMD_MOD,
    KVS_CMD_EXIST,
    KVS_CMD_SAVE,
    KVS_CMD_SETEX,
    KVS_CMD_RSET,
    KVS_CMD_RGET,
    KVS_CMD_RDEL,
    KVS_CMD_RMOD,
    KVS_CMD_REXIST,
    KVS_CMD_RSAVE,
    KVS_CMD_RSETEX,
    KVS_CMD_HSET,
    KVS_CMD_HGET,
    KVS_CMD_HDEL,
    KVS_CMD_HMOD,
    KVS_CMD_HEXIST,
    KVS_CMD_HSAVE,
    KVS_CMD_HSETEX,

    KVS_CMD_SYNC,
    KVS_CMD_COUNT,
};

// const char* response[] = {

// };

#define KVS_MAX_TOKENS 104857




/* 无符号整数转十进制写入 buf（不写 '\\0'），返回位数 */
static int kvs_u32_to_dec(char* buf, unsigned n) {
    char tmp[16];
    int k = 0;
    do {
        tmp[k++] = (char)('0' + (n % 10u));
        n /= 10u;
    } while (n != 0);
    for (int i = k - 1; i >= 0; i--) {
        *buf++ = tmp[i];
    }
    return k;
}



/* 把普通字符串转换为 RESP Bulk String，返回新分配的 msg_buffer_t */
static msg_buffer_t* kvs_build_resp_subString(char* content, int content_len) {
    // printf("%s\n",content);
    if (content == NULL || content_len <= 0) {
        return NULL;
    }

    char lenbuf[16];
    int lenlen = kvs_u32_to_dec(lenbuf, (unsigned)content_len);

    int total = 1 + lenlen + 2 + content_len + 2; // $<len>\r\n<content>\r\n

    msg_buffer_t* out = (msg_buffer_t*)kvs_malloc(sizeof(msg_buffer_t));
    if (out == NULL) {
        return NULL;
    }
    out->msgs = (char*)kvs_malloc((size_t)total + 1);
    if (out->msgs == NULL) {
        kvs_free(out);
        return NULL;
    }

    int off = 0;
    out->msgs[off++] = '$';
    memcpy(out->msgs + off, lenbuf, (size_t)lenlen);
    off += lenlen;
    out->msgs[off++] = '\r';
    out->msgs[off++] = '\n';
    memcpy(out->msgs + off, content, (size_t)content_len);
    off += content_len;
    out->msgs[off++] = '\r';
    out->msgs[off++] = '\n';
    out->msgs[off] = '\0';
    out->mLength = total;

    return out;
}

//传入一个个的子字符串他转化成以*开头的命令
/**
 *
count: 3
tokens[0] -> {"SET", 3}
tokens[1] -> {"key", 3}
tokens[2] -> {"value", 5}

传出的参数应该是(堆上申请内存并且传出字符串地址)

*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nvalue\r\n



 *
 *
 */

msg_buffer_t* kvs_build_resp_cmd(msg_buffer_t* tokens, int count) {
    if (tokens == NULL || count <= 0) {
        return NULL;
    }

    char countbuf[32];
    int countlen = snprintf(countbuf, sizeof(countbuf), "%d", count);
    if (countlen <= 0 || countlen >= (int)sizeof(countbuf)) {
        return NULL;
    }

    /* 先计算总长度：*<count>\r\n + N * ($<len>\r\n<arg>\r\n) */
    size_t total = (size_t)(1 + countlen + 2);
    for (int i = 0; i < count; i++) {
        if (tokens[i].msgs == NULL || tokens[i].mLength <= 0) {
            return NULL;
        }

        char lenbuf[32];
        int arglen = tokens[i].mLength;
        int lenlen = snprintf(lenbuf, sizeof(lenbuf), "%d", arglen);
        if (lenlen <= 0 || lenlen >= (int)sizeof(lenbuf)) {
            return NULL;
        }
        total += (size_t)(1 + lenlen + 2 + arglen + 2);
    }

    msg_buffer_t* out = (msg_buffer_t*)kvs_malloc(sizeof(msg_buffer_t));
    if (out == NULL) {
        return NULL;
    }
    out->msgs = (char*)kvs_malloc(total + 1);
    if (out->msgs == NULL) {
        kvs_free(out);
        return NULL;
    }
    out->mLength = (int)total;

    size_t off = 0;
    out->msgs[off++] = '*';
    memcpy(out->msgs + off, countbuf, (size_t)countlen);
    off += (size_t)countlen;
    out->msgs[off++] = '\r';
    out->msgs[off++] = '\n';

    for (int i = 0; i < count; i++) {
        int arglen = tokens[i].mLength;
        char lenbuf[32];
        int lenlen = snprintf(lenbuf, sizeof(lenbuf), "%d", arglen);
        if (lenlen <= 0 || lenlen >= (int)sizeof(lenbuf)) {
            destory_msg_buffer(out);
            return NULL;
        }

        out->msgs[off++] = '$';
        memcpy(out->msgs + off, lenbuf, (size_t)lenlen);
        off += (size_t)lenlen;
        out->msgs[off++] = '\r';
        out->msgs[off++] = '\n';
        memcpy(out->msgs + off, tokens[i].msgs, (size_t)arglen);
        off += (size_t)arglen;
        out->msgs[off++] = '\r';
        out->msgs[off++] = '\n';
    }

    /* 保证 C 字符串形式，方便调试；写盘使用 mLength */
    out->msgs[off] = '\0';
    return out;
}

static void aof_async_submit(msg_buffer_t* m);

void kvs_filter_protocol(msg_buffer_t* tokens, int count, msg_buffer_t** presponse, msg_buffer_t* cmd_resp) {

    int need_persist = 0;
    msg_buffer_t* cmd_resp_aof = NULL;

    /*
     * AOF：复用 server 侧已解析的整条 RESP（cmd_resp->msgs 指向 '*'，mLength 含末尾 '\n'）。
     * cmd_resp 为空或区间无效时跳过拷贝（禁止解引用 NULL）。
     */
    if (g_kvs_config.appendonly && cmd_resp != NULL && cmd_resp->msgs != NULL && cmd_resp->mLength > 0) {
        if (!kvs_strcasecmp(&tokens[0], &command_table[0]) || !kvs_strcasecmp(&tokens[0], &command_table[2]) || !kvs_strcasecmp(&tokens[0], &command_table[3]) || !kvs_strcasecmp(&tokens[0], &command_table[6])) {
            cmd_resp_aof = kvs_sub_cmd_copy(cmd_resp->msgs, cmd_resp->mLength);
            if (cmd_resp_aof != NULL) {
                need_persist = 1;
            }
        }
    }

    //执行命令
    int ret = kvs_protocol_Execute(tokens, count, presponse);
    //如果执行失败那就算了不去持久化落盘了
    if (ret < 0)
        need_persist = 0;

    //如果执行成功且是 SET / DEL / MOD / SETEX 这类写命令就直接执行增量持久化
    if (need_persist && cmd_resp_aof != NULL && g_kvs_config.appendonly) {
        aof_async_submit(cmd_resp_aof);
        cmd_resp_aof = NULL;
    }

    if (cmd_resp_aof != NULL)
        destory_msg_buffer(cmd_resp_aof);
    return;
}



int kvs_build_response(msg_buffer_t** response_ptr, char* content, int content_len) {

    if (content == NULL || content_len <= 0 || response_ptr == NULL) {
        return 0;
    }

    *response_ptr = kvs_build_resp_subString(content, content_len);
    if (*response_ptr == NULL) {
        return -1;
    }

    return (*response_ptr)->mLength;
}

/*
 * 直接拷贝 RESP 字面量（如 "+OK\r\n"、"$-1\r\n"）到 *response_ptr，
 * 不再走 kvs_build_resp_subString 的 $len\r\n... 包装。
 * 注意：literal 必须本身就是合法 RESP 协议片段，调用方负责传入正确的字面量。
 */
int kvs_build_response_const(msg_buffer_t** response_ptr, const char* literal, int literal_len) {
    if (response_ptr == NULL || literal == NULL || literal_len <= 0) {
        return 0;
    }

    msg_buffer_t* out = (msg_buffer_t*)kvs_malloc(sizeof(msg_buffer_t));
    if (out == NULL) {
        return -1;
    }
    out->msgs = (char*)kvs_malloc((size_t)literal_len + 1);
    if (out->msgs == NULL) {
        kvs_free(out);
        return -1;
    }
    memcpy(out->msgs, literal, (size_t)literal_len);
    out->msgs[literal_len] = '\0';
    out->mLength = literal_len;

    *response_ptr = out;
    return literal_len;
}
// int kvs_build_response(msg_buffer_t** response_ptr, char* content, int content_len) {

//     if (content == NULL || content_len <= 0 || response_ptr == NULL) {
//         return 0;
//     }

//     *response_ptr = kvs_build_resp_subString(content, content_len);
//     if (*response_ptr == NULL) {
//         return -1;
//     }

//     return (*response_ptr)->mLength;
// }




static int kvs_build_resp3_hello(msg_buffer_t** response_ptr) {
    if (response_ptr == NULL) return -1;

    /*
     * RESP3 HELLO reply should be a map.
     * Minimal set to satisfy common clients (e.g. go-redis) during handshake.
     *
     * %7
     * +server +redis
     * +version +0.0.0
     * +proto :3
     * +id :1
     * +mode +standalone
     * +role +master
     */
    static const char hello_map[] =
        "%6\r\n"
        "+server\r\n+redis\r\n"
        "+version\r\n+0.0.0\r\n"
        "+proto\r\n:3\r\n"
        "+id\r\n:1\r\n"
        "+mode\r\n+standalone\r\n"
        "+role\r\n+master\r\n";

    const int len = (int)(sizeof(hello_map) - 1);
    msg_buffer_t* out = (msg_buffer_t*)kvs_malloc(sizeof(msg_buffer_t));
    if (out == NULL) return -1;
    out->msgs = (char*)kvs_malloc((size_t)len + 1);
    if (out->msgs == NULL) {
        kvs_free(out);
        return -1;
    }
    memcpy(out->msgs, hello_map, (size_t)len);
    out->msgs[len] = '\0';
    out->mLength = len;
    *response_ptr = out;
    return len;
}






/* SETEX / RSETEX / HSETEX：tokens[1]=key, tokens[2]=TTL（秒，与 Redis SETEX 一致）, tokens[3]=value */
static int kvs_parse_setex_ttl_seconds(const msg_buffer_t *tok, int *out_ms) {
    if (tok == NULL || tok->msgs == NULL || tok->mLength <= 0 || out_ms == NULL)
        return -1;
    char buf[64];
    if (tok->mLength >= (int)sizeof(buf))
        return -1;
    memcpy(buf, tok->msgs, (size_t)tok->mLength);
    buf[tok->mLength] = '\0';
    char *endp = NULL;
    long long sec = strtoll(buf, &endp, 10);
    if (endp == buf || *endp != '\0' || sec < 0)
        return -1;
    /* 乘 1000 后须仍能放入 int，供 kvs_*_set 的 set_expire 使用 */
    const long long max_sec = (long long)INT_MAX / 1000LL;
    if (sec > max_sec)
        return -1;
    *out_ms = (int)(sec * 1000LL);
    return 0;
}

/********************************************************************************************************* */
int kvs_protocol_Execute(msg_buffer_t* tokens, int count, msg_buffer_t** presponse) {
    /* tokens 指向连续 msg_buffer_t；msgs 可指向复用读缓冲，业务层/存储层在落表时自行深拷贝 */

    // printf("count: %d\n", count);
    // for (int i = 0; i < count; i++) {
    //     printf("**********************************************\n");
    //     printf("token:[%d]:\n[%s]\n", i, tokens[i]->msgs);
    //     printf("**********************************************\n");
    // }
    if (tokens == NULL || count == 0)
        return -1;

    int cmd = -1;
    for (int i = KVS_CMD_SET; i <= KVS_CMD_SETEX; i++) {

        if (kvs_strcasecmp(&tokens[0], &command_table[i]) == 0) {
            /* 根据配置选择命令表偏移，替代 USE_STRUCTURE 宏编译期切换 */
            int offset = 0;
            switch (g_kvs_config.data_structure) {
                case KVS_DS_ARRAY:
                    offset = 0;
                    break;
                case KVS_DS_RBTREE:
                    offset = 7;
                    break;
                case KVS_DS_HASH:
                    offset = 14;
                    break;
                default:
                    offset = 0;
                    break;
            }
            cmd = i + offset;
            break;
        }
    }

    /* 全局命令（不依赖数据结构，固定索引匹配） */
    if (cmd == -1 && kvs_strcasecmp(&tokens[0], &command_table[KVS_CMD_SYNC]) == 0) {
        cmd = KVS_CMD_SYNC;
    }

    // printf("cmd: %d\n", cmd);

    // printf("cmd: %d, KVS_CMD_START: %d, KVS_CMD_SET: %d\n",cmd, KVS_CMD_START, KVS_CMD_SET);
    int length = -1; // 这里的 length 最终代表回发的 wlength (含头)
    int ret = 0;


    msg_buffer_t* key = (count > 1) ? &tokens[1] : NULL;
    msg_buffer_t* value = (count > 2) ? &tokens[2] : NULL;

    switch (cmd) {

#if ENABLE_ARRAY
        case KVS_CMD_SET:

            ret = kvs_array_set(&global_array, key, value, -1);
            if (ret < 0) {
                length = kvs_build_response(presponse, "ERROR", 5);
            } else if (ret == 0) {
                length = KVS_REPLY_CONST(presponse, REDIS_REPLY_OK);
            } else {
                length = kvs_build_response(presponse, "EXIST", 5);
            }
            break;

        case KVS_CMD_GET: {
            msg_buffer_t* result = kvs_array_get(&global_array, key);
            if (result == NULL) {
                length = KVS_REPLY_CONST(presponse, REDIS_REPLY_NIL);
            } else {
                length = kvs_build_response(presponse, result->msgs, result->mLength);
            }
            break;
        }

        case KVS_CMD_DEL:
            ret = kvs_array_del(&global_array, key);
            if (ret < 0) {
                length = kvs_build_response(presponse, "DEL ERROR", 9);
            } else if (ret == 0) {
                length = kvs_build_response(presponse, "DEL OK", 6);
            } else {
                length = kvs_build_response(presponse, "DEL NO EXIST", 12);
            }
            break;

        case KVS_CMD_MOD:
            ret = kvs_array_mod(&global_array, key, value);
            if (ret < 0) {
                length = kvs_build_response(presponse, "ERROR", 5);
            } else if (ret == 0) {
                length = KVS_REPLY_CONST(presponse, REDIS_REPLY_OK);
            } else {
                length = kvs_build_response(presponse, "NO EXIST", 8);
            }
            break;

        case KVS_CMD_SETEX: {
            if (count < 4 || key == NULL) {
                length = kvs_build_response(presponse, "ERROR", 5);
                break;
            }
            int ttl_ms = 0;
            if (kvs_parse_setex_ttl_seconds(&tokens[2], &ttl_ms) != 0) {
                length = kvs_build_response(presponse, "ERROR", 5);
                break;
            }
            msg_buffer_t *val_ex = &tokens[3];
            ret = kvs_array_set(&global_array, key, val_ex, ttl_ms);
            if (ret < 0)
                length = kvs_build_response(presponse, "ERROR", 5);
            else if (ret == 0)
                length = KVS_REPLY_CONST(presponse, REDIS_REPLY_OK);
            else
                length = kvs_build_response(presponse, "EXIST", 5);
            break;
        }

        case KVS_CMD_EXIST:
            /* EXIST：只读比较 key；tokens 片段仍在 recv 缓冲内，由外层 memmove/清零处理 */
            ret = kvs_array_exsit(&global_array, key);
            if (ret == 0) {
                length = kvs_build_response(presponse, "EXIST", 5);
            } else {
                length = kvs_build_response(presponse, "NO EXIST", 8);
            }
            break;

#if KVS_FULL_PERSISTENCE
        case KVS_CMD_SAVE:
            ret = kvs_snapshot_save_fork_async();
            if (ret < 0) {
                length = kvs_build_response(presponse, "ERROR", 5);
            } else {
                length = kvs_build_response(presponse, "SAVE STARTED", 12);
            }
            break;
#endif
#endif

#if ENABLE_RBTREE
        case KVS_CMD_RSET:

            ret = kvs_rbtree_set(&global_rbtree, key, value, -1);
            if (ret < 0) {
                length = kvs_build_response(presponse, "ERROR", 5);
            } else if (ret == 0) {
                length = KVS_REPLY_CONST(presponse, REDIS_REPLY_OK);
            } else {
                length = kvs_build_response(presponse, "EXIST", 5);
            }
            break;

        case KVS_CMD_RGET: {

            msg_buffer_t* result = kvs_rbtree_get(&global_rbtree, key);
            if (result == NULL) {
                length = KVS_REPLY_CONST(presponse, REDIS_REPLY_NIL);
            } else {

                length = kvs_build_response(presponse, result->msgs, result->mLength);
            }
            break;
        }

        case KVS_CMD_RDEL:

            ret = kvs_rbtree_del(&global_rbtree, key);
            if (ret < 0)
                length = kvs_build_response(presponse, "DEL ERROR", 9);
            else if (ret == 0) {
                length = kvs_build_response(presponse, "DEL OK", 6);
            }

            else
                length = kvs_build_response(presponse, "DEL NO EXIST", 12);
            break;

        case KVS_CMD_RMOD:
            ret = kvs_rbtree_mod(&global_rbtree, key, value);
            if (ret < 0)
                length = kvs_build_response(presponse, "ERROR", 5);
            else if (ret == 0)
                length = KVS_REPLY_CONST(presponse, REDIS_REPLY_OK);
            else
                length = kvs_build_response(presponse, "NO EXIST", 8);
            break;

        case KVS_CMD_RSETEX: {
            if (count < 4 || key == NULL) {
                length = kvs_build_response(presponse, "ERROR", 5);
                break;
            }
            int ttl_ms_r = 0;
            if (kvs_parse_setex_ttl_seconds(&tokens[2], &ttl_ms_r) != 0) {
                length = kvs_build_response(presponse, "ERROR", 5);
                break;
            }
            msg_buffer_t *val_rx = &tokens[3];
            ret = kvs_rbtree_set(&global_rbtree, key, val_rx, ttl_ms_r);
            if (ret < 0)
                length = kvs_build_response(presponse, "ERROR", 5);
            else if (ret == 0)
                length = KVS_REPLY_CONST(presponse, REDIS_REPLY_OK);
            else
                length = kvs_build_response(presponse, "EXIST", 5);
            break;
        }

        case KVS_CMD_REXIST:

            ret = kvs_rbtree_exsit(&global_rbtree, key);
            if (ret == 0)
                length = kvs_build_response(presponse, "EXIST", 5);
            else
                length = kvs_build_response(presponse, "NO EXIST", 8);
            break;

#if KVS_FULL_PERSISTENCE
        case KVS_CMD_RSAVE:
            ret = kvs_snapshot_save_fork_async();
            if (ret < 0) {
                length = kvs_build_response(presponse, "ERROR", 5);
            } else {
                length = kvs_build_response(presponse, "RSAVE STARTED", 13);
            }
            break;
#endif
#endif

#if ENABLE_HASH
        case KVS_CMD_HSET:
  
            ret = kvs_hash_set(&global_hash, key, value, -1);
            if (ret < 0)
                length = kvs_build_response(presponse, "ERROR", 5);
            else if (ret == 0)
                length = KVS_REPLY_CONST(presponse, REDIS_REPLY_OK);
            else
                length = kvs_build_response(presponse, "EXIST", 5);
            break;

        case KVS_CMD_HGET: {
            if (key == NULL) {
                length = kvs_build_response(presponse, "ERROR", 5);
                break;
            }
            msg_buffer_t* result = kvs_hash_get(&global_hash, key);
            if (result == NULL)
                length = KVS_REPLY_CONST(presponse, REDIS_REPLY_NIL);
            else
                length = kvs_build_response(presponse, result->msgs, result->mLength);
            break;
        }

        case KVS_CMD_HDEL:
            if (key == NULL) {
                length = kvs_build_response(presponse, "DEL ERROR", 9);
                break;
            }
            ret = kvs_hash_del(&global_hash, key);
            if (ret < 0)
                length = kvs_build_response(presponse, "DEL ERROR", 9);
            else if (ret == 0)
                length = kvs_build_response(presponse, "DEL OK", 6);
            else
                length = kvs_build_response(presponse, "DEL NO EXIST", 12);
            break;

        case KVS_CMD_HMOD:
            if (key == NULL || value == NULL) {
                length = kvs_build_response(presponse, "ERROR", 5);
                break;
            }
            ret = kvs_hash_mod(&global_hash, key, value);
            if (ret < 0)
                length = kvs_build_response(presponse, "ERROR", 5);
            else if (ret == 0)
                length = KVS_REPLY_CONST(presponse, REDIS_REPLY_OK);
            else
                length = kvs_build_response(presponse, "NO EXIST", 8);
            break;

        case KVS_CMD_HSETEX: {
            if (count < 4 || key == NULL) {
                length = kvs_build_response(presponse, "ERROR", 5);
                break;
            }
            int ttl_ms_h = 0;
            if (kvs_parse_setex_ttl_seconds(&tokens[2], &ttl_ms_h) != 0) {
                length = kvs_build_response(presponse, "ERROR", 5);
                break;
            }
            msg_buffer_t *val_hx = &tokens[3];
            ret = kvs_hash_set(&global_hash, key, val_hx, ttl_ms_h);
            if (ret < 0)
                length = kvs_build_response(presponse, "ERROR", 5);
            else if (ret == 0)
                length = KVS_REPLY_CONST(presponse, REDIS_REPLY_OK);
            else
                length = kvs_build_response(presponse, "EXIST", 5);
            break;
        }

        case KVS_CMD_HEXIST:
            if (key == NULL) {
                length = kvs_build_response(presponse, "NO EXIST", 8);
                break;
            }
            ret = kvs_hash_exist(&global_hash, key);
            if (ret == 0)
                length = kvs_build_response(presponse, "EXIST", 5);
            else
                length = kvs_build_response(presponse, "NO EXIST", 8);
            break;

#if KVS_FULL_PERSISTENCE
        case KVS_CMD_HSAVE:
            ret = kvs_snapshot_save_fork_async();
            if (ret < 0) {
                length = kvs_build_response(presponse, "ERROR", 5);
            } else {
                length = kvs_build_response(presponse, "HSAVE STARTED", 13);
            }
            break;
#endif

#endif

        case KVS_CMD_SYNC:
            ret = kvs_replication_sync_fork();
            if (ret < 0) {
                length = kvs_build_response(presponse, "ERROR", 5);
            } else {
                length = kvs_build_response(presponse, "SYNC STARTED", 12);
            }
            break;

        default:

            // 兼容 Redis 连接握手命令：HELLO ...（暂不做认证，直接放过）
            // 例如：*5 $5 hello $1 3 $4 auth $7 default $6 123456
            if (count >= 1 && &tokens[0] && tokens[0].msgs) {
                char* cmd0 = tokens[0].msgs;
                int cmd0_len = tokens[0].mLength; // tokens[i]->msgs 已是纯文本
                if (cmd0_len == 5 && (cmd0[0] == 'h' || cmd0[0] == 'H') && (cmd0[1] == 'e' || cmd0[1] == 'E') && (cmd0[2] == 'l' || cmd0[2] == 'L') && (cmd0[3] == 'l' || cmd0[3] == 'L') && (cmd0[4] == 'o' || cmd0[4] == 'O')) {
                    /*
                     * go-redis 会用 HELLO 3 协商 RESP3，并期待 map reply。
                     * 这里直接回一个最小 RESP3 map，让客户端握手通过。
                     */
                    length = kvs_build_resp3_hello(presponse);
                    break;
                }
            }

            // count >= 3, tokens[0] / tokens[1] / tokens[2] 长得就是：
            // tokens[0] -> "$6\r\nCONFIG\r\n"
            // tokens[1] -> "$3\r\nGET\r\n"
            // tokens[2] -> "$4\r\nsave\r\n" 或 "$10\r\nappendonly\r\n"

            if (count >= 3 && tokens[0].msgs && tokens[1].msgs && tokens[2].msgs) {
                // 拿出第一个元素，看是不是 CONFIG
                char* cmd = tokens[0].msgs;
                int cmd_len = tokens[0].mLength; // tokens[i]->msgs 已是纯文本
                if (cmd_len == 6 && strncmp(cmd, "CONFIG", 6) == 0) {

                    // 第二个元素，看是不是 GET
                    char* sub = tokens[1].msgs;
                    int sub_len = tokens[1].mLength;
                    if (sub_len == 3 && strncmp(sub, "GET", 3) == 0) {

                        // 第三个元素，就是你要比对的 "save" / "appendonly"
                        char* key = tokens[2].msgs;
                        int key_len = tokens[2].mLength;

                        // 直接回 key 文本，kvs_build_response 内部统一包装成 RESP
                        char buf[256];
                        int n = snprintf(buf, sizeof(buf), "%.*s", key_len, key);
                        length = kvs_build_response(presponse, buf, n);
                        break;
                    }

                    // 不是 GET 的 CONFIG，统一回 "0"
                    length = kvs_build_response(presponse, "0", 1);
                    break;
                }
            }

            // 其他未知命令：返回普通文本，由 kvs_build_response 统一包装
            length = kvs_build_response(presponse, "-ERR unknown command", 20);

            break;
    }

    return length; // 返回包含 4 字节头的总长度
}
/********************************************************************************************************* */

/* 增量 AOF：SPSC 无锁环队 + 单写线程长驻 fopen ab，热路径只入队 */
#define AOF_Q_CAP 8192u
static msg_buffer_t* g_aof_q[AOF_Q_CAP];
static _Atomic size_t g_aof_q_head;
static _Atomic size_t g_aof_q_tail;
static _Atomic int g_aof_writer_stop;
static pthread_t g_aof_writer_td;
static int g_aof_writer_join_needed;

static void aof_q_enqueue(msg_buffer_t* m) {
    const size_t mask = AOF_Q_CAP - 1u;
    for (;;) {
        size_t t = atomic_load_explicit(&g_aof_q_tail, memory_order_relaxed);
        size_t h = atomic_load_explicit(&g_aof_q_head, memory_order_acquire);
        if (t - h >= AOF_Q_CAP) {
            sched_yield();
            continue;
        }
        g_aof_q[t & mask] = m;
        atomic_store_explicit(&g_aof_q_tail, t + 1u, memory_order_release);
        return;
    }
}

static void* aof_writer_thread(void* arg) {
    (void)arg;
#if !ENABLE_IO_URING_AOF
    FILE* fp = fopen(g_kvs_config.log_file, "ab");
    if (fp == NULL) {
        KVS_LOGW_ERRNO("AOF", "异步写盘线程打开日志失败");
        return NULL;
    }
#endif
    const size_t mask = AOF_Q_CAP - 1u;
    for (;;) {
        size_t h = atomic_load_explicit(&g_aof_q_head, memory_order_relaxed);
        size_t t = atomic_load_explicit(&g_aof_q_tail, memory_order_acquire);
        if (h == t) {
            if (atomic_load_explicit(&g_aof_writer_stop, memory_order_acquire)) {
                break;
            }
#if ENABLE_IO_URING_AOF
            aof_io_uring_poll_completions();
#endif
            sched_yield();
            continue;
        }
        msg_buffer_t* m = g_aof_q[h & mask];
        atomic_store_explicit(&g_aof_q_head, h + 1u, memory_order_release);
        if (m != NULL && m->msgs != NULL && m->mLength > 0) {
#if ENABLE_IO_URING_AOF
            (void)aof_io_uring_submit(m->msgs, (size_t)m->mLength);
#else
            fwrite(m->msgs, 1, (size_t)m->mLength, fp);
            /* 全缓冲 FILE*：不 fflush 则数据停在用户态缓冲，其它进程/编辑器打开文件仍为空 */
            if (fflush(fp) != 0) {
                KVS_LOGW_ERRNO("AOF", "AOF 异步 fflush 失败");
            }
#endif
        }
        destory_msg_buffer(m);
    }
#if !ENABLE_IO_URING_AOF
    fclose(fp);
#else
    aof_io_uring_poll_completions();
#endif
    return NULL;
}

// static void* aof_writer_thread(void* arg) {
//     (void)arg;
//     FILE* fp = fopen(g_kvs_config.log_file, "ab");
//     if (fp == NULL) {
//         KVS_LOGW_ERRNO("AOF", "异步写盘线程打开日志失败");
//         return NULL;
//     }
//     const size_t mask = AOF_Q_CAP - 1u;
//     for (;;) {
//         size_t h = atomic_load_explicit(&g_aof_q_head, memory_order_relaxed);
//         size_t t = atomic_load_explicit(&g_aof_q_tail, memory_order_acquire);
//         if (h == t) {
//             if (atomic_load_explicit(&g_aof_writer_stop, memory_order_acquire)) {
//                 break;
//             }
//             sched_yield();
//             continue;
//         }
//         msg_buffer_t* m = g_aof_q[h & mask];
//         atomic_store_explicit(&g_aof_q_head, h + 1u, memory_order_release);
//         if (m != NULL && m->msgs != NULL && m->mLength > 0)
//             fwrite(m->msgs, 1, (size_t)m->mLength, fp);
//         destory_msg_buffer(m);
//     }
//     fclose(fp);
//     return NULL;
// }

static void aof_writer_start(void) {
    if (!g_kvs_config.appendonly || !g_kvs_config.aof_async_queue || g_aof_writer_join_needed)
        return;
    atomic_store(&g_aof_q_head, 0);
    atomic_store(&g_aof_q_tail, 0);
    atomic_store(&g_aof_writer_stop, 0);
    if (pthread_create(&g_aof_writer_td, NULL, aof_writer_thread, NULL) != 0) {
        KVS_LOGW_ERRNO("AOF", "异步写盘线程创建失败，将退回同步 fwrite");
        return;
    }
    g_aof_writer_join_needed = 1;
}

static void aof_writer_stop_join(void) {
    if (!g_aof_writer_join_needed)
        return;
    atomic_store(&g_aof_writer_stop, 1);
    pthread_join(g_aof_writer_td, NULL);
    g_aof_writer_join_needed = 0;
}

/* 接管 msg 所有权：成功入队后由写线程 destory；否则在此同步写并释放 */
static void aof_async_submit(msg_buffer_t* m) {
    if (m == NULL)
        return;
    if (!g_aof_writer_join_needed) {
        flush_buffer_to_file(m);
        destory_msg_buffer(m);
        return;
    }
    aof_q_enqueue(m);
}

/* fclose/fflush 之后调用：把已进入内核的文件数据刷到磁盘 */
static void kvs_fsync_file(const char* path) {
    if (path == NULL || path[0] == '\0') {
        return;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        KVS_LOGW_ERRNO("AOF", "AOF 刷盘 open 失败");
        return;
    }
    if (fsync(fd) != 0) {
        KVS_LOGW_ERRNO("AOF", "AOF fsync 失败");
    }
    close(fd);
}

void flush_buffer_to_file(msg_buffer_t* msg) {
    if (msg == NULL || msg->msgs == NULL || msg->mLength <= 0) {
        return;
    }

#if ENABLE_IO_URING_AOF
    (void)aof_io_uring_submit(msg->msgs, (size_t)msg->mLength);
#else
    // FILE* file = fopen(LOG_FILE, "ab");
    FILE* file = fopen(g_kvs_config.log_file, "ab");
    if (file == NULL) {
        KVS_LOGW_ERRNO("AOF", "AOF 刷盘时打开文件失败");
        return;
    }

    size_t n = fwrite(msg->msgs, 1, (size_t)msg->mLength, file);
    (void)n;
    fclose(file);
    // kvs_fsync_file(g_kvs_config.log_file);
#endif
}

#if KVS_FULL_PERSISTENCE

size_t kvs_snapshot_kv_record_len(int klen, int vlen) {
    size_t k_digits = 1;
    for (int t = klen; t >= 10; t /= 10) {
        k_digits++;
    }
    size_t v_digits = 1;
    for (int t = vlen; t >= 10; t /= 10) {
        v_digits++;
    }
    return k_digits + 1 + (size_t)klen + 1 + v_digits + 1 + (size_t)vlen + 1;
}

int kvs_snapshot_encode_kv_record(msg_buffer_t* key, msg_buffer_t* value, char* buf, size_t cap) {
    if (!key || !value || key->mLength <= 0 || value->mLength <= 0) {
        return -1;
    }
    int klen = key->mLength;
    int vlen = value->mLength;
    size_t need = kvs_snapshot_kv_record_len(klen, vlen);
    if (cap < need) {
        return -1;
    }
    char* p = buf;
    size_t rem = cap;
    int n1 = snprintf(p, rem, "%d\n", klen);
    if (n1 < 0 || (size_t)n1 >= rem) {
        return -1;
    }
    p += n1;
    rem -= (size_t)n1;
    memcpy(p, key->msgs, (size_t)klen);
    p += klen;
    rem -= (size_t)klen;
    *p++ = '\n';
    rem--;
    int n2 = snprintf(p, rem, "%d\n", vlen);
    if (n2 < 0 || (size_t)n2 >= rem) {
        return -1;
    }
    p += n2;
    rem -= (size_t)n2;
    memcpy(p, value->msgs, (size_t)vlen);
    p += vlen;
    rem -= (size_t)vlen;
    *p++ = '\n';
    (void)rem;
    return (int)(p - buf);
}

int kvs_snapshot_write_kv_record(FILE* file, msg_buffer_t* key, msg_buffer_t* value) {
    if (!file || !key || !value || key->mLength <= 0 || value->mLength <= 0) {
        return 0;
    }
    if (fprintf(file, "%d\n", key->mLength) < 0) {
        return -1;
    }
    if (fwrite(key->msgs, 1, (size_t)key->mLength, file) != (size_t)key->mLength) {
        return -1;
    }
    if (fputc('\n', file) == EOF) {
        return -1;
    }
    if (fprintf(file, "%d\n", value->mLength) < 0) {
        return -1;
    }
    if (fwrite(value->msgs, 1, (size_t)value->mLength, file) != (size_t)value->mLength) {
        return -1;
    }
    if (fputc('\n', file) == EOF) {
        return -1;
    }
    return 0;
}

#if ENABLE_IO_URING_FULL_SNAPSHOT
int kvs_snapshot_append_one_kv_fp_uring(msg_buffer_t* key, msg_buffer_t* value) {
    if (!key || !value || key->mLength <= 0 || value->mLength <= 0) {
        return 0;
    }
    size_t total = kvs_snapshot_kv_record_len(key->mLength, value->mLength);
    char* buf = (char*)kvs_malloc(total);
    if (buf == NULL) {
        return -1;
    }
    int n = kvs_snapshot_encode_kv_record(key, value, buf, total);
    if (n < 0) {
        kvs_free(buf);
        return -1;
    }
    int r = kvs_fp_uring_submit_append(buf, (size_t)n);
    kvs_free(buf);
    return r;
}
#endif /* ENABLE_IO_URING_AOF */

int kvs_snapshot_save() {
    /* 每次 SAVE 写不同文件：full_persistence.txt.<seq>，避免并发写同一文件导致内容交错 */
    char snapshot_path[512];
    {
        int n = snprintf(snapshot_path, sizeof(snapshot_path), "%s.%lu", g_kvs_config.log_file_full_persistence, g_snapshot_seq);
        if (n < 0 || (size_t)n >= sizeof(snapshot_path)) {
            return -1;
        }
    }

    /*
     * 边遍历边写，不再 collect 成链表。格式每行：
     * key_len\n <key>\n value_len\n <value>\n
     */

    FILE* file = fopen(snapshot_path, "wb");
    if (file == NULL) {
        return -1;
    }

#if ENABLE_IO_URING_FULL_SNAPSHOT
    if (kvs_fp_uring_begin(snapshot_path) != 0) {
        fclose(file);
        return -1;
    }
#endif

    int wr = 0;
    switch (g_kvs_config.data_structure) {
        case KVS_DS_RBTREE:
            wr = kvs_rbtree_write_snapshot_to_file(&global_rbtree, file);
            break;
        case KVS_DS_ARRAY:
            wr = kvs_array_write_snapshot_to_file(&global_array, file);
            break;
        case KVS_DS_HASH:
            wr = kvs_hash_write_snapshot_to_file(&global_hash, file);
            break;
        default:
            wr = kvs_rbtree_write_snapshot_to_file(&global_rbtree, file);
            break;
    }

    fclose(file);

#if ENABLE_IO_URING_FULL_SNAPSHOT
    if (wr != 0) {
        (void)kvs_fp_uring_end();
        return -1;
    }
    return kvs_fp_uring_end();
#else
    return wr;
#endif
}

#endif /* KVS_FULL_PERSISTENCE */

int load_and_replay_commands() {

    KVS_LOGI("Loader", "开始加载增量持久化日志文件：'%s'", g_kvs_config.log_file);
    int fd = open(g_kvs_config.log_file, O_RDONLY);
    if (fd < 0) {
        KVS_LOGI("Loader", "日志文件 '%s' 不存在或无法打开，作为新服务启动。", g_kvs_config.log_file);
        return 0;
    }

    struct stat st;
    if (fstat(fd, &st) < 0) {
        KVS_LOGE_ERRNO("Loader", "获取日志文件大小失败");
        close(fd);
        return -1;
    }

    if (st.st_size == 0) {
        KVS_LOGI("Loader", "日志文件 '%s' 为空，跳过重放。", g_kvs_config.log_file);
        close(fd);
        return 0;
    }

    size_t file_size = (size_t)st.st_size;
    void* map_base = mmap(NULL, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map_base == MAP_FAILED) {
        KVS_LOGE_ERRNO("Loader", "mmap 日志文件失败");
        close(fd);
        return -1;
    }

    KVS_LOGI("Loader", "mmap 加载增量日志（大小 %zu 字节），开始重放...", file_size);

    char* cursor = (char*)map_base;
    char* end = cursor + file_size;
    int count = 0;
    msg_buffer_t* tokens[10];

    for (int i = 0; i < 10; i++) {
        tokens[i] = NULL;
    }

    while (cursor < end) {
        //跳过*
        cursor++;
        int cmd_count = 0;
        while (*cursor >= '0' && *cursor <= '9') {
            cmd_count = cmd_count * 10 + (*cursor - '0');
            cursor++;
        }
        //跳过\n(此时已经在\r上了)
        cursor += 2;

        int exec_count = cmd_count;
        if (exec_count > 10)
            exec_count = 10; // 防止 tokens[10] 越界

        for (int i = 0; i < exec_count; i++) {
            //跳过$
            cursor++;
            int length = 0;
            while (*cursor >= '0' && *cursor <= '9') {
                length = length * 10 + (*cursor - '0');
                cursor++;
            }
            cursor += 2;
            tokens[i] = (msg_buffer_t*)kvs_malloc(sizeof(msg_buffer_t));
            if (!tokens[i]) {
                KVS_LOGE("Loader", "tokens[%d] malloc 失败", i);
                // 清理已分配 token + 资源
                for (int j = 0; j < 10; j++) {
                    if (tokens[j]) {
                        destory_msg_buffer(tokens[j]);
                        tokens[j] = NULL;
                    }
                }
                munmap(map_base, file_size);
                close(fd);
                return -1;
            }

            tokens[i]->msgs = (char*)kvs_malloc((size_t)length + 1);
            if (!tokens[i]->msgs) {
                kvs_free(tokens[i]);
                tokens[i] = NULL;
                KVS_LOGE("Loader", "tokens[%d]->msgs 分配失败", i);
                for (int j = 0; j < 10; j++) {
                    if (tokens[j]) {
                        destory_msg_buffer(tokens[j]);
                        tokens[j] = NULL;
                    }
                }
                munmap(map_base, file_size);
                close(fd);
                return -1;
            }
            memcpy(tokens[i]->msgs, cursor, (size_t)length);
            tokens[i]->msgs[length] = '\0';
            tokens[i]->mLength = length;
            cursor += length;
            //跳过\r\n
            cursor += 2;
        }

        /* kvs_protocol_Execute 需要 msg_buffer_t*（连续首址），不是 msg_buffer_t** */
        msg_buffer_t arg_linear[10];
        for (int k = 0; k < exec_count; k++) {
            if (tokens[k] == NULL) {
                for (int j = 0; j < 10; j++) {
                    if (tokens[j]) {
                        destory_msg_buffer(tokens[j]);
                        tokens[j] = NULL;
                    }
                }
                munmap(map_base, file_size);
                close(fd);
                return -1;
            }
            arg_linear[k].msgs = tokens[k]->msgs;
            arg_linear[k].mLength = tokens[k]->mLength;
        }
        int ret = kvs_protocol_Execute(arg_linear, exec_count, NULL);
        if (ret == -1) {
            KVS_LOGW("Loader", "警告：重放命令失败，跳过该命令。");
        } else {
            count++;
        }

        for (int j = 0; j < exec_count; j++) {
            if (tokens[j]) {
                destory_msg_buffer(tokens[j]);
                tokens[j] = NULL;
            }
        }
    }

    munmap(map_base, file_size);
    close(fd);

    KVS_LOGI("Loader", "增量日志重放完毕，共恢复 %d 条有效指令。", count);
    return 0;
}



int init_kvengine(void) {
    // 创建 / 打开增量 AOF 文件；io_uring 与无锁队列由宏/配置独立组合
#if ENABLE_IO_URING_AOF
    if (aof_io_uring_init(g_kvs_config.log_file) != 0) {
        KVS_LOGW("Init", "错误：io_uring AOF 子系统初始化失败，将无法使用 io_uring 增量写盘");
    }
#else
    FILE* log_file = fopen(g_kvs_config.log_file, "a");
    if (log_file == NULL) {
        KVS_LOGW("Init", "警告：无法创建增量持久化日志文件 '%s'", g_kvs_config.log_file);
    } else {
        fclose(log_file);
        KVS_LOGN("Init", "增量持久化日志文件 '%s' 已就绪", g_kvs_config.log_file);
    }
#endif
    /* aof_async_queue：仅决定是否起写线程 + SPSC 环；写盘走 fwrite 或 io_uring 由 ENABLE_IO_URING_AOF 决定 */
    if (g_kvs_config.appendonly && g_kvs_config.aof_async_queue)
        aof_writer_start();

    struct stat dir_st;
    if (stat(KVS_FULL_PERSISTENCE_DIR, &dir_st) != 0) {
        if (mkdir(KVS_FULL_PERSISTENCE_DIR, 0755) != 0) {
            KVS_LOGW("Init", "错误：无法创建全量快照目录 '%s'", KVS_FULL_PERSISTENCE_DIR);
        } else {
            KVS_LOGN("Init", "已创建全量快照目录 '%s'", KVS_FULL_PERSISTENCE_DIR);
        }
    }

    FILE* full_persistence_file = fopen(g_kvs_config.log_file_full_persistence, "a");
    if (full_persistence_file == NULL) {
        KVS_LOGW("Init", "警告：无法创建全量持久化日志文件 '%s'", g_kvs_config.log_file_full_persistence);
    } else {
        fclose(full_persistence_file);
        KVS_LOGN("Init", "全量持久化日志文件 '%s' 已就绪", g_kvs_config.log_file_full_persistence);
    }

    /* 运行时选择存储结构（替代 USE_STRUCTURE 宏） */
    switch (g_kvs_config.data_structure) {
        case KVS_DS_ARRAY:
            memset(&global_array, 0, sizeof(kvs_array_t));
            kvs_array_creat(&global_array);
            break;
        case KVS_DS_RBTREE:
            memset(&global_rbtree, 0, sizeof(kvs_rbtree_t));
            kvs_rbtree_create(&global_rbtree);
            break;
        case KVS_DS_HASH:
            memset(&global_hash, 0, sizeof(kvs_hash_t));
            kvs_hash_create(&global_hash);
            break;
        default:
            memset(&global_rbtree, 0, sizeof(kvs_rbtree_t));
            kvs_rbtree_create(&global_rbtree);
            break;
    }

    return 0;
}

/**
 *
 * @brief 方案1：从带4字节长度头的RESP格式快照文件加载数据
 *
 * 读取格式: [4字节长度头][Key的RESP字符串][Value的RESP字符串]
 */

/**
 *
 * @brief 方案1：从带4字节长度头的RESP格式快照文件加载数据
 *
 * 读取格式: [4字节长度头][Key的RESP字符串][Value的RESP字符串]
 */
void load_kv_data() {
    int fd = open(g_kvs_config.log_file_full_persistence, O_RDONLY);
    if (fd < 0) {
        KVS_LOGN("Snapshot-Loader", "未发现快照文件 '%s'，跳过全量加载。", g_kvs_config.log_file_full_persistence);
        return;
    }

    struct stat st;
    if (fstat(fd, &st) < 0) {
        KVS_LOGW_ERRNO("Snapshot-Loader", "获取快照文件大小失败");
        close(fd);
        return;
    }

    if (st.st_size == 0) {
        KVS_LOGN("Snapshot-Loader", "快照文件 '%s' 为空，跳过加载。", g_kvs_config.log_file_full_persistence);
        close(fd);
        return;
    }

    size_t file_size = (size_t)st.st_size;
    void* map_base = mmap(NULL, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map_base == MAP_FAILED) {
        KVS_LOGW_ERRNO("Snapshot-Loader", "mmap 快照文件失败");
        close(fd);
        return;
    }

    char* cursor = (char*)map_base;
    char* end = cursor + file_size;
    int count = 0;

    while (cursor < end) {
        /* 新格式：
         * 读一行长度（十进制） + '\n'
         * 读对应长度字节数据 + '\n'
         * key/value 交替
         * 格式保证正确，这里只做最基本的越界保护，避免卡死/越界。
         */

        /* ---------- 读 key_len 行 ---------- */
        int key_len = 0;
        while (cursor < end && *cursor != '\n') {
            key_len = key_len * 10 + (*cursor - '0');
            cursor++;
        }
        if (cursor >= end)
            break;
        cursor++; /* skip '\n' */

        if (key_len <= 0 || cursor + key_len > end)
            break;

        msg_buffer_t* key = (msg_buffer_t*)kvs_malloc(sizeof(msg_buffer_t));
        if (!key)
            break;
        key->msgs = (char*)kvs_malloc((size_t)key_len);
        if (!key->msgs) {
            kvs_free(key);
            break;
        }
        memcpy(key->msgs, cursor, (size_t)key_len);
        key->mLength = key_len;
        cursor += key_len;
        if (cursor >= end) {
            destory_msg_buffer(key);
            break;
        }
        cursor++; /* skip '\n' after key bytes */

        /* ---------- 读 value_len 行 ---------- */
        int value_len = 0;
        while (cursor < end && *cursor != '\n') {
            value_len = value_len * 10 + (*cursor - '0');
            cursor++;
        }
        if (cursor >= end) {
            destory_msg_buffer(key);
            break;
        }
        cursor++; /* skip '\n' */

        if (value_len <= 0 || cursor + value_len > end) {
            destory_msg_buffer(key);
            break;
        }

        msg_buffer_t* value = (msg_buffer_t*)kvs_malloc(sizeof(msg_buffer_t));
        if (!value) {
            destory_msg_buffer(key);
            break;
        }
        value->msgs = (char*)kvs_malloc((size_t)value_len);
        if (!value->msgs) {
            kvs_free(value);
            destory_msg_buffer(key);
            break;
        }
        memcpy(value->msgs, cursor, (size_t)value_len);
        value->mLength = value_len;
        cursor += value_len;
        if (cursor >= end) {
            destory_msg_buffer(key);
            destory_msg_buffer(value);
            break;
        }
        cursor++; /* skip '\n' after value bytes */

        int ret = -1;
        switch (g_kvs_config.data_structure) {
            case KVS_DS_RBTREE:
                ret = kvs_rbtree_set(&global_rbtree, key, value, -1);
                break;
            case KVS_DS_ARRAY:
                ret = kvs_array_set(&global_array, key, value, -1);
                break;
            case KVS_DS_HASH:
                ret = kvs_hash_set(&global_hash, key, value, -1);
                break;
            default:
                ret = kvs_rbtree_set(&global_rbtree, key, value, -1);
                break;
        }

        if (ret == 0) {
            count++;
        }

      /* 存储层已深拷贝；临时 key/value 始终由此释放 */
        if (key)
            destory_msg_buffer(key);
        if (value)
            destory_msg_buffer(value);
    }

    munmap(map_base, file_size);
    close(fd);
    KVS_LOGN("Snapshot-Loader", "加载完毕，共从快照恢复 %d 条记录。", count);
}

void dest_kvengine(void) {
#if !ENABLE_IO_URING_AOF
    aof_writer_stop_join();
#endif

#if ENABLE_ARRAY
    kvs_array_destory(&global_array);
#endif
#if ENABLE_RBTREE
    kvs_rbtree_destory(&global_rbtree);
#endif

#if ENABLE_HASH
    kvs_hash_destory(&global_hash);
#endif


#if ENABLE_IO_URING_FULL_SNAPSHOT
    /* 若全量快照 ring 仍活跃，收尾释放（与增量 AOF ring 独立） */
    (void)kvs_fp_uring_end();
#endif


#if ENABLE_IO_URING_AOF
    /* 关闭 io_uring AOF 子系统，确保所有 I/O 任务完成且内存释放干净 */
    aof_io_uring_shutdown();
#endif
}

static int kvs_slave_initial_sync(void) {
    /* 主从角色以配置文件 replicaof 为准（替代 REPLICATION_ROLE/MASTER_*） */
    if (g_kvs_config.replica_is_master) {
        return 0;
    }

    int sync_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (sync_fd < 0) {
        KVS_LOGW_ERRNO("Slave", "socket for SYNC");
        return -1;
    }

    struct sockaddr_in master_addr;
    memset(&master_addr, 0, sizeof(master_addr));
    master_addr.sin_family = AF_INET;
    master_addr.sin_port = htons((unsigned short)g_kvs_config.master_port);
    master_addr.sin_addr.s_addr = inet_addr(g_kvs_config.master_host);

    while (connect(sync_fd, (struct sockaddr*)&master_addr, sizeof(master_addr)) < 0) {
        KVS_LOGW("Slave", "无法连接主机 %s:%d，200ms 后重试...", g_kvs_config.master_host, g_kvs_config.master_port);
        close(sync_fd);
        usleep(200 * 1000);
        sync_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (sync_fd < 0) {
            KVS_LOGW_ERRNO("Slave", "socket for SYNC");
            return -1;
        }
    }

    KVS_LOGD("Slave", "已连接主机，发送 SYNC 命令...");

    const char* sync_cmd = "*1\r\n$4\r\nSYNC\r\n";
    if (send(sync_fd, sync_cmd, strlen(sync_cmd), 0) < 0) {
        KVS_LOGW_ERRNO("Slave", "send SYNC");
        close(sync_fd);
        return -1;
    }

    char resp_buf[256] = {0};
    ssize_t n = recv(sync_fd, resp_buf, sizeof(resp_buf) - 1, 0);
    if (n > 0) {
        KVS_LOGD("Slave", "主机响应: %.*s", (int)n, resp_buf);
    }

    close(sync_fd);
    KVS_LOGD("Slave", "SYNC 已触发，开始监听 RDMA 端口等待快照传输...");

    char rdma_port[16];
    snprintf(rdma_port, sizeof(rdma_port), "%d", g_kvs_config.port);
    kvs_rdma_sync_recv(rdma_port, g_kvs_config.log_file_full_persistence);

    load_kv_data();
    remove(g_kvs_config.log_file_full_persistence);

    return 0;
}

int main(int argc, char* argv[]) {

    const char* cfgpath = "kvstore.conf";
    if (kvs_config_load(cfgpath) != 0) {
        KVS_LOGW("config", "load failed: %s", cfgpath);
        return 1;
    }

    if (argc == 2) {
        g_kvs_config.port = atoi(argv[1]);
    }

    KVS_LOGN("config", "[kvs_config loaded from %s]", cfgpath);

    kvs_config_dump(stdout);

    init_kvengine();

    /* 主从角色以配置文件 replicaof 为准（替代 REPLICATION_ROLE/MASTER_*） */
    if (kvs_slave_initial_sync() != 0) {
        return -1;
    }

    if (g_kvs_config.appendonly)
        load_and_replay_commands();
    load_kv_data();

    /* 网络模型以配置文件 network-mode 为准（替代 NETWORK_SELECT 宏） */
    switch (g_kvs_config.network_mode) {
        case KVS_NETWORK_REACTOR:
            reactor_start((unsigned short)g_kvs_config.port);
            break;
        case KVS_NETWORK_NTYCO:
            ntyco_start((unsigned short)g_kvs_config.port);
            break;
        case KVS_NETWORK_PROACTOR:
            proactor_start((unsigned short)g_kvs_config.port);
            break;
        default:
            KVS_LOGW("config", "invalid network-mode=%d", (int)g_kvs_config.network_mode);
            return 1;
    }

    dest_kvengine();
}
