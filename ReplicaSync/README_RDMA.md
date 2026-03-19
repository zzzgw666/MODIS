# ReplicaSync RDMA + eBPF 使用说明

本目录下的代码（`ReplicaSync/`）是**独立于主工程的 demo**，用于：

- 在主机侧通过 **RDMA** 把 `full_persistence.txt` 全量持久化文件一次性发送给从机；
- 然后再启动 eBPF 用户态转发程序，把之后的增量数据实时发给从机。

下文只讲如何在当前这台机器上把 RDMA 设备调起来、以及 `rdma_ebpf_main` 的参数含义。

---

## 一、准备 Soft-RoCE（软件 RDMA 设备）

当前机器没有真实 IB/RoCE 网卡，所以需要用 **Soft-RoCE (rxe)** 在以太网卡上模拟一个 RDMA 设备。整体步骤：

### 1. 查看本机网卡名称

```bash
ip link
```

示例输出（你的机器）：

```text
1: lo: ...
2: ens33: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 ...
    link/ether 00:0c:29:1c:56:a4 brd ff:ff:ff:ff:ff:ff
    altname enp2s1
```

- 这里真正的物理网卡名是：`ens33`（`enp2s1` 是别名）。

### 2. 加载 rxe 内核模块

```bash
sudo modprobe rdma_rxe
```

- 已经加载过再执行一次也没关系，是幂等的。

### 3. 在网卡上创建 Soft-RoCE 设备

```bash
sudo rdma link add rxe0 type rxe netdev ens33
```

- `rxe0`：新建的 RDMA 设备名；
- `ens33`：第 1 步查到的物理网卡名（如果你机器上名字变了，要同步改掉）。

### 4. 确认 RDMA 设备已就绪

```bash
ls /sys/class/infiniband
rdma dev
```

期望输出类似：

```text
$ ls /sys/class/infiniband
rxe0

$ rdma dev
0: rxe0: node_type ca node_guid 020c:29ff:fe1c:56a4 sys_image_guid 020c:29ff:fe1c:56a4
```

说明：

- `/sys/class/infiniband` 下出现了 `rxe0` → 系统已经识别到一个 RDMA 设备；
- `rdma dev` 能列出 `rxe0`，表示 rxe0 正常工作，可以被 `librdmacm` / `libibverbs` 使用。

到这里，RDMA 环境准备完毕，可以运行本目录的 demo 程序。

---

## 二、编译 ReplicaSync demo

在 `E:/kvstore/ReplicaSync` 目录：

```bash
cd /path/to/kvstore/ReplicaSync
make
```

Makefile 会做三件事：

1. 用 `clang -target bpf` 编译 `test_ringbuf.bpf.c` 为 BPF 字节码；
2. 用 `bpftool gen skeleton` 生成 `test_ringbuf.skel.h`；
3. 编译并链接以下用户态代码为一个可执行文件 `rdma_ebpf_main`：
   - `test_ringbuf_user.c`（eBPF 用户态转发逻辑，封装成 `run_ebpf_forwarder(int listen_port)`）；
   - `rdma_common.h`（公共 RDMA 结构和宏）；
   - `rdma_master_file.c`（主机：RDMA 发送文件，实现 `rdma_master_send_file`）；
   - `rdma_slave_file.c`（从机：RDMA 接收文件，实现 `rdma_slave_recv_file`，供你在别处调用）；
   - `rdma_ebpf_main.c`（本目录的主函数入口）。

---

## 三、`rdma_ebpf_main` 运行参数说明

编译成功后，当前目录下会有一个可执行文件：`rdma_ebpf_main`。

运行方式：

```bash
sudo ./rdma_ebpf_main <tcp_listen_port> <rdma_port> <full_persistence_file>
```

以你刚刚的示例为例：

```bash
sudo ./rdma_ebpf_main 3000 3001 full_persistence.txt
```

三个参数的含义：

- `<tcp_listen_port>`：
  - eBPF 用户态转发进程监听的 TCP 端口；
  - 也就是你现有 `test_ringbuf_user.c` 中 `wait_for_slave_connection()` 所用的端口；
  - 在例子里是 `3000`，表示从机会通过 TCP 3000 来连接主机，接收之后的增量数据。

- `<rdma_port>`：
  - **RDMA CM** 使用的“伪 TCP 端口”，只在 RDMA 连接建立阶段使用；
  - 主机侧会在这个端口上调用 `rdma_create_id`/`rdma_bind_addr`/`rdma_listen`，等待从机通过 RDMA CM 发起连接；
  - 在例子里是 `3001`，从机侧的 `rdma_slave_recv_file()` 就要连到主机 IP + 端口 `3001`。

- `<full_persistence_file>`：
  - 要从主机发送到从机的**全量持久化文件路径**；
  - 主机进程会把这个文件整个读入内存，然后通过 RDMA WRITE 写进从机暴露的缓冲区，最后发送一个 `"DONE"`；
  - 从机在收到 `"DONE"` 后会把缓冲区内容写到自己的本地文件（同名或你指定的名字）。

主机端的执行流程概括为：

1. 在 `<rdma_port>` 上通过 RDMA CM 等待从机连上来，并拿到从机暴露的 `{addr, rkey, length}`；
2. 打开 `<full_persistence_file>`，检查文件大小不超过从机缓冲区长度；
3. 将文件内容一次性读入内存，通过 RDMA WRITE 写入从机缓冲区；
4. 发送 `"DONE"` 给从机，表示全量同步结束；
5. 调用 `run_ebpf_forwarder(<tcp_listen_port>)`，进入 eBPF 用户态转发循环，开始把后续增量数据经 TCP 推送给从机。

---

## 四、从机侧如何配合（简要）

从机侧你已经在主工程中引用了 `rdma_slave_file.c` 的接口：

```c
extern int rdma_slave_recv_file(const char *master_ip,
                                const char *port,
                                const char *out_path);
```

典型用法（在从机 `kvstore.c` 中、`init_kvengine()` 之前调用）：

```c
// 示例：从主机 192.168.1.100:3001 接收 full_persistence.txt
rdma_slave_recv_file("192.168.1.100", "3001", "full_persistence.txt");
```

这一步完成后，从机本地的 `full_persistence.txt` 会被主机发来的最新全量文件覆盖，接下来再按你的逻辑加载并回放，就能在“半路启动”的情况下赶上最新状态；后续的实时变更再通过 eBPF + TCP 继续同步。  

