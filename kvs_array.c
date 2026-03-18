#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "kvstore.h"

kvs_array_t global_array = {0};

int kvs_array_creat(kvs_array_t *inst) {
    if (inst == NULL)
        return -1;
    
    if (inst->table) {
        printf("table has alloc\n");
        return -1;
    }
    
    inst->table = kvs_malloc(KVS_ARRAY_SIZE * sizeof(kvs_array_item_t));
    if (!inst->table) {
        return -1;
    }
    
    // 初始化所有槽位为 NULL
    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        inst->table[i].key = NULL;
        inst->table[i].value = NULL;
    }
    
    inst->total = 0;
    return 0;
}

void kvs_array_destory(kvs_array_t *inst) {
    if (inst == NULL)
        return;
    
    if (inst->table) {
        // 释放所有已分配的 key 和 value
        for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
            if (inst->table[i].key) {
                kvs_free(inst->table[i].key);
                inst->table[i].key = NULL;
            }
            if (inst->table[i].value) {
                kvs_free(inst->table[i].value);
                inst->table[i].value = NULL;
            }
        }
        kvs_free(inst->table);
        inst->table = NULL;
    }
    inst->total = 0;
}

/**
 * @brief SET：在数组中插入键值对（RESP 格式）
 * @return < 0: error; 0: success; 1: already exists
 */
int kvs_array_set(kvs_array_t *inst, char *key, char *value) {
    if (inst == NULL || key == NULL || value == NULL)
        return -1;
    
    // 1. 先检查 key 是否已存在（模仿红黑树的 rbtree_search）
    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        if (inst->table[i].key != NULL) {
            // 使用 kvs_strcmp 定长比较，避免溢出
            if (kvs_strcmp(inst->table[i].key, key) == 0) {
                return 1; // 已存在
            }
        }
    }
    
    // 2. 检查数组是否已满
    if (inst->total >= KVS_ARRAY_SIZE) {
        return -1; // 数组已满
    }
    
    // 3. 使用 kvs_sub_cmd_copy 复制 key（完全模仿红黑树）
    char *kcopy = kvs_sub_cmd_copy(key);
    if (!kcopy) {
        return -2;
    }
    
    // 4. 使用 kvs_sub_cmd_copy 复制 value（完全模仿红黑树）
    char *vcopy = kvs_sub_cmd_copy(value);
    if (!vcopy) {
        kvs_free(kcopy);
        return -2;
    }
    
    // 5. 找到第一个空闲位置插入
    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        if (inst->table[i].key == NULL) {
            inst->table[i].key = kcopy;
            inst->table[i].value = vcopy;
            inst->total++;
            return 0;
        }
    }
    
    // 理论上不会到这里
    kvs_free(kcopy);
    kvs_free(vcopy);
    return -1;
}

/**
 * @brief GET：从数组中获取 value
 * @return RESP 格式的 value，不存在返回 NULL
 */
char *kvs_array_get(kvs_array_t *inst, char *key) {
    if (!inst || !key)
        return NULL;
    
    // 遍历数组查找 key（模仿红黑树的 rbtree_search）
    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        if (inst->table[i].key == NULL) {
            continue;
        }
        
        // 使用 kvs_strcmp 定长比较
        if (kvs_strcmp(inst->table[i].key, key) == 0) {
            return (char *)inst->table[i].value;
        }
    }
    
    return NULL;
}

/**
 * @brief DEL：删除数组中的键值对
 * @return < 0: error; 0: success; 1: not found
 */
int kvs_array_del(kvs_array_t *inst, char *key) {
    if (!inst || !key)
        return -1;
    
    if (inst->total == 0) {
        return 1; // 数组为空
    }
    
    // 遍历数组查找并删除（模仿红黑树的删除逻辑）
    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        if (inst->table[i].key == NULL) {
            continue;
        }
        
        // 使用 kvs_strcmp 定长比较
        if (kvs_strcmp(inst->table[i].key, key) == 0) {
            // 释放 key 和 value（模仿红黑树）
            kvs_free(inst->table[i].key);
            inst->table[i].key = NULL;
            
            kvs_free(inst->table[i].value);
            inst->table[i].value = NULL;
            
            inst->total--;
            return 0;
        }
    }
    
    return 1; // 不存在
}

/**
 * @brief MOD：修改数组中的 value
 * @return < 0: error; 0: success; 1: not found
 */
