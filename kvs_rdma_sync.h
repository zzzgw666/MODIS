#pragma once

/*
 * kvs_rdma_sync.h
 * RDMA 主从同步接口声明。
 *
 * 新的同步方向（与 ReplicaSync/rdma_master_file.c 的原始设计相反）：
 *   - 主机（master）收到 SYNC 指令后，作为 RDMA CLIENT 主动连接从机，发送快照文件。
 *   - 从机（slave）启动时，作为 RDMA SERVER 监听端口，等待主机连接并接收快照文件。
 */

/*
 * 主机侧：作为 RDMA 客户端连接到从机的 slave_ip:port，
 * 通过 RDMA WRITE 发送本地 file_path 指定的快照文件。
 * 从机已提前在该端口监听（kvs_rdma_sync_recv）。
 *
 * @param slave_ip   从机 RDMA 网卡 IP
 * @param port       从机监听端口字符串（如 "2000"）
 * @param file_path  要发送的本地快照文件路径
 * @return 0 成功，-1 失败（内部错误会直接 exit）
 */
int kvs_rdma_sync_send(const char *slave_ip, const char *port, const char *file_path);

/*
 * 从机侧：作为 RDMA 服务端监听 port，等待主机连接，
 * 暴露接收缓冲区，通过 RDMA WRITE 接收快照文件后写入 out_path。
 *
 * @param port     本机监听端口字符串（如 "2000"）
 * @param out_path 接收到的文件写入路径
 * @return 0 成功，-1 失败（内部错误会直接 exit）
 */
int kvs_rdma_sync_recv(const char *port, const char *out_path);
