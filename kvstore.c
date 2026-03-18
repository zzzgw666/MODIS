// #include "server.h"

#include "kvstore.h"
#include <assert.h>
#include <sys/time.h>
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

    if (ptr == NULL)
        return;

#if ENABLE_MEM_POOL
    mp_free_large(&g_kvs_pool, ptr);

#else
    return free(ptr);
#endif
}

#include <string.h>
// 假设你的自定义长度函数声明（无需实现）
int get_sub_string_totalLength(char* s);

int kvs_strcmp(char* a, char* b) {

    if (a == NULL || b == NULL) {
        return -2;
    }

    // 2. 获取自定义长度（此时a/b均非NULL，可安全调用）
    int lengtha = get_sub_string_totalLength(a);
    int lengthb = get_sub_string_totalLength(b);

    // 3. 修复类型不匹配：转size_t，适配strncmp的参数要求，同时防御负数
    // 额外防御：如果长度为负，强制设为0，避免越界
    size_t len_a = (lengtha < 0) ? 0 : (size_t)lengtha;
    size_t len_b = (lengthb < 0) ? 0 : (size_t)lengthb;
    size_t compare_len = (len_a <= len_b) ? len_a : len_b;

    // 4. 你的核心比对逻辑（完全保留，不做任何改动）
    int res = strncmp(a, b, compare_len);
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

char* kvs_sub_cmd_copy(char* subString) {
    if (subString == NULL) {
        return NULL;
    }
    int subStringLength = get_sub_string_totalLength(subString);

    // 防护2：长度负数防御，避免kvs_malloc传入负数（转成超大无符号数导致内存溢出）
    if (subStringLength <= 0) {
        return NULL;
    }
    char* res = kvs_malloc(subStringLength);
    if (!res)
        return NULL;
    strncpy(res, subString, subStringLength);
    return res;
}

const char* command[] = {"SET",  "GET",  "DEL",  "MOD",  "EXIST",  "SAVE", 
                         "RSET", "RGET", "RDEL", "RMOD", "REXIST", "RSAVE", 
                         "HSET", "HGET", "HDEL", "HMOD", "HEXIST", "HSAVE"};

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

    KVS_CMD_COUNT,

};

const char* response[] = {

};

#define KVS_MAX_TOKENS 104857

static int kvs_build_response(char** response_ptr, char* content, int content_len) {
    if (content == NULL)
        return -1;
    int total_len = 0;
    if (response_ptr != NULL) {
        // printf("content: %s\n", content);
        total_len = get_sub_string_totalLength(content);

        *response_ptr = kvs_sub_cmd_copy(content);
    }
    // printf("total_len: %d, response_ptr: %p\n", total_len, response_ptr);
    return total_len;
}

#if ENABLE_LONG_MESSAGE
// 注意：response 改成了 char** 才能修改外部的 wbuffer 指针

