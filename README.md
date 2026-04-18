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

| 系统    | 场景           | 落盘方式    | 命令集      | 并发/连接 |      QPS | 备注                                                                    |
| ------- | -------------- | ----------- | ----------- | --------: | -------: | ----------------------------------------------------------------------- |
| KVStore | echo           | N/A         | ECHO        |    200000 | 11008.37 | ./single_send_client -m inc -c 200000 -p 2000                           |
| KVStore | 关闭增量持久化 | 关闭        | SET/MOD/DEL |    200000 |  9854.16 | ./single_send_client -m inc -c 200000 -p 2000                           |
| KVStore | 开启增量持久化 | 同步 fwrite | SET/MOD/DEL |    200000 |  8514.62 | ./single_send_client -m inc -c 200000 -p 2000                           |
| KVStore | 开启增量持久化 | io_uring    | SET/MOD/DEL |    200000 |  8445.59 | ./single_send_client -m inc -c 200000 -p 2000                           |
| Redis   | 关闭 AOF       | 关闭        | SET/DEL     |    200000 |  9864.36 | ./redis_single_send_client -m inc -c 200000 -p 6379<br />appendonly no  |
| Redis   | 开启 AOF       | AOF         | SET/DEL     |    200000 |  9549.73 | ./redis_single_send_client -m inc -c 200000 -p 6379<br />appendonly yes |

### 2) 全量持久化（SAVE）对业务吞吐的影响（固定 100 万条 SET）

严格按你的要求：**固定 SET 总数 = 1,000,000**，比较不同 SAVE 触发频率对吞吐/延迟的影响。

|  系统  |  SET 总数 | SAVE 频率（每 N 条 SET 触发 1 次） | 预期 SAVE 次数 |   QPS   |                        备                        |
| :-----: | --------: | :--------------------------------: | :------------: | :------: | :----------------------------------------------: |
| KVStore | 1,000,000 |         （100w 一次 SAVE）         |       1       | 8944.38 | ./save_test_client -c 1000000 -p 2000 -s 1000000 |
| KVStore | 1,000,000 |         （10w 一次 SAVE）         |       10       | 8911.39 | ./save_test_client -c 1000000 -p 2000 -s 100000 |
| KVStore | 1,000,000 |          （1w 一次 SAVE）          |      100      | 9746.11 |  ./save_test_client -c 1000000 -p 2000 -s 10000  |
| KVStore | 1,000,000 |          （1k 一次 SAVE）          |      1000      | 11924.49 |  ./save_test_client -c 1000000 -p 2000 -s 1000  |

### 3) 批量处理（Pipeline）对比 Redis pipeline（10/20/40/80/160）

严格按你的要求：pipeline 需要测试 **10、20、40、80、160** 条/批，对比 Redis 同样批大小下的吞吐差异。

**echo测试：**

./batch_send_client -m inc -c 1000000 -pip 160 -p 2000 -echo

测得qps:    **1196172.25**

| 系统    | 模式     | 每批条数 | 总请求数 |   命令集   |       QPS |                             备注                             |
| ------- | -------- | -------: | -------: | :---------: | --------: | :----------------------------------------------------------: |
| KVStore | 批量处理 |       10 |     100w | SET/MOD/DEL | 125770.34 |    ./batch_send_client -m inc -c 1000000 -pip 10 -p 2000    |
| KVStore | 批量处理 |       20 |     100w | SET/MOD/DEL | 213356.09 |    ./batch_send_client -m inc -c 1000000 -pip 20 -p 2000    |
| KVStore | 批量处理 |       40 |     100w | SET/MOD/DEL | 345781.47 |    ./batch_send_client -m inc -c 1000000 -pip 40 -p 2000    |
| KVStore | 批量处理 |       80 |     100w | SET/MOD/DEL | 533617.93 |    ./batch_send_client -m inc -c 1000000 -pip 80 -p 2000    |
| KVStore | 批量处理 |      160 |     100w | SET/MOD/DEL | 728332.12 |    ./batch_send_client -m inc -c 1000000 -pip 160 -p 2000    |
| Redis   | pipeline |       10 |     100w |   SET/DEL   | 117591.72 | ./redis_batch_send_client -m inc -c 1000000 -pip 10 -p 6379 |
| Redis   | pipeline |       20 |     100w |   SET/DEL   | 206100.58 | ./redis_batch_send_client -m inc -c 1000000 -pip 20 -p 6379 |
| Redis   | pipeline |       40 |     100w |   SET/DEL   | 295246.53 | ./redis_batch_send_client -m inc -c 1000000 -pip 40 -p 6379 |
| Redis   | pipeline |       80 |     100w |   SET/DEL   | 498007.97 | ./redis_batch_send_client -m inc -c 1000000 -pip 80 -p 6379 |
| Redis   | pipeline |      160 |     100w |   SET/DEL   | 630517.02 | ./redis_batch_send_client -m inc -c 1000000 -pip 160 -p 6379 |

### 4) 主从同步对比（开启 vs 关闭）

说明：在同一套压测命令、并发与网络环境下，对比**启用主从同步（从机 + 复制链路）与关闭主从（仅单机 master，无 replica）**的吞吐。具体命令与 `kvstore.conf` 中 `replicaof` 等配置以你实际测试为准，把结果填入 QPS。（关闭增量持久化）

| 主从同步 | 说明                        | 命令集 | 并发/连接 |     QPS | 备注 |
| -------- | --------------------------- | ------ | --------: | ------: | ---- |
| 开启     | 从机接入，主从复制/同步生效 | 待测   |         1 | 9710.58 |      |
| 关闭     | 单机运行，不配置从机/不同步 | 待测   |         1 | 9780.05 |      |

| 主从同步方式 | 说明                                                             | 命令集                                                 | 并发/连接 |       QPS | 备注 |
| ------------ | ---------------------------------------------------------------- | ------------------------------------------------------ | --------: | --------: | ---- |
| ebpf         | 主机端epbf截取recv接受的消息后再以客户端的方式发送给主机         | ./batch_send_client -m dec -c 2000000 -p 2000 -pip 160 |         1 | 513874.61 |      |
| 直接转发     | 主机端把接收后的消息直接同样的转发给从机然后再继续自己的业务处理 | ./batch_send_client -m dec -c 2000000 -p 2000 -pip 160 |         1 | 497883.99 |      |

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
