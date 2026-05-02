#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "kvstore.h"

kvs_hash_t global_hash;

// ============================================================================
// 辅助函数：计算哈希值（处理 RESP 格式的 key）
// - 热路径：避免在循环体内做取模（%）运算
// - 使用 FNV-1a（32-bit）后在末尾一次性取模
// ============================================================================
static int _hash(msg_buffer_t* key, int size) {
    if (key == NULL || key->msgs == NULL || key->mLength <= 0 || size <= 0) {
        return -1;
    }

    uint32_t h = 2166136261u; /* FNV offset basis */
    const unsigned char* p = (const unsigned char*)key->msgs;
    int n = key->mLength;
    for (int i = 0; i < n; i++) {
        h ^= (uint32_t)p[i];
        h *= 16777619u; /* FNV prime */
    }

    return (int)(h % (uint32_t)size);
}

// ============================================================================
// 辅助函数：创建哈希节点（完全模仿红黑树风格）
// ============================================================================
static hashnode_t* _create_node(const msg_buffer_t* key, const msg_buffer_t* value) {
    hashnode_t* node = (hashnode_t*)kvs_malloc(sizeof(hashnode_t));
    if (!node)
        return NULL;

#if ENABLE_KEY_POINTER
    if (key == NULL || value == NULL) {
        kvs_free(node);
        return NULL;
    }

    // 拷贝 tokens 里的 key/value
    node->key = kvs_sub_cmd_copy(key->msgs, key->mLength);
    node->value = kvs_sub_cmd_copy(value->msgs, value->mLength);

    if (node->key == NULL || node->value == NULL) {
        if (node->key)
            destory_msg_buffer(node->key);
        if (node->value)
            destory_msg_buffer(node->value);
        kvs_free(node);
        return NULL;
    }

#else
    (void)key;
    (void)value;
    kvs_free(node);
    return NULL;
#endif

    node->next = NULL;
    return node;
}

// ============================================================================
// 创建哈希表
// ============================================================================
int kvs_hash_create(hashtable_t *hash) {
    if (!hash) 
        return -1;

    hash->nodes = (hashnode_t**)kvs_malloc(sizeof(hashnode_t*) * MAX_TABLE_SIZE);
    if (!hash->nodes)
        return -1;

    // 初始化所有槽位为 NULL
    for (int i = 0; i < MAX_TABLE_SIZE; i++) {
        hash->nodes[i] = NULL;
    }

    hash->max_slots = MAX_TABLE_SIZE;
    hash->count = 0;

    return 0;
}

// ============================================================================
// 销毁哈希表（完全模仿红黑树的销毁逻辑）
// ============================================================================
void kvs_hash_destory(hashtable_t *hash) {
    if (!hash) 
        return;

    for (int i = 0; i < hash->max_slots; i++) {
        hashnode_t *node = hash->nodes[i];

        while (node != NULL) {
            hashnode_t *tmp = node;
            node = node->next;

#if ENABLE_KEY_POINTER
            // 释放 key 和 value（完全模仿红黑树）
            destory_msg_buffer(tmp->key);
            destory_msg_buffer(tmp->value);
#endif
            kvs_free(tmp);
        }
    }

    kvs_free(hash->nodes);
    hash->nodes = NULL;
    hash->count = 0;
}

// ============================================================================
// SET：插入键值对（完全模仿红黑树的 kvs_rbtree_set）
// ============================================================================
int kvs_hash_set(hashtable_t* hash, const msg_buffer_t* key, const msg_buffer_t* value) {
    if (!hash || !key || !value )
        return -1;

    int idx = _hash((msg_buffer_t*)key, hash->max_slots);
    if (idx < 0) 
        return -1;

    // 检查 key 是否已存在（使用 kvs_strcmp 定长比较）
    hashnode_t *node = hash->nodes[idx];
    while (node != NULL) {
        if (kvs_strcmp(node->key, (msg_buffer_t*)key) == 0) {
            return 1; // 已存在
        }
        node = node->next;
    }

    // 创建新节点并插入到链表头部
    hashnode_t *new_node = _create_node(key, value);
    if (!new_node) {
        return -2; // 内存分配失败
    }

    new_node->next = hash->nodes[idx];
    hash->nodes[idx] = new_node;
    hash->count++;

    return 0;
}