int kvs_filter_protocol(char** tokens, int count, char** response, int value_length) {
    if (tokens == NULL || count == 0)
        return -1;

    int cmd = -1;
    for (int i = KVS_CMD_SET; i <= KVS_CMD_SAVE; i++) {

        char* cmd_string = tokens[0];
        int cmd_length = 0;

        get_sub_cmd(&cmd_string, &cmd_length);

        if (strncmp(cmd_string, command[i], cmd_length) == 0) {

#if (USE_STRUCTURE == ENABLE_ARRAY)
            cmd = i;

#elif (USE_STRUCTURE == ENABLE_RBTREE)
            cmd = i + 6;
#elif (USE_STRUCTURE == ENABLE_HASH)
            cmd = i + 12;
#endif
            break;
        }
    }

    // printf("cmd: %d, KVS_CMD_START: %d, KVS_CMD_SET: %d\n",cmd, KVS_CMD_START, KVS_CMD_SET);
    int length = -1; // 这里的 length 最终代表回发的 wlength (含头)
    int ret = 0;

    char* key = tokens[1];
    char* value = tokens[2];

    switch (cmd) {

#if ENABLE_ARRAY
        case KVS_CMD_SET:
            ret = kvs_array_set(&global_array, key, value);
            if (ret < 0) {
                length = kvs_build_response(response, "$5\r\nERROR\r\n", 12);
            } else if (ret == 0) {
                length = kvs_build_response(response, "$2\r\nOK\r\n", 8);
            } else {
                length = kvs_build_response(response, "$5\r\nEXIST\r\n", 12);
            }
            break;

        case KVS_CMD_GET: {
            char* result = kvs_array_get(&global_array, key);
            if (result == NULL) {
                length = kvs_build_response(response, "$8\r\nNO EXIST\r\n", 15);
            } else {
                // ✅ 关键修改：result 已经是 RESP 格式，用 get_sub_string_totalLength 测量
                // int result_len = get_sub_string_totalLength(result);
                length = kvs_build_response(response, result, 0);
            }
            break;
        }

        case KVS_CMD_DEL:
            ret = kvs_array_del(&global_array, key);
            if (ret < 0) {
                length = kvs_build_response(response, "$9\r\nDEL ERROR\r\n", 16);
            } else if (ret == 0) {
                length = kvs_build_response(response, "$6\r\nDEL OK\r\n", 13);
            } else {
                length = kvs_build_response(response, "$12\r\nDEL NO EXIST\r\n", 19);
            }
            break;

        case KVS_CMD_MOD:
            ret = kvs_array_mod(&global_array, key, value);
            if (ret < 0) {
                length = kvs_build_response(response, "$5\r\nERROR\r\n", 12);
            } else if (ret == 0) {
                length = kvs_build_response(response, "$2\r\nOK\r\n", 8);
            } else {
                length = kvs_build_response(response, "$8\r\nNO EXIST\r\n", 15);
            }
            break;

        case KVS_CMD_EXIST:
            ret = kvs_array_exsit(&global_array, key);
            if (ret == 0) {
                length = kvs_build_response(response, "$5\r\nEXIST\r\n", 12);
            } else {
                length = kvs_build_response(response, "$8\r\nNO EXIST\r\n", 15);
            }
            break;

#if KVS_FULL_PERSISTENCE
        case KVS_CMD_SAVE:
            ret = kvs_snapshot_save();
            if (ret < 0)
                length = kvs_build_response(response, "$5\r\nERROR\r\n", 7);
            else
                length = kvs_build_response(response, "$15\r\nSAVE SUCCESSFUL\r\n", 18);
            break;
#endif
#endif

#if ENABLE_RBTREE
        case KVS_CMD_RSET:
            ret = kvs_rbtree_set(&global_rbtree, key, value, value_length);
            if (ret < 0) {
                length = kvs_build_response(response, "$5\r\nERROR\r\n", 7);
            } else if (ret == 0) {
                length = kvs_build_response(response, "$2\r\nOK\r\n", 4);
            } else {
                length = kvs_build_response(response, "$5\r\nEXIST\r\n", 7);
            }
            break;

        case KVS_CMD_RGET: {
            // printf("KVS_CMD_RGET\n");
            char* result = kvs_rbtree_get(&global_rbtree, key);
            if (result == NULL) {
                length = kvs_build_response(response, "$8\r\nNO EXIST\r\n", 10);
            } else {
                // 如果是长文章，strlen 也是二进制安全的，因为你之前存入时补了 \0
                // printf("!!! %s %ld\n", result, strlen(result));

                length = kvs_build_response(response, result, 0);
            }
            break;
        }

        case KVS_CMD_RDEL:
            ret = kvs_rbtree_del(&global_rbtree, key);
            if (ret < 0)
                length = kvs_build_response(response, "$9\r\nDEL ERROR\r\n", 11);
            else if (ret == 0)
                length = kvs_build_response(response, "$6\r\nDEL OK\r\n", 8);
            else
                length = kvs_build_response(response, "$12\r\nDEL NO EXIST\r\n", 14);
            break;

        case KVS_CMD_RMOD:
            ret = kvs_rbtree_mod(&global_rbtree, key, value, value_length);
            if (ret < 0)
                length = kvs_build_response(response, "$5\r\nERROR\r\n", 7);
            else if (ret == 0)
                length = kvs_build_response(response, "$2\r\nOK\r\n", 4);
            else
                length = kvs_build_response(response, "$8\r\nNO EXIST\r\n", 10);
            break;

        case KVS_CMD_REXIST:
            ret = kvs_rbtree_exsit(&global_rbtree, key);
            if (ret == 0)
                length = kvs_build_response(response, "$5\r\nEXIST\r\n", 7);
            else
                length = kvs_build_response(response, "$8\r\nNO EXIST\r\n", 10);
            break;

#if KVS_FULL_PERSISTENCE
        case KVS_CMD_RSAVE:
            ret = kvs_snapshot_save();
            if (ret < 0)
                length = kvs_build_response(response, "$5\r\nERROR\r\n", 7);
            else
                length = kvs_build_response(response, "$16\r\nRSAVE SUCCESSFUL\r\n", 18);
            break;
#endif
#endif
#if ENABLE_HASH
        case KVS_CMD_HSET:
            ret = kvs_hash_set(&global_hash, key, value);
            if (ret < 0)
                length = kvs_build_response(response, "$5\r\nERROR\r\n", 11);
            else if (ret == 0)
                length = kvs_build_response(response, "$2\r\nOK\r\n", 8);
            else
                length = kvs_build_response(response, "$5\r\nEXIST\r\n", 11);
            break;

        case KVS_CMD_HGET: {
            char* result = kvs_hash_get(&global_hash, key);
            if (result == NULL)
                length = kvs_build_response(response, "$8\r\nNO EXIST\r\n", 14);
            else {
                int result_len = get_sub_string_totalLength(result);
                length = kvs_build_response(response, result, result_len);
            }
            break;
        }

        case KVS_CMD_HDEL:
            ret = kvs_hash_del(&global_hash, key);
            if (ret < 0)
                length = kvs_build_response(response, "$9\r\nDEL ERROR\r\n", 15);
            else if (ret == 0)
                length = kvs_build_response(response, "$6\r\nDEL OK\r\n", 12);
            else
                length = kvs_build_response(response, "$12\r\nDEL NO EXIST\r\n", 19);
            break;

        case KVS_CMD_HMOD:
            ret = kvs_hash_mod(&global_hash, key, value);
            if (ret < 0)
                length = kvs_build_response(response, "$5\r\nERROR\r\n", 11);
            else if (ret == 0)
                length = kvs_build_response(response, "$2\r\nOK\r\n", 8);
            else
                length = kvs_build_response(response, "$8\r\nNO EXIST\r\n", 14);
            break;

        case KVS_CMD_HEXIST:
            ret = kvs_hash_exist(&global_hash, key);
            if (ret == 0)
                length = kvs_build_response(response, "$5\r\nEXIST\r\n", 11);
            else
                length = kvs_build_response(response, "$8\r\nNO EXIST\r\n", 14);
            break;

#if KVS_FULL_PERSISTENCE
        case KVS_CMD_HSAVE:
            ret = kvs_snapshot_save();
            if (ret < 0)
                length = kvs_build_response(response, "$5\r\nERROR\r\n", 11);
            else
                length = kvs_build_response(response, "$16\r\nHSAVE SUCCESSFUL\r\n", 23);
            break;
#endif

#endif

        default:
            // count >= 3, tokens[0] / tokens[1] / tokens[2] 长得就是：
            // tokens[0] -> "$6\r\nCONFIG\r\n"
            // tokens[1] -> "$3\r\nGET\r\n"
            // tokens[2] -> "$4\r\nsave\r\n" 或 "$10\r\nappendonly\r\n"

            if (count >= 3 && tokens[0] && tokens[1] && tokens[2]) {
                // 拿出第一个元素，看是不是 CONFIG
                char* cmd = tokens[0];
                int cmd_len = 0;
                get_sub_cmd(&cmd, &cmd_len); // 得到 "CONFIG"
                if (cmd_len == 6 && strncmp(cmd, "CONFIG", 6) == 0) {

                    // 第二个元素，看是不是 GET
                    char* sub = tokens[1];
                    int sub_len = 0;
                    get_sub_cmd(&sub, &sub_len); // 得到 "GET"
                    if (sub_len == 3 && strncmp(sub, "GET", 3) == 0) {

                        // 第三个元素，就是你要比对的 "save" / "appendonly"
                        char* key = tokens[2];
                        int key_len = 0;
                        get_sub_cmd(&key, &key_len); // 得到 "save" 或 "appendonly"

                        // 这里我们现在直接拼：
                        // "*2\r\n$len\r\nkey\r\n$0\r\n\r\n"
                        // 也就是你说的：“看见 CONFIG GET xxx 就固定回复一坨东西”
                        char buf[256];
                        int n = snprintf(buf, sizeof(buf), "*2\r\n$%d\r\n%.*s\r\n$0\r\n\r\n", key_len, key_len, key);
                        //    printf("buf:\n[%s]\n",buf);
                        length = kvs_build_response(response, buf, n);
                        break;
                    }

                    // 不是 GET 的 CONFIG，统一回 "*0\r\n"
                    length = kvs_build_response(response, "*0\r\n", 4);
                    break;
                }
            }

            // ✅ 其他未知命令：返回简单错误字符串格式
            // 简单错误字符串：-ERR unknown command\r\n
            // ✅ 现在可以用 kvs_build_response 统一处理（get_sub_string_totalLength 已兼容）
            length = kvs_build_response(response, "-ERR unknown command\r\n", 22);

            break;
    }

    return length; // 返回包含 4 字节头的总长度
}

