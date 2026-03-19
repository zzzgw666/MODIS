// E:/kvstore/ReplicaSync/rdma_ebpf_main.c
// 主机入口：先通过 RDMA 把 full_persistence.txt 发送给从机，
// 然后再启动原来的 eBPF 转发逻辑。

#include <stdio.h>
#include <stdlib.h>

// RDMA 发送文件的接口（在 rdma_master_file.c 中实现）
int rdma_master_send_file(const char *port, const char *file_path);

// eBPF 转发逻辑封装后的入口（在 test_ringbuf_user.c 中实现）
int run_ebpf_forwarder(int listen_port);

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr,
                "Usage: %s <tcp_listen_port> <rdma_port> <full_persistence_file>\n",
                argv[0]);
        return 1;
    }

    int tcp_listen_port = atoi(argv[1]);
    const char *rdma_port = argv[2];
    const char *file_path = argv[3];

    if (tcp_listen_port <= 0 || tcp_listen_port > 65535) {
        fprintf(stderr, "invalid tcp_listen_port: %d\n", tcp_listen_port);
        return 1;
    }

    // 1) 先通过 RDMA 把指定文件发送到从机（写入从机暴露的 buffer）
    if (rdma_master_send_file(rdma_port, file_path) != 0) {
        fprintf(stderr, "rdma_master_send_file failed.\n");
        return 1;
    }

    // 2) 然后再启动原来的 eBPF 转发逻辑（监听 tcp_listen_port）
    return run_ebpf_forwarder(tcp_listen_port);
}