// ============================================================================
// GET：获取 value（完全模仿红黑树的 kvs_rbtree_get）
// ============================================================================
msg_buffer_t *kvs_hash_get(hashtable_t *hash, msg_buffer_t *key) {
    if (!hash || !key) 
        return NULL;

    int idx = _hash(key, hash->max_slots);
    if (idx < 0) 
        return NULL;

    hashnode_t *node = hash->nodes[idx];

    while (node != NULL) {
        // 使用 kvs_strcmp 定长比较（完全模仿红黑树）
        if (kvs_strcmp(node->key, key) == 0) {
            return node->value;
        }
        node = node->next;
    }

    return NULL;
}


// ============================================================================
// MOD：修改 value（完全模仿红黑树的 kvs_rbtree_mod）
// ============================================================================
int kvs_hash_mod(hashtable_t *hash, msg_buffer_t *key, const msg_buffer_t *new_value) {
    if (!hash || !key || !new_value)
        return -1;

    int idx = _hash(key, hash->max_slots);
    if (idx < 0)
        return -1;

    hashnode_t* node = hash->nodes[idx];

    // 查找节点（使用 kvs_strcmp 定长比较）
    while (node != NULL) {
        if (kvs_strcmp(node->key, key) == 0) {
            break;
        }
        node = node->next;
    }

    if (node == NULL) {
        return 1; // 不存在
    }

#if ENABLE_KEY_POINTER
    msg_buffer_t* nv = kvs_sub_cmd_copy(new_value->msgs, new_value->mLength);
    if (nv == NULL)
        return -2;
    destory_msg_buffer(node->value);
    node->value = nv;
#else
    (void)node;
    return -1;
#endif

    return 0;
}

// ============================================================================
// DEL：删除键值对（完全模仿红黑树的 kvs_rbtree_del）
// ============================================================================
int kvs_hash_del(hashtable_t *hash, msg_buffer_t *key) {
    if (!hash || !key) 
        return -1;

    int idx = _hash(key, hash->max_slots);
    if (idx < 0)
        return -1;

    hashnode_t *head = hash->nodes[idx];
    if (head == NULL)
        return 1; // 不存在

    // 检查头节点
    if (kvs_strcmp(head->key, key) == 0) {
        hashnode_t *tmp = head;
        hash->nodes[idx] = head->next;

#if ENABLE_KEY_POINTER
        // 释放 key 和 value（完全模仿红黑树）
        destory_msg_buffer(tmp->key);
        destory_msg_buffer(tmp->value);
#endif
        kvs_free(tmp);
        hash->count--;
        return 0;
    }

    // 查找并删除非头节点
    hashnode_t *cur = head;
    while (cur->next != NULL) {
        if (kvs_strcmp(cur->next->key, key) == 0) {
            break;
        }
        cur = cur->next;
    }

    if (cur->next == NULL) {
        return 1; // 不存在
    }

    hashnode_t *tmp = cur->next;
    cur->next = tmp->next;

#if ENABLE_KEY_POINTER
    // 释放 key 和 value（完全模仿红黑树）
    destory_msg_buffer(tmp->key);
    destory_msg_buffer(tmp->value);
#endif
    kvs_free(tmp);
    hash->count--;

    return 0;
}

// ============================================================================
// EXIST：检查 key 是否存在（完全模仿红黑树的 kvs_rbtree_exsit）
// ============================================================================
int kvs_hash_exist(hashtable_t *hash, msg_buffer_t *key) {
    if (!hash || !key)
        return -1;

    msg_buffer_t *value = kvs_hash_get(hash, key);
    if (!value) {
        return 1; // 不存在
    }
    
    return 0; // 存在
}

