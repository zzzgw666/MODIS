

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

        if (kvs_strcmp(z->key, x->key) < 0) {
            x = x->left;
        } else if (kvs_strcmp(z->key, x->key) > 0) {
            x = x->right;
        } else { // Exist
            return;
        }

    }

    z->parent = y;
    if (y == T->nil) {
        T->root = z;

    } else if (kvs_strcmp(z->key, y->key) < 0) {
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

        void* tmp = z->key;
        z->key = y->key;
        y->key = tmp;

        tmp = z->value;
        z->value = y->value;
        y->value = tmp;

    }

    if (y->color == BLACK) {
        rbtree_delete_fixup(T, x);
    }

    return y;
}

rbtree_node* rbtree_search(rbtree* T, msg_buffer_t* key) {

    rbtree_node* node = T->root;
    while (node != T->nil) {

        if (kvs_strcmp(key, node->key) < 0) {
            node = node->left;
        } else if (kvs_strcmp(key, node->key) > 0) {
            node = node->right;
        } else {
            return node;
        }

    }
    return T->nil;
}

#if KVS_FULL_PERSISTENCE

void rbtree_traversal(rbtree* T, rbtree_node* node, kvs_collection_t* kvs_collection) {
    if (node != T->nil) {
        rbtree_traversal(T, node->left, kvs_collection);

        kv_val_t *vo = node->value;
        if (vo != NULL && vo->str != NULL && !kvs_expire_is_passed(vo->expire)) {
            kvs_pair_t* kvs_pair = (kvs_pair_t*)kvs_malloc(sizeof(kvs_pair_t));
            if (kvs_pair != NULL) {
                kvs_pair->key = node->key;
                kvs_pair->value = node->value;
                kvs_pair->next = kvs_collection->table;
                kvs_collection->table = kvs_pair;
                kvs_collection->count++;
            }
        }
        rbtree_traversal(T, node->right, kvs_collection);
    }
}

#else

void rbtree_traversal(rbtree* T, rbtree_node* node) {
    if (node != T->nil) {
        rbtree_traversal(T, node->left);


        if (node->key && node->key->msgs && node->value && node->value->str && node->value->str->msgs)
            printf("key:%.*s, value:%.*s\n", node->key->mLength, node->key->msgs,
                   node->value->str->mLength, node->value->str->msgs);

        rbtree_traversal(T, node->right);
    }
}

#endif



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
        destory_msg_buffer(cur->key);
        kvs_free_kv_val(cur->value);
        kvs_free(cur);
    }
    kvs_free(inst->nil);
}

/**
 * @brief SET / SETEX：键存在且未过期返回 1；过期删掉再插入；否则插入新结点
 */
int kvs_rbtree_set(kvs_rbtree_t* inst, const msg_buffer_t* key, const msg_buffer_t* value, int set_expire) {
    if (inst == NULL || key == NULL || value == NULL)
        return -1;

    long long deadline = -1;
    if (set_expire >= 0)
        deadline = kvs_wallclock_ms() + (long long)set_expire;

    rbtree_node* node = rbtree_search(inst, (msg_buffer_t*)key);
    if (node != inst->nil) {
        kv_val_t *vo = node->value;
        if (vo == NULL)
            return -1;
        if (kvs_expire_is_passed(vo->expire)) {
            rbtree_node* cur = rbtree_delete(inst, node);
            destory_msg_buffer(cur->key);
            kvs_free_kv_val(cur->value);
            kvs_free(cur);
        } else {
            return 1;
        }
    }

    msg_buffer_t* kcopy = kvs_sub_cmd_copy(key->msgs, key->mLength);
    msg_buffer_t* vcopy = kvs_sub_cmd_copy(value->msgs, value->mLength);
    if (kcopy == NULL || vcopy == NULL) {
        if (kcopy)
            destory_msg_buffer(kcopy);
        if (vcopy)
            destory_msg_buffer(vcopy);
        return -2;
    }

    kv_val_t *val_obj = (kv_val_t*)kvs_malloc(sizeof(kv_val_t));
    if (val_obj == NULL) {
        destory_msg_buffer(kcopy);
        destory_msg_buffer(vcopy);
        return -2;
    }
    val_obj->str = vcopy;
    val_obj->expire = deadline;

    node = (rbtree_node*)kvs_malloc(sizeof(rbtree_node));
    if (node == NULL) {
        destory_msg_buffer(kcopy);
        destory_msg_buffer(vcopy);
        kvs_free(val_obj);
        return -2;
    }

    node->key = kcopy;
    node->value = val_obj;

    rbtree_insert(inst, node);
    return 0;
}

