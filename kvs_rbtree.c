

#include "kvstore.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

rbtree_node* rbtree_mini(rbtree* T, rbtree_node* x) {
    while (x->left != T->nil) {
        x = x->left;
    }
    return x;
}

rbtree_node* rbtree_maxi(rbtree* T, rbtree_node* x) {
    while (x->right != T->nil) {
        x = x->right;
    }
    return x;
}

rbtree_node* rbtree_successor(rbtree* T, rbtree_node* x) {
    rbtree_node* y = x->parent;

    if (x->right != T->nil) {
        return rbtree_mini(T, x->right);
    }

    while ((y != T->nil) && (x == y->right)) {
        x = y;
        y = y->parent;
    }
    return y;
}

void rbtree_left_rotate(rbtree* T, rbtree_node* x) {

    rbtree_node* y = x->right; // x  --> y  ,  y --> x,   right --> left,  left --> right

    x->right = y->left;      // 1 1
    if (y->left != T->nil) { // 1 2
        y->left->parent = x;
    }

    y->parent = x->parent;     // 1 3
    if (x->parent == T->nil) { // 1 4
        T->root = y;
    } else if (x == x->parent->left) {
        x->parent->left = y;
    } else {
        x->parent->right = y;
    }

    y->left = x;   // 1 5
    x->parent = y; // 1 6
}

void rbtree_right_rotate(rbtree* T, rbtree_node* y) {

    rbtree_node* x = y->left;

    y->left = x->right;
    if (x->right != T->nil) {
        x->right->parent = y;
    }

    x->parent = y->parent;
    if (y->parent == T->nil) {
        T->root = x;
    } else if (y == y->parent->right) {
        y->parent->right = x;
    } else {
        y->parent->left = x;
    }

    x->right = y;
    y->parent = x;
}

void rbtree_insert_fixup(rbtree* T, rbtree_node* z) {

    while (z->parent->color == RED) { // z ---> RED
        if (z->parent == z->parent->parent->left) {
            rbtree_node* y = z->parent->parent->right;
            if (y->color == RED) {
                z->parent->color = BLACK;
                y->color = BLACK;
                z->parent->parent->color = RED;

                z = z->parent->parent; // z --> RED
            } else {

                if (z == z->parent->right) {
                    z = z->parent;
                    rbtree_left_rotate(T, z);
                }

                z->parent->color = BLACK;
                z->parent->parent->color = RED;
                rbtree_right_rotate(T, z->parent->parent);
            }
        } else {
            rbtree_node* y = z->parent->parent->left;
            if (y->color == RED) {
                z->parent->color = BLACK;
                y->color = BLACK;
                z->parent->parent->color = RED;

                z = z->parent->parent; // z --> RED
            } else {
                if (z == z->parent->left) {
                    z = z->parent;
                    rbtree_right_rotate(T, z);
                }

                z->parent->color = BLACK;
                z->parent->parent->color = RED;
                rbtree_left_rotate(T, z->parent->parent);
            }
        }
    }

    T->root->color = BLACK;
}

void rbtree_insert(rbtree* T, rbtree_node* z) {

    rbtree_node* y = T->nil;
    rbtree_node* x = T->root;

    while (x != T->nil) {
        y = x;

#if ENABLE_KEY_CHAR
        if (kvs_strcmp(z->key, x->key) < 0) {
            x = x->left;
        } else if (kvs_strcmp(z->key, x->key) > 0) {
            x = x->right;
        } else { // Exist
            return;
        }
#else

        if (z->key < x->key) {
            x = x->left;
        } else if (z->key > x->key) {
            x = x->right;
        } else { // Exist
            return;
        }
#endif
    }

    z->parent = y;
    if (y == T->nil) {
        T->root = z;

#if ENABLE_KEY_CHAR
    } else if (kvs_strcmp(z->key, y->key) < 0) {
#else
    } else if (z->key < y->key) {
#endif
        y->left = z;
    } else {
        y->right = z;
    }

    z->left = T->nil;
    z->right = T->nil;
    z->color = RED;

    rbtree_insert_fixup(T, z);
}

