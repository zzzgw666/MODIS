// #include "server.h"

#include "kvstore.h"
#include "kvs_rdma_sync.h"
#include <assert.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <unistd.h>
#if ENABLE_MMAP_REPLAY
/* mmap 版本的增量日志重放需要的头文件，仅在启用宏时参与编译 */
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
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
            fprintf(stderr, "mp_create for kvs failed, fallback to malloc\n");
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







#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static void kvs_sigchld_reap_handler(int signo) {
    (void)signo;
    for (;;) {
        int status = 0;
        pid_t pid = waitpid(-1, &status, WNOHANG);
        if (pid <= 0) break;
    }
}

static void kvs_install_sigchld_reaper_once(void) {
    static int installed = 0;
    if (installed) return;
    installed = 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = kvs_sigchld_reap_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);
}

/* 全量快照序号：父进程在 fork 前递增，子进程继承该值（COW）用于命名快照文件 */
static unsigned long g_snapshot_seq = 0;
/* @return 0: fork 成功（父进程立即返回；子进程后台落盘）
 *        -1: fork 失败
 */
static int kvs_snapshot_save_fork_async(void) {
    kvs_install_sigchld_reaper_once();

    /* 在 fork 前递增序号，保证每次 SAVE 的快照文件名按先后递增 */
    g_snapshot_seq++;

    pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        int ret = kvs_snapshot_save();
        if (ret != 0) {
            _exit(1);
        }

        char snapshot_path[512];
        {
            int n = snprintf(snapshot_path, sizeof(snapshot_path), "%s.%lu", g_kvs_config.log_file_full_persistence, g_snapshot_seq);
            if (n < 0 || (size_t)n >= sizeof(snapshot_path)) {
                _exit(1);
            }
        }

        ret = rename(snapshot_path, g_kvs_config.log_file_full_persistence);
        _exit((ret == 0) ? 0 : 1);
    }
    return 0;
}

/*
 * 主从同步专用 fork：子进程先全量落盘，再通过 RDMA 把快照文件发给从机。
 * 与 kvs_snapshot_save_fork_async 分开，业务 SAVE 指令不走这里。
 * 主机作为 RDMA 客户端，连接到已在 SYNC_RDMA_PORT 监听的从机。
 */

static int kvs_replication_sync_fork(void) {
    kvs_install_sigchld_reaper_once();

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
            int n = snprintf(snapshot_path, sizeof(snapshot_path), "%s.%lu",
                             g_kvs_config.log_file_full_persistence, g_snapshot_seq);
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

        /* Step 3：发送成功后再把本次版本快照提升为正式快照文件 */
        ret = rename(snapshot_path, g_kvs_config.log_file_full_persistence);
        _exit((ret == 0) ? 0 : 1);
    }

    return 0;
}

