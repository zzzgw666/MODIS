


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include"kvstore.h"



rbtree_node *rbtree_mini(rbtree *T, rbtree_node *x) {
	while (x->left != T->nil) {
		x = x->left;
	}
	return x;
}

rbtree_node *rbtree_maxi(rbtree *T, rbtree_node *x) {
	while (x->right != T->nil) {
		x = x->right;
	}
	return x;
}

rbtree_node *rbtree_successor(rbtree *T, rbtree_node *x) {
	rbtree_node *y = x->parent;

	if (x->right != T->nil) {
		return rbtree_mini(T, x->right);
	}

	while ((y != T->nil) && (x == y->right)) {
		x = y;
		y = y->parent;
	}
	return y;
}


void rbtree_left_rotate(rbtree *T, rbtree_node *x) {

	rbtree_node *y = x->right;  // x  --> y  ,  y --> x,   right --> left,  left --> right

	x->right = y->left; //1 1
	if (y->left != T->nil) { //1 2
		y->left->parent = x;
	}

	y->parent = x->parent; //1 3
	if (x->parent == T->nil) { //1 4
		T->root = y;
	} else if (x == x->parent->left) {
		x->parent->left = y;
	} else {
		x->parent->right = y;
	}

	y->left = x; //1 5
	x->parent = y; //1 6
}


