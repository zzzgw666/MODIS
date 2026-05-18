# KVStore - 高性能键值存储引擎

## 编译步骤

在项目根目录执行：

```bash
make
```

编译完成后会生成以下可执行文件：

- `kvstore` - 主服务器程序
- `big_send_client` - 批量发送测试客户端
- `client_single` - 单条发送测试客户端
- `article_client` - 大文章测试客户端

---

## 性能测试结果（表格模板，待填数据）

本节按你的要求把表格**重画**，并把测试维度严格固定下来。请在同一台机器/同一网络环境下完成测试后，把数据填回表格（或把原始输出贴给我，我来帮你统一整理）。

### 1) 增量持久化（AOF）性能对比（对比 `echo` / 开启 / 关闭 / Redis）

说明：

- **echo**：仅测网络/协议回包开销（不落盘、不做复杂业务逻辑），用于做吞吐上限参考。
- **开启增量持久化**：开启 AOF 落盘路径。
- **关闭增量持久化**：关闭 AOF 落盘路径，用于对比落盘开销。
- **Redis**：同样命令/key/value 分布下测得的数据。

| 系统    | 场景     | 落盘            | 命令集      |   并发 |      QPS |
| ------- | -------- | --------------- | ----------- | -----: | -------: |
| KVStore | echo     | N/A             | ECHO        | 200000 | 13082.16 |
| KVStore | 关持久化 | 关闭            | SET/MOD/DEL | 200000 | 12316.79 |
| KVStore | 开持久化 | fwrite          | SET/MOD/DEL | 200000 | 10611.21 |
| KVStore | 开持久化 | 无锁队列+fwrite | SET/MOD/DEL | 200000 | 12042.39 |
| Redis   | 关 AOF   | 关闭            | SET/DEL     | 200000 |  9864.36 |
| Redis   | 开 AOF   | AOF             | SET/DEL     | 200000 |  9549.73 |

命令：KVStore 均为 `./single_send_client -m inc -c 200000 -p 2000`。Redis 为 `./redis_single_send_client -m inc -c 200000 -p 6379`，并分别配置 `appendonly no` / `appendonly yes`。

### 并发环境对比：

压测命令：

> redis-benchmark -h 127.0.0.1 -p 2000 -n 1000000 -r 1000000 -c 50 -P 10 SET __rand_int__ __rand_int__

开增量持久化：

| 系统    | qps       |
| ------- | --------- |
| KVStore | 706214.69 |
| Redis   | 503524.69 |

不开增量持久化：

| 系统    | qps       |
| ------- | --------- |
| KVStore | 857632.94 |
| Redis   | 652741.56 |

### 2) 全量持久化（SAVE）对业务吞吐的影响（固定 100 万条 SET

严格按你的要求：**固定 SET 总数 = 1,000,000**，比较不同 SAVE 触发频率对吞吐/延迟的影响。

|  系统  |  SET 总数 | SAVE 间隔  | SAVE 次数 |      QPS (KVStore) | QPS(redis) |
| :-----: | --------: | ---------- | --------: | -----------------: | ---------- |
| KVStore | 1,000,000 | 100w 条/次 |         1 | **12358.19** | 8703.67    |
| KVStore | 1,000,000 | 10w 条/次  |        10 | **11746.33** | 8684.78    |
| KVStore | 1,000,000 | 1w 条/次   |       100 |  **9866.41** | 6869.92    |
| KVStore | 1,000,000 | 1k 条/次   |      1000 |  **3665.97** | 2565.69    |

命令：`./save_test_client -c 1000000 -p 2000 -s <间隔>`（上表 `-s` 分别为 `1000000` / `100000` / `10000` / `1000`）。

### 3) 批量处理（Pipeline）对比 Redis pipeline（10/20/40/80/160）

严格按你的要求：pipeline 需要测试 **10、20、40、80、160** 条/批，对比 Redis 同样批大小下的吞吐差异。

**echo测试：**

./batch_send_client -m inc -c 1000000 -pip 160 -p 2000 -echo

