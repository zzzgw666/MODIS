// E:/kvstore/ReplicaSync/rdma_ebpf_main.c
// 主机入口：先通过 RDMA 发送全量持久化文件，再启动 eBPF 转发逻辑。
// 端口、文件路径均在下面宏里改，不再从命令行读参数。

#include <stdio.h>
#include <stdlib.h>

/* ========== 按部署改这里即可 ========== */
// TCP（eBPF 转发）与 RDMA CM 使用同一端口号（字符串给 RDMA，整数给 TCP listen）
#define REPLICA_SYNC_PORT 1997
#define FULL_PERSISTENCE_FILE "../full_persistence.txt"
/* ===================================== */

#define STR_HELPER(x) #x
#define STR(x)        STR_HELPER(x)
#define REPLICA_SYNC_PORT_STR STR(REPLICA_SYNC_PORT)

// RDMA 发送文件的接口（在 rdma_master_file.c 中实现）
int rdma_master_send_file(const char *port, const char *file_path);

// eBPF 转发逻辑封装后的入口（在 test_ringbuf_user.c 中实现）
int run_ebpf_forwarder(int listen_port);

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    printf("[ReplicaSync] RDMA + eBPF: port=%d, file=%s\n", REPLICA_SYNC_PORT,
           FULL_PERSISTENCE_FILE);

    // 1) 先通过 RDMA 把全量文件发到从机
    if (rdma_master_send_file(REPLICA_SYNC_PORT_STR, FULL_PERSISTENCE_FILE) != 0) {
        fprintf(stderr, "rdma_master_send_file failed.\n");
        return 1;
    }

    // 2) 再启动 eBPF 转发（TCP 监听同一端口）
    return run_ebpf_forwarder(REPLICA_SYNC_PORT);
}