#else

#endif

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

    int ret = kvs_filter_protocol(tokens, count, response, length);

    return ret;
}

void flush_buffer_to_file(char* msg) {
    int mLength = get_length_of_cmd(msg);
    if (mLength <= 0)
        return;

#if ENABLE_IO_URING_AOF
    /* 使用 io_uring 异步写盘：接口内部会拷贝数据并在完成时释放内存 */
    // printf("AOF msg: %.*s\n", mLength, msg);
    (void)aof_io_uring_submit(msg, (size_t)mLength);
#else
    /* 传统同步刷盘路径：使用 "ab" (二进制追加) 模式打开，确保跨平台换行符不被干扰 */
    FILE* file = fopen(LOG_FILE, "ab");
    if (file == NULL) {
        perror("AOF 刷盘时打开文件失败");
        return;
    }

    /* 先写入4字节长度头（网络字节序），再写入完整命令 */
    uint32_t net_len = htonl((uint32_t)mLength);
    fwrite(&net_len, 1, 4, file);

    /* 写入完整的RESP格式命令 */
    fwrite(msg, 1, mLength, file);

    fclose(file);
#endif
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

    // 只对需要持久化的命令进行落盘
    if (need_persist && ENABLE_AOF) {

        flush_buffer_to_file(msg);
    }
    // struct timeval aof_t1, aof_t2;
    // gettimeofday(&aof_t1, NULL);

    // flush_buffer_to_file(msg);

    // gettimeofday(&aof_t2, NULL);
    // long aof_usecs = (aof_t2.tv_sec - aof_t1.tv_sec) * 1000000L +
    //                  (aof_t2.tv_usec - aof_t1.tv_usec);
    // printf("[AOF-TIME] flush_buffer_to_file took %ld us\n", aof_usecs);
    // 注意：msg 不是在此函数内分配的内存，不能释放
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

#if (USE_STRUCTURE == ENABLE_RBTREE)
    collection = kvs_rbtree_collect_data(&global_rbtree);
#elif (USE_STRUCTURE == ENABLE_ARRAY)
    collection = kvs_array_collect_data(&global_array);
#elif (USE_STRUCTURE == ENABLE_HASH)
    collection = kvs_hash_collect_data(&global_hash);
#endif

    /* collection == NULL 说明数据结构为空，写零字节覆盖旧快照即可 */
    if (collection == NULL) {
        FILE* file = fopen(LOG_FILE_FULL_PERSISTENCE, "wb");
        if (file == NULL) {
            return -1;
        }
        fclose(file);
        return 0;
    }

    /* 第一遍遍历链表：计算所有 key+value 的总字节数 */
    size_t total_len = 0;
    kvs_pair_t* cur = collection->table;
    while (cur != NULL) {
        int key_len = get_sub_string_totalLength(cur->key);
        int value_len = get_sub_string_totalLength(cur->value);
        if (key_len > 0 && value_len > 0) {
            total_len += (size_t)key_len + (size_t)value_len;
        }
        cur = cur->next;
    }

    /* total_len == 0 说明所有KV都无效，同样写空文件覆盖旧快照 */
    if (total_len == 0) {
        kvs_pair_t* cleanup = collection->table;
        while (cleanup != NULL) {
            kvs_pair_t* temp = cleanup;
            cleanup = cleanup->next;
            kvs_free(temp);
        }
        kvs_free(collection);
        FILE* file = fopen(LOG_FILE_FULL_PERSISTENCE, "wb");
        if (file == NULL) {
            return -1;
        }
        fclose(file);
        return 0;
    }

    /* 分配连续缓冲区 */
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

    /* 第二遍遍历链表：把数据紧挨着拷贝进连续缓冲区，同时释放链表节点 */
    char* dest = buf;
    cur = collection->table;
    while (cur != NULL) {
        int key_len = get_sub_string_totalLength(cur->key);
        int value_len = get_sub_string_totalLength(cur->value);
        if (key_len > 0 && value_len > 0) {
            memcpy(dest, cur->key, key_len);
            dest += key_len;
            memcpy(dest, cur->value, value_len);
            dest += value_len;
        }
        kvs_pair_t* temp = cur;
        cur = cur->next;
        kvs_free(temp);
    }
    kvs_free(collection);

    FILE* file = fopen(LOG_FILE_FULL_PERSISTENCE, "wb");
    if (file == NULL) {
        kvs_free(buf);
        return -1;
    }
    fwrite(buf, 1, total_len, file);
    fclose(file);
    kvs_free(buf);


    return 0;
}