// ============================================================================
// COUNT：获取哈希表中的键值对数量
// ============================================================================
int kvs_hash_count(hashtable_t *hash) {
    if (!hash)
        return -1;
    return hash->count;
}

kvs_collection_t* kvs_hash_collect_data(hashtable_t *hash) {
    if (hash == NULL || hash->nodes == NULL) {
        return NULL;
    }

    kvs_collection_t* collection = (kvs_collection_t*)kvs_malloc(sizeof(kvs_collection_t));
    if (collection == NULL) {
        return NULL;
    }
    memset(collection, 0, sizeof(kvs_collection_t));

    for (int i = 0; i < hash->max_slots; i++) {
        hashnode_t *node = hash->nodes[i];

        while (node != NULL) {
            kvs_pair_t *pair = (kvs_pair_t *)kvs_malloc(sizeof(kvs_pair_t));
            if (pair == NULL) {
                kvs_pair_t *cleanup = collection->table;
                while (cleanup != NULL) {
                    kvs_pair_t *temp = cleanup;
                    cleanup = cleanup->next;
                    kvs_free(temp);
                }
                kvs_free(collection);
                return NULL;
            }

            pair->key = node->key;
            pair->value = node->value;
            pair->next = collection->table;
            collection->table = pair;
            collection->count++;

            node = node->next;
        }
    }

    if (collection->count == 0) {
        kvs_free(collection);
        return NULL;
    }

    return collection;
}


#if KVS_FULL_PERSISTENCE

int kvs_hash_write_snapshot_to_file(hashtable_t* hash, FILE* file) {
    if (hash == NULL || hash->nodes == NULL) {
        return -1;
    }
    if (!file) {
        return -1;
    }
    for (int i = 0; i < hash->max_slots; i++) {
        hashnode_t* node = hash->nodes[i];
        while (node != NULL) {
            if (node->key && node->value && node->key->mLength > 0 && node->value->mLength > 0) {
#if ENABLE_IO_URING_FULL_SNAPSHOT
                if (kvs_snapshot_append_one_kv_fp_uring(node->key, node->value) != 0) {
                    return -1;
                }
#else
                if (kvs_snapshot_write_kv_record(file, node->key, node->value) != 0) {
                    return -1;
                }
#endif
            }
            node = node->next;
        }
    }
    return 0;
}

#endif /* KVS_FULL_PERSISTENCE */


// /**
//  * @brief 方案1：将哈希表中的所有键值对以RESP格式写入持久化文件，每对KV前加4字节长度头
//  *
//  * 存储格式: [4字节长度头][Key的RESP字符串][Value的RESP字符串]
//  * 例如: [4字节][$5\r\nmykey\r\n][$7\r\nmyvalue\r\n]
//  */
// int kvs_hash_load_in_file(hashtable_t *hash) {
//     if (hash == NULL) {
//         return -1;
//     }
    
//     // "wb" 代表二进制写模式。每次调用都会覆盖旧文件，这符合全量快照的逻辑。
//     FILE* file = fopen(LOG_FILE_FULL_PERSISTENCE, "wb");
//     if (file == NULL) {
//         perror("无法打开或创建全量持久化文件");
//         return -1;
//     }

//     // 临时容器，用于在遍历时收集节点
//     kvs_collection_t collection;
//     memset(&collection, 0, sizeof(kvs_collection_t));

//     // 1. 遍历哈希表的所有槽位，将所有节点指针存入临时链表
//     for (int i = 0; i < hash->max_slots; i++) {
//         hashnode_t *node = hash->nodes[i];
        
//         // 遍历当前槽位的链表
//         while (node != NULL) {
//             // 将当前节点添加到临时链表（只保存 key 和 value 指针，不复制）
//             kvs_pair_t *pair = (kvs_pair_t *)kvs_malloc(sizeof(kvs_pair_t));
//             if (pair == NULL) {
//                 // 内存分配失败，清理已收集的节点
//                 kvs_pair_t *cleanup = collection.table;
//                 while (cleanup != NULL) {
//                     kvs_pair_t *temp = cleanup;
//                     cleanup = cleanup->next;
//                     kvs_free(temp);
//                 }
//                 fclose(file);
//                 return -1;
//             }
            