int kvs_rbtree_mod(kvs_rbtree_t* inst, msg_buffer_t* key, const msg_buffer_t* new_value) {
    if (inst == NULL || key == NULL || new_value == NULL)
        return -1;

    rbtree_node* node = rbtree_search(inst, key);
    if (node == inst->nil)
        return 1;

    kv_val_t *vo = node->value;
    if (vo == NULL)
        return -1;
    if (kvs_expire_is_passed(vo->expire)) {
        rbtree_node* cur = rbtree_delete(inst, node);
        destory_msg_buffer(cur->key);
        kvs_free_kv_val(cur->value);
        kvs_free(cur);
        return 1;
    }

    msg_buffer_t* vcopy = kvs_sub_cmd_copy(new_value->msgs, new_value->mLength);
    if (vcopy == NULL)
        return -2;
    if (vo->str)
        destory_msg_buffer(vo->str);
    vo->str = vcopy;
    return 0;
}

msg_buffer_t* kvs_rbtree_get(kvs_rbtree_t* inst, msg_buffer_t* key) {
    if (!inst || !key)
        return NULL;

    rbtree_node* node = rbtree_search(inst, key);

    /* ✅ 必须加这个判断：如果找到的是哨兵节点，说明 Key 不存在 */
    if (node == inst->nil) {
        return NULL;
    }

    kv_val_t *vo = node->value;
    if (vo == NULL)
        return NULL;
    if (kvs_expire_is_passed(vo->expire)) {
        rbtree_node* cur = rbtree_delete(inst, node);
        destory_msg_buffer(cur->key);
        kvs_free_kv_val(cur->value);
        kvs_free(cur);
        return NULL;
    }
    return vo->str;
}


int kvs_rbtree_del(kvs_rbtree_t* inst, msg_buffer_t* key) {
    if (!inst || !key)
        return -1;

    rbtree_node* node = rbtree_search(inst, key);

    if (node == inst->nil) {
        // 如果返回的是哨兵节点，说明没有找到
        return 1; // 1 表示不存在
    }

    rbtree_node* cur = rbtree_delete(inst, node);
    destory_msg_buffer(cur->key);
    kvs_free_kv_val(cur->value);
    kvs_free(cur);
    return 0;
}

int kvs_rbtree_exsit(kvs_rbtree_t* inst, msg_buffer_t* key) {
    if (!inst || !key)
        return -1;

    rbtree_node* node = rbtree_search(inst, key);
    if (node == inst->nil) {
        return 1;
    }
    kv_val_t *vo = node->value;
    if (vo == NULL)
        return 1;
    if (kvs_expire_is_passed(vo->expire)) {
        rbtree_node* cur = rbtree_delete(inst, node);
        destory_msg_buffer(cur->key);
        kvs_free_kv_val(cur->value);
        kvs_free(cur);
        return 1;
    }
    return 0;
}
#if KVS_FULL_PERSISTENCE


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

static int rbtree_snapshot_inorder_write(rbtree* T, rbtree_node* node, FILE* file) {
    if (node == T->nil) {
        return 0;
    }
    if (rbtree_snapshot_inorder_write(T, node->left, file) != 0) {
        return -1;
    }
    {
        kv_val_t *vo = node->value;
        if (node->key && vo != NULL && vo->str != NULL && !kvs_expire_is_passed(vo->expire)
            && node->key->mLength > 0 && vo->str->mLength > 0) {
#if ENABLE_IO_URING_FULL_SNAPSHOT
            (void)file;
            if (kvs_snapshot_append_one_kv_fp_uring(node->key, vo->str) != 0) {
                return -1;
            }
#else
            if (kvs_snapshot_write_kv_record(file, node->key, vo->str) != 0) {
                return -1;
            }
#endif
        }
    }
    if (rbtree_snapshot_inorder_write(T, node->right, file) != 0) {
        return -1;
    }
    return 0;
}

int kvs_rbtree_write_snapshot_to_file(rbtree* T, FILE* file) {
    if (T == NULL || T->root == T->nil) {
        return 0;
    }
    if (!file) {
        return -1;
    }
    return rbtree_snapshot_inorder_write(T, T->root, file);
}
#endif