/**
 * 
 * @brief 方案1：从带4字节长度头的RESP格式快照文件加载数据
 *
 * 读取格式: [4字节长度头][Key的RESP字符串][Value的RESP字符串]
 */
void load_kv_data() {
    int fd = open(LOG_FILE_FULL_PERSISTENCE, O_RDONLY);
    if (fd < 0) {
        printf("[Snapshot-Loader] 未发现快照文件 '%s'，跳过全量加载。\n", LOG_FILE_FULL_PERSISTENCE);
        return;
    }

    struct stat st;
    if (fstat(fd, &st) < 0) {
        perror("[Snapshot-Loader] 获取快照文件大小失败");
        close(fd);
        return;
    }

    if (st.st_size == 0) {
        printf("[Snapshot-Loader] 快照文件 '%s' 为空，跳过加载。\n", LOG_FILE_FULL_PERSISTENCE);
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
        /* 解析 Key */
        int key_len = get_sub_string_totalLength(cursor);
        if (key_len <= 0 || cursor + key_len > end) {
            fprintf(stderr, "[Snapshot-Loader] 文件损坏：无法解析Key。\n");
            break;
        }
        char* key = cursor;
        cursor += key_len;

        /* 解析 Value */
        if (cursor >= end) {
            fprintf(stderr, "[Snapshot-Loader] 文件损坏：Key后没有Value数据。\n");
            break;
        }
        int value_len = get_sub_string_totalLength(cursor);
        if (value_len <= 0 || cursor + value_len > end) {
            fprintf(stderr, "[Snapshot-Loader] 文件损坏：无法解析Value。\n");
            break;
        }
        char* value = cursor;
        cursor += value_len;

        int ret = -1;
#if (USE_STRUCTURE == ENABLE_RBTREE)
        ret = kvs_rbtree_set(&global_rbtree, key, value, 0);
#elif (USE_STRUCTURE == ENABLE_ARRAY)
        ret = kvs_array_set(&global_array, key, value);
#elif (USE_STRUCTURE == ENABLE_HASH)
        ret = kvs_hash_set(&global_hash, key, value);
#endif

        if (ret == 0) {
            count++;
        }
    }

    munmap(map_base, file_size);
    close(fd);
    printf("[Snapshot-Loader] 加载完毕，共从快照恢复 %d 条记录。\n", count);
}

