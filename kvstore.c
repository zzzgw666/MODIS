// #include "server.h"

#include "kvstore.h"
#include <assert.h>

#if ENABLE_ARRAY
extern kvs_array_t global_array;
#endif

#if ENABLE_RBTREE
extern kvs_rbtree_t global_rbtree;
#endif

#if ENABLE_HASH
extern kvs_hash_t global_hash;
#endif

msg_buffer_t msg_buffer;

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
#if ENABLE_MEM_POOL
    kvs_pool_init_once();

    /* 如果内存池创建失败，就退回到系统 malloc */
    if (g_kvs_pool_inited != 1) {
        return malloc(size);
    }
    return mp_alloc(&g_kvs_pool, size);

#else
    return malloc(size);
#endif
}

void kvs_free(void* ptr) {

#if ENABLE_MEM_POOL
    mp_free_large(&g_kvs_pool, ptr);

#else
    return free(ptr);
#endif
}

const char* command[] = {"SET", "GET", "DEL", "MOD", "EXIST", "RSET", "RGET", "RDEL", "RMOD", "REXIST", "RSAVE", "HSET", "HGET", "HDEL", "HMOD", "HEXIST", "SAVE"};

enum {

    KVS_CMD_START = 0,
    // array
    KVS_CMD_SET = KVS_CMD_START,
    KVS_CMD_GET,
    KVS_CMD_DEL,
    KVS_CMD_MOD,
    KVS_CMD_EXIST,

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

    KVS_CMD_SAVE,

    KVS_CMD_COUNT,

};

const char* response[] = {

};

#define KVS_MAX_TOKENS 128

int kvs_split_token(char* msg, char* tokens[]) {

    if (msg == NULL || tokens == NULL)
        return -1;

    int idx = 0;
    char* token = strtok(msg, " ");
    while (token != NULL) {
        // printf("idx: %d, %s\n", idx, token);
        tokens[idx++] = token;
        token = strtok(NULL, " "); //请继续你上一个任务
    }
    // memset(msg, 0, sizeof(msg));
    return idx;
}

/*
tokens[0]:SET
tokens[1]:key
tokens[2]:value
*/

