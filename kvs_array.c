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

void kvs_array_destory(kvs_array_t* inst) {
    if (inst == NULL)
        return;

    if (inst->table) {
        // 统一使用 msg_buffer 销毁函数，避免遗漏内部 msgs 释放
        for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
            if (inst->table[i].key) {
                destory_msg_buffer(inst->table[i].key);
                inst->table[i].key = NULL;
            }
            if (inst->table[i].value) {
                kvs_free_kv_val(inst->table[i].value);
                inst->table[i].value = NULL;
            }
        }
        kvs_free(inst->table);
        inst->table = NULL;
    }
    inst->total = 0;
}




/**
 * @brief SET / SETEX：键存在且未过期返回 1（不改数据）；过期则删槽再插入；不存在则插入
 * @return 0 成功；1 已存在；<0 错误（-2 分配失败）
 */
int kvs_array_set(kvs_array_t* inst, const msg_buffer_t* key, const msg_buffer_t* value, int set_expire) {

    if (inst == NULL || key == NULL || value == NULL)
        return -1;

    long long deadline = -1;
    if (set_expire >= 0)
        deadline = kvs_wallclock_ms() + (long long)set_expire;

    int idx_found = -1;
    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        if (inst->table[i].key == NULL)
            continue;
        if (kvs_strcmp(inst->table[i].key, key) != 0)
            continue;
        idx_found = i;
        break;
    }

    if (idx_found >= 0) {
        kv_val_t *vo = inst->table[idx_found].value;
        if (vo == NULL)
            return -1;
        if (kvs_expire_is_passed(vo->expire)) {
            destory_msg_buffer(inst->table[idx_found].key);
            inst->table[idx_found].key = NULL;
            kvs_free_kv_val(vo);
            inst->table[idx_found].value = NULL;
            inst->total--;
            idx_found = -1;
        } else {
            return 1;
        }
    }

    if (inst->total >= KVS_ARRAY_SIZE)
        return -1;

    msg_buffer_t* kcopy = kvs_sub_cmd_copy(key->msgs, key->mLength);
    msg_buffer_t* vcopy = kvs_sub_cmd_copy(value->msgs, value->mLength);

    if (kcopy == NULL || vcopy == NULL) {
        if (kcopy)
            destory_msg_buffer(kcopy);
        if (vcopy)
            destory_msg_buffer(vcopy);
        return -2;
    }

    kv_val_t* value_obj = (kv_val_t*)kvs_malloc(sizeof(kv_val_t));
    if (value_obj == NULL) {
        destory_msg_buffer(kcopy);
        destory_msg_buffer(vcopy);
        return -2;
    }
    
    value_obj->str = vcopy;
    value_obj->expire = deadline;

    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        if (inst->table[i].key == NULL) {
            inst->table[i].key = kcopy;
            inst->table[i].value = value_obj;
            inst->total++;
            return 0;
        }
    }

    kvs_free_kv_val(value_obj);
    destory_msg_buffer(kcopy);
    return -1;
}

/**
 * @brief MOD：只替换 str，不改 expire；过期则惰性删除并返回 1（不存在）
 * @return 0 成功；1 不存在；<0 错误（-2 分配失败）
 */
int kvs_array_mod(kvs_array_t *inst, msg_buffer_t *key, const msg_buffer_t *new_value) {
    if (inst == NULL || key == NULL || new_value == NULL)
        return -1;

    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        if (inst->table[i].key == NULL)
            continue;
        if (kvs_strcmp(inst->table[i].key, key) != 0)
            continue;

        kv_val_t *vo = inst->table[i].value;
        if (vo == NULL)
            return -1;
        if (kvs_expire_is_passed(vo->expire)) {
            destory_msg_buffer(inst->table[i].key);
            inst->table[i].key = NULL;
            kvs_free_kv_val(vo);
            inst->table[i].value = NULL;
            inst->total--;
            return 1;
        }
        msg_buffer_t *vcopy = kvs_sub_cmd_copy(new_value->msgs, new_value->mLength);
        if (vcopy == NULL)
            return -2;
        if (vo->str)
            destory_msg_buffer(vo->str);
        vo->str = vcopy;
        return 0;
    }

    return 1;
}