#endif

void load_and_replay_commands() {

#if ENABLE_MMAP_REPLAY
    /* ================= mmap 版本增量日志重放 =================
     * 日志格式：重复的 [4字节网络序长度][RESP 命令体]
     * 这里采用一次 mmap 整个文件，然后在内存中顺序解析每条命令，
     * 避免多次 fread / malloc，且不产生额外堆内存，需要注意的只有
     * munmap/close 的资源释放。
     */

    int fd = open(LOG_FILE, O_RDONLY);
    if (fd < 0) {
        printf("[Loader-mmap] 日志文件 '%s' 不存在或无法打开，作为新服务启动。\n", LOG_FILE);
        return;
    }

    struct stat st;
    if (fstat(fd, &st) < 0) {
        perror("[Loader-mmap] 获取日志文件大小失败");
        close(fd);
        return;
    }

    if (st.st_size == 0) {
        printf("[Loader-mmap] 日志文件 '%s' 为空，跳过重放。\n", LOG_FILE);
        close(fd);
        return;
    }

    size_t file_size = (size_t)st.st_size;
    void* map_base = mmap(NULL, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map_base == MAP_FAILED) {
        perror("[Loader-mmap] mmap 日志文件失败");
        close(fd);
        return;
    }

    printf("[Loader-mmap] 使用 mmap 方式加载二进制历史日志（大小 %zu 字节），开始精准重放...\n", file_size);

    char* cursor = (char*)map_base;
    char* end = cursor + file_size;
    int count = 0;

    while (cursor + 4 <= end) {
        /* 1. 读取 4 字节长度头（网络字节序） */
        uint32_t net_len = 0;
        memcpy(&net_len, cursor, 4);
        cursor += 4;

        uint32_t body_len = ntohl(net_len);

        /* 基本健壮性检查，防止日志损坏导致越界 */
        if (body_len == 0) {
            printf("[Loader-mmap] 警告：遇到长度为 0 的记录，停止重放。\n");
            break;
        }
        if (cursor + body_len > end) {
            printf("[Loader-mmap] 警告：记录长度越界（长度 %u，剩余 %ld），日志可能损坏，停止重放。\n", body_len, (long)(end - cursor));
            break;
        }

        /* 2. 直接在 mmap 出来的内存上调用协议解析
         *    注意：kvs_protocol 只依赖长度，不强制需要 '\0' 结尾，
         *    所以这里不再进行额外拷贝和 malloc，避免额外内存管理。
         */
        int ret = kvs_protocol(cursor, (int)body_len, NULL);
        if (ret == -1) {
            printf("[Loader-mmap] 警告：重放命令失败，跳过该命令。\n");
        } else {
            count++;
        }

        /* 3. 前进到下一条记录 */
        cursor += body_len;
    }

    /* 4. 释放 mmap 及文件描述符，确保没有资源泄漏 */
    munmap(map_base, file_size);
    close(fd);

    printf("[Loader-mmap] 二进制日志重放完毕，共恢复 %d 条有效指令。\n", count);

#else

    /* ✅ 原始版本：使用 "rb" (二进制只读) + fread 逐条读取 */
    FILE* file = fopen(LOG_FILE, "rb");
    if (file == NULL) {
        printf("[Loader] 日志文件 '%s' 不存在，作为新服务启动。\n", LOG_FILE);
        return;
    }
    printf("[Loader] 发现二进制历史日志，开始精准重放...\n");

    uint32_t net_len;
    int count = 0;

    /* ✅ 先读取4字节长度头，然后读取对应长度的命令内容 */
    while (fread(&net_len, 1, 4, file) == 4) {
        // 解析内容长度（网络字节序转主机字节序）
        uint32_t body_len = ntohl(net_len);

        /* ✅ 根据解析出的长度动态分配内存，只存储命令内容（不包含4字节头） */
        char* cmd_packet = (char*)kvs_malloc(body_len + 1); // +1 为了安全补 \0
        if (!cmd_packet) {
            printf("[Loader] 错误：内存分配失败。\n");
            break;
        }

        // 精准读取 body_len 字节的命令内容（不包含长度头）
        size_t n = fread(cmd_packet, 1, body_len, file);
        if (n != body_len) {
            printf("[Loader] 警告：读取指令内容不完整（期望 %u 字节，实际 %zu 字节），日志可能损坏。\n", body_len, n);
            kvs_free(cmd_packet);
            break;
        }
        cmd_packet[body_len] = '\0'; // 安全补 \0

        /* ✅ 直接调用协议函数重放完整的RESP命令 */
        int ret = kvs_protocol(cmd_packet, (int)body_len, NULL);

        kvs_free(cmd_packet);

        if (ret == -1) {
            printf("[Loader] 警告：重放命令失败，跳过该命令。\n");
            // 继续处理下一条命令，不退出
        } else {
            count++;
        }
    }

    fclose(file);
    printf("[Loader] 二进制日志重放完毕，共恢复 %d 条有效指令。\n", count);

#endif
}