int kvs_strcmp(msg_buffer_t* a, msg_buffer_t* b) {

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

msg_buffer_t* kvs_sub_cmd_copy(char* string, int length) {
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

msg_buffer_t command_table[] = {{"SET", 3}, {"GET", 3}, {"DEL", 3}, {"MOD", 3}, {"EXIST", 5},
 {"SAVE", 4}, {"RSET", 4}, {"RGET", 4}, {"RDEL", 4}, {"RMOD", 4}, {"REXIST", 6}, {"RSAVE", 5}, 
 {"HSET", 4}, {"HGET", 4}, {"HDEL", 4}, {"HMOD", 4}, {"HEXIST", 6}, {"HSAVE", 5}, {"SYNC", 4}};

enum {

    KVS_CMD_START = 0,
    // array
    KVS_CMD_SET = KVS_CMD_START,
    KVS_CMD_GET,
    KVS_CMD_DEL,
    KVS_CMD_MOD,
    KVS_CMD_EXIST,
    KVS_CMD_SAVE,
    // rbtree
    KVS_CMD_RSET,
    KVS_CMD_RGET,
    KVS_CMD_RDEL,
    KVS_CMD_RMOD,
    KVS_CMD_REXIST,
    KVS_CMD_RSAVE,

    // hash
    KVS_CMD_HSET,
    KVS_CMD_HGET,
    KVS_CMD_HDEL,
    KVS_CMD_HMOD,
    KVS_CMD_HEXIST,
    KVS_CMD_HSAVE,

    // replication
    KVS_CMD_SYNC,

    KVS_CMD_COUNT,

};

// const char* response[] = {

// };

#define KVS_MAX_TOKENS 104857

/* 把普通字符串转换为 RESP Bulk String，返回新分配的 msg_buffer_t */
static msg_buffer_t* kvs_build_resp_subString(char* content, int content_len) {
    if (content == NULL || content_len <= 0) {
        return NULL;
    }

    char lenbuf[32];
    int lenlen = snprintf(lenbuf, sizeof(lenbuf), "%d", content_len);
    if (lenlen <= 0 || lenlen >= (int)sizeof(lenbuf)) {
        return NULL;
    }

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

msg_buffer_t* kvs_build_resp_cmd(msg_buffer_t** tokens, int count) {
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
        if (tokens[i] == NULL || tokens[i]->msgs == NULL || tokens[i]->mLength <= 0) {
            return NULL;
        }

        char lenbuf[32];
        int arglen = tokens[i]->mLength;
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
        int arglen = tokens[i]->mLength;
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
        memcpy(out->msgs + off, tokens[i]->msgs, (size_t)arglen);
        off += (size_t)arglen;
        out->msgs[off++] = '\r';
        out->msgs[off++] = '\n';
    }

    /* 保证 C 字符串形式，方便调试；写盘使用 mLength */
    out->msgs[off] = '\0';
    return out;
}

void kvs_filter_protocol(msg_buffer_t** tokens, int count, msg_buffer_t** presponse) {

    int need_persist = 0;
    msg_buffer_t* cmd_resp = NULL;
    if (!kvs_strcmp(tokens[0], &command_table[0]) || !kvs_strcmp(tokens[0], &command_table[2]) || !kvs_strcmp(tokens[0], &command_table[3])) {
        cmd_resp = kvs_build_resp_cmd(tokens, count);
        if (cmd_resp != NULL) {
            need_persist = 1;
        }
    }

    //执行命令
    int ret = kvs_protocol_Execute(tokens, count, presponse);
    //如果执行失败那就算了不去持久化落盘了
    if (ret < 0)
        need_persist = 0;

    //如果执行成功且是SET，MOD,DEL这种就直接执行增量持久化
    if (need_persist && cmd_resp != NULL)
        flush_buffer_to_file(cmd_resp);

    if (cmd_resp != NULL)
        destory_msg_buffer(cmd_resp);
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

/********************************************************************************************************* */
int kvs_protocol_Execute(msg_buffer_t** tokens, int count, msg_buffer_t** presponse) {
    // [约定] kvs_filter_protocol 若接管某个 token，需要把 tokens[i] 置 NULL

    // printf("count: %d\n", count);
    // for (int i = 0; i < count; i++) {
    //     printf("**********************************************\n");
    //     printf("token:[%d]:\n[%s]\n", i, tokens[i]->msgs);
    //     printf("**********************************************\n");
    // }
    if (tokens == NULL || count == 0)
        return -1;

    int cmd = -1;
    for (int i = KVS_CMD_SET; i <= KVS_CMD_SAVE; i++) {

        msg_buffer_t* cmd_string = tokens[0];
        if (kvs_strcmp(tokens[0], &command_table[i]) == 0) {
            /* 根据配置选择命令表偏移，替代 USE_STRUCTURE 宏编译期切换 */
            int offset = 0;
            switch (g_kvs_config.data_structure) {
                case KVS_DS_ARRAY:
                    offset = 0;
                    break;
                case KVS_DS_RBTREE:
                    offset = 6;
                    break;
                case KVS_DS_HASH:
                    offset = 12;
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
    if (cmd == -1 && kvs_strcmp(tokens[0], &command_table[KVS_CMD_SYNC]) == 0) {
        cmd = KVS_CMD_SYNC;
    }

    // printf("cmd: %d\n", cmd);

    // printf("cmd: %d, KVS_CMD_START: %d, KVS_CMD_SET: %d\n",cmd, KVS_CMD_START, KVS_CMD_SET);
    int length = -1; // 这里的 length 最终代表回发的 wlength (含头)
    int ret = 0;

    // msg_buffer_t** pkey = &tokens[1];
    // msg_buffer_t** pvalue = &tokens[2];
    msg_buffer_t** pkey = (count > 1) ? &tokens[1] : NULL;
    msg_buffer_t** pvalue = (count > 2) ? &tokens[2] : NULL;

    switch (cmd) {

#if ENABLE_ARRAY
        case KVS_CMD_SET:

            ret = kvs_array_set(&global_array, pkey, pvalue);
            if (ret < 0) {
                length = kvs_build_response(presponse, "ERROR", 5);
            } else if (ret == 0) {
                length = kvs_build_response(presponse, "OK", 2);
            } else {
                length = kvs_build_response(presponse, "EXIST", 5);
            }
            break;

        case KVS_CMD_GET: {
            msg_buffer_t* result = kvs_array_get(&global_array, *pkey);
            if (result == NULL) {
                length = kvs_build_response(presponse, "NO EXIST", 8);
            } else {
                length = kvs_build_response(presponse, result->msgs, result->mLength);
            }
            break;
        }

        case KVS_CMD_DEL:
            ret = kvs_array_del(&global_array, *pkey);
            if (ret < 0) {
                length = kvs_build_response(presponse, "DEL ERROR", 9);
            } else if (ret == 0) {
                length = kvs_build_response(presponse, "DEL OK", 6);
            } else {
                length = kvs_build_response(presponse, "DEL NO EXIST", 12);
            }
            break;

        case KVS_CMD_MOD:
            // MOD 只托管 value：成功后 kvs_array_mod 会将 *pvalue 置空
            ret = kvs_array_mod(&global_array, *pkey, pvalue);
            if (ret < 0) {
                length = kvs_build_response(presponse, "ERROR", 5);
            } else if (ret == 0) {
                length = kvs_build_response(presponse, "OK", 2);
            } else {
                length = kvs_build_response(presponse, "NO EXIST", 8);
            }
            break;

        case KVS_CMD_EXIST:
            // EXIST 不托管 key，仅做临时比较；tokens_clear 会在末尾释放它
            ret = kvs_array_exsit(&global_array, *pkey);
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

            ret = kvs_rbtree_set(&global_rbtree, pkey, pvalue);
            if (ret < 0) {
                length = kvs_build_response(presponse, "ERROR", 5);
            } else if (ret == 0) {

                length = kvs_build_response(presponse, "OK", 2);

            } else {
                length = kvs_build_response(presponse, "EXIST", 5);
            }
            break;

        case KVS_CMD_RGET: {

            msg_buffer_t* result = kvs_rbtree_get(&global_rbtree, *pkey);
            if (result == NULL) {
                length = kvs_build_response(presponse, "NO EXIST", 8);
            } else {

                length = kvs_build_response(presponse, result->msgs, result->mLength);
            }
            break;
        }

        case KVS_CMD_RDEL:

            ret = kvs_rbtree_del(&global_rbtree, *pkey);
            if (ret < 0)
                length = kvs_build_response(presponse, "DEL ERROR", 9);
            else if (ret == 0) {
                length = kvs_build_response(presponse, "DEL OK", 6);
            }

            else
                length = kvs_build_response(presponse, "DEL NO EXIST", 12);
            break;

        case KVS_CMD_RMOD:

            ret = kvs_rbtree_mod(&global_rbtree, *pkey, pvalue);
            if (ret < 0)
                length = kvs_build_response(presponse, "ERROR", 5);
            else if (ret == 0)
                length = kvs_build_response(presponse, "OK", 2);
            else
                length = kvs_build_response(presponse, "NO EXIST", 8);
            break;

        case KVS_CMD_REXIST:

            ret = kvs_rbtree_exsit(&global_rbtree, *pkey);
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
            if (pkey == NULL || pvalue == NULL || *pkey == NULL || *pvalue == NULL) {
                length = kvs_build_response(presponse, "ERROR", 5);
                break;
            }
            ret = kvs_hash_set(&global_hash, pkey, pvalue);
            if (ret < 0)
                length = kvs_build_response(presponse, "ERROR", 5);
            else if (ret == 0)
                length = kvs_build_response(presponse, "OK", 2);
            else
                length = kvs_build_response(presponse, "EXIST", 5);
            break;

        case KVS_CMD_HGET: {
            if (pkey == NULL || *pkey == NULL) {
                length = kvs_build_response(presponse, "ERROR", 5);
                break;
            }
            msg_buffer_t* result = kvs_hash_get(&global_hash, *pkey);
            if (result == NULL)
                length = kvs_build_response(presponse, "NO EXIST", 8);
            else
                length = kvs_build_response(presponse, result->msgs, result->mLength);
            break;
        }

        case KVS_CMD_HDEL:
            if (pkey == NULL || *pkey == NULL) {
                length = kvs_build_response(presponse, "DEL ERROR", 9);
                break;
            }
            ret = kvs_hash_del(&global_hash, *pkey);
            if (ret < 0)
                length = kvs_build_response(presponse, "DEL ERROR", 9);
            else if (ret == 0)
                length = kvs_build_response(presponse, "DEL OK", 6);
            else
                length = kvs_build_response(presponse, "DEL NO EXIST", 12);
            break;

        case KVS_CMD_HMOD:
            if (pkey == NULL || pvalue == NULL || *pkey == NULL || *pvalue == NULL) {
                length = kvs_build_response(presponse, "ERROR", 5);
                break;
            }
            ret = kvs_hash_mod(&global_hash, *pkey, pvalue);
            if (ret < 0)
                length = kvs_build_response(presponse, "ERROR", 5);
            else if (ret == 0)
                length = kvs_build_response(presponse, "OK", 2);
            else
                length = kvs_build_response(presponse, "NO EXIST", 8);
            break;

        case KVS_CMD_HEXIST:
            if (pkey == NULL || *pkey == NULL) {
                length = kvs_build_response(presponse, "NO EXIST", 8);
                break;
            }
            ret = kvs_hash_exist(&global_hash, *pkey);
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
            // count >= 3, tokens[0] / tokens[1] / tokens[2] 长得就是：
            // tokens[0] -> "$6\r\nCONFIG\r\n"
            // tokens[1] -> "$3\r\nGET\r\n"
            // tokens[2] -> "$4\r\nsave\r\n" 或 "$10\r\nappendonly\r\n"

            if (count >= 3 && tokens[0] && tokens[1] && tokens[2]) {
                // 拿出第一个元素，看是不是 CONFIG
                char* cmd = tokens[0]->msgs;
                int cmd_len = tokens[0]->mLength; // tokens[i]->msgs 已是纯文本
                if (cmd_len == 6 && strncmp(cmd, "CONFIG", 6) == 0) {

                    // 第二个元素，看是不是 GET
                    char* sub = tokens[1]->msgs;
                    int sub_len = tokens[1]->mLength;
                    if (sub_len == 3 && strncmp(sub, "GET", 3) == 0) {

                        // 第三个元素，就是你要比对的 "save" / "appendonly"
                        char* key = tokens[2]->msgs;
                        int key_len = tokens[2]->mLength;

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

/**
 给出起始地址测量出整个字符串的长度（根据$号的识别和探测）
  @param string_head: 当前要解析的字符串的首地址
 */
int get_sub_string_totalLength(char* string_head) {

    char* string_current = string_head;

    if ((*string_current) == '$') {
        //跳过‘$’
        string_current++;

        int string_length = 0; //换算数字的大小
        int number_length = 0;
        while (1) {
            if ((*string_current) >= '0' && (*string_current) <= '9') {
                string_length = string_length * 10 + ((*string_current) - '0');
                number_length++;
                string_current++;
            } else
                break;
        }

        //这里我们把前面的'$'还有前后的/r/n还有后面的数字长度都算进来
        string_length = string_length + 1 + 4 + number_length;

        return string_length;
    } else if ((*string_current) == '-') {
        int string_length = 0;
        while ((*string_current) != '\r') {
            string_current++;
            string_length++;
        }
        //加上末尾的后的/r/n
        string_length += 2;
        return string_length;
    } else if ((*string_current) == '*') {
        int string_length = get_length_of_cmd(string_current);
        return string_length;
    } else {
        printf("(*string_current) != '$' && != '-' && != '*':\n%s", string_current);
        return -1;
    }
}

/**
 给出起始地址测量出整个字符串的长度（根据$号的识别和探测）
  @param string_head: 当前要解析的字符串的首地址
 */
int get_sub_cmd(char** sub_cmd_head, int* sub_cmd_length) {

    char* string_current = *sub_cmd_head;

    if ((*string_current) != '$') {
        printf("(*string_current) != '$'");
        return -1;
    }

    //跳过‘$’
    string_current++;
    int string_length = 0; //换算数字的大小
    while (1) {
        if ((*string_current) >= '0' && (*string_current) <= '9') {
            string_length = string_length * 10 + ((*string_current) - '0');
            string_current++;
        } else
            break;
    }

    // 跳过/r/n
    string_current += 2;
    *sub_cmd_head = string_current;
    *sub_cmd_length = string_length;
    return string_length;
}

/**
 获取一条命令里面元素个数（就是获取*号后面的数字的大小）
 @param cmd_head: 当前要解析的命令的首地址
 */

int get_cmd_subString_count(char** cmd_head) {

    char* cmd_current = *cmd_head;

    if ((*cmd_current) != '*') {
        return -1;
    }

    cmd_current++;
    //读取数字
    int cmd_count = 0;
    while (1) {
        if ((*cmd_current) >= '0' && (*cmd_current) <= '9') {
            cmd_count = cmd_count * 10 + ((*cmd_current) - '0');
            cmd_current++;
        } else
            break;
    }

    cmd_current += 2;
    *cmd_head = cmd_current;

    return cmd_count;
}

/**
 给出命令的起始位置，返回整条命令的长度
 @param cmd_head: 当前要解析的命令的首地址
 */

int get_length_of_cmd(char* cmd_head) {
    char* cmd_current = cmd_head;
    if ((*cmd_current) != '*') {
        return -1;
    }

    cmd_current++;

    //读取数字
    int cmd_count = 0;
    int cmd_length = 1;

    while (1) {
        if ((*cmd_current) >= '0' && (*cmd_current) <= '9') {
            cmd_count = cmd_count * 10 + ((*cmd_current) - '0');
            cmd_length++;
            cmd_current++;
        } else
            break;
    }

    // 跳过/r/n
    cmd_current += 2;
    cmd_length += 2;

    for (int i = 0; i < cmd_count; i++) {
        int sub_length = get_sub_string_totalLength(cmd_current);
        cmd_length += sub_length;
        cmd_current += sub_length;
    }

    return cmd_length;
}

/**
 * @param msg: 原始数据指针（前4字节是长度头）
 * @param length: 已经解析出来的消息体长度（不含4字节头）
 * @param tokens: 存储分割后的指针数组
 */
//直接提取出数组的每个元素，并且返回元素的个数

int kvs_split_token(char* msg, int* length, char** tokens) {
    int count = get_cmd_subString_count(&msg);
    if (count > 3) {
        return -1;
    }
    char* iter = msg; // 此时 msg 已经被 get_cmd_subString_count 修改，指向第一个元素
    for (int i = 0; i < count; i++) {
        tokens[i] = iter;
        int sublength = get_sub_string_totalLength(iter);
        // 使用 %.*s 精确控制打印长度，避免 \r\n 导致显示问题
        // printf("tokens[%d] (长度=%d):\n%.*s\n", i, sublength, sublength, tokens[i]);
        iter += sublength;
    }
    return count; // 必须返回 count
}

int kvs_protocol(char* msg, int length, char** response) {

    if (msg == NULL || length <= 0)
        return -1;

    // printf("len %d: msg %s\n", length, msg);

    char* tokens[3] = {0};
    int count = kvs_split_token(msg, &length, tokens);
    // printf("tokens count: %d\n", count);

    if (count == -1) {
        // ✅ 修复：解析失败时也要返回有效的 RESP 错误响应，不能让客户端卡住
        if (response != NULL) {
            const char* err_msg = "-ERR protocol error\r\n";
            int err_len = strlen(err_msg);
            *response = (char*)kvs_malloc(err_len + 1);
            if (*response != NULL) {
                memcpy(*response, err_msg, err_len);
                (*response)[err_len] = '\0';
                return err_len;
            }
        }
        return -1;
    }

    // memcpy(response, msg, length);

    // int ret = kvs_filter_protocol(tokens, count, response, length);

    return 0;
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
        perror("AOF 刷盘时打开文件失败");
        return;
    }

    fwrite(msg->msgs, 1, (size_t)msg->mLength, file);

    fclose(file);
#endif
}

void kvs_filter_persistence_cmd(msg_buffer_t** tokens, int cmd_count) {

    // // 需要持久化的命令列表（只有这些命令会改变数据状态）
    // const char* persist_commands[] = {"SET", "MOD", "DEL"};
    // const int persist_cmd_count = 3;
    // const int persist_cmd_lens[] = {3, 3, 3}; // RSET, RMOD, RDEL 都是4个字符

    // // 安全地比较命令名（防止溢出）
    // int need_persist = 0;
    // for (int i = 0; i < persist_cmd_count; i++) {
    //     // 使用实际命令长度和已知命令长度的最小值进行比较
    //     int compare_len = (cmd_length < persist_cmd_lens[i]) ? cmd_length : persist_cmd_lens[i];

    //     // 安全比较：使用 strncmp，长度限制为 compare_len
    //     if (strncmp(ptr, persist_commands[i], compare_len) == 0) {
    //         // 进一步检查：确保长度也匹配（防止 "RSETX" 被误判为 "RSET"）
    //         if (cmd_length == persist_cmd_lens[i]) {
    //             need_persist = 1;
    //             break;
    //         }
    //     }
    // }
}

// 增量式持久化 - 处理被拆解出来的每一条子命令
int kvs_protocol_incremental_persistence(char* msg, int length, char** response) {

    int ret = kvs_protocol(msg, length, response);

    if (ret == -1) {
        return -1;
    }

    // 解析命令类型，判断是否需要持久化
    char* ptr = msg;
    int count = get_cmd_subString_count(&ptr);
    if (count <= 0) {
        // 无法解析命令，不进行持久化
        return ret;
    }

    // 获取第一个元素（命令名）
    int cmd_length = 0;
    int parse_ret = get_sub_cmd(&ptr, &cmd_length);
    if (parse_ret < 0 || cmd_length <= 0) {
        // 无法解析命令名，不进行持久化
        return ret;
    }

    // 需要持久化的命令列表（只有这些命令会改变数据状态）
    const char* persist_commands[] = {"SET", "MOD", "DEL"};
    const int persist_cmd_count = 3;
    const int persist_cmd_lens[] = {3, 3, 3}; // RSET, RMOD, RDEL 都是4个字符

    // 安全地比较命令名（防止溢出）
    int need_persist = 0;
    for (int i = 0; i < persist_cmd_count; i++) {
        // 使用实际命令长度和已知命令长度的最小值进行比较
        int compare_len = (cmd_length < persist_cmd_lens[i]) ? cmd_length : persist_cmd_lens[i];

        // 安全比较：使用 strncmp，长度限制为 compare_len
        if (strncmp(ptr, persist_commands[i], compare_len) == 0) {
            // 进一步检查：确保长度也匹配（防止 "RSETX" 被误判为 "RSET"）
            if (cmd_length == persist_cmd_lens[i]) {
                need_persist = 1;
                break;
            }
        }
    }

  
    return ret;
}

/**
 获取一条命令里面元素个数（就是获取*号后面的数字的大小）
 @param cmd_head: 当前要解析的命令的首地址
 返回：
 -1代表消息不全
 -2代表格式错误
 */
int get_substring_number(char** start_iter_p, char* cmd_tail) {
    //读取数字

    char* current_iter = *start_iter_p;

    //判断长度是否够判断第一个字符
    if (current_iter > cmd_tail) {
        return -1;
    }

    //判断第一个不是数字直接不合法（必须有数字）
    if (!((*current_iter) >= '0' && (*current_iter) <= '9')) {
        return -2;
    }

    int cmd_count = 0;
    //最后两个字符留下判断"\r\n"
    while (current_iter < cmd_tail - 1) {

        if ((*current_iter) >= '0' && (*current_iter) <= '9') {
            cmd_count = cmd_count * 10 + ((*current_iter) - '0');

            if (cmd_count >= MAX_MESSAGE_SIZE) {
                printf("cmd_count >= MAX_MESSAGE_SIZE\n");
                return -2;
            }
        } else {
            break;
        }
        current_iter++;
    }
    if ((*current_iter) >= '0' && (*current_iter) <= '9') {
        //说明信息还不够
        return -1;
    } else if (current_iter + 1 <= cmd_tail && *current_iter == '\r' && *(current_iter + 1) == '\n') {
        // ✅ 修复：访问 current_iter+1 前先检查边界
        *start_iter_p = current_iter + 2;
        //提取数据成功并且掉过"\r\n",返回提取数值大小
        return cmd_count;
    } else {
        //检测出非法字符
        return -2;
    }
}

/*
返回0表示消息不全暂时无法提取，返回-1代表有错误
*/
int Judgment_complete(char** cmd_head_p, char* cmd_tail) {

    if (cmd_tail - *cmd_head_p <= 4)
        return 0;

    char* cmd_current = *cmd_head_p;

    if (*cmd_current != '*')
        return -1;

    cmd_current++;

    int cmd_count = get_substring_number(&cmd_current, cmd_tail);

    if (cmd_count == -1)
        return 0;
    if (cmd_count == -2)
        return -1;

    if (cmd_count > 3) {
        //命令数组不能太多
        return -1;
    }

    for (int i = 0; i < cmd_count; i++) {
        //判断是否够判断第一个字符$
        if (cmd_current > cmd_tail)
            return 0;
        if (*cmd_current != '$') {
            return -1;
        }
        cmd_current++;
        int len = get_substring_number(&cmd_current, cmd_tail);
        if (len == -1)
            return 0;
        if (len == -2)
            return -1;
        //直接跳过字符内容
        cmd_current += len;
        if (cmd_current > cmd_tail - 1)
            return 0;
        else if (!(*cmd_current == '\r' && *(cmd_current + 1) == '\n')) {
            return -1;
        }
        cmd_current += 2;
    }

    //返回这个完整版命令的长度（相对起始地址*cmd_head_p）
    return (cmd_current - *cmd_head_p);
}

/* ✅ 优化版本：使用链表结构替代大数组，节省内存 */
int kvs_protocol_batch_wrapper(char* msg, int* used_length, char** response) {

    int current_length = *used_length;
    if (msg == NULL || current_length < 4)
        return -1;

    // 定义响应链表节点结构（函数内定义）
    typedef struct response_node {
        char* response_ptr;
        struct response_node* next;
    } response_node_t;

    char* current_ptr = msg;
    uint32_t processed = 0;
    int last_ret = 0;

    // 2. 使用链表存储响应（尾插法）
    response_node_t* head = NULL; // 链表头
    response_node_t* tail = NULL; // 链表尾（用于尾插）
    int responses_count = 0;
    uint32_t total_responses_payload_size = 0;

    // 3. 循环拆解并执行命令
    while (processed < current_length && responses_count < KVS_MAX_TOKENS) {

        int sub_len;
        // ✅ 修复bug1：cmd_tail 应该是固定的结尾位置（msg + current_length - 1）
        sub_len = Judgment_complete(&current_ptr, msg + current_length - 1);
        if (sub_len == 0) {
            int remain = current_length - (current_ptr - msg);
            if (remain > 0 && current_ptr > msg)
                memmove(msg, current_ptr, remain);
            *used_length = remain;
            break;
        } else if (sub_len < 0) {
            printf("Judgment_complete Illegal\n");
            // 清理已分配的节点并返回
            response_node_t* current = head;
            while (current != NULL) {
                if (current->response_ptr) {
                    kvs_free(current->response_ptr);
                }
                response_node_t* temp = current;
                current = current->next;
                kvs_free(temp);
            }
            return -1;
        }

        sub_len = get_length_of_cmd(current_ptr);
        if (sub_len <= 0) {
            // ✅ 修复bug2：命令长度无效时，清理已分配的链表节点，避免内存泄漏
            response_node_t* current = head;
            while (current != NULL) {
                if (current->response_ptr) {
                    kvs_free(current->response_ptr);
                }
                response_node_t* temp = current;
                current = current->next;
                kvs_free(temp);
            }
            return -1;
        }

        // 创建新的响应节点
        response_node_t* new_node = (response_node_t*)kvs_malloc(sizeof(response_node_t));
        if (new_node == NULL) {
            // 内存分配失败，清理已分配的节点并返回
            response_node_t* current = head;
            while (current != NULL) {
                if (current->response_ptr) {
                    kvs_free(current->response_ptr);
                }
                response_node_t* temp = current;
                current = current->next;
                kvs_free(temp);
            }
            return -1;
        }

        new_node->response_ptr = NULL;
        new_node->next = NULL;

        // 调用协议处理函数
        last_ret = kvs_protocol_incremental_persistence(current_ptr, sub_len, &(new_node->response_ptr));

        // 如果响应不为空，加入链表并累计大小
        if (new_node->response_ptr != NULL) {
            // 累计子包物理全长
            total_responses_payload_size += get_sub_string_totalLength(new_node->response_ptr);
            responses_count++;

            // 尾插法：将新节点连接到链表尾部
            if (head == NULL) {
                // 第一个节点
                head = new_node;
                tail = new_node;
            } else {
                // 连接到尾部
                tail->next = new_node;
                tail = new_node;
            }
        } else {
            // 响应为空，释放节点
            kvs_free(new_node);
        }

        uint32_t step = sub_len;
        current_ptr += step;
        processed += step;
    }

    // ✅ 修复严重bug：如果所有命令都处理完了，更新 used_length
    // 如果是通过 sub_len == 0 的 break 退出，used_length 已经在第794行更新了
    // 如果是正常处理完所有命令退出，需要在这里更新
    if (processed > 0 && processed == current_length) {
        *used_length = 0; // 所有数据都处理完了
    }

    // 4. 合并所有响应到最终缓冲区
    int final_wlength = 0;
    if (responses_count > 0 && total_responses_payload_size > 0) {
        *response = (char*)kvs_malloc(total_responses_payload_size);
        if (*response != NULL) {

            char* dest_ptr = *response;
            response_node_t* current = head;

            // 按顺序合并所有响应并释放节点
            while (current != NULL) {
                if (current->response_ptr != NULL) {
                    int sub_res_full_size = get_sub_string_totalLength(current->response_ptr);
                    memcpy(dest_ptr, current->response_ptr, sub_res_full_size);
                    dest_ptr += sub_res_full_size;

                    // 拷贝完立刻释放子回复内存块
                    kvs_free(current->response_ptr);
                    current->response_ptr = NULL;
                }

                // 释放当前节点并移动到下一个
                response_node_t* temp = current;
                current = current->next;
                kvs_free(temp);
            }

            final_wlength = (int)(total_responses_payload_size);
        } else {
            // *response 分配失败，清理所有节点
            response_node_t* current = head;
            while (current != NULL) {
                if (current->response_ptr) {
                    kvs_free(current->response_ptr);
                }
                response_node_t* temp = current;
                current = current->next;
                kvs_free(temp);
            }
            return -1;
        }
    } else {
        // 没有响应，清理链表（虽然正常情况下head应该为NULL）
        response_node_t* current = head;
        while (current != NULL) {
            if (current->response_ptr) {
                kvs_free(current->response_ptr);
            }
            response_node_t* temp = current;
            current = current->next;
            kvs_free(temp);
        }
    }

    return final_wlength;
}

#if KVS_FULL_PERSISTENCE

int kvs_snapshot_save() {
    kvs_collection_t* collection = NULL;

    /* 运行时选择从哪种结构收集数据（替代 USE_STRUCTURE 宏） */
    switch (g_kvs_config.data_structure) {
    case KVS_DS_RBTREE:
        collection = kvs_rbtree_collect_data(&global_rbtree);
        break;
    case KVS_DS_ARRAY:
        collection = kvs_array_collect_data(&global_array);
        break;
    case KVS_DS_HASH:
        collection = kvs_hash_collect_data(&global_hash);
        break;
    default:
        collection = kvs_rbtree_collect_data(&global_rbtree);
        break;
    }

    /* 每次 SAVE 写不同文件：full_persistence.txt.<seq>，避免并发写同一文件导致内容交错 */
    char snapshot_path[512];
    {
        int n = snprintf(snapshot_path, sizeof(snapshot_path), "%s.%lu",
                         g_kvs_config.log_file_full_persistence, g_snapshot_seq);
        if (n < 0 || (size_t)n >= sizeof(snapshot_path)) {
            return -1;
        }
    }

    /* collection == NULL 说明数据结构为空，写零字节覆盖旧快照即可 */
    if (collection == NULL) {
        FILE* file = fopen(snapshot_path, "wb");
        if (file == NULL) {
            return -1;
        }
        fclose(file);
        return 0;
    }

    /* 新格式：
     * key_len\n
     * <key bytes>\n
     * value_len\n
     * <value bytes>\n
     * ... 交替写入
     */

    /* 统计总长度（用于 io_uring 需要一段连续 buffer 的场景） */
    size_t total_len = 0;
    kvs_pair_t* cur = collection->table;
    while (cur != NULL) {
        if (cur->key && cur->value && cur->key->mLength > 0 && cur->value->mLength > 0) {
            int klen = cur->key->mLength;
            int vlen = cur->value->mLength;

            /* 计算十进制长度字符串占用字节数（不含 '\0'） */
            size_t k_digits = 1;
            for (int t = klen; t >= 10; t /= 10)
                k_digits++;
            size_t v_digits = 1;
            for (int t = vlen; t >= 10; t /= 10)
                v_digits++;

            total_len += k_digits + 1 + (size_t)klen + 1; /* "klen\n" + key + "\n" */
            total_len += v_digits + 1 + (size_t)vlen + 1; /* "vlen\n" + value + "\n" */
        }
        cur = cur->next;
    }

    /* 没有有效 KV，写空文件覆盖旧快照 */
    if (total_len == 0) {
        kvs_pair_t* cleanup = collection->table;
        while (cleanup != NULL) {
            kvs_pair_t* temp = cleanup;
            cleanup = cleanup->next;
            kvs_free(temp);
        }
        kvs_free(collection);
        FILE* file = fopen(snapshot_path, "wb");
        if (file == NULL)
            return -1;
        fclose(file);
        return 0;
    }

#if ENABLE_IO_URING_AOF
    /* io_uring 路径：构建连续缓冲区后一次性提交覆盖写 */
    char* buf = (char*)kvs_malloc(total_len);
    if (buf == NULL) {
        kvs_pair_t* cleanup = collection->table;
        while (cleanup != NULL) {
            kvs_pair_t* temp = cleanup;
            cleanup = cleanup->next;
            kvs_free(temp);
        }
        kvs_free(collection);
        return -1;
    }

    char* p = buf;
    cur = collection->table;
    while (cur != NULL) {
        if (cur->key && cur->value && cur->key->mLength > 0 && cur->value->mLength > 0) {
            int klen = cur->key->mLength;
            int vlen = cur->value->mLength;

            int n1 = snprintf(p, total_len - (size_t)(p - buf), "%d\n", klen);
            p += n1;
            memcpy(p, cur->key->msgs, (size_t)klen);
            p += klen;
            *p++ = '\n';

            int n2 = snprintf(p, total_len - (size_t)(p - buf), "%d\n", vlen);
            p += n2;
            memcpy(p, cur->value->msgs, (size_t)vlen);
            p += vlen;
            *p++ = '\n';
        }

        kvs_pair_t* temp = cur;
        cur = cur->next;
        kvs_free(temp);
    }
    kvs_free(collection);

    if (aof_io_uring_submit_full_snapshot(snapshot_path, buf, total_len) != 0) {
        kvs_free(buf);
        return -1;
    }
    kvs_free(buf);
    return 0;
#else
    /* 同步写文件：不需要额外构建大 buffer */
    FILE* file = fopen(snapshot_path, "wb");
    if (file == NULL) {
        kvs_pair_t* cleanup = collection->table;
        while (cleanup != NULL) {
            kvs_pair_t* temp = cleanup;
            cleanup = cleanup->next;
            kvs_free(temp);
        }
        kvs_free(collection);
        return -1;
    }

    cur = collection->table;
    while (cur != NULL) {
        if (cur->key && cur->value && cur->key->mLength > 0 && cur->value->mLength > 0) {
            fprintf(file, "%d\n", cur->key->mLength);
            fwrite(cur->key->msgs, 1, (size_t)cur->key->mLength, file);
            fputc('\n', file);

            fprintf(file, "%d\n", cur->value->mLength);
            fwrite(cur->value->msgs, 1, (size_t)cur->value->mLength, file);
            fputc('\n', file);
        }
        kvs_pair_t* temp = cur;
        cur = cur->next;
        kvs_free(temp);
    }
    kvs_free(collection);

    fclose(file);
    return 0;
#endif
}

#endif

int load_and_replay_commands() {
   
    printf("[Loader] 开始加载增量持久化日志文件：'%s'\n", g_kvs_config.log_file);
    int fd = open(g_kvs_config.log_file, O_RDONLY);
    if (fd < 0) {
        printf("[Loader] 日志文件 '%s' 不存在或无法打开，作为新服务启动。\n", g_kvs_config.log_file);
        return 0;
    }

    struct stat st;
    if (fstat(fd, &st) < 0) {
        perror("[Loader] 获取日志文件大小失败");
        close(fd);
        return -1;
    }

    if (st.st_size == 0) {
        printf("[Loader] 日志文件 '%s' 为空，跳过重放。\n", g_kvs_config.log_file);
        close(fd);
        return 0;
    }

    size_t file_size = (size_t)st.st_size;
    void* map_base = mmap(NULL, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map_base == MAP_FAILED) {
        perror("[Loader] mmap 日志文件失败");
        close(fd);
        return -1;
    }

    printf("[Loader] mmap 加载增量日志（大小 %zu 字节），开始重放...\n", file_size);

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
                printf("tokens[i] malloc 失败\n");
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
                printf("[load_and_replay_commands]: tokens[i]->msgs 分配失败\n");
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

        int ret = kvs_protocol_Execute(tokens, exec_count, NULL);
        if (ret == -1) {
            printf("[Loader] 警告：重放命令失败，跳过该命令。\n");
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

    printf("[Loader] 增量日志重放完毕，共恢复 %d 条有效指令。\n", count);
    return 0;
}

int init_kvengine(void) {
    // 创建日志文件（如果不存在）
#if !ENABLE_IO_URING_AOF
    /* 未开启 io_uring 时，沿用原有 fopen 创建日志文件的逻辑 */
    FILE* log_file = fopen(g_kvs_config.log_file, "a");
    if (log_file == NULL) {
        fprintf(stderr, "[Init] 警告：无法创建增量持久化日志文件 '%s'\n", g_kvs_config.log_file);
    } else {
        fclose(log_file);
        printf("[Init] 增量持久化日志文件 '%s' 已就绪\n", g_kvs_config.log_file);
    }
#else
    /* 开启 io_uring 时，使用 io_uring AOF 子系统初始化并顺带创建文件 */
    if (aof_io_uring_init(g_kvs_config.log_file) != 0) {
        fprintf(stderr, "[Init] 错误：io_uring AOF 子系统初始化失败，将无法使用异步 AOF 写盘\n");
    }
#endif

    struct stat dir_st;
    if (stat(KVS_FULL_PERSISTENCE_DIR, &dir_st) != 0) {
        if (mkdir(KVS_FULL_PERSISTENCE_DIR, 0755) != 0) {
            fprintf(stderr, "[Init] 错误：无法创建全量快照目录 '%s'\n", KVS_FULL_PERSISTENCE_DIR);
        } else {
            printf("[Init] 已创建全量快照目录 '%s'\n", KVS_FULL_PERSISTENCE_DIR);
        }
    }

    FILE* full_persistence_file = fopen(g_kvs_config.log_file_full_persistence, "a");
    if (full_persistence_file == NULL) {
        fprintf(stderr, "[Init] 警告：无法创建全量持久化日志文件 '%s'\n", g_kvs_config.log_file_full_persistence);
    } else {
        fclose(full_persistence_file);
        printf("[Init] 全量持久化日志文件 '%s' 已就绪\n", g_kvs_config.log_file_full_persistence);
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
        printf("[Snapshot-Loader] 未发现快照文件 '%s'，跳过全量加载。\n", g_kvs_config.log_file_full_persistence);
        return;
    }

    struct stat st;
    if (fstat(fd, &st) < 0) {
        perror("[Snapshot-Loader] 获取快照文件大小失败");
        close(fd);
        return;
    }

    if (st.st_size == 0) {
        printf("[Snapshot-Loader] 快照文件 '%s' 为空，跳过加载。\n", g_kvs_config.log_file_full_persistence);
        close(fd);
        return;
    }

    size_t file_size = (size_t)st.st_size;
    void* map_base = mmap(NULL, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map_base == MAP_FAILED) {
        perror("[Snapshot-Loader] mmap 快照文件失败");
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
                ret = kvs_rbtree_set(&global_rbtree, &key, &value);
                break;
            case KVS_DS_ARRAY:
                ret = kvs_array_set(&global_array, &key, &value);
                break;
            case KVS_DS_HASH:
                ret = kvs_hash_set(&global_hash, &key, &value);
                break;
            default:
                ret = kvs_rbtree_set(&global_rbtree, &key, &value);
                break;
        }

        if (ret == 0) {
            count++;
        }

        /* set 成功会把 *pkey/*pvalue 置 NULL 并托管；
         * set 失败则需要由这里兜底释放，避免泄露。
         */
        if (key)
            destory_msg_buffer(key);
        if (value)
            destory_msg_buffer(value);
    }

    munmap(map_base, file_size);
    close(fd);
    printf("[Snapshot-Loader] 加载完毕，共从快照恢复 %d 条记录。\n", count);
}

void dest_kvengine(void) {

#if ENABLE_ARRAY
    kvs_array_destory(&global_array);
#endif
#if ENABLE_RBTREE
    kvs_rbtree_destory(&global_rbtree);
#endif

#if ENABLE_HASH
    kvs_hash_destory(&global_hash);
#endif

#if ENABLE_IO_URING_AOF
    /* 关闭 io_uring AOF 子系统，确保所有 I/O 任务完成且内存释放干净 */
    aof_io_uring_shutdown();
#endif
}

int main(int argc, char* argv[]) {

    const char* cfgpath = "kvstore.conf";
    if (kvs_config_load(cfgpath) != 0) {
        fprintf(stderr, "[config] load failed: %s\n", cfgpath);
        return 1;
    }

    if (argc == 2) {
        g_kvs_config.port = atoi(argv[1]);
    }

    fprintf(stdout, "[kvs_config loaded from %s]\n", cfgpath);

    kvs_config_dump(stdout);

    init_kvengine();
    /* 主从角色以配置文件 replicaof 为准（替代 REPLICATION_ROLE/MASTER_*） */
    if (!g_kvs_config.replica_is_master) {
        int sync_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (sync_fd < 0) {
            perror("[Slave] socket for SYNC");
            return -1;
        }

        struct sockaddr_in master_addr;
        memset(&master_addr, 0, sizeof(master_addr));
        master_addr.sin_family = AF_INET;
        master_addr.sin_port = htons((unsigned short)g_kvs_config.master_port);
        master_addr.sin_addr.s_addr = inet_addr(g_kvs_config.master_host);

        while (connect(sync_fd, (struct sockaddr *)&master_addr,
                       sizeof(master_addr)) < 0) {
            printf("[Slave] 无法连接主机 %s:%d，200ms 后重试...\n",
                   g_kvs_config.master_host, g_kvs_config.master_port);
            close(sync_fd);
            usleep(20 * 1000);
            sync_fd = socket(AF_INET, SOCK_STREAM, 0);
            if (sync_fd < 0) {
                perror("[Slave] socket for SYNC");
                return -1;
            }
        }

        printf("[Slave] 已连接主机，发送 SYNC 命令...\n");

        const char *sync_cmd = "*1\r\n$4\r\nSYNC\r\n";
        if (send(sync_fd, sync_cmd, strlen(sync_cmd), 0) < 0) {
            perror("[Slave] send SYNC");
            close(sync_fd);
            return -1;
        }

        char resp_buf[256] = {0};
        ssize_t n = recv(sync_fd, resp_buf, sizeof(resp_buf) - 1, 0);
        if (n > 0) {
            printf("[Slave] 主机响应: %.*s\n", (int)n, resp_buf);
        }

        close(sync_fd);
        printf("[Slave] SYNC 已触发，开始监听 RDMA 端口等待快照传输...\n");

        char rdma_port[16];
        snprintf(rdma_port, sizeof(rdma_port), "%d", g_kvs_config.port);
        kvs_rdma_sync_recv(rdma_port, g_kvs_config.log_file_full_persistence);
    }




  

    // #if ENABLE_AOF
    // load_and_replay_commands();
    // #endif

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
            fprintf(stderr, "[config] invalid network-mode=%d\n", (int)g_kvs_config.network_mode);
            return 1;
    }

    dest_kvengine();
}