测得qps:    **1196172.25**

| 系统    | 模式     | 每批 | 总请求 | 命令集      |                 QPS |
| ------- | -------- | ---: | -----: | ----------- | ------------------: |
| KVStore | 批量     |   10 |   100w | SET/MOD/DEL | **128452.15** |
| KVStore | 批量     |   20 |   100w | SET/MOD/DEL | **241429.26** |
| KVStore | 批量     |   40 |   100w | SET/MOD/DEL | **401929.26** |
| KVStore | 批量     |   80 |   100w | SET/MOD/DEL | **608272.51** |
| KVStore | 批量     |  160 |   100w | SET/MOD/DEL | **870322.02** |
| Redis   | pipeline |   10 |   100w | SET/DEL     |           117591.72 |
| Redis   | pipeline |   20 |   100w | SET/DEL     |           206100.58 |
| Redis   | pipeline |   40 |   100w | SET/DEL     |           295246.53 |
| Redis   | pipeline |   80 |   100w | SET/DEL     |           498007.97 |
| Redis   | pipeline |  160 |   100w | SET/DEL     |           630517.02 |

命令：KVStore 为 `./batch_send_client -m inc -c 1000000 -pip <每批> -p 2000`；Redis 为 `./redis_batch_send_client -m inc -c 1000000 -pip <每批> -p 6379`（每批即上表「每批」列）。

### 4) 主从同步对比（开启 vs 关闭）

说明：在同一套压测命令、并发与网络环境下，对比**启用主从同步（从机 + 复制链路）与关闭主从（仅单机 master，无 replica）**的吞吐。具体命令与 `kvstore.conf` 中 `replicaof` 等配置以你实际测试为准，把结果填入 QPS。（关闭增量持久化）

redis-benchmark -h 127.0.0.1 -p 2000 -n 1000000 -r 1000000 -c 50 -P 10 SET __rand_int__ __rand_int__

| 主从                   |       QPS | 并发 |
| ---------------------- | --------: | ---: |
| 开启（从机接入复制）   | 526592.94 |    1 |
| 关闭（单机无 replica） | 857632.94 |    1 |

命令集 / `replicaof` 等待测，与 `kvstore.conf` 一致。

| 方式     |       QPS | 并发 |
| -------- | --------: | ---: |
| ebpf     | 526592.94 |    1 |
| 直接转发 | 402414.50 |    1 |

- **ebpf**：主机 eBPF 截 `recv` 消息，再以客户端方式发回主机。
- **直接转发**：主机收到后原样转发从机，再继续本地业务。
- **命令（两次相同）**：`./batch_send_client -m dec -c 2000000 -p 2000 -pip 160`

### 5) `rdma_test/`：RDMA 与 TCP `sendfile` 单文件传输吞吐对比

说明：

- **目录**：`rdma_test/`，进入后执行 `make` 生成 `sendfile_file_server`、`sendfile_file_client`、`rdma_file_server`、`rdma_file_client`。
- **传输内容**：由宏 `FILE_TO_SEND` / `FILE_SAVE_AS`（默认 `send.txt` → `received.txt`）；**下表与摘录共用同一文件大小**（见「统一数据」一行）。
- **角色**：两种都是「接收端 = 监听方、落盘」，「发送端 = 主动连接、读文件发送」。RDMA 与 sendfile **默认共用端口宏**（如 `3000`），**同一时刻只跑一种接收端**，否则端口冲突。
- **计时**：只测**发送端**「从开始进入传文件到发完」这一段（看日志 `[xxx client] xfer`）；不含建连；RDMA 这侧不含先把整文件读进内存。

**测试命令（复现时：先起服务端，再起客户端）：**

```bash
# —— sendfile 对照组 ——
cd rdma_test
make
./sendfile_file_server    # 终端 A：接收端监听
./sendfile_file_client     # 终端 B：发送端（读 send.txt，TCP sendfile）

# —— RDMA 组（勿与上组同时占用同一监听端口）——
./rdma_file_server        # 终端 A
./rdma_file_client        # 终端 B：发送端（读 send.txt，RDMA WRITE）
```