void rbtree_delete_fixup(rbtree* T, rbtree_node* x) {

    while ((x != T->root) && (x->color == BLACK)) {
        if (x == x->parent->left) {

            rbtree_node* w = x->parent->right;
            if (w->color == RED) {
                w->color = BLACK;
                x->parent->color = RED;

                rbtree_left_rotate(T, x->parent);
                w = x->parent->right;
            }

            if ((w->left->color == BLACK) && (w->right->color == BLACK)) {
                w->color = RED;
                x = x->parent;
            } else {

                if (w->right->color == BLACK) {
                    w->left->color = BLACK;
                    w->color = RED;
                    rbtree_right_rotate(T, w);
                    w = x->parent->right;
                }

                w->color = x->parent->color;
                x->parent->color = BLACK;
                w->right->color = BLACK;
                rbtree_left_rotate(T, x->parent);

                x = T->root;
            }

        } else {

            rbtree_node* w = x->parent->left;
            if (w->color == RED) {
                w->color = BLACK;
                x->parent->color = RED;
                rbtree_right_rotate(T, x->parent);
                w = x->parent->left;
            }

            if ((w->left->color == BLACK) && (w->right->color == BLACK)) {
                w->color = RED;
                x = x->parent;
            } else {

                if (w->left->color == BLACK) {
                    w->right->color = BLACK;
                    w->color = RED;
                    rbtree_left_rotate(T, w);
                    w = x->parent->left;
                }

                w->color = x->parent->color;
                x->parent->color = BLACK;
                w->left->color = BLACK;
                rbtree_right_rotate(T, x->parent);

                x = T->root;
            }
        }
    }

    x->color = BLACK;
}

rbtree_node* rbtree_delete(rbtree* T, rbtree_node* z) {

    rbtree_node* y = T->nil;
    rbtree_node* x = T->nil;

    if ((z->left == T->nil) || (z->right == T->nil)) {
        y = z;
    } else {
        y = rbtree_successor(T, z);
    }

    if (y->left != T->nil) {
        x = y->left;
    } else if (y->right != T->nil) {
        x = y->right;
    }

    x->parent = y->parent;
    if (y->parent == T->nil) {
        T->root = x;
    } else if (y == y->parent->left) {
        y->parent->left = x;
    } else {
        y->parent->right = x;
    }

    if (y != z) {

#if ENABLE_KEY_CHAR
        void* tmp = z->key;
        z->key = y->key;
        y->key = tmp;

        tmp = z->value;
        z->value = y->value;
        y->value = tmp;
#else
        z->key = y->key;
        z->value = y->value;
#endif
    }

    if (y->color == BLACK) {
        rbtree_delete_fixup(T, x);
    }

    return y;
}

rbtree_node* rbtree_search(rbtree* T, KEY_TYPE key) {

    rbtree_node* node = T->root;
    while (node != T->nil) {

#if ENABLE_KEY_CHAR

        if (kvs_strcmp(key, node->key) < 0) {
            node = node->left;
        } else if (kvs_strcmp(key, node->key) > 0) {
            node = node->right;
        } else {
            return node;
        }
#else
        if (key < node->key) {
            node = node->left;
        } else if (key > node->key) {
            node = node->right;
        } else {
            return node;
        }
#endif
    }
    return T->nil;
}

#if KVS_FULL_PERSISTENCE

void rbtree_traversal(rbtree* T, rbtree_node* node, kvs_collection_t* kvs_collection) {
    if (node != T->nil) {
        rbtree_traversal(T, node->left, kvs_collection);

        kvs_pair_t* kvs_pair = (kvs_pair_t*)kvs_malloc(sizeof(kvs_pair_t));
        // printf("key:%s, value:%s\n", node->key, (char*)node->value);
        // kvs_pair->key = (char*)malloc(sizeof(node->key));
        // memset(kvs_pair->key,0,sizeof(sizeof(node->key)));

        // kvs_pair->value = (char*)malloc(sizeof(node->value));
        // memset(kvs_pair->value,0,sizeof(sizeof(node->value)));

        kvs_pair->key = node->key;
        kvs_pair->value = node->value;

        kvs_pair->next = kvs_collection->table;
        kvs_collection->table = kvs_pair;
        kvs_collection->count++;
        rbtree_traversal(T, node->right, kvs_collection);
    }
}