int kvs_array_mod(kvs_array_t *inst, char *key, char *value) {
    if (inst == NULL || key == NULL || value == NULL)
        return -1;
    
    // 遍历数组查找并修改（完全模仿红黑树的 kvs_rbtree_mod）
    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        if (inst->table[i].key == NULL) {
            continue;
        }
        
        // 使用 kvs_strcmp 定长比较
        if (kvs_strcmp(inst->table[i].key, key) == 0) {
            // 使用 kvs_sub_cmd_copy 复制新 value
            char *new_value = kvs_sub_cmd_copy(value);
            if (!new_value) {
                return -2;
            }
            
            // 释放旧 value，设置新 value（完全模仿红黑树）
            kvs_free(inst->table[i].value);
            inst->table[i].value = new_value;
            
            return 0;
        }
    }
    
    return 1; // 不存在
}

/**
 * @brief EXIST：检查 key 是否存在
 * @return 0: exists; 1: not found; < 0: error
 */
int kvs_array_exsit(kvs_array_t *inst, char *key) {
    if (!inst || !key)
        return -1;
    
    // 遍历数组查找（模仿红黑树的 kvs_rbtree_exsit）
    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        if (inst->table[i].key == NULL) {
            continue;
        }
        
        // 使用 kvs_strcmp 定长比较
        if (kvs_strcmp(inst->table[i].key, key) == 0) {
            return 0; // 存在
        }
    }
    
    return 1; // 不存在
}


// /**
//  * @brief 方案1：将数组中的所有键值对以RESP格式写入持久化文件，每对KV前加4字节长度头
//  *
//  * 存储格式: [4字节长度头][Key的RESP字符串][Value的RESP字符串]
//  * 例如: [4字节][$5\r\nmykey\r\n][$7\r\nmyvalue\r\n]
//  */
// int kvs_array_load_in_file(kvs_array_t *inst) {
//     if (inst == NULL) {
//         return -1;
//     }
    
//     // "wb" 代表二进制写模式。每次调用都会覆盖旧文件，这符合全量快照的逻辑。
//     FILE* file = fopen(LOG_FILE_FULL_PERSISTENCE, "wb");
//     if (file == NULL) {
//         perror("无法打开或创建全量持久化文件");
//         return -1;
//     }

//     int write_count = 0;

//     // 遍历数组，将所有有效的键值对写入文件
//     for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
//         // 跳过空槽位
//         if (inst->table[i].key == NULL || inst->table[i].value == NULL) {
//             continue;
//         }

//         // 1. 获取 Key 和 Value 的完整长度（使用 get_sub_string_totalLength）
//         int key_total_len = get_sub_string_totalLength(inst->table[i].key);
//         int value_total_len = get_sub_string_totalLength(inst->table[i].value);

//         // 安全检查
//         if (key_total_len <= 0 || value_total_len <= 0) {
//             fprintf(stderr, "[Snapshot-方案1] 发现无效的Key或Value，跳过该节点。\n");
//             continue;
//         }

//         // 2. 计算这对KV的总长度（不包括4字节头）
//         uint32_t kv_pair_len = (uint32_t)(key_total_len + value_total_len);

//         // 3. 写入4字节长度头（网络字节序）
//         uint32_t net_kv_len = htonl(kv_pair_len);
//         fwrite(&net_kv_len, 1, 4, file);

//         // 4. 将 Key 的完整RESP字符串写入文件
//         fwrite(inst->table[i].key, 1, key_total_len, file);

//         // 5. 紧接着，将 Value 的完整RESP字符串写入文件
//         fwrite(inst->table[i].value, 1, value_total_len, file);

//         write_count++;
//     }

//     fclose(file);
//     // printf("[Snapshot-方案1] 全量持久化完成，共成功写入 %d 条记录到 %s。\n", write_count, LOG_FILE_FULL_PERSISTENCE);
//     return 0;
// }


kvs_collection_t* kvs_array_collect_data(kvs_array_t *inst) {
    if (inst == NULL || inst->table == NULL) {
        return NULL;
    }

    kvs_collection_t* collection = (kvs_collection_t*)kvs_malloc(sizeof(kvs_collection_t));
    if (collection == NULL) {
        return NULL;
    }
    memset(collection, 0, sizeof(kvs_collection_t));

    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        if (inst->table[i].key == NULL || inst->table[i].value == NULL) {
            continue;
        }

        kvs_pair_t* pair = (kvs_pair_t*)kvs_malloc(sizeof(kvs_pair_t));
        if (pair == NULL) {
            kvs_pair_t* cleanup = collection->table;
            while (cleanup != NULL) {
                kvs_pair_t* temp = cleanup;
                cleanup = cleanup->next;
                kvs_free(temp);
            }
            kvs_free(collection);
            return NULL;
        }

        pair->key = inst->table[i].key;
        pair->value = inst->table[i].value;
        pair->next = collection->table;
        collection->table = pair;
        collection->count++;
    }

    if (collection->count == 0) {
        kvs_free(collection);
        return NULL;
    }

    return collection;
}