//             pair->key = node->key;
//             pair->value = node->value;
//             pair->next = collection.table;
//             collection.table = pair;
//             collection.count++;
            
//             node = node->next;
//         }
//     }

//     // printf("[Snapshot-方案1] 开始将 %d 条记录以RESP格式（带长度头）写入到 %s ...\n", collection.count, LOG_FILE_FULL_PERSISTENCE);

//     kvs_pair_t* current = collection.table;
//     int write_count = 0;

//     while (current != NULL) {
//         // 2. 获取 Key 和 Value 的完整长度
//         int key_total_len = get_sub_string_totalLength(current->key);
//         int value_total_len = get_sub_string_totalLength(current->value);

//         // 安全检查
//         if (key_total_len <= 0 || value_total_len <= 0) {
//             fprintf(stderr, "[Snapshot-方案1] 发现无效的Key或Value，跳过该节点。\n");
//             current = current->next;
//             continue;
//         }

//         // 3. 计算这对KV的总长度（不包括4字节头）
//         uint32_t kv_pair_len = (uint32_t)(key_total_len + value_total_len);

//         // 4. 写入4字节长度头（网络字节序）
//         uint32_t net_kv_len = htonl(kv_pair_len);
//         fwrite(&net_kv_len, 1, 4, file);

//         // 5. 将 Key 的完整RESP字符串写入文件
//         fwrite(current->key, 1, key_total_len, file);

//         // 6. 紧接着，将 Value 的完整RESP字符串写入文件
//         fwrite(current->value, 1, value_total_len, file);

//         write_count++;
//         current = current->next;
//     }

//     // 7. 释放临时链表容器（但不释放key/value本身，因为它们属于哈希表）
//     kvs_pair_t* cleanup_node = collection.table;
//     while (cleanup_node != NULL) {
//         kvs_pair_t* temp = cleanup_node;
//         cleanup_node = cleanup_node->next;
//         kvs_free(temp);
//     }

//     fclose(file);
//     // printf("[Snapshot-方案1] 全量持久化完成，共成功写入 %d 条记录到 %s。\n", write_count, LOG_FILE_FULL_PERSISTENCE);
//     return 0;
// }
#if 0

int main(){

    /*
        kvs_hash_create(&hash);
    kvs_hash_set(&hash, "Teacher1", "King");
    kvs_hash_set(&hash, "Teacher2", "Darren");
    kvs_hash_set(&hash, "Teacher3", "Mark");
    kvs_hash_set(&hash, "Teacher4", "Vico");
    kvs_hash_set(&hash, "Teacher5", "Nick");
    */

    kvs_hash_create(&hash);
    kvs_hash_set(&hash, "Teacher1", "King");
    kvs_hash_set(&hash, "Teacher2", "Darren");
    kvs_hash_set(&hash, "Teacher3", "Mark");
    kvs_hash_set(&hash, "Teacher4", "Vico");
    kvs_hash_set(&hash, "Teacher5", "Nick");

	char *valur1 = kvs_hash_get(&hash, "Teacher1");
	printf("Teacher1: %s\n",valur1);

	int ret = kvs_hash_mod(&hash, "Teacher1", "zzzgw");
	printf("mod %d\n", ret);

	char *valur2 = kvs_hash_get(&hash, "Teacher1");
	printf("Teacher1: %s\n",valur2);

	ret = kvs_hash_del(&hash, "Teacher1");
	printf("delete %d\n", ret);

	ret = kvs_hash_exist(&hash, "Teacher1");
	printf("Exist Teacher1 ret: %d\n", ret);

	kvs_hash_destory(&hash);
	return 0;
}

#endif