int kvs_filter_protocol(char** tokens, int count, char* response) {
    if (tokens == NULL || count == 0 || response == NULL)
        return -1;

    int cmd = KVS_CMD_START;
    for (cmd = KVS_CMD_START; cmd < KVS_CMD_COUNT; cmd++) {
        if (strcmp(tokens[0], command[cmd]) == 0) {
            break;
        }
    }

    int length = -1;
    int ret = 0;

    char* key = tokens[1];
    char* value = tokens[2];

    switch (cmd) {

#if ENABLE_ARRAY
        case KVS_CMD_SET:
            ret = kvs_array_set(&global_array, key, value);
            if (ret < 0) {
                length = sprintf(response, "ERROR\r\n");
            } else if (ret == 0) {
                length = sprintf(response, "OK\r\n");
            } else {
                length = sprintf(response, "EXIST\r\n");
            }

            break;
        case KVS_CMD_GET: {
            char* result = kvs_array_get(&global_array, key);
            if (result == NULL) {
                length = sprintf(response, "NO EXIST\r\n");
            } else {
                length = sprintf(response, "%s\r\n", result);
            }
            break;
        }

        case KVS_CMD_DEL:
            ret = kvs_array_del(&global_array, key);
            if (ret < 0) {
                length = sprintf(response, "DEL ERROR\r\n");
            } else if (ret == 0) {
                length = sprintf(response, "DEL OK\r\n");
            } else {
                length = sprintf(response, "DEL NO EXIST\r\n");
            }
            break;
        case KVS_CMD_MOD:
            ret = kvs_array_mod(&global_array, key, value);
            if (ret < 0) {
                length = sprintf(response, "ERROR\r\n");
            } else if (ret == 0) {
                length = sprintf(response, "OK\r\n");
            } else {
                length = sprintf(response, "NO EXIST\r\n");
            }
            break;
        case KVS_CMD_EXIST:
            ret = kvs_array_exsit(&global_array, key);
            if (ret == 0) {
                length = sprintf(response, "EXIST\r\n");
            } else {
                length = sprintf(response, "NO EXIST\r\n");
            }
            break;
#endif

#if ENABLE_RBTREE
        case KVS_CMD_RSET:
            // ret = kvs_array_set(&global_array, key, value);
            ret = kvs_rbtree_set(&global_rbtree, key, value);
            if (ret < 0) {
                length = sprintf(response, "ERROR\r\n");
            } else if (ret == 0) {
                length = sprintf(response, "OK\r\n");
            } else {
                length = sprintf(response, "EXIST\r\n");
            }

            break;

        case KVS_CMD_RGET: {
            char* result = kvs_rbtree_get(&global_rbtree, key);
            if (result == NULL) {
                length = sprintf(response, "NO EXIST\r\n");
            } else {
                length = sprintf(response, "%s\r\n", result);
            }
            break;
        }

        case KVS_CMD_RDEL:
            ret = kvs_rbtree_del(&global_rbtree, key);
            if (ret < 0) {
                length = sprintf(response, "DEL ERROR\r\n");
            } else if (ret == 0) {
                length = sprintf(response, "DEL OK\r\n");
            } else {
                length = sprintf(response, "DEL NO EXIST\r\n");
            }
            break;
        case KVS_CMD_RMOD:
            ret = kvs_rbtree_mod(&global_rbtree, key, value);
            if (ret < 0) {
                length = sprintf(response, "ERROR\r\n");
            } else if (ret == 0) {
                length = sprintf(response, "OK\r\n");
            } else {
                length = sprintf(response, "NO EXIST\r\n");
            }
            break;
        case KVS_CMD_REXIST:
            ret = kvs_rbtree_exsit(&global_rbtree, key);
            if (ret == 0) {
                length = sprintf(response, "EXIST\r\n");
            } else {
                length = sprintf(response, "NO EXIST\r\n");
            }
            break;

#if KVS_FULL_PERSISTENCE
        case KVS_CMD_RSAVE:
            ret = kvs_rbtree_load_in_file(&global_rbtree);
            if (ret < 0) {
                length = sprintf(response, "ERROR\r\n");
            } else if (ret == 0) {
                length = sprintf(response, "RSAVE SUCCESSFUL\r\n");
            }

            break;

#endif

#endif

#if ENABLE_HASH
        case KVS_CMD_HSET:
            // ret = kvs_array_set(&global_array, key, value);
            ret = kvs_hash_set(&global_hash, key, value);
            if (ret < 0) {
                length = sprintf(response, "ERROR\r\n");
            } else if (ret == 0) {
                length = sprintf(response, "OK\r\n");
            } else {
                length = sprintf(response, "EXIST\r\n");
            }

            break;

        case KVS_CMD_HGET: {
            char* result = kvs_hash_get(&global_hash, key);
            if (result == NULL) {
                length = sprintf(response, "NO EXIST\r\n");
            } else {
                length = sprintf(response, "%s\r\n", result);
            }
            break;
        }

        case KVS_CMD_HDEL:
            ret = kvs_hash_del(&global_hash, key);
            if (ret < 0) {
                length = sprintf(response, "DEL ERROR\r\n");
            } else if (ret == 0) {
                length = sprintf(response, "DEL OK\r\n");
            } else {
                length = sprintf(response, "DEL NO EXIST\r\n");
            }
            break;
        case KVS_CMD_HMOD:
            ret = kvs_hash_mod(&global_hash, key, value);
            if (ret < 0) {
                length = sprintf(response, "ERROR\r\n");
            } else if (ret == 0) {
                length = sprintf(response, "OK\r\n");
            } else {
                length = sprintf(response, "NO EXIST\r\n");
            }
            break;
        case KVS_CMD_HEXIST:
            ret = kvs_hash_exist(&global_hash, key);
            if (ret == 0) {
                length = sprintf(response, "EXIST\r\n");
            } else {
                length = sprintf(response, "NO EXIST\r\n");
            }
            break;
#endif

        case KVS_CMD_SAVE:
            flush_buffer_to_file(&msg_buffer);
            length = sprintf(response, "SAVE SUCCESSFUL\r\n");
            break;

            // #if KVS_FULL_PERSISTENCE
            // case KVS_CMD_SAVE:
            //     flush_buffer_to_file(&msg_buffer);
            //     length = sprintf(response, "SAVE SUCCESSFUL\r\n");
            //     break;
            // #endif

        default:
            assert(0);
            return -1;
            // assert(0);
    }
    return length;
}