void rbtree_right_rotate(rbtree *T, rbtree_node *y) {

	rbtree_node *x = y->left;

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

void rbtree_insert_fixup(rbtree *T, rbtree_node *z) {

	while (z->parent->color == RED) { //z ---> RED
		if (z->parent == z->parent->parent->left) {
			rbtree_node *y = z->parent->parent->right;
			if (y->color == RED) {
				z->parent->color = BLACK;
				y->color = BLACK;
				z->parent->parent->color = RED;

				z = z->parent->parent; //z --> RED
			} else {

				if (z == z->parent->right) {
					z = z->parent;
					rbtree_left_rotate(T, z);
				}

				z->parent->color = BLACK;
				z->parent->parent->color = RED;
				rbtree_right_rotate(T, z->parent->parent);
			}
		}else {
			rbtree_node *y = z->parent->parent->left;
			if (y->color == RED) {
				z->parent->color = BLACK;
				y->color = BLACK;
				z->parent->parent->color = RED;

				z = z->parent->parent; //z --> RED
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


void rbtree_insert(rbtree *T, rbtree_node *z) {

	rbtree_node *y = T->nil;
	rbtree_node *x = T->root;

	while (x != T->nil) {
		y = x;

#if ENABLE_KEY_CHAR
        if (strcmp(z->key, x->key) < 0) {
            x = x->left;
        } else if (strcmp(z->key, x->key) > 0) {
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
    } else if (strcmp(z->key, y->key) < 0) {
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

void rbtree_delete_fixup(rbtree * T, rbtree_node * x) {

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

        if (strcmp(key, node->key) < 0) {
            node = node->left;
        } else if (strcmp(key, node->key) > 0) {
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


int kvs_rbtree_create(kvs_rbtree_t *inst){

	if(inst == NULL) return 1;
    inst->nil = (rbtree_node*)kvs_malloc(sizeof(rbtree_node));
    inst->nil->color = BLACK;
    inst->root = inst->nil;
	return 0;
}

void kvs_rbtree_destory(kvs_rbtree_t *inst){
	if(inst == NULL) return;
	rbtree_node *node = NULL;
	while(!(node = inst->root)){
        rbtree_node* mini = rbtree_mini(inst, node);

        rbtree_node* cur = rbtree_delete(inst, mini);
        kvs_free(cur);
    }
	kvs_free(inst->nil);
}



int kvs_rbtree_set(kvs_rbtree_t *inst, char *key, char *value, int value_length) {
    if (inst == NULL || key == NULL || value == NULL) return -1;

    rbtree_node* node = rbtree_search(inst, key);
    if (node != inst->nil) {
        return 1; // 已存在
    }

    node = (rbtree_node*)kvs_malloc(sizeof(rbtree_node));

    // 1. 存储 Key
    node->key = kvs_malloc(strlen(key) + 1);
    strcpy(node->key, key);

    // 2. 存储 Value：申请空间 = 4字节头 + 实际内容长度
    node->value = kvs_malloc(value_length + 4);
    if (!node->value) return -2;

    // 3. 将长度转为大端序存入前4字节
    uint32_t net_len = htonl((uint32_t)value_length);
    memcpy(node->value, &net_len, 4);

    // 4. 将实际内容拷贝到 4 字节之后的位置
    memcpy((char*)node->value + 4, value, value_length);

    rbtree_insert(inst, node);
    return 0;
}


// int kvs_rbtree_set(kvs_rbtree_t *inst, char *key, char *value, int value_length){

// 	if(inst == NULL || key == NULL || value == NULL) return -1;

//     rbtree_node* node = rbtree_search(inst, key);

//     if (node != inst->nil) {
//         // printf("!!!!\n");
//         return 1; // 1 表示存在 
//     }

//     node = (rbtree_node*)kvs_malloc(sizeof(rbtree_node));

//     node->key = kvs_malloc(strlen(key) + 1);
// 	if(!node->key) return -2;
//     memset(node->key, 0, strlen(key) + 1);
//     strcpy(node->key, key);

//     node->value = kvs_malloc(strlen(value) + 1);
// 	if(!node->value) return -2;

//     memset(node->value, 0, strlen(value) + 1);
//     memcpy(node->value, value, strlen(value) + 1); // 用 memcpy 替代 strcpy
//     // strcpy(node->value, value);

//     rbtree_insert(inst, node);
// 	return 0;
// }

char* kvs_rbtree_get(kvs_rbtree_t *inst, char *key){
    if (!inst || !key)
        return NULL;

    rbtree_node* node = rbtree_search(inst, key);

    /* ✅ 必须加这个判断：如果找到的是哨兵节点，说明 Key 不存在 */
    if (node == inst->nil) {
        return NULL; 
    }

    /* 只有确定节点存在，才能放心地进行指针偏移 */
    return (char*)node->value + 4;
}
int kvs_rbtree_del(kvs_rbtree_t *inst, char *key){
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



int kvs_rbtree_mod(kvs_rbtree_t *inst, char *key, char *value, int value_length) {
    if (inst == NULL || key == NULL || value == NULL)
        return -1;
	
	rbtree_node *node = rbtree_search(inst, key);

    if (node == inst->nil) {
        // 如果没有找到对应的 key
        return 1; 
    }

    // 1. 释放原有的 Value 内存（原本存的也是带头的格式，直接释放即可）
    kvs_free(node->value);

    // 2. 重新申请空间：4字节头 + 实际内容长度
    node->value = kvs_malloc(value_length + 4);
    if (node->value == NULL) return -2;

    // 3. 将长度转为大端序存入前4字节
    uint32_t net_len = htonl((uint32_t)value_length);
    memcpy(node->value, &net_len, 4);

    // 4. 将实际内容拷贝到 4 字节偏移之后的位置
    // 不再使用 strlen，确保二进制安全
    memcpy((char*)node->value + 4, value, value_length);

    return 0;
}


int kvs_rbtree_exsit(kvs_rbtree_t *inst,char *key){
    if (!inst || !key)
        return -1;

	rbtree_node *node = rbtree_search(inst, key);
	if (node == inst->nil) {
        // 如果返回的是哨兵节点，说明没有找到
        return 1; // 1 表示不存在 (Not Found)
    }
	return 0;
}


#if KVS_FULL_PERSISTENCE


int kvs_rbtree_load_in_file(rbtree* T) {
    // "ab" 代表二进制追加模式。如果文件不存在则创建，存在则在末尾追加。
    FILE* file = fopen(LOG_FILE_FULL_PERSISTENCE, "ab");
    if (file == NULL) {
        perror("无法打开或创建全量持久化文件");
        return -1;
    }

    kvs_collection_t collection;
    memset(&collection, 0, sizeof(kvs_collection_t));

    // 遍历红黑树，将节点先存入临时链表
    rbtree_traversal(T, T->root, &collection);

    printf("[Snapshot] 开始将数据以二进制紧凑格式写入到 %s ...\n", LOG_FILE_FULL_PERSISTENCE);

    kvs_pair_t* current = collection.table;
    int count = 0;
    while (current != NULL) {
        // 1. 获取纯 Value 的长度
        // 注意：根据之前的设计，current->value 的前4字节是网络序的长度
        uint32_t net_pure_v_len;
        memcpy(&net_pure_v_len, current->value, 4);
        uint32_t pure_v_len = ntohl(net_pure_v_len);

        // 2. 获取 Key 的长度
        uint32_t k_len = (uint32_t)strlen(current->key);

        // 3. 计算这一条的总 Body 长度 = Key长 + 1(空格) + 纯Value长
        uint32_t total_body_len = k_len + 1 + pure_v_len;
        uint32_t net_total_len = htonl(total_body_len);

        // 4. 写入 4 字节总长度头
        fwrite(&net_total_len, sizeof(uint32_t), 1, file);

        // 5. 写入 Key 内容
        fwrite(current->key, 1, k_len, file);

        // 6. 写入分隔空格
        char space = ' ';
        fwrite(&space, 1, 1, file);

        // 7. 写入纯 Value 内容 (跳过 current->value 里的前4字节长度)
        fwrite((char*)current->value + 4, 1, pure_v_len, file);

        // 清理链表节点
        kvs_pair_t* current_tmp = current;
        current = current->next;
        // 注意：由于 current->key 和 value 指向的是树节点，这里只释放容器节点
        kvs_free(current_tmp);

        count++;
    }

    fclose(file);
    printf("[Snapshot] 全量持久化完成，共追加写入 %d 条记录到 %s。\n", count, LOG_FILE_FULL_PERSISTENCE);
    return 0;
}


#endif