**统一数据**：**411980100 字节（392.895 MiB）** — 两次测试同一文件、同一环境一次实测。

| 方式             | 耗时 (s) |  MiB/s | 接收端                   | 发送端                   |
| ---------------- | -------: | -----: | ------------------------ | ------------------------ |
| TCP `sendfile` | 1.251643 | 313.90 | `sendfile_file_server` | `sendfile_file_client` |
| RDMA             | 4.983854 |  78.83 | `rdma_file_server`     | `rdma_file_client`     |

（TCP 为内核 `sendfile` 发送路径；RDMA 为 `SEND` 协商 + `RDMA WRITE` + `SEND` 完成通知。可执行文件在 `rdma_test/` 目录，运行前加 `./`。）

**原始输出摘录：**

```text
zzzgw: $ ./sendfile_file_client
[sendfile client] xfer: elapsed 1.251643 s, 411980100 bytes (392.895 MiB), 313.90 MiB/s
sendfile: exit.

zzzgw: $ ./rdma_file_client
send: connected to recv (RDMA client, same role as kvs_rdma_sync_send).
send: file size = 411980100 bytes
send: got remote buf addr=0x00007fa606ece010 rkey=0000277b len=411980100
[rdma client] xfer: elapsed 4.983854 s, 411980100 bytes (392.895 MiB), 78.83 MiB/s
send: file transfer finished.
send: exit.
```

> 注：RDMA 与 TCP 的绝对数值强依赖网卡、RoCE/IB 配置、对端机器负载与是否同机；上表仅为**示例环境**下的一次对比，换机器请重新跑命令更新表格。



### 6) 内存池优化

测试命令：redis-benchmark -h 127.0.0.1 -p 2000 -n 1000000 -r 1000000 -c 50 -P 10 SET __rand_int__ __rand_int__

|            | 编译命令            | qps       |
| ---------- | ------------------- | --------- |
| 开内存池   | make USE_JEMALLOC=1 | 738552.44 |
| 不开内存池 | make USE_JEMALLOC=0 | 645577.81 |

---

## 测试方案

### 1. 批量打包压力测试（big_send_client）

**测试目标**：测量批量打包发送 100000 条命令的 QPS 性能

**测试步骤**：

```bash
# 启动服务器
./kvstore 2000

# 在另一个终端执行批量测试
./big_send_client -m RSET -c 100000    # 批量发送 100000 条 RSET 命令
./big_send_client -m RGET -c 100000    # 批量发送 100000 条 RGET 命令
./big_send_client -m RMOD -c 100000    # 批量发送 100000 条 RMOD 命令
./big_send_client -m RDEL -c 100000    # 批量发送 100000 条 RDEL 命令
```

**说明**：该测试将所有命令打包在一个数据包中发送，测试服务器批量处理能力。

**可行性**：✅ 高 - 工具已实现，可直接使用

---

### 2. 单条命令 QPS 测试（client_single）

**测试目标**：测量单条命令逐个发送的 QPS 性能

**测试步骤**：

```bash
# 启动服务器
./kvstore 2000

# 在另一个终端执行单条测试
./client_single -m RSET -c 100000    # 单条发送 100000 条 RSET 命令
./client_single -m RGET -c 100000    # 单条发送 100000 条 RGET 命令
./client_single -m RMOD -c 100000    # 单条发送 100000 条 RMOD 命令
```

**说明**：该测试每条命令单独发送和接收响应，测试服务器单条处理能力。

**可行性**：✅ 高 - 工具已实现，可直接使用

---

### 3. 大文章存储查询测试（article_client）

**测试目标**：验证大文章存储和查询功能，支持包含空格、回车、特殊字符的内容

**测试步骤**：

```bash
# 启动服务器
./kvstore 2000

# 在另一个终端执行文章测试
./article_client
```

**说明**：

- 测试文章内容位于 `test_article.txt` 文件中
- 验证 key 和 value 支持空格、回车、特殊字符等复杂内容
- 测试大文件（最大 10MB）的存储和检索能力

