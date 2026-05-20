# 编译器定义
CC = gcc

# jemalloc 开关：make USE_JEMALLOC=1
USE_JEMALLOC ?= 0
# 若 jemalloc 不在系统默认路径，可传入例如：make USE_JEMALLOC=1 JEMALLOC_LIB_DIR=/usr/local/lib
JEMALLOC_LIB_DIR ?=

# 内存泄漏检测：make MEM_LEAK_CHECK=1
#   - 链接 mem_leak_hook.c，仅拦截 kvs_malloc/kvs_free，记录 ./block/
#   - 全工程 -O0，便于定位泄漏调用点
# 默认 0：不链接钩子，-O2 -march=native 追求运行性能
MEM_LEAK_CHECK ?= 0

# 编译和链接标志
# -I: 指定头文件搜索路径
# -L: 指定库文件搜索路径
# -l: 指定要链接的库
# ⭐ embedding 文本转向量（bge-small-zh-v1.5 + ONNX Runtime）
# ⭐ embedding 文本转向量（bge-small-zh-v1.5 + ONNX Runtime）
# 目录结构：deps/ (onnxruntime, libtokenizers_c, tokenizers_c.h) + models/ (模型+分词器)
EMBEDDING_DIR = ./embedding
EMBEDDING_INC  = -I$(EMBEDDING_DIR)/deps/include -I$(EMBEDDING_DIR)/deps/onnxruntime/include
EMBEDDING_LIB  = -L$(EMBEDDING_DIR)/deps/lib -L$(EMBEDDING_DIR)/deps/onnxruntime/lib
EMBEDDING_LINK = -ltokenizers_c -lonnxruntime
EMBEDDING_RPATH = -Wl,-rpath,$(EMBEDDING_DIR)/deps/onnxruntime/lib

COMMON_FLAGS = -I. \
        -I ./NtyCo/core/ \
        -I ./ReplicaSync \
        $(EMBEDDING_INC) \
        -L ./NtyCo/ \
        $(EMBEDDING_LIB) \
        -lntyco -lpthread -luring -ldl -lm \
        -lrdmacm -libverbs \
        $(EMBEDDING_LINK) \
        $(EMBEDDING_RPATH)

ifeq ($(MEM_LEAK_CHECK),1)
OPT_FLAGS = -g -O0 -DKVS_MEM_LEAK_HOOK
$(info --- MEM_LEAK_CHECK=1: hook kvs_malloc/kvs_free, build without optimization ---)
else
OPT_FLAGS = -g -O2 -march=native
endif

FLAGS = $(OPT_FLAGS) $(COMMON_FLAGS)

ifeq ($(USE_JEMALLOC),1)
FLAGS += -DUSE_JEMALLOC -ljemalloc
ifneq ($(strip $(JEMALLOC_LIB_DIR)),)
FLAGS += -L $(JEMALLOC_LIB_DIR) -Wl,-rpath,$(JEMALLOC_LIB_DIR)
endif
endif

# 主程序源文件（mem_leak_hook.c 仅 MEM_LEAK_CHECK=1 时参与链接）
KVS_SRCS = kvstore.c server.c ntyco.c reactor.c proactor.c kvs_array.c kvs_rbtree.c Kvs_hash.c kvs_vector.c Mem_pool.c io_uring_aof.c \
       kvs_rdma_sync.c kvs_config.c kvs_log.c kvs_str.c kvs_alloc.c kvobj.c \
       embedding/kvs_embedding.c embedding/kvs_text_preprocess.c

ifeq ($(MEM_LEAK_CHECK),1)
SRCS = $(KVS_SRCS) mem_leak_hook.c
else
SRCS = $(KVS_SRCS)
endif

# 测试程序的源文件列表
TESTCASE_SRCS        = client.c
SINGLE_SEND_CLIENT_SRCS = single_send_client.c
BATCH_SEND_CLIENT_SRCS  = batch_send_client.c
ARTICLE_CLIENT_SRCS     = article_client.c
CLIENT_SINGLE_SRCS      = client_single.c
HIREDIS_CLIENT_SRCS     = hiredis_client.c
SAVE_TEST_CLIENT_SRCS   = save_test_client.c
REDIS_SINGLE_SEND_CLIENT_SRCS = redis_single_send_client.c
REDIS_BATCH_SEND_CLIENT_SRCS  = redis_batch_send_client.c
SETV_BENCH_SRCS   = setv_bench_client.c
HALFPACK_TEST_SRCS = test_halfpack.c
# 最终生成的目标文件名
TARGET = kvstore

# 需要先行编译的子目录（依赖库）
SUBDIR = ./NtyCo/

# 测试程序的目标文件名
TESTCASE           = client
SINGLE_SEND_CLIENT = single_send_client
BATCH_SEND_CLIENT  = batch_send_client
ARTICLE_CLIENT     = article_client
CLIENT_SINGLE      = client_single
HIREDIS_CLIENT     = hiredis_client
SAVE_TEST_CLIENT   = save_test_client
REDIS_SINGLE_SEND_CLIENT = redis_single_send_client
REDIS_BATCH_SEND_CLIENT  = redis_batch_send_client
SETV_BENCH  = setv_bench_client
HALFPACK_TEST = test_halfpack
# 自动将源文件列表 (.c) 转换为目标文件列表 (.o)
OBJS = $(SRCS:.c=.o)