int kvs_protocol(char* msg, int length, char* response) {

    if (msg == NULL || length <= 0 || response == NULL)
        return -1;

    // printf("len %d: msg %s\n", length, msg);

    char* tokens[KVS_MAX_TOKENS] = {0};
    int count = kvs_split_token(msg, tokens);

    if (count == -1)
        return -1;

    // memcpy(response, msg, length);

    int ret = kvs_filter_protocol(tokens, count, response);

    return ret;
}

void flush_buffer_to_file(msg_buffer_t* msg_buffer) {
    // 1. 打开文件（追加模式）
    FILE* file = fopen(LOG_FILE, "a");
    if (file == NULL) {
        perror("刷盘时打开文件失败");
        // 在实际应用中，这里需要有错误处理逻辑
        return;
    }

    // 2. 写入数据
    // printf("flush: %s, msg_buffer->mLength: length: %d\n",msg_buffer->msgs, msg_buffer->mLength);
    fwrite(msg_buffer->msgs, 1, msg_buffer->mLength, file);

    // 3. 立刻关闭文件
    fclose(file);

    memset(msg_buffer->msgs, 0, msg_buffer->mLength);
    msg_buffer->mLength = 0; // 清空内存缓冲区
    // printf("[System] 缓冲区已安全刷入磁盘并关闭文件。\n");
}

//增量式持久化
int kvs_protocol_incremental_persistence(char* msg, int length, char* response) {

    //命令的执行
    char* msg_ = (char*)kvs_malloc(length + 1);
    memcpy(msg_, msg, length);

    int ret = kvs_protocol(msg, length, response);

    if (ret == -1) {
        kvs_free(msg_);
        return -1;
    }

    if (strncmp(msg_, "SAVE", 4) == 0) {

        kvs_free(msg_);
        return ret;
    }

    //执行完再缓存一下
    if (length > MAX_MSG_BUFFER_LENGTH) {
        printf("cmd length too long\n");

        kvs_free(msg_);
        return 0;
    }

    if (msg_buffer.mLength + length + 2 > MAX_MSG_BUFFER_LENGTH) {
        // printf("!! msg_ : %s\n", msg_);
        flush_buffer_to_file(&msg_buffer);
    }

    memcpy(msg_buffer.msgs + msg_buffer.mLength, msg_, length);
    msg_buffer.mLength += length;
    msg_buffer.msgs[msg_buffer.mLength] = '\n';
    msg_buffer.mLength++;

    kvs_free(msg_);
    return ret;
}

#if KVS_FULL_PERSISTENCE