#elif

void rbtree_traversal(rbtree* T, rbtree_node* node) {
    if (node != T->nil) {
        rbtree_traversal(T, node->left);

#if ENABLE_KEY_CHAR
        printf("key:%s, value:%s\n", node->key, (char*)node->value);
#else
        printf("key:%d, color:%d\n", node->key, node->color);
#endif
        rbtree_traversal(T, node->right);
    }
}

#endif

#if 0
int main() {

#if ENABLE_KEY_CHAR
	char* keyArray[10] = {"1", "2", "3", "4", "5", "6", "7", "8", "9", "10"};
    char* valueArray[10] = {"1aaa", "2aaa", "3aaa", "4aaa", "5aaa", "6aaa", "7aaa", "8aaa", "9aaa", "10aaa"};

    rbtree* T = (rbtree*)malloc(sizeof(rbtree));
    if (T == NULL) {
        printf("malloc failed\n");
        return -1;
    }

    T->nil = (rbtree_node*)malloc(sizeof(rbtree_node));
    T->nil->color = BLACK;
    T->root = T->nil;

    rbtree_node* node = T->nil;
    int i = 0;
    for (i = 0; i < 10; i++) {
        node = (rbtree_node*)malloc(sizeof(rbtree_node));

		node->key = malloc(strlen(keyArray[i]) + 1);
		memset(node->key, 0, strlen(keyArray[i]) + 1);
		strcpy(node->key, keyArray[i]);
		

		node->value = malloc(strlen(valueArray[i]) + 1);
		memset(node->value, 0, strlen(valueArray[i]) + 1);
		strcpy(node->value, valueArray[i]);

        rbtree_insert(T, node);
    }

    rbtree_traversal(T, T->root);
    printf("----------------------------------------\n");

    for (i = 0; i < 10; i++) {

        rbtree_node* node = rbtree_search(T, keyArray[i]);
        rbtree_node* cur = rbtree_delete(T, node);
        free(cur->key);
        free(cur->value);

        free(cur);

        rbtree_traversal(T, T->root);
        printf("----------------------------------------\n");
    }

#else

    int keyArray[20] = {24, 25, 13, 35, 23, 26, 67, 47, 38, 98, 20, 19, 17, 49, 12, 21, 9, 18, 14, 15};

    rbtree* T = (rbtree*)malloc(sizeof(rbtree));
    if (T == NULL) {
        printf("malloc failed\n");
        return -1;
    }

    T->nil = (rbtree_node*)malloc(sizeof(rbtree_node));
    T->nil->color = BLACK;
    T->root = T->nil;

    rbtree_node* node = T->nil;
    int i = 0;
    for (i = 0; i < 20; i++) {
        node = (rbtree_node*)malloc(sizeof(rbtree_node));
        node->key = keyArray[i];
        node->value = NULL;

        rbtree_insert(T, node);
    }

    rbtree_traversal(T, T->root);
    printf("----------------------------------------\n");

    for (i = 0; i < 20; i++) {

        rbtree_node* node = rbtree_search(T, keyArray[i]);
        rbtree_node* cur = rbtree_delete(T, node);
        free(cur);

        rbtree_traversal(T, T->root);
        printf("----------------------------------------\n");
    }

#endif
}
#endif

typedef struct _rbtree kvs_rbtree_t;

kvs_rbtree_t global_rbtree;

int kvs_rbtree_create(kvs_rbtree_t* inst) {

    if (inst == NULL)
        return 1;
    inst->nil = (rbtree_node*)kvs_malloc(sizeof(rbtree_node));
    inst->nil->color = BLACK;
    inst->root = inst->nil;
    return 0;
}

void kvs_rbtree_destory(kvs_rbtree_t* inst) {
    if (inst == NULL)
        return;
    rbtree_node* node = NULL;
    while ((node = inst->root) != inst->nil) {
        rbtree_node* mini = rbtree_mini(inst, node);
        rbtree_node* cur = rbtree_delete(inst, mini);
        // 注意：Key/Value 也是 kvs_malloc 出来的，要一并释放
        kvs_free(cur->key);
        kvs_free(cur->value);
        kvs_free(cur);
    }
    kvs_free(inst->nil);
}