# 默认目标 "all"，执行 `make` 时会运行这个
# 先编译 SUBDIR，然后编译 TARGET，最后编译各客户端
all: $(SUBDIR) $(TARGET) $(TESTCASE) $(SINGLE_SEND_CLIENT) $(REDIS_SINGLE_SEND_CLIENT) $(REDIS_BATCH_SEND_CLIENT) $(BATCH_SEND_CLIENT) $(ARTICLE_CLIENT) $(CLIENT_SINGLE) $(HIREDIS_CLIENT) $(SAVE_TEST_CLIENT) $(SETV_BENCH) $(HALFPACK_TEST)

# 如何构建子目录 (SUBDIR)
# $@ 代表目标名，即 ./NtyCo/
# -C 参数让 make 先切换到该目录再执行 make
$(SUBDIR): ECHO
	make -C $@

# 一个伪目标，用来打印信息
ECHO:
	@echo "--- Building Subdirectory: $(SUBDIR) ---"

# 如何构建主程序 (TARGET)
# 它依赖于所有的 .o 文件
# $@: 目标名 (kvstore)
# $^: 所有的依赖名 (所有的 .o 文件)
$(TARGET): $(OBJS)
	$(CC) -o $@ $^ $(FLAGS)

# 如何构建测试程序 (TESTCASE)
# 它只依赖于自己的源文件
$(TESTCASE): $(TESTCASE_SRCS)
	$(CC) -o $@ $^

# 如何构建 single_send_client（逐条发送）
$(SINGLE_SEND_CLIENT): $(SINGLE_SEND_CLIENT_SRCS)
	$(CC) -o $@ $^

# 如何构建 redis_single_send_client（逐条发送，MOD 改为 SET，用于压测 Redis）
$(REDIS_SINGLE_SEND_CLIENT): $(REDIS_SINGLE_SEND_CLIENT_SRCS)
	$(CC) -o $@ $^

# 如何构建 redis_batch_send_client（打包批量发送，MOD 改为 SET，用于压测 Redis）
$(REDIS_BATCH_SEND_CLIENT): $(REDIS_BATCH_SEND_CLIENT_SRCS)
	$(CC) -o $@ $^

# 如何构建 batch_send_client（打包批量发送）
$(BATCH_SEND_CLIENT): $(BATCH_SEND_CLIENT_SRCS)
	$(CC) -o $@ $^

# 如何构建 article_client 程序
# 它只依赖于自己的源文件
$(ARTICLE_CLIENT): $(ARTICLE_CLIENT_SRCS)
	$(CC) -o $@ $^

# 如何构建 client_single 程序
$(CLIENT_SINGLE): $(CLIENT_SINGLE_SRCS)
	$(CC) -o $@ $^

# 如何构建 hiredis_client（使用 hiredis 库，需要 -lhiredis）
$(HIREDIS_CLIENT): $(HIREDIS_CLIENT_SRCS)
	$(CC) -o $@ $^ -lhiredis

# 如何构建 save_test_client（全量持久化 SAVE 性能测试）
$(SAVE_TEST_CLIENT): $(SAVE_TEST_CLIENT_SRCS)
	$(CC) -o $@ $^

# 如何构建 setv_bench_client（SETV QPS 压测）
$(SETV_BENCH): $(SETV_BENCH_SRCS)
	$(CC) -o $@ $^

# 如何构建 test_halfpack（半包/粘包容错测试）
$(HALFPACK_TEST): $(HALFPACK_TEST_SRCS)
	$(CC) -o $@ $^

# 通用规则（模式规则）：如何从 .c 文件生成 .o 文件
# %.o: %.c 匹配所有 .o 和 .c 的文件对
# -c: 只编译，不链接
# $^: 依赖名 (即 .c 文件)
# $@: 目标名 (即 .o 文件)
%.o: %.c
	$(CC) $(FLAGS) -c $^ -o $@

# 清理规则，执行 `make clean` 时会运行这个
# 删除所有生成的文件，让项目目录恢复干净
clean:
	rm -rf $(OBJS) mem_leak_hook.o embedding/kvs_embedding.o $(TARGET) $(TESTCASE) $(SINGLE_SEND_CLIENT) $(REDIS_SINGLE_SEND_CLIENT) $(REDIS_BATCH_SEND_CLIENT) $(BATCH_SEND_CLIENT) $(ARTICLE_CLIENT) $(CLIENT_SINGLE) $(HIREDIS_CLIENT) $(SAVE_TEST_CLIENT) $(SETV_BENCH) $(HALFPACK_TEST) \
		server_commands.txt server.log full_persistence.txt client_responses.txt received_article.txt last_response.txt \
		client_responses_single.txt client_sent_data_single.txt client_sent_data.txt article_send_data.txt \
		block block/* full_persistence/* sent_cmds.resp redis_sent_cmds.resp