void load_kv_data() {
    // 1. 打开全量快照文件
    FILE* file = fopen(LOG_FILE_FULL_PERSISTENCE, "r");
    if (file == NULL) {
        printf("[Snapshot-Loader] 未发现快照文件 '%s'，跳过全量加载。\n", LOG_FILE_FULL_PERSISTENCE);
        return;
    }

    printf("[Snapshot-Loader] 正在从 '%s' 加载数据到红黑树...\n", LOG_FILE_FULL_PERSISTENCE);

    char line[MAX_VALUE_LEN + MAX_KEY_LEN];
    char key[MAX_KEY_LEN];     // 假设 key 不超过 255 字节
    char value[MAX_VALUE_LEN]; // 假设 value 不超过 255 字节
    int count = 0;

    // 2. 逐行读取
    while (fgets(line, sizeof(line), file) != NULL) {
        // 去掉末尾换行符
        line[strcspn(line, "\n")] = 0;

        // 3. 解析 key 和 value
        // 使用 sscanf 解析以空格分隔的两个字符串
        // %s 读取到空格为止，%[^\n] 读取剩下的所有内容（包括带空格的 value）
        if (sscanf(line, "%s %[^\n]", key, value) >= 2) {

            // 4. 调用你现有的 set 函数插入红黑树
            int ret = kvs_rbtree_set(&global_rbtree, key, value);
            // printf("ret: %d\n", ret);
            if (ret == 0) {
                // printf("count: %d\n", count);
                count++;
            } else if (ret == 1) {
                // 如果快照里有重复的 key（理论上 RSAVE 不会产生这种情况）
                // printf("[Warning] Key '%s' already exists.\n", key);
            }
        }
    }

    // 5. 关闭文件
    fclose(file);
    printf("[Snapshot-Loader] 加载完毕，共成功导入 %d 条记录。\n", count);
}

#endif

void load_and_replay_commands() {
    FILE* file = fopen(LOG_FILE, "r");
    if (file == NULL) {
        printf("[Loader] 日志文件 '%s' 不存在，作为新服务启动。\n", LOG_FILE);
        return;
    }
    printf("[Loader] 发现历史日志，开始从 '%s' 加载并重放指令...\n", LOG_FILE);

    // 准备一个临时的行缓冲区和一个响应区
    // char *line_buffer = (char *)kvs_malloc(MAX_MSG_BUFFER_LENGTH);
    char line_buffer[MAX_MSG_BUFFER_LENGTH];
    char replay_response[MAX_MSG_BUFFER_LENGTH];

    // 2. 循环逐行读取文件
    while (fgets(line_buffer, sizeof(line_buffer), file) != NULL) {
        // a. fgets会把末尾的换行符'\n'也读进来，我们需要去掉它
        line_buffer[strcspn(line_buffer, "\n")] = 0;

        int len = strlen(line_buffer);
        // b. 如果是空行，则跳过
        if (len == 0) {
            continue;
        }

        // c. 【核心】调用协议函数，重放指令
        // 在重放期间，我们通常不关心 response 的内容，因为目的只是恢复状态
        kvs_protocol(line_buffer, len, replay_response);
        // printf("replay_response: %s\n",replay_response);
    }

    // 3. 关闭文件
    fclose(file);
    printf("[Loader] 所有历史指令已重放完毕，服务状态已恢复。\n");
}

int init_kvengine(void) {

#if ENABLE_ARRAY
    memset(&global_array, 0, sizeof(kvs_array_t));
    kvs_array_creat(&global_array);
#endif

#if ENABLE_RBTREE
    memset(&global_rbtree, 0, sizeof(kvs_rbtree_t));
    kvs_rbtree_create(&global_rbtree);
#endif

#if ENABLE_HASH
    memset(&global_hash, 0, sizeof(kvs_hash_t));
    kvs_hash_create(&global_hash);
#endif

    msg_buffer.msgs = (char*)kvs_malloc(MAX_MSG_BUFFER_LENGTH);
    msg_buffer.mLength = 0;
    return 0;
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

    kvs_free(msg_buffer.msgs);
    msg_buffer.mLength = 0;
}

int main(int argc, char* argv[]) {

    if (argc != 2) {
        return -1;
    }

    int port = atoi(argv[1]);

    init_kvengine();

    load_and_replay_commands();

    load_kv_data();

#if (NETWORK_SELECT == NETWORK_REACTOR)
    // reactor_start(port, kvs_protocol);
    reactor_start(port, kvs_protocol_incremental_persistence);
#endif

#if (NETWORK_SELECT == NETWORK_NTYCO)
    ntyco_start(port, kvs_protocol_incremental_persistence);
#endif

#if (NETWORK_SELECT == NETWORK_PROACTOR)
    proactor_start(port, kvs_protocol_incremental_persistence);
#endif

    dest_kvengine();
}