**可行性**：✅ 高 - 工具已实现，可直接使用

---

### 4. 主从同步测试

**测试目标**：验证基于 eBPF 的主从数据同步功能

**测试步骤**：

1. **启动主服务器**

   ```bash
   ./kvstore 2000
   ```
2. **编译并运行 eBPF 程序**

   ```bash
   cd ebpf_replication
   make
   # 运行 eBPF 程序（具体运行方式根据实现而定）
   ```
3. **启动从服务器并连接 eBPF**

   ```bash
   # 从服务器连接到 eBPF，获取主服务器截取的命令数据
   ```
4. **验证同步**

   ```bash
   # 在主服务器执行 RSET 操作
   # 在从服务器查询，应能实时获取到主服务器的数据
   ```

**说明**：通过 eBPF 技术截取主服务器处理的命令数据，实现实时数据同步。

**可行性**：✅ 中 - 需要配置 eBPF 环境和从服务器连接

---

## 性能优化记录（2026-05-17）

### 痛点

`redis-benchmark -h 127.0.0.1 -p 2000 -n 1000000 -r 1000000 -c 50 -P 10 SET __rand_int__ __rand_int__` 压测时 QPS 波动很大：上次跑 671140.94，这次就跑 50 多万，关了 `appendonly` 也不稳定。根因是 **CPU 空闲时性能尚可，CPU 稍微繁忙一点性能就大幅下降**——热路径上有多个点会放大 CPU 竞争和磁盘 I/O 的影响。

### 优化点

#### 1. 编译加 `-O2 -march=native`（Makefile:22）

**原因**：之前只有 `-g`，相当于 `-O0`，函数调用不内联、循环不优化、寄存器分配差。热路径上 `_hash`、`kvs_str_cmp`、`kvs_str_new_copy` 等频繁调用的小函数全都走 call/ret，CPU 缓存和分支预测利用率极低。`-O2` 开启内联和标准优化，`-march=native` 针对本机 CPU 生成指令。

#### 2. AOF 写盘从「每条 fflush」改为「每 500 条 fflush」（kvstore.c:1180-1235）

**原因**：之前写盘线程每条命令都 `fwrite` + `fflush`。67 万 QPS 下等于每秒 67 万次 `write()` 系统调用、每次只写 ~50 字节。磁盘子系统处理不过来，AOF 队列（SPSC 环）迅速被填满，进而触发下一条的「队列满 → 主线程自旋」。改成每 500 条批量刷一次，fflush 次数从 67 万/秒 降到 ~1300/秒，队列反压彻底消除。同时队列空时和线程退出前也会兜底 flush，数据不丢。

#### 3. `sched_yield()` 自旋换成 `nanosleep`（kvstore.c:1170,1209）

**原因**：之前两个线程都用 `sched_yield()` 忙等——主线程 `aof_q_enqueue` 队列满时空转、写盘线程 `aof_writer_thread` 队列空时空转。`sched_yield` 只是把 CPU 让给同级线程，立刻又回到调度队列继续抢 CPU，形成 **100% CPU 空转**。主线程空转时业务完全停滞，表现为 QPS 断崖下跌；队列消费一条后又能继续处理，表现为 QPS 回升——这就是「忽高忽低」的直接原因。

- **主线程**（队列满）：`nanosleep` 1 微秒，实际让出 CPU 给写盘线程排空队列
- **写盘线程**（队列空）：`nanosleep` 100 微秒，空闲时 CPU 占用几乎为零

#### 4. AOF 队列容量从 8192 扩到 65536（kvstore.c:1156）

**原因**：队列太小时写盘抖动容易传导到主线程（队列满 → 主线程等待）。配合批量刷盘，8 倍容量进一步降低队列满的概率。

### 预期效果

- QPS 稳定性：消除「忽高忽低」波动，多次跑分结果一致
- 开 AOF 的吞吐应与关 AOF 接近，不再因落盘拖累热路径
- 写盘线程 CPU 占用从 ~100% 降到几乎空闲