/**
 * @brief GET：按 key 查询 value（仅借用返回，不转移所有权）
 * @param key 临时比较参数，不托管；通常来自 tokens，后续由外层统一清理
 * @return 指向表内 value 的指针；不存在返回 NULL
 */
msg_buffer_t *kvs_array_get(kvs_array_t *inst, msg_buffer_t *key) {
    if (!inst || !key)
        return NULL;
    
    // 遍历数组查找 key（模仿红黑树的 rbtree_search）
    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        if (inst->table[i].key == NULL) {
            continue;
        }
        
        // 使用 kvs_strcmp 定长比较
        if (kvs_strcmp(inst->table[i].key, key) == 0) {
            kv_val_t *vo = inst->table[i].value;
            if (vo == NULL)
                return NULL;
            if (kvs_expire_is_passed(vo->expire)) {
                destory_msg_buffer(inst->table[i].key);
                inst->table[i].key = NULL;
                kvs_free_kv_val(vo);
                inst->table[i].value = NULL;
                inst->total--;
                return NULL;
            }
            return vo->str;
        }
    }
    
    return NULL;
}


/**
 * @brief DEL：删除数组中的键值对
 * @param key 临时比较参数，不托管；通常来自 tokens，后续由外层统一清理
 * @return < 0: error; 0: success; 1: not found
 */
int kvs_array_del(kvs_array_t *inst, msg_buffer_t *key) {
    if (!inst || !key)
        return -1;
    
    if (inst->total == 0) {
        return 1; // 数组为空
    }
    
    // 遍历数组查找并删除
    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        if (inst->table[i].key == NULL) {
            continue;
        }
        // 使用 kvs_strcmp 定长比较
        if (kvs_strcmp(inst->table[i].key, key) == 0) {
            destory_msg_buffer(inst->table[i].key);
            inst->table[i].key = NULL;
            kvs_free_kv_val(inst->table[i].value);
            inst->table[i].value = NULL;
            inst->total--;
            return 0;
        }
    }
    
    return 1; // 不存在
}

/**
 * @brief EXIST：检查 key 是否存在
 * @param key 临时比较参数，不托管；通常来自 tokens，后续由外层统一清理
 * @return 0: exists; 1: not found; < 0: error
 */
int kvs_array_exsit(kvs_array_t *inst, msg_buffer_t *key) {
    if (!inst || !key)
        return -1;
    
    // 遍历数组查找（模仿红黑树的 kvs_rbtree_exsit）
    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        if (inst->table[i].key == NULL) {
            continue;
        }
        
        // 使用 kvs_strcmp 定长比较
        if (kvs_strcmp(inst->table[i].key, key) == 0) {
            kv_val_t *vo = inst->table[i].value;
            if (vo == NULL)
                return 1;
            if (kvs_expire_is_passed(vo->expire)) {
                destory_msg_buffer(inst->table[i].key);
                inst->table[i].key = NULL;
                kvs_free_kv_val(vo);
                inst->table[i].value = NULL;
                inst->total--;
                return 1;
            }
            return 0;
        }
    }
    
    return 1; // 不存在
}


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
        kv_val_t *vo = inst->table[i].value;
        if (vo->str == NULL || kvs_expire_is_passed(vo->expire)) {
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

#if KVS_FULL_PERSISTENCE

int kvs_array_write_snapshot_to_file(kvs_array_t* inst, FILE* file) {
    if (inst == NULL || inst->table == NULL) {
        return -1;
    }
    if (!file) {
        return -1;
    }
    for (int i = 0; i < KVS_ARRAY_SIZE; i++) {
        if (inst->table[i].key == NULL || inst->table[i].value == NULL) {
            continue;
        }
        kv_val_t *vo = inst->table[i].value;
        if (vo->str == NULL || kvs_expire_is_passed(vo->expire)) {
            continue;
        }
        if (inst->table[i].key->mLength > 0 && vo->str->mLength > 0) {
#if ENABLE_IO_URING_FULL_SNAPSHOT
            if (kvs_snapshot_append_one_kv_fp_uring(inst->table[i].key, vo->str) != 0) {
                return -1;
            }
#else
            if (kvs_snapshot_write_kv_record(file, inst->table[i].key, vo->str) != 0) {
                return -1;
            }
#endif
        }
    }
    return 0;
}


#endif /* KVS_FULL_PERSISTENCE */