int init_kvengine(void) {
    // 创建日志文件（如果不存在）
#if !ENABLE_IO_URING_AOF
    /* 未开启 io_uring 时，沿用原有 fopen 创建日志文件的逻辑 */
    FILE* log_file = fopen(LOG_FILE, "a");
    if (log_file == NULL) {
        fprintf(stderr, "[Init] 警告：无法创建增量持久化日志文件 '%s'\n", LOG_FILE);
    } else {
        fclose(log_file);
        printf("[Init] 增量持久化日志文件 '%s' 已就绪\n", LOG_FILE);
    }
#else
    /* 开启 io_uring 时，使用 io_uring AOF 子系统初始化并顺带创建文件 */
    if (aof_io_uring_init(LOG_FILE) != 0) {
        fprintf(stderr, "[Init] 错误：io_uring AOF 子系统初始化失败，将无法使用异步 AOF 写盘\n");
    }
#endif
    
    FILE* full_persistence_file = fopen(LOG_FILE_FULL_PERSISTENCE, "a");
    if (full_persistence_file == NULL) {
        fprintf(stderr, "[Init] 警告：无法创建全量持久化日志文件 '%s'\n", LOG_FILE_FULL_PERSISTENCE);
    } else {
        fclose(full_persistence_file);
        printf("[Init] 全量持久化日志文件 '%s' 已就绪\n", LOG_FILE_FULL_PERSISTENCE);
    }

#if USE_STRUCTURE == ENABLE_ARRAY
    memset(&global_array, 0, sizeof(kvs_array_t));
    kvs_array_creat(&global_array);

#elif USE_STRUCTURE == ENABLE_RBTREE
    memset(&global_rbtree, 0, sizeof(kvs_rbtree_t));
    kvs_rbtree_create(&global_rbtree);

#elif USE_STRUCTURE == ENABLE_HASH
    memset(&global_hash, 0, sizeof(kvs_hash_t));
    kvs_hash_create(&global_hash);
#endif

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

#if ENABLE_IO_URING_AOF
    /* 关闭 io_uring AOF 子系统，确保所有 I/O 任务完成且内存释放干净 */
    aof_io_uring_shutdown();
#endif
}