int kvs_rbtree_set(kvs_rbtree_t* inst, char* key, char* value, int value_length) {
    if (inst == NULL || key == NULL || value == NULL)
        return -1;

    rbtree_node* node = rbtree_search(inst, key);
    if (node != inst->nil) {
        return 1; // 已存在
    }

    node = (rbtree_node*)kvs_malloc(sizeof(rbtree_node));

    // 1. 存储 Key
    node->key = kvs_sub_cmd_copy(key);

    // 2. 存储 Value：申请空间 = 4字节头 + 实际内容长度
    node->value = kvs_sub_cmd_copy(value);

    if (!node->value || !node->key)
        return -2;

    rbtree_insert(inst, node);
    return 0;
}

char* kvs_rbtree_get(kvs_rbtree_t* inst, char* key) {
    if (!inst || !key)
        return NULL;

    rbtree_node* node = rbtree_search(inst, key);

    /* ✅ 必须加这个判断：如果找到的是哨兵节点，说明 Key 不存在 */
    if (node == inst->nil) {
        return NULL;
    }

    return (char*)node->value;
}

int kvs_rbtree_del(kvs_rbtree_t* inst, char* key) {
    if (!inst || !key)
        return -1;

    rbtree_node* node = rbtree_search(inst, key);

    if (node == inst->nil) {
        // 如果返回的是哨兵节点，说明没有找到
        return 1; // 1 表示不存在
    }

    rbtree_node* cur = rbtree_delete(inst, node);
    kvs_free(cur->key);
    kvs_free(cur->value);
    kvs_free(cur);
    return 0;
}

int kvs_rbtree_mod(kvs_rbtree_t* inst, char* key, char* value, int value_length) {
    if (inst == NULL || key == NULL || value == NULL)
        return -1;
    rbtree_node* node = rbtree_search(inst, key);
    if (node == inst->nil) {
        // 如果没有找到对应的 key
        return 1;
    }

    kvs_free(node->value);
    node->value = kvs_sub_cmd_copy(value);
    return 0;
}

int kvs_rbtree_exsit(kvs_rbtree_t* inst, char* key) {
    if (!inst || !key)
        return -1;

    rbtree_node* node = rbtree_search(inst, key);
    if (node == inst->nil) {
        // 如果返回的是哨兵节点，说明没有找到
        return 1; // 1 表示不存在 (Not Found)
    }
    return 0;
}

#if KVS_FULL_PERSISTENCE

// /**
//  * @brief 方案1：将红黑树中的所有节点以RESP格式写入持久化文件，每对KV前加4字节长度头
//  *
//  * 存储格式: [4字节长度头][Key的RESP字符串][Value的RESP字符串]
//  * 例如: [4字节][$5\r\nmykey\r\n][$7\r\nmyvalue\r\n]
//  */
// int kvs_rbtree_load_in_file(rbtree* T) {
//     // "wb" 代表二进制写模式。每次调用都会覆盖旧文件，这符合全量快照的逻辑。
//     FILE* file = fopen(LOG_FILE_FULL_PERSISTENCE, "wb");
//     if (file == NULL) {
//         perror("无法打开或创建全量持久化文件");
//         return -1;
//     }

//     // 临时容器，用于在遍历时收集节点
//     kvs_collection_t collection;
//     memset(&collection, 0, sizeof(kvs_collection_t));

//     // 1. 遍历红黑树，将所有节点指针存入一个临时链表
//     rbtree_traversal(T, T->root, &collection);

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

//     // 7. 释放临时链表容器（但不释放key/value本身，因为它们属于树）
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


kvs_collection_t* kvs_rbtree_collect_data(rbtree* T) {
    if (T == NULL || T->root == T->nil) {
        return NULL;
    }

    kvs_collection_t* collection = (kvs_collection_t*)kvs_malloc(sizeof(kvs_collection_t));
    if (collection == NULL) {
        return NULL;
    }
    memset(collection, 0, sizeof(kvs_collection_t));

    rbtree_traversal(T, T->root, collection);

    if (collection->count == 0) {
        kvs_free(collection);
        return NULL;
    }

    return collection;
}


#endif