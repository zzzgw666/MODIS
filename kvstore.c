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
    return mp_calloc(&g_kvs_pool, size);

#else
    return malloc(size);
#endif
}

void kvs_free(void* ptr) {

    if(ptr == NULL) return;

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

#define KVS_MAX_TOKENS 104857
/**
 * @param msg: 原始数据指针（前4字节是长度头）
 * @param length: 已经解析出来的消息体长度（不含4字节头）
 * @param tokens: 存储分割后的指针数组
 */
int kvs_split_token(char* msg, int* length, char* tokens[]) {
    if (msg == NULL || tokens == NULL || *length <= 0)
        return -1;

    // 实际文字内容的起始位置（跳过4字节长度头）
    char* data = msg + 4;

    // 初始化指针
    tokens[0] = NULL; // CMD
    tokens[1] = NULL; // KEY
    tokens[2] = NULL; // VALUE

    // 1. 手动寻找第一个空格 (CMD 结束)
    int first_space_pos = -1;
    for (int i = 0; i < (*length); i++) {
        if (data[i] == ' ') {
            first_space_pos = i;
            break;
        }
    }

    if (first_space_pos == -1) {
        // 如果没找到空格，说明整段消息可能就是一个命令（如 "RSAVE"）
        // 此时我们需要手动补 \0，因为后面要按字符串处理
        // 注意：这要求调用方保证 msg+4 后面有足够的空间或不在乎原数据被改
        data[(*length)] = '\0';
        tokens[0] = data;
        (*length) = 0;
        return 1;
    }

    data[first_space_pos] = '\0'; // 截断得到 CMD
    tokens[0] = data;

    // 2. 手动寻找第二个空格 (KEY 结束)
    int second_space_pos = -1;
    for (int i = first_space_pos + 1; i < (*length); i++) {
        if (data[i] == ' ') {
            second_space_pos = i;
            break;
        }
    }

    if (second_space_pos == -1) {
        // 只有 CMD 和 KEY，没有 VALUE
        tokens[1] = data + first_space_pos + 1;
        // 同样在末尾补 \0 确保 KEY 字符串安全
        data[*length] = '\0';
        //  printf("cmd: %s\nkey: %s\nno value\n", tokens[0], tokens[1]);
        (*length) = 0;
        return 2;
    }

    data[second_space_pos] = '\0'; // 截断得到 KEY
    tokens[1] = data + first_space_pos + 1;

    // 3. 提取 VALUE (二进制安全提取)
    // Value 的起始位置是第二个空格之后
    char* value_ptr = data + second_space_pos + 1;

    // Value 的真实长度 = 总长度 - (第二个空格的索引 + 1)
    int value_len = *length - (second_space_pos + 1);

    if (value_len > 0) {
        // // 按照物理长度分配内存
        // tokens[2] = (char*)malloc(value_len + 1);
        // if (tokens[2] == NULL) {
        //     (*length) = 0;
        //     return -1;
        // }

        // // 使用 memcpy 拷贝，保证中间的空格、换行、\0 全部被原样搬运
        // memcpy(tokens[2], value_ptr, value_len);

        // 补上结束符，方便 printf 打印。但对于存储来说，它不影响二进制内容
        tokens[2] = data + second_space_pos + 1;
        tokens[2][value_len] = '\0';
    }

    (*length) = value_len;
    // // 在函数末尾修改打印
    // if (tokens[2] != NULL) {
    //     // 如果长度超过 100，只打印前 100 个字符预览
    //     printf("cmd: %s\nkey: %s\nvalue_length: %d\nvalue_preview: |%s|\n", tokens[0], tokens[1], *length, tokens[2]);
    // } else {
    //     printf("cmd: %s\nkey: %s\nno value\n", tokens[0], tokens[1]);
    // }
    return 3;
}

// 辅助函数：构建带 4 字节头的响应包
// 返回值：总包长度 (header + body)
static int kvs_build_response(char** response_ptr, const char* content, int content_len) {
    if (content == NULL) return -1;

    // 1. 申请内存：4 字节头 + 内容长度 + 1 字节预留位(\0)
    int total_len = content_len + 4;
    *response_ptr = (char*)kvs_malloc(total_len + 1);  
    if (*response_ptr == NULL) return -1;

    // 2. 填入 4 字节头（转换为网络字节序/大端）
    uint32_t net_len = htonl(content_len);
    memcpy(*response_ptr, &net_len, 4);

    // 3. 填入内容
    memcpy(*response_ptr + 4, content, content_len);

    // 4. 补一个 \0 方便打印调试（不计入总长度）
    (*response_ptr)[total_len] = '\0';
    // printf("total_len: %d\n",total_len);
    return total_len;
}

#if ENABLE_LONG_MESSAGE
// 注意：response 改成了 char** 才能修改外部的 wbuffer 指针

int kvs_filter_protocol(char** tokens, int count, char** response, int value_length) {
    if (tokens == NULL || count == 0 || response == NULL)
        return -1;

    int cmd = KVS_CMD_START;
    for (cmd = KVS_CMD_START; cmd < KVS_CMD_COUNT; cmd++) {
        if (strcmp(tokens[0], command[cmd]) == 0) {
            break;
        }
    }

    int length = -1; // 这里的 length 最终代表回发的 wlength (含头)
    int ret = 0;

    char* key = tokens[1];
    char* value = tokens[2];

    switch (cmd) {

#if ENABLE_ARRAY
        case KVS_CMD_SET:
            ret = kvs_array_set(&global_array, key, value);
            if (ret < 0) {
                length = kvs_build_response(response, "ERROR\r\n", 7);
            } else if (ret == 0) {
                length = kvs_build_response(response, "OK\r\n", 4);
            } else {
                length = kvs_build_response(response, "EXIST\r\n", 7);
            }
            break;

        case KVS_CMD_GET: {
            char* result = kvs_array_get(&global_array, key);
            if (result == NULL) {
                length = kvs_build_response(response, "NO EXIST\r\n", 10);
            } else {
                length = kvs_build_response(response, result, strlen(result));
            }
            break;
        }

        case KVS_CMD_DEL:
            ret = kvs_array_del(&global_array, key);
            if (ret < 0) {
                length = kvs_build_response(response, "DEL ERROR\r\n", 11);
            } else if (ret == 0) {
                length = kvs_build_response(response, "DEL OK\r\n", 8);
            } else {
                length = kvs_build_response(response, "DEL NO EXIST\r\n", 14);
            }
            break;

        case KVS_CMD_MOD:
            ret = kvs_array_mod(&global_array, key, value);
            if (ret < 0) {
                length = kvs_build_response(response, "ERROR\r\n", 7);
            } else if (ret == 0) {
                length = kvs_build_response(response, "OK\r\n", 4);
            } else {
                length = kvs_build_response(response, "NO EXIST\r\n", 10);
            }
            break;

        case KVS_CMD_EXIST:
            ret = kvs_array_exsit(&global_array, key);
            if (ret == 0) {
                length = kvs_build_response(response, "EXIST\r\n", 7);
            } else {
                length = kvs_build_response(response, "NO EXIST\r\n", 10);
            }
            break;
#endif

#if ENABLE_RBTREE
        case KVS_CMD_RSET:
            ret = kvs_rbtree_set(&global_rbtree, key, value, value_length);
            if (ret < 0) {
                length = kvs_build_response(response, "ERROR\r\n", 7);
            } else if (ret == 0) {
                length = kvs_build_response(response, "OK\r\n", 4);
            } else {
                length = kvs_build_response(response, "EXIST\r\n", 7);
            }
            break;

        case KVS_CMD_RGET: {
            // printf("KVS_CMD_RGET\n");
            char* result = kvs_rbtree_get(&global_rbtree, key);
            if (result == NULL) {
                length = kvs_build_response(response, "NO EXIST\r\n", 10);
            } else {
                // 如果是长文章，strlen 也是二进制安全的，因为你之前存入时补了 \0
                // printf("!!! %s %ld\n", result, strlen(result));
                length = kvs_build_response(response, result, strlen(result));
            }
            break;
        }

        case KVS_CMD_RDEL:
            ret = kvs_rbtree_del(&global_rbtree, key);
            if (ret < 0) length = kvs_build_response(response, "DEL ERROR\r\n", 11);
            else if (ret == 0) length = kvs_build_response(response, "DEL OK\r\n", 8);
            else length = kvs_build_response(response, "DEL NO EXIST\r\n", 14);
            break;

        case KVS_CMD_RMOD:
            ret = kvs_rbtree_mod(&global_rbtree, key, value, value_length);
            if (ret < 0) length = kvs_build_response(response, "ERROR\r\n", 7);
            else if (ret == 0) length = kvs_build_response(response, "OK\r\n", 4);
            else length = kvs_build_response(response, "NO EXIST\r\n", 10);
            break;

        case KVS_CMD_REXIST:
            ret = kvs_rbtree_exsit(&global_rbtree, key);
            if (ret == 0) length = kvs_build_response(response, "EXIST\r\n", 7);
            else length = kvs_build_response(response, "NO EXIST\r\n", 10);
            break;

#if KVS_FULL_PERSISTENCE
        case KVS_CMD_RSAVE:
            ret = kvs_rbtree_load_in_file(&global_rbtree);
            if (ret < 0) length = kvs_build_response(response, "ERROR\r\n", 7);
            else length = kvs_build_response(response, "RSAVE SUCCESSFUL\r\n", 18);
            break;
#endif
#endif

#if ENABLE_HASH
        case KVS_CMD_HSET:
            ret = kvs_hash_set(&global_hash, key, value);
            if (ret < 0) length = kvs_build_response(response, "ERROR\r\n", 7);
            else if (ret == 0) length = kvs_build_response(response, "OK\r\n", 4);
            else length = kvs_build_response(response, "EXIST\r\n", 7);
            break;

        case KVS_CMD_HGET: {
            char* result = kvs_hash_get(&global_hash, key);
            if (result == NULL) length = kvs_build_response(response, "NO EXIST\r\n", 10);
            else length = kvs_build_response(response, result, strlen(result));
            break;
        }

        case KVS_CMD_HDEL:
            ret = kvs_hash_del(&global_hash, key);
            if (ret < 0) length = kvs_build_response(response, "DEL ERROR\r\n", 11);
            else if (ret == 0) length = kvs_build_response(response, "DEL OK\r\n", 8);
            else length = kvs_build_response(response, "DEL NO EXIST\r\n", 14);
            break;

        case KVS_CMD_HMOD:
            ret = kvs_hash_mod(&global_hash, key, value);
            if (ret < 0) length = kvs_build_response(response, "ERROR\r\n", 7);
            else if (ret == 0) length = kvs_build_response(response, "OK\r\n", 4);
            else length = kvs_build_response(response, "NO EXIST\r\n", 10);
            break;

        case KVS_CMD_HEXIST:
            ret = kvs_hash_exist(&global_hash, key);
            if (ret == 0) length = kvs_build_response(response, "EXIST\r\n", 7);
            else length = kvs_build_response(response, "NO EXIST\r\n", 10);
            break;
#endif

        case KVS_CMD_SAVE:
            flush_buffer_to_file(&msg_buffer);
            length = kvs_build_response(response, "SAVE SUCCESSFUL\r\n", 17);
            break;

        default:
            length = kvs_build_response(response, "UNKNOWN COMMAND\r\n", 17);
            break;
    }

    return length; // 返回包含 4 字节头的总长度
}


#else
// 注意：response 改成了 char** 才能修改外部的 wbuffer 指针
int kvs_filter_protocol(char** tokens, int count, char** response, int value_length) {
    if (tokens == NULL || count == 0 || response == NULL)
        return -1;

    int cmd = KVS_CMD_START;
    for (cmd = KVS_CMD_START; cmd < KVS_CMD_COUNT; cmd++) {
        if (strcmp(tokens[0], command[cmd]) == 0) {
            break;
        }
    }

    int length = -1; // 这里的 length 最终代表回发的 wlength (含头)
    int ret = 0;

    char* key = tokens[1];
    char* value = tokens[2];

    switch (cmd) {

#if ENABLE_ARRAY
        case KVS_CMD_SET:
            ret = kvs_array_set(&global_array, key, value);
            if (ret < 0) {
                length = kvs_build_response(response, "ERROR\r\n", 7);
            } else if (ret == 0) {
                length = kvs_build_response(response, "OK\r\n", 4);
            } else {
                length = kvs_build_response(response, "EXIST\r\n", 7);
            }
            break;

        case KVS_CMD_GET: {
            char* result = kvs_array_get(&global_array, key);
            if (result == NULL) {
                length = kvs_build_response(response, "NO EXIST\r\n", 10);
            } else {
                length = kvs_build_response(response, result, strlen(result));
            }
            break;
        }

        case KVS_CMD_DEL:
            ret = kvs_array_del(&global_array, key);
            if (ret < 0) {
                length = kvs_build_response(response, "DEL ERROR\r\n", 11);
            } else if (ret == 0) {
                length = kvs_build_response(response, "DEL OK\r\n", 8);
            } else {
                length = kvs_build_response(response, "DEL NO EXIST\r\n", 14);
            }
            break;

        case KVS_CMD_MOD:
            ret = kvs_array_mod(&global_array, key, value);
            if (ret < 0) {
                length = kvs_build_response(response, "ERROR\r\n", 7);
            } else if (ret == 0) {
                length = kvs_build_response(response, "OK\r\n", 4);
            } else {
                length = kvs_build_response(response, "NO EXIST\r\n", 10);
            }
            break;

        case KVS_CMD_EXIST:
            ret = kvs_array_exsit(&global_array, key);
            if (ret == 0) {
                length = kvs_build_response(response, "EXIST\r\n", 7);
            } else {
                length = kvs_build_response(response, "NO EXIST\r\n", 10);
            }
            break;
#endif

#if ENABLE_RBTREE
        case KVS_CMD_RSET:
            ret = kvs_rbtree_set(&global_rbtree, key, value);
            if (ret < 0) {
                length = kvs_build_response(response, "ERROR\r\n", 7);
            } else if (ret == 0) {
                length = kvs_build_response(response, "OK\r\n", 4);
            } else {
                length = kvs_build_response(response, "EXIST\r\n", 7);
            }
            break;

        case KVS_CMD_RGET: {
            char* result = kvs_rbtree_get(&global_rbtree, key);
            if (result == NULL) {
                length = kvs_build_response(response, "NO EXIST\r\n", 10);
            } else {
                // 如果是长文章，strlen 也是二进制安全的，因为你之前存入时补了 \0
                length = kvs_build_response(response, result, strlen(result));
            }
            break;
        }

        case KVS_CMD_RDEL:
            ret = kvs_rbtree_del(&global_rbtree, key);
            if (ret < 0) length = kvs_build_response(response, "DEL ERROR\r\n", 11);
            else if (ret == 0) length = kvs_build_response(response, "DEL OK\r\n", 8);
            else length = kvs_build_response(response, "DEL NO EXIST\r\n", 14);
            break;

        case KVS_CMD_RMOD:
            ret = kvs_rbtree_mod(&global_rbtree, key, value);
            if (ret < 0) length = kvs_build_response(response, "ERROR\r\n", 7);
            else if (ret == 0) length = kvs_build_response(response, "OK\r\n", 4);
            else length = kvs_build_response(response, "NO EXIST\r\n", 10);
            break;

        case KVS_CMD_REXIST:
            ret = kvs_rbtree_exsit(&global_rbtree, key);
            if (ret == 0) length = kvs_build_response(response, "EXIST\r\n", 7);
            else length = kvs_build_response(response, "NO EXIST\r\n", 10);
            break;

#if KVS_FULL_PERSISTENCE
        case KVS_CMD_RSAVE:
            ret = kvs_rbtree_load_in_file(&global_rbtree);
            if (ret < 0) length = kvs_build_response(response, "ERROR\r\n", 7);
            else length = kvs_build_response(response, "RSAVE SUCCESSFUL\r\n", 18);
            break;
#endif
#endif

#if ENABLE_HASH
        case KVS_CMD_HSET:
            ret = kvs_hash_set(&global_hash, key, value);
            if (ret < 0) length = kvs_build_response(response, "ERROR\r\n", 7);
            else if (ret == 0) length = kvs_build_response(response, "OK\r\n", 4);
            else length = kvs_build_response(response, "EXIST\r\n", 7);
            break;

        case KVS_CMD_HGET: {
            char* result = kvs_hash_get(&global_hash, key);
            if (result == NULL) length = kvs_build_response(response, "NO EXIST\r\n", 10);
            else length = kvs_build_response(response, result, strlen(result));
            break;
        }

        case KVS_CMD_HDEL:
            ret = kvs_hash_del(&global_hash, key);
            if (ret < 0) length = kvs_build_response(response, "DEL ERROR\r\n", 11);
            else if (ret == 0) length = kvs_build_response(response, "DEL OK\r\n", 8);
            else length = kvs_build_response(response, "DEL NO EXIST\r\n", 14);
            break;

        case KVS_CMD_HMOD:
            ret = kvs_hash_mod(&global_hash, key, value);
            if (ret < 0) length = kvs_build_response(response, "ERROR\r\n", 7);
            else if (ret == 0) length = kvs_build_response(response, "OK\r\n", 4);
            else length = kvs_build_response(response, "NO EXIST\r\n", 10);
            break;

        case KVS_CMD_HEXIST:
            ret = kvs_hash_exist(&global_hash, key);
            if (ret == 0) length = kvs_build_response(response, "EXIST\r\n", 7);
            else length = kvs_build_response(response, "NO EXIST\r\n", 10);
            break;
#endif

        case KVS_CMD_SAVE:
            flush_buffer_to_file(&msg_buffer);
            length = kvs_build_response(response, "SAVE SUCCESSFUL\r\n", 17);
            break;

        default:
            length = kvs_build_response(response, "UNKNOWN COMMAND\r\n", 17);
            break;
    }
    return length; // 返回包含 4 字节头的总长度
}

#endif


int kvs_protocol(char* msg, int length, char** response) {

    if (msg == NULL || length <= 0 || response == NULL)
        return -1;

    // printf("len %d: msg %s\n", length, msg);

    char* tokens[3] = {0};
    int count = kvs_split_token(msg, &length, tokens);

    if (count == -1)
        return -1;

    // memcpy(response, msg, length);

    int ret = kvs_filter_protocol(tokens, count, response, length);

    return ret;
}

void flush_buffer_to_file(msg_buffer_t* msg_buffer) {
    if (msg_buffer->mLength == 0) return;

    /* ✅ 修改部分：使用 "ab" (二进制追加) 模式打开，确保跨平台换行符不被干扰 */
    FILE* file = fopen(LOG_FILE, "ab");
    if (file == NULL) {
        perror("AOF 刷盘时打开文件失败");
        return;
    }

    /* ✅ 修改部分：直接将内存缓冲区按字节数一次性写入，保持紧凑存储 */
    fwrite(msg_buffer->msgs, 1, msg_buffer->mLength, file);
    fclose(file);

    msg_buffer->mLength = 0; // 清空内存缓冲区
    printf("[AOF] 缓冲区数据已安全刷入二进制日志文件。\n");
}

//增量式持久化

// // 增量式持久化 - 纯二进制流追加
// int kvs_protocol_incremental_persistence(char* msg, int length, char** response) {
//     /* ✅ 修改部分：计算含 4 字节头的总长度，并预先拷贝一份原始数据，
//        因为 kvs_protocol 内部会原地修改（截断） msg 内容 */
//     int full_packet_len = length + 4;
//     char* msg_copy = (char*)kvs_malloc(full_packet_len);
//     if (!msg_copy) return -1;
//     memcpy(msg_copy, msg, full_packet_len);

//     // 执行命令（注意：msg 的内容在此调用后会被 split_token 插入 '\0' 破坏掉）
//     int ret = kvs_protocol(msg, length, response);

//     /* ✅ 修改部分：仅在业务逻辑成功(ret != -1) 且不是 SAVE 命令时才记录日志 */
//     if (ret == -1) {
//         kvs_free(msg_copy);
//         return -1;
//     }

//     // 过滤 SAVE 命令：SAVE 指令在 msg + 4 的位置
//     if (strncmp(msg_copy + 4, "SAVE", 4) == 0) {
//         kvs_free(msg_copy);
//         return ret;
//     }

//     /* ✅ 修改部分：检查缓冲区空间，如果塞不下当前的 full_packet_len，则先刷盘 */
//     if (msg_buffer.mLength + full_packet_len > MAX_MSG_BUFFER_LENGTH) {
//         flush_buffer_to_file(&msg_buffer);
//     }

//     /* ✅ 修改部分：一股脑拷贝完整的二进制包（含头），不加任何换行符 \n */
//     memcpy(msg_buffer.msgs + msg_buffer.mLength, msg_copy, full_packet_len);
//     msg_buffer.mLength += full_packet_len;

//     kvs_free(msg_copy);
//     return ret;
// }


// 增量式持久化 - 处理被拆解出来的每一条子命令
int kvs_protocol_incremental_persistence(char* msg, int length, char** response) {
    // 计算包含子头部的总长度
    int full_packet_len = length + 4;

    /* ✅ 修改部分：必须先拷贝原始数据。
       因为 kvs_protocol 会调用 split_token，后者会在 msg 指向的内存里写 '\0'。
       如果不拷贝，大包中下一条命令的长度头会被破坏。 */
    char* msg_copy = (char*)kvs_malloc(full_packet_len + 1); 
    if (!msg_copy) return -1;
    memcpy(msg_copy, msg, full_packet_len);
    msg_copy[full_packet_len] = '\0'; // 强制封底，双重保险

    /* ✅ 修改部分：使用副本 msg_copy 执行业务逻辑，保护原始 msg 缓冲区 */
    int ret = kvs_protocol(msg_copy, length, response);

    // 仅在业务逻辑成功且不是 SAVE 时记录日志
    if (ret == -1) {
        kvs_free(msg_copy);
        return -1;
    }

    if (strncmp(msg_copy + 4, "SAVE", 4) == 0) {
        kvs_free(msg_copy);
        return ret;
    }

    // AOF 缓冲区管理
    if (msg_buffer.mLength + full_packet_len > MAX_MSG_BUFFER_LENGTH) {
        flush_buffer_to_file(&msg_buffer);
    }

    // 存入 AOF 日志 (紧凑存储，不带 '\0')
    memcpy(msg_buffer.msgs + msg_buffer.mLength, msg_copy, full_packet_len);
    msg_buffer.mLength += full_packet_len;

    kvs_free(msg_copy);
    return ret;
}


/* ✅ 最终修正：使用堆内存管理响应指针栈，支持超大规模批量处理 */
int kvs_protocol_batch_wrapper(char* msg, int length, char** response) {
    if (msg == NULL || length < 4)
        return -1;

    // 1. 获取整个大包的总长度 L
    uint32_t L_net;
    memcpy(&L_net, msg, 4);
    uint32_t L = ntohl(L_net);

    char* current_ptr = msg + 4; 
    uint32_t processed = 0;
    int last_ret = 0;

    /* ✅ 修改点 1：将指针栈改为堆分配 */
    // 申请一个能存放 KVS_MAX_TOKENS 个 char* 的数组
    char** responses_stack = (char**)kvs_malloc(sizeof(char*) * KVS_MAX_TOKENS);
    if (responses_stack == NULL) return -1;
    memset(responses_stack, 0, sizeof(char*) * KVS_MAX_TOKENS);

    int responses_count = 0;
    uint32_t total_responses_payload_size = 0; 

    // 2. 循环拆解并执行命令
    while (processed < L && responses_count < KVS_MAX_TOKENS) {
        uint32_t sub_len_net;
        memcpy(&sub_len_net, current_ptr, 4);
        uint32_t sub_len = ntohl(sub_len_net);
        
        // printf("[Debug] 收到请求子包: 长度=%u\n", sub_len);

        last_ret = kvs_protocol_incremental_persistence(current_ptr, (int)sub_len, &responses_stack[responses_count]);

        if (responses_stack[responses_count] != NULL) {
            uint32_t sub_res_len_net;
            memcpy(&sub_res_len_net, responses_stack[responses_count], 4);
            uint32_t sub_res_len = ntohl(sub_res_len_net);
            
            // 累计子包物理全长：4字节头 + 内容 + 1字节 '\0'
            total_responses_payload_size += (sub_res_len + 4 + 1);
            responses_count++;
        }

        uint32_t step = 4 + sub_len + 1;
        current_ptr += step;
        processed += step;
    }

    /* ✅ 修改点 2：合并逻辑 */
    int final_wlength = 0;
    if (responses_count > 0) {
        *response = (char*)kvs_malloc(total_responses_payload_size + 4);
        if (*response != NULL) {
            // 写入总长度头
            uint32_t net_total_payload_L = htonl(total_responses_payload_size);
            memcpy(*response, &net_total_payload_L, 4);

            char* dest_ptr = *response + 4; 
            for (int i = 0; i < responses_count; i++) {
                char* sub_res_ptr = responses_stack[i];
                
                uint32_t sub_res_body_len_net;
                memcpy(&sub_res_body_len_net, sub_res_ptr, 4);
                uint32_t sub_res_full_size = ntohl(sub_res_body_len_net) + 4 + 1;

                memcpy(dest_ptr, sub_res_ptr, sub_res_full_size);
                dest_ptr += sub_res_full_size;

                // 拷贝完立刻释放子回复内存块
                kvs_free(sub_res_ptr);
                responses_stack[i] = NULL;
            }
            final_wlength = (int)(total_responses_payload_size + 4);
        }
    }

    /* ✅ 修改点 3：释放堆上的指针栈内存 */
    // 即使发生错误，也要确保释放这个临时数组
    if (responses_stack != NULL) {
        // 如果是因为出错提前退出，需要清理没来得及合并的子包
        for (int i = 0; i < responses_count; i++) {
            if (responses_stack[i]) kvs_free(responses_stack[i]);
        }
        kvs_free(responses_stack);
    }

    return final_wlength;
}


#if KVS_FULL_PERSISTENCE


void load_kv_data() {
    // 1. 以二进制只读模式打开文件
    FILE* file = fopen(LOG_FILE_FULL_PERSISTENCE, "rb");
    if (file == NULL) {
        printf("[Snapshot-Loader] 未发现快照文件 '%s'，跳过全量加载。\n", LOG_FILE_FULL_PERSISTENCE);
        return;
    }

    printf("[Snapshot-Loader] 正在从二进制快照 '%s' 恢复数据...\n", LOG_FILE_FULL_PERSISTENCE);

    uint32_t net_total_len;
    int count = 0;

    // 2. 循环读取：先读取 4 字节的“总长度头”
    while (fread(&net_total_len, sizeof(uint32_t), 1, file) == 1) {
        
        // 3. 解析该条记录的总长度 (Key + 空格 + 纯Value)
        uint32_t total_len = ntohl(net_total_len);

        // 4. 动态分配内存来读取这一整条记录
        // 多给 1 字节位置存 '\0' 以防万一
        char *load_buf = (char *)kvs_malloc(total_len + 1);
        if (load_buf == NULL) {
            printf("[Snapshot-Loader] 内存分配失败\n");
            break;
        }

        // 5. 读取 total_len 字节的内容
        if (fread(load_buf, 1, total_len, file) != total_len) {
            printf("[Snapshot-Loader] 文件损坏，读取中断\n");
            kvs_free(load_buf);
            break;
        }
        load_buf[total_len] = '\0'; // 逻辑封底

        // 6. 手动拆分 Key 和 Value
        // 我们约定的格式是 [Key][空格][Value]，所以寻找第一个空格
        char *space_ptr = NULL;
        for (uint32_t i = 0; i < total_len; i++) {
            if (load_buf[i] == ' ') {
                space_ptr = &load_buf[i];
                break;
            }
        }

        if (space_ptr != NULL) {
            // 原地截断，使 load_buf 变成 Key 字符串
            *space_ptr = '\0';
            
            char *key = load_buf;
            char *pure_value = space_ptr + 1;
            
            // 计算纯 Value 的长度 = 总长 - (Key长度 + 1个空格)
            int key_len = (int)(space_ptr - load_buf);
            int v_len = (int)(total_len - key_len - 1);

            // 7. 调用 set 函数存入红黑树
            // 注意：kvs_rbtree_set 内部会执行自己的 malloc 和 memcpy
            int ret = kvs_rbtree_set(&global_rbtree, key, pure_value, v_len);
            
            if (ret == 0 || ret == 1) {
                count++;
            }
        }

        // 8. 释放当前条目的临时缓冲区
        kvs_free(load_buf);
    }

    // 9. 关闭文件
    fclose(file);
    printf("[Snapshot-Loader] 加载完毕，共从二进制快照恢复 %d 条记录。\n", count);
}

#endif

void load_and_replay_commands() {
    /* ✅ 修改部分：使用 "rb" (二进制只读) 模式打开 */
    FILE* file = fopen(LOG_FILE, "rb");
    if (file == NULL) {
        printf("[Loader] 日志文件 '%s' 不存在，作为新服务启动。\n", LOG_FILE);
        return;
    }
    printf("[Loader] 发现二进制历史日志，开始精准重放...\n");

    uint32_t net_len;
    char* replay_response_ptr = NULL;
    int count = 0;

    /* ✅ 修改部分：废弃 fgets，改用 fread 先读取 4 字节长度头 */
    while (fread(&net_len, 1, 4, file) == 4) {
        // 解析内容长度
        uint32_t body_len = ntohl(net_len);

        /* ✅ 修改部分：根据解析出的长度动态分配临时内存，构造完整包 [4B头 + Body] */
        char* cmd_packet = (char*)malloc(body_len + 5); // +5 为了 split_token 补 \0 安全
        if (!cmd_packet) break;

        // 将头存回 buffer 起始位置
        memcpy(cmd_packet, &net_len, 4);

        // 精准读取 body_len 字节的内容到 buffer+4 的位置
        size_t n = fread(cmd_packet + 4, 1, body_len, file);
        if (n != body_len) {
            printf("[Loader] 警告：读取指令内容不完整，日志可能损坏。\n");
            free(cmd_packet);
            break;
        }

        /* ✅ 修改部分：调用协议函数重放。注意传入的是包含头的 buffer 和 body 长度 */
        kvs_protocol(cmd_packet, (int)body_len, &replay_response_ptr);

        // 清理重放产生的响应内存
        if (replay_response_ptr) {
            kvs_free(replay_response_ptr);
            replay_response_ptr = NULL;
        }
        free(cmd_packet);
        count++;
    }

    fclose(file);
    printf("[Loader] 二进制日志重放完毕，共恢复 %d 条有效指令。\n", count);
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

    // load_and_replay_commands();

    load_kv_data();

#if (NETWORK_SELECT == NETWORK_REACTOR)
    // reactor_start(port, kvs_protocol);
    reactor_start(port, kvs_protocol_batch_wrapper);
#endif

#if (NETWORK_SELECT == NETWORK_NTYCO)
    ntyco_start(port, kvs_protocol_batch_wrapper);
#endif

#if (NETWORK_SELECT == NETWORK_PROACTOR)
    proactor_start(port, kvs_protocol_batch_wrapper);
#endif

    dest_kvengine();
}