int main(int argc, char* argv[]) {

    if (argc != 2) {
        return -1;
    }

    int port = atoi(argv[1]);

    init_kvengine();

    /* ================= 性能测试：测量 load_and_replay_commands 耗时 ================= */
    struct timeval start_time, end_time;
    gettimeofday(&start_time, NULL);

    // load_and_replay_commands();

    gettimeofday(&end_time, NULL);
    long total_usecs = (end_time.tv_sec - start_time.tv_sec) * 1000000L + (end_time.tv_usec - start_time.tv_usec);

    printf("\n");
    printf("========================================\n");
    printf("[性能统计] load_and_replay_commands() 执行时间\n");
    printf("========================================\n");
    printf("总耗时:          %ld 微秒 (%.3f 毫秒, %.3f 秒)\n", total_usecs, total_usecs / 1000.0, total_usecs / 1000000.0);
    printf("========================================\n");
    printf("\n");
    /* ================= 性能测试：测量 load_and_replay_commands 耗时 ================= */

    load_kv_data();

#if (NETWORK_SELECT == NETWORK_REACTOR)
    reactor_start(port);
#endif

#if (NETWORK_SELECT == NETWORK_NTYCO)
    ntyco_start(port);
#endif

#if (NETWORK_SELECT == NETWORK_PROACTOR)
    proactor_start(port);
#endif

    dest_kvengine();
}
