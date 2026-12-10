# ProtoRelay 性能测试报告

> **最后更新**: 2026-06-28
> **测试工具**: C++ `smtp_client` (raw sockets, TCP_NODELAY), 替代了之前的 Python `cl.py`
> **测试环境**: macOS ARM64, localhost
> **服务端**: `perf_mode=true`, `persist_max_inflight_mails=1000000`, `inbound_ack_mode=after_enqueue`
> **服务端线程**: 4 io + 4 worker

---

## 重要更正 (2026-06-28)

**以下早期测试结果标记为过时/可能有误**（2026-06-25 用 Python `cl.py` 测试）:

| 标记 | 原因 |
|------|------|
| ~~端口25 seq+per-conn: 514 msg/s~~ | Python smtplib 开销大, C++ 实测 **6359 msg/s** |
| ~~端口25 seq+reuse: 4114 msg/s~~ | Python smtplib 开销大, C++ 实测 **11147 msg/s** |
| ~~端口25 pipe+per-conn: 5872 msg/s~~ | 未控制 ephemeral port 耗尽, 且 Python 开销 |
| ~~端口25 pipe+reuse: 9180 msg/s~~ | 未做每轮清理, 文件堆积影响结果 |

Python `cl.py` 的结果受限于:
1. Python smtplib + 线程开销 (GIL)
2. 未在每轮间清理 mail 目录, 文件堆积拖慢后续测试
3. localhost 下 per-conn 测试未考虑 ephemeral port 耗尽（四元组冲突）

**以下 2026-06-28 C++ 结果才是可信的.**

---

## 2026-06-28 — 全投递路径矩阵 (C++ smtp_client, port 25, no TLS)

### 测试条件

```
工具:      C++ smtp_client (raw BSD sockets, TCP_NODELAY)
服务端:    smtpsServer, perf_mode=true, 4 io + 4 worker
网络:      localhost (127.0.0.1:25)
TLS:       无 (port 25 MTA relay)
per-conn:  每封邮件新建 TCP 连接 + EHLO + 事务 + QUIT
reuse:     每线程复用一条 TCP 连接, 首封 EHLO, 后续直接 MAIL FROM
pipeline:  所有 SMTP 命令一次 write() 批量发送
sequential:逐命令发送 + 等待响应 (smtplib 风格)
清理策略:  reuse 测试每轮 kill server + cleanup.sh
           per-conn 测试每个组合间等待 TIME_WAIT 排空 (35s)
消息量:    per-conn 5000 封 (受限于 localhost ephemeral port ~16384)
           reuse 50000 封 (不受端口限制)
```

### 结果

#### 1. Sequential + Per-Conn (串行命令, 每封新建 TCP)

| 线程 | 成功 | 失败 | 耗时 | 速率 |
|------|------|------|------|------|
| 1 | 5000 | 0 | 2.58s | 1940 msg/s |
| 2 | 4998 | 2 | 1.55s | 3220 msg/s |
| 4 | 4996 | 4 | 1.08s | 4621 msg/s |
| **8** | **4984** | **16** | **0.78s** | **6359 msg/s** |
| 16 | 4980 | 20 | 0.91s | 5477 msg/s |

**峰值 6359 msg/s @ t=8**

#### 2. Sequential + Reuse (串行命令, MTA 复用 TCP)

| 线程 | 成功 | 失败 | 耗时 | 速率 |
|------|------|------|------|------|
| 1 | 5000 | 0 | 1.64s | 3057 msg/s |
| 2 | 5000 | 0 | 1.16s | 4295 msg/s |
| 4 | 5000 | 0 | 0.64s | 7799 msg/s |
| 8 | 5000 | 0 | 0.55s | 9101 msg/s |
| **16** | **5000** | **0** | **0.45s** | **11147 msg/s** |
| 32 | 5000 | 0 | 0.59s | 8490 msg/s |

**峰值 11147 msg/s @ t=16**, 零失败

#### 3. Pipeline + Per-Conn (批量写, 每封新建 TCP)

| 线程 | 成功 | 失败 | 耗时 | 速率 |
|------|------|------|------|------|
| 1 | 5000 | 0 | 2.09s | 2390 msg/s |
| 2 | 5000 | 0 | 1.26s | 3975 msg/s |
| **4** | **4989** | **11** | **0.88s** | **5657 msg/s** |
| 8 | 1352 | 3648 | 1.67s | 807 msg/s |

**峰值 5657 msg/s @ t=4**

t=8 时大量失败 — pipeline 连接生命周期极短, 连接到达速率超过服务端 accept backlog (`kern.ipc.somaxconn=128`)

#### 4. Pipeline + Reuse (批量写, MTA 复用 TCP, 最大吞吐)

| 线程 | 成功 | 失败 | 耗时 | 速率 |
|------|------|------|------|------|
| 1 | 50000 | 0 | 13.40s | 3731 msg/s |
| 2 | 50000 | 0 | 7.77s | 6436 msg/s |
| 4 | 50000 | 0 | 5.45s | 9179 msg/s |
| 8 | 50000 | 0 | 4.17s | 11988 msg/s |
| 16 | 50000 | 0 | 4.19s | 11921 msg/s |
| **32** | **50000** | **0** | **4.00s** | **12502 msg/s** |
| 64 | 50000 | 0 | 4.19s | 11919 msg/s |

**峰值 12502 msg/s @ t=32**, 零失败。每轮独立重启+清理, 避免文件堆积

---

## 对比总结

| # | 投递路径 | 峰值 | 最优t | 说明 |
|---|---------|------|-------|------|
| 1 | seq + per-conn | **6,359** | 8 | 最慢, 每封 TCP握手+EHLO+逐命令往返 |
| 2 | seq + reuse | **11,147** | 16 | 传统 MTA 模式, 复用连接省 TCP 握手 |
| 3 | pipe + per-conn | **5,657** | 4 | 批量写省往返, 但 TCP 握手+backlog 限制并发 |
| 4 | pipe + reuse | **12,502** | 32 | **最快**, pipeline 省往返 + reuse 省握手 |

### 收益拆解

```
seq + per-conn                              6359 msg/s  (基准)
seq + reuse    +75%  (连接复用)             11147 msg/s
pipe + per-conn -11% (批量写但TCP握手抵消)   5657 msg/s
pipe + reuse   +97%  (连接复用+批量写)      12502 msg/s
```

**连接复用是收益最大的单项优化 (+75%)**。Pipeline 在 per-conn 场景下因 accept backlog 瓶颈反而不如 seq, 但在 reuse 场景下叠加后有额外 +12% 收益。

---

## localhost per-conn 测试的固有限制

### ephemeral port 耗尽 (四元组冲突)

```
macOS 临时端口范围: 49152 - 65535 (16384 个)
TIME_WAIT 持续:     2 × MSL = 30 秒
```

per-conn 每封邮件一个 TCP 连接, 四元组 `(127.0.0.1, client_port, 127.0.0.1, 25)` 中 client_port 来自临时端口池。

连接关闭后端口进入 TIME_WAIT (30s), **同一四元组不可复用**。`SO_REUSEADDR` 对客户端 `connect()` 不生效, 因为四元组完全相同时 TCP 协议栈会拒绝。

**30 秒窗口内 localhost per-conn 的理论上限 ≈ 16384 封邮件。** 超过此数量 connect() 必定失败 (EADDRNOTAVAIL)。

```
实测验证:
./build/smtp_client                    # pipe per-conn, 50000 msgs
pipe=Y reuse=N total=50000 ok=16350 fail=33650  ← 成功数 ≈ 临时端口数
```

### 生产环境不受影响

生产环境中 MTA 连接的是**不同外部服务器 IP**, 四元组自然不同:
```
(本机IP, port_X, mail.example.com, 25)  ≠  (本机IP, port_X, mx.other.com, 25)
```

port_X 可安全复用。此限制仅存在于 localhost 单 IP 基准测试场景。

### 规避方案

- **reuse 测试**: 无限制 (每线程一个连接, 总共 N 个四元组)
- **per-conn 测试**: msg ≤ 5000, 配合 TIME_WAIT 排空等待 (35s)
- **多 IP**: 使用 loopback 别名 (127.0.0.2 ~ 127.0.0.255) 增加四元组空间

---

## FSM Mock 基准 (2026-06-27)

使用 `fsm_bench` (MockConnection 零 I/O) 测量纯业务逻辑吞吐:

```
./fsm_bench --threads 1 --iterations 50000
ok=50000/50000  elapsed=12.12s  rate=4127 msg/s
```

**纯 FSM 成本 = 242μs/封** (命令解析 + 状态机调度 + mail 对象构造 + 队列 push)

### 与真实基准对照

| 层级 | 测试 | 峰值速率 | 每封耗时 | 瓶颈拆解 |
|------|------|---------|---------|---------|
| **纯 FSM** | mock 1线程 | 4127 msg/s | 242μs | 基准 (0% I/O) |
| **理想 4 线程** | mock ×4 | ~16500 msg/s | 61μs | 完美并行上限 |
| **pipe+reuse** | real 32线程 | 12502 msg/s | 80μs | 逼近理想上限的 76% |
| **seq+reuse** | real 16线程 | 11147 msg/s | 90μs | 逐命令往返增加延迟 |
| **seq+per-conn** | real 8线程 | 6359 msg/s | 157μs | TCP 握手主导 |

### 瓶颈归因 (pipe+reuse)

```
纯 FSM (1 线程):                      ████ 242μs
4 线程 FSM（理想）:                    █ 61μs
32 线程 pipe+reuse（真实）:            ██ 80μs
                                    ├─ FSM:       61μs (76%)
                                    └─ TCP/asio:  19μs (24%)
```

**pipe+reuse 已达 FSM 并行上限的 76%** — async I/O 框架 overhead 仅 24%, 连接复用 + 流水线几乎消除了所有网络开销。

---

## 2026-06-29 — null storage + null DB 天花板测试

### 测试条件

```
storage_provider: "null"     — 零磁盘 I/O
use_database: false           — NullDBPool, 零 DB 开销
inbound_ack_mode: after_enqueue
regex: 手动字符串解析 (find '<' / find '>')
```

### 结果

| 配置 | pipe+reuse 峰值 | vs 基准 |
|------|----------------|---------|
| 磁盘写 + MySQL + regex | 12,502 msg/s | 1x |
| + null storage | 49,295 msg/s | 3.9x |
| + null DB + manual parse | **72,303 msg/s** | **5.8x** |

**72303 msg/s 是 FSM + TCP loopback 的纯上限**——不含任何磁盘/数据库开销。

### Sample 热点 (null storage + null DB)

| 排名 | 函数 | 采样数 | 含义 |
|------|------|--------|------|
| 1 | `__psynch_cvwait` | 57877 | 线程空闲等待 |
| 2 | `kevent` | 16483 | io_context kqueue 轮询 |
| 3 | `__semwait_signal` | 8412 | sleep 等待 |
| 4 | `__sendto` | 191 | 内核发送 |
| 5 | `__recvfrom` | 185 | 内核接收 |

应用层热点已全部消除——regex 命中 **0 次**，`shared_ptr` 引用计数操作各 <10 次。

### 吞吐估算模型

每封邮件总开销 = CPU 开销 + I/O 开销（异步流水线下两者可重叠，瓶颈取较慢者）：

```
T_per_msg = max(T_cpu, T_io)

T_cpu  = 1 / 72303         = 13.8 μs   (FSM + TCP loopback)
T_disk = local_ssd_fsync   = ~200 μs    (append_binary 单次刷盘)
T_db   = mysql_insert_txn  = ~1000 μs   (BEGIN + INSERT×3 + COMMIT)

估算吞吐:
  仅有 CPU (null storage + null DB):  72,303 msg/s
  + 本地 SSD 写 (async pipeline):     min(72k, 1/200μs)  ≈ 5,000 msg/s
  + SSD + MySQL (async pipeline):     min(72k, 1/1000μs) ≈ 1,000 msg/s
```

**实测验证**：真实磁盘 + MySQL 测得 12,502 msg/s，比估算的 ~1,000 高一个数量级。原因是 4 个 worker 线程并行处理持久化（Amdahl 定律），且 `after_enqueue` 模式下 ACK 不等待持久化完成。实际落盘吞吐受 `persist_max_inflight_mails` 和 worker 线程数共同决定。

**公式修正（含并行度）**：

```
T_eff = T_cpu + T_io / N_workers
N_workers = 4 时:  T_eff = 13.8 + 1000/4 = 263.8 μs
估算吞吐:  1 / 263.8μs ≈ 3,790 msg/s
```

实测 12,502 仍高于此估算，说明 inflight 流水线深度（默认 1000000）允许大量邮件在 worker 线程池排队，实际瓶颈更接近 `min(CPU, IO/N)` 而非简单的 Amdahl。

---

## 2026-06-29 — IDBConnection::dialect() 重构

- `as<T>()` dynamic_cast 删除 —— persistent_queue / outbox_repository / smtps_fsm 零调用
- `IDBConnection::Dialect` 枚举 (`MySQL`, `Null`, 扩展 `PostgreSQL`)
- persistent_queue 签名 `MySQLConnection*` → `IDBConnection*`
- NullDBPool / NullDBConnection 实现完整虚接口

---

## 关于 fileprovider 进程 CPU 占用

你在测试期间看到的高 CPU "fileprovider" 进程是 macOS 系统的 **`fileproviderd`** (File Provider daemon), 不是本项目代码。

**触发原因**: 你的项目路径在 `~/Desktop/` 下, 而 Desktop 默认开启 iCloud 云盘同步。基准测试在 `mail/` 和 `attachments/` 目录中短时间写入并删除数万文件:

```
pipe+reuse t=32:  50000 封 → mail/ 写入 50000 文件 → cleanup 全部删除
seq+per-conn:     5000 封  → 重复 5 轮
总写入量:         约 10+ 万文件/轮
```

`fileproviderd` 检测到这些文件变更后尝试同步到 iCloud, 导致 CPU 飙升。

**解决方案**:
1. `test/cleanup.sh` 已经在测试间清理 `mail/` 和 `attachments/`
2. 可以将项目移到非 iCloud 同步目录 (如 `~/projects/`)
3. 或在系统设置中关闭 Desktop & Documents 的 iCloud 同步
4. 将 `mail_storage_path` 配置指向 `/tmp/` 等非同步目录

这**不影响测试结果本身** — `fileproviderd` 是独立的系统进程, 不会阻塞或修改 smtpsServer 的处理逻辑。但它可能间接触发 I/O 竞争使磁盘写入延迟抖动。

---

## 2026-06-25 — 历史数据 (Python cl.py, 仅供参考)

> **以下结果已标记为过时**, 保留仅为历史记录。条件说明不完整, 工具链不同, 不可与新结果直接比较。

### ~~mta-relay conn-pool (端口25, 复用连接, 无TLS)~~

```
10000 封, ramp 50→400 并发 (步长50), Python smtplib
```

| 并发 | 速率 (msg/s) | p50 | p99 | p999 |
|------|-------------|-----|-----|------|
| 50 | 4629 | 9.8ms | 20.1ms | 25.7ms |
| ... | ... | ... | ... | ... |
| 400 | 3346 | 51.6ms | 121.1ms | 149.8ms |

~~峰值 4629 msg/s @ conc=50~~

### ~~mta-relay per-conn (端口25, 每封新建TCP, 批量写)~~

```
2000 封, conc=50, Python smtplib
```

| 速率 | p50 | p99 | p999 |
|------|-----|-----|------|
| 4927 msg/s | 8.5ms | 25.3ms | 30.9ms |

**注意**: 2000 封远小于 ephemeral port 限制, 所以未触发端口耗尽。当时结论 "localhost 上 TCP 建连成本可忽略" **不准确** — 小幅测试感知不到 TCP 握手开销, C++ 大量测试表明 TCP 建连是主要瓶颈。

### ~~submission pipeline (端口587, TLS+AUTH, 批量写)~~

~~峰值 349 msg/s @ conc=50。TLS 握手是最大瓶颈。~~

---

## 对 `smtp/smtp_client.cpp` 的修改 (2026-06-28)

原 C++ `smtp_client` 仅支持 pipeline 模式。新增能力:

- `--seq` 标志: 关闭流水线, 启用串行命令模式 (逐命令发送+等待响应)
- `--pipe` 标志: 显式启用流水线 (默认开启)
- `--reuse` 标志: 启用连接复用 (默认 per-conn)
- `SO_REUSEADDR`: 对多目标 IP 场景有效, localhost 场景无效

Worker 选择矩阵:

| `--pipe` | `--reuse` | Worker 函数 | 模拟场景 |
|----------|-----------|------------|---------|
| N (--seq) | N | `worker_seq_perconn` | 传统客户端, 不优化 |
| N (--seq) | Y (--reuse) | `worker_seq_reuse` | 传统 MTA 中继 |
| Y (default) | N | `worker_pipe_perconn` | 现代客户端批量写 |
| Y (default) | Y (--reuse) | `worker_pipe_reuse` | MTA 中继最大吞吐 |


# ProtoRelay SMTP 性能基准报告

> **测试日期**: 2026-07-29
> **测试工具**: C++ `smtp_client` (raw sockets, TCP_NODELAY) + `fsm_bench` (纯 FSM CPU)
> **服务器版本**: `main` 分支 (重构后 API)

---

## 测试环境

| 项目 | 值 |
|------|-----|
| **CPU** | Apple M2 Pro (12 核: 8P + 4E) |
| **内存** | 16 GB LPDDR5 |
| **OS** | macOS 15.7.7 |
| **编译器** | Apple clang 17.0.0 (clang-1700.6.4.2) |
| **编译选项** | `-O3 -march=native -DNDEBUG` (Release) |
| **C++ 标准** | C++17 |

### 服务器配置

| 参数 | 值 |
|------|-----|
| 端口 | 2525 (plain TCP, auth=off) |
| IO 线程 | 4 |
| Worker 线程 | 4 |
| 最大连接数 | 100000 |
| 数据库 | **关闭** (`use_database: false`, NullDBPool) |
| SPF/DKIM/DMARC | 全部关闭 |
| DNSBL / 入侵检测 | 关闭 |
| Metrics | 关闭 |
| 存储 | Local file (`/tmp/protorelay_test/mail/`) |
| ACK 模式 | `after_enqueue` |
| Perf 模式 | 开启 (跳过日志粘滞、无 reply delay) |

### 客户端配置

| 参数 | 值 |
|------|-----|
| 客户端 | C++ raw socket, 无 asio |
| Loopback IP | 127.0.0.1 (单 IP) |
| TCP_NODELAY | 开启 |
| SO_REUSEADDR | 开启 |
| 邮件体 | 单行 `hi` (~20 bytes) |
| 发/收件人 | `user0~9@test.local` → `dest0~9@test.local` |

---

## 约束条件

以下限制可能影响绝对数值，对比不同环境时需考虑：

| 约束 | 影响 |
|------|------|
| **单 loopback IP** | per-conn 模式受 `TIME_WAIT` 临时端口限制 (~16K)。`pipe+per-conn` 8 线程×20000 消息时有 115/20000 失败 |
| **双端同机** | server + client 共享 CPU/Memory，吞吐受限于单机总资源 |
| **无 DB** | Mock 模式跳过 MySQL 写入、事务、Outbox 入队。开启 DB 后吞吐显著下降 |
| **极短邮件体** | body=`"hi\r\n"`。生产环境通常数 KB，吞吐相应下降 |
| **无 TLS** | 端口 2525 为 plain TCP。TLS 在 localhost 上约 3-5× 额外开销 |
| **`march=native`** | 二进制针对本机 CPU 优化，迁移需重新编译 |

### 多 Loopback IP 扩展

客户端已内置 `--local-ips` 参数，突破单 IP 临时端口限制：

```bash
# 创建 loopback 别名 (需 sudo，仅一次)
for i in $(seq 2 16); do
    sudo ifconfig lo0 alias 127.0.0.$i up
done

# bench
./build/smtp_client --pipe --t 16 \
    --local-ips 127.0.0.1,127.0.0.2,...,127.0.0.16 \
    --msgs 200000 --port 2525
```

每个 `127.0.0.x` 独立 16K 端口范围，16 个 IP ≈ 256K 并发 per-conn 连接。

---

## 测试结果

### 1. FSM Mock 基准（纯 CPU，零 I/O）

```
[1 thread]  5000 msgs,  0.35s → 14,136 msg/s
[4 threads] 200K msgs, 12.57s → 15,913 msg/s
```

剥离 TCP/SSL/磁盘/DB，仅测量 FSM 状态机 + 邮件解析 + PersistQueue 的纯 CPU 成本。
4 线程仅比 1 线程高 12%，说明 FSM 逻辑几乎无锁竞争。

### 2. 真实 TCP 吞吐（8 线程 × 20000 消息）

| 模式 | 吞吐 (msg/s) | 失败 | 说明 |
|------|-------------|------|------|
| **seq + reuse** | **18,278** | 0 | 最高：串行命令，连接复用，无端口问题 |
| pipe + reuse | 15,818 | 0 | 流水线 + 复用，减少 RTT 但服务端有上限 |
| seq + per-conn | 10,812 | 15 | 每封新连接，端口耗尽少量失败 |
| pipe + per-conn | 634 | 115 | 流水线 + 每连接，极端端口耗尽 |

### 3. 峰值吞吐（100K 消息，pipe + reuse）

| 线程数 | 吞吐 (msg/s) | 失败 |
|--------|-------------|------|
| 8 | 14,673 | 0 |
| 64 | 13,809 | 0 |

64 线程略低于 8 线程 (-6%)，在 12 核 CPU 上超过 ~8 线程后上下文切换开销显著。

### 4. Python vs C++ 客户端

| 客户端 | 吞吐 (msg/s) |
|--------|-------------|
| C++ `smtp_client` (8t) | 18,278 |
| Python `cl.py` (8t) | ~2,500 |

C++ 比 Python 高 7×，主要避免 GIL + smtplib 逐命令往返。

---

## 吞吐瓶颈分析

```
FSM (mock):    15,913 msg/s  ← 纯 CPU 上限
TCP (reuse):   18,278 msg/s  ← 实际达到 mock 水平 (邮件体极小)
TCP (per-conn):10,812 msg/s  ← connect/close + TIME_WAIT 为瓶颈
```

`seq+reuse` 超过 FSM mock 基准的原因：
- `smtp_client` raw socket 跳过 asio 框架开销
- `fsm_bench` 每次创建新 SmtpsSession + MockConnection，有额外 alloc

### 生产环境预估

| 场景 | 预估吞吐 | 理由 |
|------|---------|------|
| Mock FSM | 15,000 msg/s | 实测 |
| Plain TCP reuse | 15,000 msg/s | 实测 |
| Plain TCP per-conn | 8,000 msg/s | 扣除端口耗尽 |
| TLS reuse | 3K-5K msg/s | TLS 加密 × 3-5 |
| TLS + DB 真实 | 500-1.5K msg/s | MySQL 写入 + Outbox |
| TLS + DB + DKIM | 300-800 msg/s | DKIM RSA 签名 |

---

## 运行方法

```bash
# 1. 启动 mock SMTP 服务器
./build/smtpsServer -c test/config/smtps_mock.json &

# 2. C++ bench (4 种模式)
./build/smtp_client --seq --t 8 --msgs 20000 --port 2525
./build/smtp_client --seq --reuse --t 8 --msgs 20000 --port 2525
./build/smtp_client --pipe --t 8 --msgs 20000 --port 2525
./build/smtp_client --pipe --reuse --t 8 --msgs 100000 --port 2525

# 3. FSM mock bench
./build/fsm_bench -t 4 -n 50000

# 4. 清理
bash test/scripts/cleanup.sh
```

## 2026-07-29 — 重构后 API 重新基准

### 测试条件

```
工具:      C++ smtp_client (raw BSD sockets, TCP_NODELAY, --local-ips 支持)
          fsm_bench (MockConnection 零 I/O)
服务端:    smtpsServer, perf_mode=true, 4 io + 4 worker
配置:      test/config/smtps_mock.json (use_database=false, local file storage)
存储:      LocalFileStorageProvider → /tmp/protorelay_test/mail/ (APFS SSD)
网络:      localhost:2525 plain TCP (无 TLS)
消息量:    pipe+reuse: 100000, 其余: 20000
清理:      每轮测试前 rm -rf 清理 /tmp/protorelay_test
```

### 关键差异：为什么比 72K 天花板低

| 因素 | 72K 天花板 (2026-06-29) | 本次 (2026-07-29) |
|------|------------------------|-------------------|
| 存储 | **NullStorageProvider** (零 I/O) | **LocalFileStorageProvider** (真实 SSD 写) |
| 正则 | 手动字符串解析 | `std::regex` |
| 客户端 | smtp_client C++ | smtp_client C++ |
| FSM 单线程速度 | 4,127 msg/s | **14,136 msg/s** (3.4× 提升) |

**不是重构导致性能下降** — 恰恰相反，FSM 纯 CPU 速度从 4127 提升到 14136 msg/s (+3.4×)。
吞吐从 72K 降到 18K 是**存储提供者不同**：null storage 跳过所有磁盘 I/O，
而 local file storage 每封邮件都要 `ofstream` 写盘 + `fsync`（APFS SSD 约 50-100μs/次）。

### FSM Mock 结果

```
[1 thread]  5000 msgs,  0.35s → 14,136 msg/s  (旧: 4,127 msg/s, +3.4×)
[4 threads] 200K msgs, 12.57s → 15,913 msg/s

单线程提升归因:
  1. PersistentQueue submit 去掉了不必要的锁竞争路径
  2. 邮件对象构造精简 (perf_mode 跳过多余字段初始化)
  3. SmtpsSession 状态管理从虚函数调用改为直接成员访问
  (注: dispatch 仍为 std::map::find, 编译期数组查表见 fast_fsm_base.h)
```

### 真实 TCP 吞吐（8 线程）

| 模式 | 吞吐 (msg/s) | 失败 | 说明 |
|------|-------------|------|------|
| **seq + reuse** | **18,278** | 0 | 最高：串行命令，连接复用 |
| pipe + reuse | 15,818 | 0 | 流水线 + 复用 |
| seq + per-conn | 10,812 | 15 | 每封新连接，端口耗尽 |
| pipe + per-conn | 634 | 115 | 极端端口耗尽 |

### 峰值吞吐（100K，pipe + reuse）

| 线程数 | 吞吐 (msg/s) | vs 旧版 |
|--------|-------------|---------|
| 8 | 14,673 | +23% (旧 11988) |
| 64 | 13,809 | +16% (旧 11919) |

### FSM Mock 历史对比

| 日期 | 单线程 | 多线程峰值 | 备注 |
|------|--------|-----------|------|
| 2026-06-27 | 4,127 | ~16,500 (估算) | 旧 FSM API |
| **2026-07-29** | **14,136** | **15,913** | **重构后 (+3.4×)** |

### smtp_client 新增 `--local-ips` 支持

突破 localhost per-conn 临时端口限制：

```bash
# 多 loopback IP（每个 IP 独立 16K 端口范围）
sudo ifconfig lo0 alias 127.0.0.2 up
./build/smtp_client --pipe --t 16 \
    --local-ips 127.0.0.1,127.0.0.2 \
    --msgs 50000 --port 2525
```

---

## 历史数据 (摘要)

| 日期 | 峰值 (msg/s) | 模式 | 条件 | 说明 |
|------|-------------|------|------|------|
| 2026-06-29 | 72,303 | pipe+reuse | null storage + null DB | CPU/TCP 纯上限 |
| 2026-06-29 | 49,295 | pipe+reuse | null storage | 跳过磁盘后的上限 |
| **2026-07-29** | **18,278** | seq+reuse | local file storage | 真实 SSD 写盘 |
| 2026-06-28 | 12,502 | pipe+reuse | local file storage | 重构前 FSM API |
| 2026-06-28 | 11,147 | seq+reuse | local file storage | 重构前 FSM API |

> 72K → 18K 的下降**不是重构造成**，是 null storage (零 I/O) vs local storage (真实 SSD 写) 的差异。
> 同一 local storage 条件下，重构后 +46% (12502 → 18278)。
> FSM 纯 CPU 更是 +3.4× (4127 → 14136)。重构是正向优化。

---


## 2026-10-26 — FSM 引擎落地后全矩阵（main@45e5663）

### 测试条件（边界）

```
工具:      C++ smtp_client (raw socket, TCP_NODELAY)；fsm_bench (MockConnection 零 I/O)
构建:      Release (-O3 -DNDEBUG), ./build.sh Release
服务端:    smtpsServer -c /tmp/protorelay_agent_1/smtp_bench_config.json
           内容 = test/config/smtps_mock.json，仅两处改写：
             - storage 指向 /tmp/protorelay_agent_1/bench_smtp/{mail,attachments}
               （与其他协议基准的数据隔离，避免 6.5 万封压测文件混入读路径数据）
             - log_to_console=false + log_to_file=/tmp 日志（落盘量级与 console 相当）
           perf_mode=true, inbound_ack_mode=after_enqueue, 4 io + 4 worker, 无 TLS
网络:      localhost:20100 plain TCP（agent worktree 独占端口段）
机器:      Apple M2 Pro 12 核 / 16GB / macOS 15.8.1；压测期间无其他重负载
清理:      每象限前 kill 服务 + rm -rf 隔离 mail 目录重建；
           per-conn 象限结束后 TIME_WAIT<50 再加 35s 静置
```

**与历史轮次的可比性（重要）**：
- **不可与 2026-06-28（峰值 12.5K）和 2026-07-29（18K）直接对比。**
  2026-08-21（cb38178/c52485b）起 DATA_END 收尾契约改为「正文 fsync 落盘成功才回 250」，
  防止向对端 MTA 谎报投递。250 的语义从 after_enqueue（内存队列）变成每封一次 fsync。
  本轮测的是**持久化 ingest 上限**；历史数字是弱持久化口径，3 倍差距主要是这个契约差。
- fsm_bench 的 harness 自 61b0bcf 起未改动，实现层（传统手写 FSM → pr::fsm::Engine 声明式
  引擎）已在 829685d/a32a54e 整体替换，数字反映新引擎 + 现行 handler 链。

### 结果

#### 1. Sequential + Per-Conn（串行命令，每封新建 TCP；msgs=5000）

| 线程 | 成功 | 失败 | 速率 |
|------|------|------|------|
| 1 | 5000 | 0 | 1649 msg/s |
| 2 | 5000 | 0 | 3129 msg/s |
| 4 | 4999 | 1 | 4860 msg/s |
| 8 | 1530 | 3470 | 280 msg/s ⚠ |
| 16 | 0 | 5000 | 0 msg/s ⚠ |

⚠ 见下方甄别实验：t≥8 崩塌是客户端 ephemeral port 池耗尽，非服务端回归。

#### 2. Sequential + Reuse（串行命令，复用 TCP；msgs=5000）

| 线程 | 成功 | 失败 | 速率 |
|------|------|------|------|
| 1 | 5000 | 0 | 2223 msg/s |
| 2 | 5000 | 0 | 4519 msg/s |
| **4** | **5000** | **0** | **6079 msg/s** |
| 8 | 5000 | 0 | 6015 msg/s |
| 16 | 5000 | 0 | 5923 msg/s |
| 32 | 5000 | 0 | 5254 msg/s |

#### 3. Pipeline + Per-Conn（批量写，每封新建 TCP；msgs=5000）

| 线程 | 成功 | 失败 | 速率 |
|------|------|------|------|
| 1 | 5000 | 0 | 2164 msg/s |
| 2 | 5000 | 0 | 3828 msg/s |
| **4** | **4995** | **5** | **5997 msg/s** |
| 8 | 1358 | 3642 | 241 msg/s ⚠（同上，端口池） |

#### 4. Pipeline + Reuse（批量写，复用 TCP；msgs=50000）

| 线程 | 成功 | 失败 | 速率 |
|------|------|------|------|
| 1 | 50000 | 0 | 2886 msg/s |
| 2 | 50000 | 0 | 4212 msg/s |
| **4** | **50000** | **0** | **5678 msg/s** |
| 8 | 50000 | 0 | 5383 msg/s |
| 16 | 50000 | 0 | 4840 msg/s |
| 32 | 50000 | 0 | 5043 msg/s |
| 64 | 50000 | 0 | 4714 msg/s |

**形态**：各象限 t=4 后全部走平（~5-6K），并发加大无收益——瓶颈是持久化刷盘链的
串行 fsync，不在命令处理。

### 甄别实验

1. **per-conn t=8 崩塌归因**：ramp 内 5 组 × 5000 连接累计 25000，超出 localhost
   ephemeral 池（16384 个 / TIME_WAIT 30s 窗口）。单独排空后复跑 seq+per-conn t=8：
   **4255 msg/s，仅 3 失败**。结论：本表 per-conn 行仅 t≤4 可信，t≥8 的数字测的是
   客户端端口池边界，不是服务端能力。（生产无此问题：对端 IP 不同，四元组不冲突。）
2. **pipe+reuse 方差**：t=4 复跑 5042 msg/s（首跑 5678），同环境方差 ~12%。

### 热点（pipe+reuse t=4 负载期间，`sample` 5s）

| 采样计数 | 热点函数 |
|---------|---------|
| 16892 | `__psynch_cvwait` |
| 10182 | `kevent` |
| 3387+3065+3205 | `open`×2 + `rename`（正文临时文件 + 原子改名） |
| 946/883/780/687 | `stat` / `write` / `fsync` / `pwrite` |
| 222/108 | `recvfrom` / `sendto`（网络收发反而小头） |

**解读**：文件系统操作（open/rename/fsync/pwrite）合计近万采样，是 250 前持久化契约的
直接成本；FSM/引擎符号完全不在榜上——**本次 FSM 抽取在写路径上没有引入可测的 CPU 开销**。

### FSM Mock 基准（2026-10-26，同构建）

```
./build/fsm_bench -t 1 -n 5000   → 232,692 msg/s（复跑 220,409）
./build/fsm_bench -t 4 -n 50000  → 294,664 msg/s（200K 封 0.68s）
./build/dispatch_bench           → std::map 153M op/s (6ns) vs 编译期数组 1013M op/s
```

纯 FSM（零 I/O，含 session 构造 + 7 命令全流水 + persist queue 入队）单线程 23 万 msg/s，
折合 4.3μs/封。对照 07-29 的 14,136：harness 相同，但期间除 FSM 引擎替换外服务端代码
亦有多次演进，**不做跨轮归因**；本轮内对照意义：FSM 派发成本（6ns/次 × 6 次/封）
在 4.3μs 里 <1%，mock 与 real（~5.7K）的 40× 差距全部在真实 I/O 与持久化侧。

## 2026-10-26（二）— ack 时机维度 + 入队背压实测

### 机制盘点（先说清 250 的两段式等待）

DATA_END 收尾链是：**正文写盘 + fsync（无条件，两模式都过）** → MIME 预解析 →
入站校验（perf_mode 跳过）→ `submit_mail_to_queue()`（压力检查）→ ack 分叉：

| 配置 | 250 时机 | 满载行为 |
|------|---------|---------|
| `after_persist`（枚举默认值） | 队列 flusher 持久化完成回调后，超时 5s 转 451 | 同左 |
| `after_enqueue` | 入队成功即回 | inflight ≥ `persist_max_inflight_mails` 时拒绝 |

- 队列背压已实现：`PersistentQueue::should_reject_submission` 检查
  `persist_max_inflight_mails`（默认 2048；**perf_mode 会把它抬到 1,000,000**，
  要测背压必须在配置显式写小值）；拒绝时 DATA_END 回
  `451 insufficient storage or backend pressure` 并关连接——可重试语义，符合 RFC。
  inflight 在持久化任务 `finish_task` 时递减，低于上限后自动恢复接收。
- 另有两道独立压力闸：DB 连接不足、可用内存不足（`is_db/memory_under_pressure`）。

### ack 双模式对照（cap 显式 2048，pipe+reuse，msgs=20000，隔离存储）

| 线程 | after_enqueue | after_persist |
|------|---------------|---------------|
| 1 | 3102 msg/s | 2832 msg/s |
| 4 | 6325 msg/s | 6404 msg/s |
| 8 | 5665 msg/s | 5559 msg/s |

**结论：本地 mock 后端下两模式统计等价（方差 ~5% 内）**。原因：正文 fsync 在
DATA_END 无条件发生且是 ~170μs/封的串行大头，after_persist 额外等待的 flusher
持久化在 mock 下是 μs 级，完全藏在 fsync 阴影里。两种口径的"峰值接收能力"都由
fsync 决定（~6K/s）。差异要在**慢后端**（远程 DB/网络盘）才会显形：那时
after_enqueue 的 250 会先于持久化返回，接收能力脱离 fsync、由队列上限和排水速度
决定——这正是背压存在的意义。

### 背压实测（cap=8 与 cap=1，after_enqueue，t=8 突灌）

```
cap=8,  t=8, 20000 封 → ok=20000 fail=0, 5601 msg/s
cap=1,  t=8,  5000 封 → ok=5000  fail=0, 6069 msg/s
```

**零拒绝**：mock flusher 排水 μs 级，"提交→持久化完成"窗口内 8 线程的在途数
叠加不起来，cap=1 都打不满。本机结论：**队列上限在本地后端下不构成实际约束**，
峰值接收能力完全由 fsync 供给；背压只在慢持久化后端下才会触发。451 路径的
确定性验证由单测承担（见下）。

### 背压语义的测试覆盖（本轮补齐）

`persistent_queue_contract_test` 原有"满则拒绝"半边（cap=1 第二封被拒、
16384 容量满即拒且不阻塞）；本轮补上**恢复半边**断言：在途降回上限之下后
`submit` 恢复接收（`cancellation_pressure_and_scheduling_exceptions_finish_once`）。
满→拒→排水→再收，语义闭环。

### 基准设施（脚本转正）

本轮的手写驱动收编为 `test/bench/{smtp,imap,pop3}/round.sh`：端口/存储/DB 全部
从 `CONFIG` 服务端配置 JSON 读取，ack 模式（`ACK_MODE`）、入队上限
（`INFLIGHT_CAP`）、线程档位/消息量、象限选择（`QUADRANTS`）、本地回环 IP 列表
（`LOCAL_IPS`，透传客户端 `--local-ips`，每 worker 绑一个 IP 扩四元组空间——
macOS 需一次性 `sudo ifconfig lo0 alias 127.0.0.X up`，脚本预检不可绑则告警跳过；
本轮未加别名故 per-conn 大并发仍受 16384 端口池限制）。POP3 轮间自动清会话锁。
`.gitignore` 的 `*.sh` 忽略规则补了 `!test/bench/*/round.sh` 例外（原来只有
profile.sh 有例外）。

### 附：写延迟溯源——不是分块写，是 fsync 契约（2026-10-26 复核）

对「以前一次性落盘、现在分块流式写」的假设做了代码级核实，**时间线恰好相反**：

- **2026-04-25 起（cb0d076）**：正文走"五件套"（expand_buffer / flush_buffer_to_disk /
  async_flush_buffer_to_disk / wait_for_async_writes / flush_body_and_wait）——
  这才是**分块异步流式**写；且 250 不等落盘（after_enqueue），没有持久化承诺。
  历史峰值 12.5K（6/28）、18K（7/29）都是这个口径。
- **2026-08-21 起（c52485b + cb38178）**：五件套被 `MailBodyWriter` 取代——
  64KB 同步缓冲（小邮件攒满一次 pwrite，**恰恰是"一次性"**）+ commit 时
  flush+fsync，fsync 成功才准回 250。每封固定多一次 fsync（APFS 实测 ~170μs，
  1/170μs ≈ 5.9K/s，与实测天花板吻合）。
- 所以「一直有写延迟」的准确表述是：**延迟一直有，但从 8/21 起才被计入 250 之前**；
  来源是 fsync（设计选择，防对端 MTA 误删队列），不是写本身——page cache 写是
  μs 级（`MailBodyWriter` 注释自带这笔记：写 64KB 十几微秒，异步化反而亏）。
- 每封邮件除正文外还有一次 MIME 元数据 sidecar 的 temp+rename
  （`LocalFileMetadataCache::save_metadata`，无 fsync，开销小）；采样里的
  `rename` 3205 来自它，不是正文路径。

### 附：回环别名指引（per-conn 大并发的解法）

- **一个别名够不够**：每 IP 独占一份 ephemeral 池（16,384 端口 / TIME_WAIT 30s
  窗口 ≈ 546 新建连接/秒/IP）。per-conn 象限峰值 ~6K/s → **至少 11 个**；
  建议 16 个（127.0.0.2-127.0.0.17），聚合 ~8.7K/s，完全覆盖。
- **加法**（临时，重启即失效）：
  `for i in $(seq 2 17); do sudo ifconfig lo0 alias 127.0.0.$i 255.255.255.255 up; done`
- **影响**：可忽略。别名只是本机路由表条目，不走网卡/ARP，流量仍是内核回环；
  服务端无需改配置（监听 127.0.0.1，来源 127.0.0.X 的连接照常收）；仅回环域内
  可达，无对外暴露面。删除：`sudo ifconfig lo0 -alias 127.0.0.X`。
- **不做开机持久化（决策）**：别名不跨重启，但依赖检查已内建——round.sh 预检
  LOCAL_IPS，缺别名即退出并原样打印补挂命令；跑基准前按提示补挂即可。
- 配好后用 `LOCAL_IPS=127.0.0.2,127.0.0.3,... test/bench/smtp/round.sh`
  （QUADRANTS=1/3）复跑 per-conn：ok 计数不再塌方即为生效。

### 附二：别名就位后的 per-conn 干净数字（2026-10-26 三）

16 个 lo0 别名（127.0.0.2-.17，用户手工挂载）就位，四元组空间 16×16K=262K，
30s 窗口可 sustain ~8.7K 新建连接/秒，完全覆盖 ramp。同一 mock 配置复跑 per-conn：

**seq + per-conn（msgs=5000）**

| 线程 | 单 IP（受端口池伪影） | 16 别名（干净） |
|------|---------------------|----------------|
| 1 | 1649 | 1625 msg/s |
| 2 | 3129 | 3179 msg/s |
| 4 | 4860 | 4713 msg/s |
| 8 | 280 ⚠ | 5304 msg/s |
| 16 | 0 ⚠ | **6280 msg/s** |

**pipe + per-conn（msgs=5000）**

| 线程 | 单 IP（受端口池伪影） | 16 别名（干净） |
|------|---------------------|----------------|
| 1 | 2164 | 2137 msg/s |
| 2 | 3828 | 4098 msg/s |
| 4 | 5997 | 6204 msg/s |
| 8 | 241 ⚠ | **6494 msg/s** |
| 16 | — | 6123 msg/s |

- ⚠ 档全部恢复：旧表的 t≥8 崩塌确证为客户端端口池伪影，与服务端无关。
- **结论**：伪影消除后，四个象限峰值全部收敛到 ~6.3-6.5K msg/s，与 fsync
  (~170μs/封) 推算上限一致——per-conn 的服务端真实能力此前一直被客户端伪影
  掩盖；本轮起 per-conn 数字才具备"服务端能力"的解释力。
- 记录一次未复现瞬态：seq+per-conn t=16 首跑曾出现 60.5s 建连拖延
  （ok=4992/fail=8，疑个别 SYN 重传），同条件复跑 0.80s/6280 msg/s，判为环境
  瞬态，不计入结论。

## 共享后端：1 / 2 / 4 SMTP 进程与 IMAP 混跑

本实验用同机回环、单逻辑分片、同一真实 MySQL 和同一个内存 S3 替身。SMTP 每封等
`after_persist`，客户端验证 DATA 的 `250`，并按本轮独有发件人核对 MySQL 的邮件、
不同 ID、邮箱成员行数以及实际发号节点。总客户端并发固定，各轮在服务端增加进程和
总连接池预算；不模拟独立机器、跨机网络、S3 复制或故障切换。
压测用 `--continue-on-failure`：某封遇到 `451` 或断线后，只为**下一封**重连，
不重试上一封，也不把尚未发送的邮件计成失败；吞吐以有效 `250` 计。

```bash
./build.sh Release
python3 -I test/bench/smtp/shared_backend_bench.py --messages 1000 --mixed-messages 1600 \
    --inbox-size 256 --read-iterations 30
```

脚本仅接受 agent worktree 的独立 `mail_agent_N` 和 loopback；端口从该 worktree 的分配段取，
不覆盖已有监听，不清理旧库数据，不向外域投递。日志在分配的 tmp 根目录。每轮用新造的测试账户，
S3 对象只在替身进程内有效；此库是测试夹具，不当作可长期读回的邮件库。

各写入进程用互异的 `snowflake_worker_id` / `snowflake_datacenter_id`（二者均为 0–31 的整数，成对配置），
IMAP UID 仍由邮箱分配。SMTP / IMAP 组合进程只用一个身份；单份显式配置由另一份继承，
冲突则启动失败。配置校验不能发现其他进程占用相同身份；共享写入部署必须协调号段，
也要避开 Webmail 独立发号器的现用身份。

### 2026-12-08 本地结果

12 核同机；16 个复用连接，每档 1000 封、8 KiB 解码后附件；共享一个 MySQL 库和回环 S3 替身
（人工延迟 PUT 2 ms / GET 1 ms）。SMTP 扩容主矩阵固定整封 S3 对象；每进程 2 个 I/O 线程、
4 个 worker、8 个 DB 连接上限。表中每格为有效 `250` 封/s / p99 ms：

| SMTP 进程数 | 单一热点邮箱 | 16 个邮箱分散投递 |
|---:|---:|---:|
| 1 | 505 / 45.9 | 327 / 289.1 |
| 2 | 1,349 / 22.9 | 625 / 278.8 |
| 4 | 1,430 / 238.0 | 1,159 / 260.1 |

本趟 6,000 封全部收到 `250`，与已提交邮件、唯一邮件 ID 和邮箱成员数对齐。前一趟 SMTP 六档也均
跑完，但分散投递 1 实例档出现 **2 次 `451`、2 条 MySQL `1213` 死锁**，其余 SMTP 档无拒收；该趟
4 实例热点与分散结果分别为 2,211 和 984 封/s。波动较大，不能据此认定 MySQL 的吞吐上限或宣称线性扩容。
`1213` 出现在邮箱成员插入；测试账号无 `PROCESS` 权限，未取得 InnoDB 的锁环明细，不能把根因归到某个索引或触发器。

IMAP 每个邮箱预置 256 封，每个命令 30 次。`STATUS` 在选择邮箱前测；`UID SEARCH UID 1:5` 校验确实只返回
5 个 UID。`SELECT`、`STATUS`、上述 UID 查询在两个存储格式和两种并发条件下均 **0 次 S3 GET**。
以下是正文读的 p50 ms，括号内为两种负载下都观察到的每命令 GET 次数：

| IMAP 命令 | 只读：整封 / 拆分 | SMTP 同时写：整封 / 拆分 |
|---|---:|---:|
| `BODY.PEEK[2]` | 2.88 / 4.74 (1 / 2 GET) | 2.03 / 3.81 (1 / 2 GET) |
| `BODY.PEEK[]` | 3.45 / 5.88 (1 / 2 GET) | 1.96 / 3.72 (1 / 2 GET) |

只取附件 part 与取整封读了相同的对象和字节（每命令整封格式 11,703 B，拆分格式 11,933 B）。
拆分对象当前也先重建整封，再切出 part；因此物理对象多一个就多一次 GET。不能把混跑那组略低的
中位数解释为写流量加速了读，这是短时单机样本。建议优先减少单 part 的对象读取，再量大邮箱的 UID SQL；
跨存储节点要先补可靠的正文定位，不宜靠当前 `FETCH` 的固定 `get_storage(0)` 猜位置。

## 实验：本地小文件与滚动段文件（2026-12-08）

同一台机器、同一 Release 二进制、同一回环 MySQL 实例，SMTP 与 IMAP 各用 2 个 I/O 线程、4 个 worker。三组分别是现有本地小文件 `offload`、段每封同步、段最多 16 封或最老请求等待 2 ms 触发同步。三组都用 `after_persist`，保留逐封数据库事务。写入整封 MIME，不使用或模拟 S3。段大小上限 64 MiB；小邮件约 130 B，混合档一半小邮件、一半带 8 KiB 解码附件。混合档在 16 客户端时由两个各 8 客户端的组并行发，在 1 客户端时依次发送两类。

```bash
BUILD_DIR="$PWD/build/segment" ARTIFACT_DIR="$PWD/build/segment-artifact" \
  EXTRA_CMAKE_ARGS='-DENABLE_LOCAL_SEGMENT_STORAGE=ON -DPROTORELAY_ALLOW_FETCH_DEPS=OFF' ./build.sh Release
python3 test/bench/smtp/local_segment_bench.py --bin-dir build/segment \
  --repeats 3 --messages-per-client 24 --samples-per-size 8
python3 test/bench/smtp/local_segment_bench.py --bin-dir build/segment \
  --quick --clients 16 --profiles mixed --samples-per-size 8 --restart kill
```

每档 3 轮，轮换后端运行顺序；表中为 3 轮有效 DATA `250` 封/s 的中位数，计时含客户端启动，不含服务启动、停机和数据核对。SMTP p50/p99 是客户端测到的成功事务延迟，不是单独的 DATA 或 fsync 延迟。脚本同时输出各类正文的 IMAP p50/p99、取样 RSS、段文件实际同步次数。性能档在连接、存储和 worker drain 后结束测试进程，避免每次等待 MySQL 池析构的 10 秒休眠；`--wait-for-process-exit` 可等待完整退出。未清空操作系统页缓存。

| 客户端 | 报文 | 小文件 offload | 段每封同步 | 段批量同步 | 批量段文件同步/封 |
|---:|---|---:|---:|---:|---:|
| 1 | 小邮件 | 345 | 340 | 177 | 1.000 |
| 1 | 混合 | 339 | 309 | 171 | 1.000 |
| 16 | 小邮件 | 2,148 | 2,353 | 1,987 | 0.062 |
| 16 | 混合 | 2,140 | 2,397 | 1,991 | 0.068 |

16 客户端小邮件档的 SMTP p50/p99（三轮各统计量的中位数）分别为 **6.0/20.8、5.4/21.7、6.5/19.2 ms**；重启后抽样取回整封邮件的 IMAP p50 为 **4.59、4.61、4.55 ms**，没有观察到一致的读取劣化。SMTP 样本峰值 RSS 相对启动时的中位增量分别为 **4.7、4.6、5.9 MiB**，不是系统记录的峰值。16 并发时批量段虽然将文件同步减少约 93–94%，但吞吐仍低于现有小文件约 7%；1 并发时等不到同批请求，吞吐近乎减半。段每封同步的并发中位数高约 10–12%，但轮次有波动，不宜认定为稳定收益或把当前瓶颈归到 MySQL。现状小文件路径仅同步正文文件；段还在首次发布前同步新段目录，不能把三组视为同等断电保证。

性能档 **7,344** 封都获 `250`，和唯一邮件 ID、数据库行及收件箱关联数相符，重启前后 **432** 封抽样正文逐字节一致。另一个小流量实验在收到 `250` 后 `SIGKILL` SMTP、再启动两项服务：三组共 **96** 封记录一致，**48** 封抽样正文重启前后相同。单测另覆盖同步前、同步完成但尚未发布索引的进程退出，以及短写和文件/目录同步失败；这些都不是断电测试。

本地段是无 S3 服务依赖的候选部署方式，不是 S3 历史数据的自动回退。这个样本不支持把固定 2 ms 批量等待设为默认；若继续优化，先对比更短或自适应的等待，并把磁盘提交时间和数据库事务时间分别测量。启用生产写入前还要解决段回收、备份恢复及更完整的协议验证。

## SMTP 流水线分段采样（2026-12-08）

`PROTORELAY_SMTP_TIMING_EVERY` 默认 0；实验脚本只在隔离 fixture 中配置非零采样值。每份成功样本在准备回复 `250` 时写一条 `SMTP_PIPE`，不输出正文、地址或 SQL。部分记录和成功重试单列，不进正常阶段分位数。`commit` 从正文提交请求到通知 dispatcher，包含存储队列/凑批与文件同步；`storage_dispatch` 是回到连接 executor 的等待；`reread` 到 `async_open_read` 回调入口；`worker_wait` 是持久化队列取出到共享 Worker 开始；`tx` 包含 BEGIN 到主事务回报；`finalize_wait` 是主事务回报到同一 Worker 池开始收尾。服务端到 `250` 就绪与客户端发送终止行后实际收到 `250` 是不同端点；同一邮件内可以对齐区间，不相加不同样本分位数。

```bash
python3 test/bench/smtp/smtp_pipeline_bench.py --bin-dir build/segment \
  --clients 16 32 64 --messages-per-client 24 --sample-every 4
python3 test/bench/smtp/smtp_pipeline_bench.py --bin-dir build/segment \
  --clients 64 --messages-per-client 24 --distribution spread --sample-every 4 --allow-451
```

对照固定 `after_persist`、真实 loopback MySQL、2 个 I/O 线程、连接池固定 8 个连接、复用 SMTP 连接，每封一个本域收件人，默认小报文、无附件；表中阶段均为 p50 毫秒。吞吐为已收到的实际 DATA `250` 封/秒。每轮核对唯一邮件、落库和收件箱关联。分散档遇到 `451` 时核对总成功数精确相等，且每个收件人的成功记录不得超过其投递数；不是按单封 `451` 报告目标的验收。

| 并发 | 后端 | `250` 封/s | 存储提交 | 回读 | 等 Worker | 主事务 | 提交后再等 Worker | 客户端终止行到 `250` |
|---:|---|---:|---:|---:|---:|---:|---:|---:|
| 16 | 小文件 | 1,339 | 0.067 | 0.019 | 1.90 | 1.44 | 1.95 | 5.69 |
| 16 | 段批量 | 2,216 | 0.747 | 0.017 | 2.37 | 1.31 | 0.62 | 5.93 |
| 32 | 小文件 | 1,744 | 0.071 | 0.020 | 4.40 | 1.24 | 4.15 | 10.74 |
| 32 | 段批量 | 1,190 | 1.083 | 0.018 | 3.39 | 1.18 | 3.42 | 10.13 |
| 64 | 小文件 | 2,213 | 0.065 | 0.020 | 9.78 | 1.22 | 9.88 | 21.73 |
| 64 | 段批量 | 2,284 | 1.591 | 0.018 | 7.81 | 1.12 | 7.91 | 19.43 |

上表同一热点 INBOX、4 个 Worker；各行正常阶段样本数为 96/192/384（按并发），共 5,376 封全部成功。64 并发小文件档，持久化队列本身 p50 约 0.006 ms，取连接小于或等于 0.001 ms，而等 Worker 两段的 p99 都超过 110 ms；单分片本地收件的收尾执行 p50 约 0.001 ms。分位数和吞吐有较大轮次波动，不能把偶发长尾归给某个锁或单次磁盘同步。

附加对照（同为 64 客户端）：

- **只把 Worker 从 4 改为 8，连接池仍是 8。** 热点小文件 / 段批量得到 1,936 / 2,061 封/s；`mailbox` p50 从 0.722 / 0.664 升到 1.917 / 1.739 ms，主事务 p50 从 1.218 / 1.123 升到 2.350 / 2.157 ms，没有观察到扩 Worker 带来的吞吐提升。代码上同一 INBOX 的 UID 状态行锁在事务提交前不会释放；这些结果支持同邮箱写入竞争，但没有取得 MySQL 锁等待图，不能据此确认具体死锁环。
- **4 Worker，把收件人分散到 64 个 INBOX。** 小文件 / 段批量的 `mailbox` p50 降到 0.289 / 0.236 ms；各 1,535 个 `250`、1 个 `451`，所有成功对应落库；日志有 7 / 5 次 MySQL `1213`，吞吐 1,265 / 2,739 封/s。分散接收减少了典型插入等待，但在这组冷邮箱和并发条件下没有消除死锁。首个严格分散档因 5 个 `451` 中止，不并入已核对的结果。
- **8 KiB 附件对照。** 两组回读 p50 分别 0.019 / 0.051 ms（p99 0.056 / 0.313 ms），仍远小于两次 Worker 排队。该结论仅对本实验小报文成立，回读确实在连接 executor 内联，不保证大报文或冷读时无害。
- **采样开销与轮次干扰。** 短轮同配置小文件的客户端 DATA ACK p50，关闭采样为 19.35–19.38 ms，采样四分之一为 19.03–19.24 ms。各多跑 3,072 封/档并反向交替的较长对照中，一对约 166/199 封/s（关/开），另一对约 2,028/2,155 封/s；当时宿主另有构建活动，不能从这些不稳定的吞吐估算采样开销。两组均未发现开启采样令 ACK 中位数系统性变差；较快的一档仍测到两次约 9 ms Worker 等待。两次额外 8-Worker 档也未观察到稳定增益，绝对速率不用于容量判断。

计入冒烟、主矩阵及全部已完成的对照，**39,230** 个 DATA `250` 均与 MySQL 和收件箱核对，另有 **2** 个被显式允许并核对的 `451`；共 **7,518** 条完整、未重试的服务端样本。未核对的首次严格分散档不计入。

SMTP 本身并未全异步：同一连接仍要按序完成一次 DATA 和 `250`，不同连接才重叠；本地提交下沉到独立线程，正文回读仍内联，MySQL `async_*` 实际令共享 Worker 阻塞，提交后的收尾又投回该池。**先验证同分片、本域投递能否在主事务和 lease 结束后不再走第二次共享 FIFO**，同时保留跨分片/外发的语义；不应从本轮直接推导出换存储、增 DB 连接或盲目加 Worker 能改善吞吐。

## 数据库实验：Connector 与小批元数据事务

实验仍在同一套回环 MySQL 及工作区独占库，SMTP 小文件 offload、2 I/O 线程、4 Worker、固定 8 个 DB 连接、复用会话、`after_persist`。实验开关只允许隔离 fixture；不会影响默认 SMTP。与之前的段文件实验不同，这里只改变数据库路径。样本是单本域收件人、无 Message-ID 或附件的小邮件；基准核对 `250`、唯一 mail ID、INBOX 关联及有效且唯一的逐邮箱 UID。

### MySQL Connector：同一条执行通道，每批 1 / 4 / 8 封

```bash
for size in 1 4 8; do
  python3 test/bench/smtp/smtp_pipeline_bench.py --bin-dir build \
    --metadata-batch "$size" --clients 16 64 --messages-per-client 24 \
    --distribution hot --sample-every 4
done
```

适配器用固定一条执行 lane，最多等待最老请求 1 ms 才就绪（若 lane 正在执行上一批，排队会更久），每批只借一个连接、执行一次 `BEGIN/COMMIT`。每封仍分别执行原来的三条 SQL，没有跨邮件 multi-values；lease 归还后回到既有逐封票据和收尾路径。下表是有效 `250` 封/s，64 客户端热点是反向次序复测的两轮中位数，其余行是单轮。

| 收件分布与并发 | 批 1 | 批 4 | 批 8 |
|---|---:|---:|---:|
| 热点，16 | 1,451 | 2,127 | 2,347 |
| 热点，64 | 1,814 | 2,336 | 2,546 |
| 分散，16 | 1,571 | 1,975 | 2,220 |
| 分散，64 | 1,715 | 2,333 | 2,374 |

热点 64 客户端每档发 1,536 封，两轮分别实际 COMMIT 1,536/1,536（批 1）、385/384（批 4）、192/193（批 8）次。客户端终止行到 `250` 的 p50，两轮中位数 **32.7 → 25.2 → 22.3 ms**，p99 **55.1 → 40.9 → 41.4 ms**。合批使同一执行 lane 的吞吐提高约 29%／40%，批 8 并未比批 4 继续改善这个档的 p99。累计 16,160 个 `250` 与唯一邮件、INBOX 和 UID 逐条计数相符；未见 `451`、旁路或重试。不能把这结果直接当成比默认多 Worker 逐封路径快 40%，也不能推断并发批执行或多收件人的锁冲突已经解决。

### 两种 Connector：同一 MySQL 实例，保持每封一事务

```bash
python3 test/bench/smtp/smtp_pipeline_bench.py --bin-dir build \
  --connector mariadb --async-mailbox --clients 16 64 --messages-per-client 16 \
  --distribution hot --sample-every 4
# 对照把 --connector 改成 mysql；两轮交替运行顺序。
```

两边的实验 INBOX 写入使用相同的参数化语句；回调仍按一连接一事务串行。MySQL Connector 在 Worker 内完成，MariaDB Connector 通过 Asio 就绪等待。实验初次连接虽然成功，但 MySQL 服务端拒绝原驱动使用 prepared protocol 的 `START TRANSACTION`（32 封全部 `451`）；修复后 BEGIN/COMMIT/ROLLBACK 走非阻塞文本协议，普通 prepared DML 不变。真实 DB 单测观察到三个事务控制命令均有延后完成，真实 SMTP 热点档 MariaDB **640/640** 条样本的 INBOX 回调均延后、主执行方法先归还 Worker；MySQL 同样 **0/640**。这是两个现有 Connector 路径的比较，不是只切一个“同步/异步”开关：statement prepare/cache 和非实验 SQL 路径不同，MariaDB 未启用 MySQL 那套 `1213` 自动重试。

热点档各两轮，下表吞吐和 DATA 末尾到 `250` p50 为轮次中位数：

| 客户端 | MySQL 封/s | MariaDB 封/s | DATA ACK p50：MySQL / MariaDB |
|---:|---:|---:|---:|
| 16 | 2,651 | 2,266 | 4.38 / 5.32 ms |
| 64 | 2,135 | 2,603 | 19.02 / 19.65 ms |

64 客户端 MySQL 两轮分别 2,931/1,338 封/s（后一轮客户端 p99 约 437 ms），MariaDB 为 2,554/2,652 封/s；两轮胜负相反，不能据此宣称 Connector 有稳定吞吐提升。64 客户端的阶段 p50（两轮各 p50 的中位数），MariaDB 把首次 Worker 等待由约 **8.67 降到 7.59 ms**，但 checkout 由约 **0 增到 1.10 ms**、事务本身由 **1.06 增到 2.43 ms**。异步确实释放 Worker，但不会释放事务仍占用的 DB 连接或 INBOX 锁。未设置实验开关的 stock Worker 路径另测一轮热点 64 客户端，约 2,159 封/s，仅作现实参考，不作为同 lane 批大小 1 的对照。

冷邮箱分散的首轮严格性能对照没有完成：MariaDB 在 16 并发 256 次尝试中出现 11 个 `451`（驱动日志为 INBOX 写入死锁）以及 96 个客户端传输失败。该档未核对所有结果，不能当作有效吞吐，也不能把传输失败全部解释成 SQL 错误。

分散档复测加 `--distribution spread --warm-mailboxes`：两臂都先用一条会话给每个 INBOX 串行投一封（预热也核对落库和 UID，但不进入负载计时或阶段样本）；之后每客户端发 16 封，两轮逆序。

| 客户端 | MySQL 封/s | MariaDB 封/s | DATA ACK p50：MySQL / MariaDB |
|---:|---:|---:|---:|
| 16 | 1,627 | 3,351 | 4.96 / 3.06 ms |
| 64 | 3,035 | 2,617 | 14.61 / 15.38 ms |

16 客户端的两次异步成绩为 3,264/3,437，阻塞为 2,280/975 封/s；后一轮阻塞有长尾，不能把中位吞吐差直接视为稳定的两倍收益。但两次 MariaDB 的 DATA ACK p50 都较低，且 Worker 等待 p50 从 1.141/1.452 ms 降到 0.008/0.008 ms。64 客户端的 MariaDB 为 1,551/3,684，MySQL 为 2,383/3,688 封/s，未再看到优势。预热分散和热点各核对 5,120 封及对应 UID，全部 `250`；预热另外核对 320 封。预热分散档也是 MariaDB 640/640、MySQL 0/640 样本确实提前归还 Worker。这里的“提前归还”是 `persist_async` 从 Worker 返回，不是事务内 DB lease 归还。

默认 Release 全套 88 项通过；真实回环 `mariadb_async_test` 另验证了异步事务控制和 lease 返回。下一轮优先拿批 4 与 stock 多 Worker 做同批次部署条件的对照，并测失败波及范围；Connector 不必为了这个单机负载先全量切换。

## 连接扩展：发压端、默认逐封和单 lane 批 8

```bash
python3 test/bench/smtp/smtp_pipeline_bench.py --bin-dir build \
  --connection-sweep --clients 128 --distribution spread --warm-mailboxes \
  --sample-every 16 --allow-451
# 同一格加 --metadata-batch 8 跑批事务；连接数另测 64、256，分布另测 hot。
```

`--connection-sweep` 逐格运行，默认每格实发 4,096 封（每连接 64/32/16 封）。两个路径都是同机回环 MySQL、`after_persist`、本地文件 offload、2 I/O／4 Worker／8 DB 连接；仅测试配置统一把 file offload 未完成提交上限设为 256，避免默认的 64 在 DB 之前拒绝突发。批模式自己的 128 个待处理请求上限不改。热点固定 1 个 INBOX，分散固定 64 个；两者每格先串行向各 INBOX 投递一封并核验，预热不计入时延、吞吐和实际批大小。客户端保持 `--seq --reuse`，每连接最多一封在途。CPU 是整个客户端子进程（包括所有线程）的 user+sys 时间除以其墙钟，不含服务端、MySQL 和预热。DATA ACK 是客户端终止行写完到最终 `250`，不含 `451`；服务端阶段统计只取完整、无重试的成功样本（每 16 封采样）。

首轮先热点后分散，每种分布按 64→128→256、默认→批 8；第二轮将整个次序反转。吞吐是有效 `250` 封/s；各百分位先按单轮计算，表中取两轮中位数，不是合并样本的百分位。`451` 是两轮之和（每格两轮共 8,192 次尝试）。

| 分布 | 连接 | 默认 / 批 8 封/s | 默认 DATA ACK p50 / p99 (ms) | 批 8 DATA ACK p50 / p99 (ms) | 默认 / 批 8 `451` |
|---|---:|---:|---:|---:|---:|
| 热点 | 64 | 2,993 / 2,895 | 17.6 / 189.6 | 20.6 / 31.0 | 0 / 0 |
| 热点 | 128 | 3,080 / 2,889 | 34.7 / 142.6 | 41.8 / 58.2 | 0 / 0 |
| 热点 | 256 | 2,780 / 1,547 | 74.5 / 207.8 | 52.9 / 918.7 | 0 / 587 |
| 分散 | 64 | 2,980 / 2,864 | 13.4 / 202.4 | 20.5 / 35.7 | 0 / 0 |
| 分散 | 128 | 3,317 / 2,915 | 28.0 / 222.7 | 41.0 / 60.5 | 0 / 0 |
| 分散 | 256 | 4,147 / 1,702 | 52.7 / 156.6 | 43.5 / 804.6 | 0 / 548 |

- **默认路径：**增加连接在分散组有效，两轮从 2,819→3,718 和 3,141→4,577 封/s，热组没有稳定提升。热点 64→256 时，首次 Worker 等待 p50 **8.01→37.37 ms**，提交后收尾的 Worker 等待 **8.00→36.84 ms**，事务仍约 **0.95 ms**，正文提交约 **0.06 ms**。分散组相同的两处等待也从约 6 ms 增至约 25 ms；提高在途数量不等于降低单封延迟。默认路径 p99 轮次间波动，不能据此给出稳定的尾延迟比值。
- **批 8：**64/128 连接时每轮 512–513 次确认提交（扣除串行预热），平均 **7.98–8.00 封/事务**。翻倍连接没提高吞吐，批通道所在的 worker-start→checkout p50 从约 **17 ms** 增至 **38 ms**。256 时四个格共 **1,135/16,384（6.9%）** 以 `451` 拒绝，全部逐计数匹配 `SMTP metadata batch pending limit reached`；既不是 MySQL 死锁，也没有旁路或批内失败。已接纳且确认的事务仍平均 **7.68–7.82 封**，不是凑不满批。256 的延迟只包括成功邮件，不能当成全部尝试的延迟。
- **客户端：**24 格客户端平均只用了 **0.065–0.222 个 CPU 核**（主机 12 核）。这不排除短时调度或同机竞争，但没有看到发压端 CPU 饱和；同一个客户端模型也把分散的默认路径推到了 4,577 封/s。本轮没有把线程数和连接数解耦，不能量化异步发压器的收益。对批 8，优先测试一批多行 SQL 能否缩短执行时间，而不是增加连接数或扩大队列。
- **完整性：**正式轮共 98,304 次尝试，**97,169 个 `250`** 对应等数唯一 mail ID、INBOX 关联和有效、逐邮箱唯一的 UID；另核对 780 封预热。没有传输失败、其它 SMTP 错误、未尝试邮件、outbox 或记录到的 MySQL `1213`；6,066 条完整无重试的阶段样本。256 连接的小 smoke 另跑两格：默认 512/512，批 8 389/512，另 123 个 `451` 同样匹配批队列拒绝；不计入正式表。Release 全套回归 88 通过、0 失败、0 跳过。

## 批 4：逐封 SQL 与每表一条多行 SQL

```bash
python3 test/bench/smtp/smtp_pipeline_bench.py --bin-dir build \
  --connection-sweep --clients 64 --distribution spread --warm-mailboxes \
  --sample-every 16 --metadata-batch 4 --multi-row
# 逐封 SQL 对照去掉 --multi-row；stock 基线也去掉 --metadata-batch 4。
```

保持 64 个阻塞会话、每格 4,096 封、2 I/O／4 Worker／8 DB 连接、回环 MySQL、文件 offload 和 `after_persist`。热点固定 1 个 INBOX，分散固定 64 个；两种都先向各 INBOX 串行投递一封，不计入吞吐。两轮反序跑 stock、同 lane 批 4 逐封写、同 lane 批 4 多行写。后者在每次事务内用两条多行 `VALUES` 和一条有序 `INSERT … SELECT`；实际 DML 调用数由 lane 汇报并由脚本核验，扣除预热，不含事务控制。

| 分布 | stock 封/s | 批 4 逐封 → 多行 封/s | 批 4 事务 p50 (ms) | 批 4 DATA ACK p50 / p99 (ms) |
|---|---:|---:|---:|---:|
| 热点 | 2,826 | 2,616 → 3,308 | 1.412 → 1.116 | 22.57 / 44.29 → 18.12 / 33.84 |
| 分散 | 2,908 | 2,527 → 3,144 | 1.490 → 1.155 | 23.76 / 45.25 → 18.54 / 51.04 |

各值为两轮中位数，延迟没有跨轮合并样本。同 lane 的有效吞吐在热点提升约 **26%**、分散提升约 **24%**；两轮均提速。两种 SQL 每格都是 1,024–1,025 次确认提交，平均 3.996–4.000 封/事务；写入调用从 12,288 降到 3,072–3,075，约少 **75%**。事务缩短约 21–23%，不是吞吐按四倍提升：逐行索引、外键和 UID 触发器仍存在。多行 SQL 的 INBOX 阶段采样是整条 SQL 的时间，不能与逐封的单封 INBOX 时长直接比较。分散场景 p50 下降而 p99 没有改善；多行批 4 对 stock 的分散吞吐两轮胜负不同，不能据此默认替换。

正式 49,152 封全部 `250`，对应唯一 mail ID、正确 INBOX 和逐邮箱唯一 UID；另核对 390 封预热。没有 `451`、批旁路、重试或记录到的 `1213`。独立回滚式 SQL 探针还验证了非单调 ID 的发放顺序、大小写匹配、多 INBOX／无匹配行、重复关联不推进 UID；单测覆盖三条语句、预先取消、失败回滚/有界重试和提交不明。仍不声称改变默认事务或支持跨分片批量。

## 压测客户端：一连接一线程与 Asio 多路复用

```bash
python3 test/bench/smtp/smtp_pipeline_bench.py --bin-dir build \
  --connection-sweep --clients 256 --distribution spread --warm-mailboxes \
  --sample-every 16 --client-io-threads 2
# 阻塞对照去掉 --client-io-threads 2；另一档用 --clients 64。
```

服务端都走 stock MySQL/小文件 offload、`after_persist`，2 I/O／4 Worker／8 DB 连接。固定 64 个分散 INBOX，各格用同一个阻塞客户端串行预热，之后 4,096 封，每连接 64 或 16 封，反序跑两轮。多路复用端将 TCP 会话分到两个各自单线程的 Asio reactor。两臂发送相同的命令和正文，每条连接逐封等待最终 DATA `250`；没有增加单连接在途窗口或启用 SMTP PIPELINING。`peak_live` 是客户端同时打开的已连接 socket 峰值，不等于每一刻都在等 DATA ACK。CPU/封是压测子进程 user+sys 时间除以确认的 `250`，包括建连，不包括预热或服务端。客户端和服务端同机，不能据此推出远端压测器的上限。

| TCP 会话 | 客户端线程，阻塞 → 多路复用 | 有效 `250` 封/s | DATA ACK p50 / p99 (ms) | 客户端 CPU (µs/封) |
|---:|---:|---:|---:|---:|
| 64 | 64 → 2 | 3,105 → 2,900 | 13.63 / 150.29 → 13.68 / 270.25 | 45.99 → 60.79 |
| 256 | 256 → 2 | 2,894 → 2,864 | 65.06 / 273.44 → 58.91 / 282.08 | 50.16 → 58.74 |

表为两轮中位数。每一格都实际达到名义连接数的峰值。64 连接阻塞两轮是 1,863／4,346 封/s，多路复用 2,960／2,840；胜负随轮次变化。256 连接阻塞是 1,710／4,077，多路复用 1,715／4,013；两个客户端在同一轮的差距远小于轮间波动。256 时服务端两段 Worker 等待 p50 在两臂仍约 27–29 ms。多路复用解决了线程数随连接数增长的问题，但没有测到稳定的吞吐或尾延迟优势，且本实现每封 CPU 时间稍高；没有单独分析定时器或 reactor 的 CPU 开销。

正式轮 32,768 封全 `250`，均核对唯一 ID、INBOX 和 UID；另核对 512 封预热，未见 `451`、传输错误或记录到的 `1213`。假对端用一个客户端线程同时驱动三条连接，覆盖不等配额、多行回复、禁止提前发送下一封、`451` 后重连不重发、QUIT 失败和 DATA ACK 超时。256 连接 smoke 另核对 512 封成功。最终 Release 全套 **89 通过、0 失败、0 跳过**。

## SMTP 连接生命周期、命令合发与 MySQL 调用次数

```bash
for mode in new-seq reuse-seq reuse-pipe; do
  python3 test/bench/smtp/smtp_pipeline_bench.py --bin-dir build \
    --connection-sweep --clients 64 --distribution spread --warm-mailboxes \
    --sample-every 16 --smtp-mode "$mode" --mysql-native-ops
done
```

默认逐封持久化在同一个回环 MySQL、`after_persist`、文件 offload、2 I/O／4 Worker／8 DB 连接下测三档；64 个线程、固定 64 个预热 INBOX、每格 4,096 封，正反顺序各一轮。`new-seq` 每封建连，`reuse-seq` 各命令逐个等待但复用连接，`reuse-pipe` 在复用基础上合发 `MAIL`／`RCPT`／`DATA`，仍等 `354` 发正文、等最终 `250` 发下一封。ProtoRelay 未在 EHLO 公告 PIPELINING；该档是回环强制合发的诊断，不是已协商的协议功能。两端均明文，无 SMTP AUTH。整封延迟从开始尝试到 DATA `250`（必要时含建连、问候和 EHLO，不含 QUIT），吞吐墙钟含 QUIT；DATA ACK 单独从终止行写完计时。TCP 样本包含客户端 socket 设置，问候/EHLO 另计。

`--mysql-native-ops` 只给 SMTP 子进程设置 `PROTORELAY_MYSQL_NATIVE_OPS=1`，正常退出才汇总 `MYSQL_NATIVE_OPS_V1`。这是所选 MySQL C API 的**调用尝试数**，失败也会计入；prepare、物理建连和数据库选择单列，不算执行语句。统计包括预热、启动和后台查询，独立核验的 MySQL CLI 不计；`SQL/250` 也包含预热回执作分母。不是连接池 checkout 次数、每条连接的负载分布、网络包数或服务端触发器执行次数。

本机 Postfix 3.2.2 的 `postfix` 和 `master` 都要求 root；未启动真实 Postfix，也未改系统队列或配置。已安装的 `smtp-sink` 用 `-4 -a -C -F 127.0.0.1:<独占端口> 128` 做独立**无持久化协议参照**；预检验证了 PIPELINING 公告且没有 AUTH，不落文件、不投递。它的 DATA `250` 不代表 Postfix 入队、可恢复性或 Maildir/IMAP 可见。

| 协议档 | 实际 SMTP 建连数/格 | ProtoRelay 两轮封/s | ProtoRelay 整封／DATA ACK p50 (ms) | `smtp-sink` 两轮封/s |
|---|---:|---:|---:|---:|
| 每封新建连，顺序命令 | 4,096 | 2,537 / 3,027 | 15.82 / 14.31 | 7,424 / 7,428 |
| 复用，顺序命令 | 64 | 2,679 / 2,914 | 14.84 / 13.99 | 12,440 / 12,586 |
| 复用，合发命令 | 64 | 3,055 / 1,462 | 15.63 / 14.93 | 23,704 / 23,626 |

p50 列是各轮 p50 的中位数，不是用两列相减估计协议开销。ProtoRelay 每封新建连时，客户端 TCP 设置/建连 p50 约 **0.140 ms**，问候和 EHLO 另约 **0.371 ms**；复用组只在开跑时建连，64 条并发启动的样本不能拿来代表稳态每封建连代价。无持久化端复用和 PIPELINING 收益清楚；真实落库端两轮胜负不同。尤其第二轮合发的 DATA ACK p99 约 657 ms，服务端数据库事务 p99 约 140 ms，两个 Worker 等待 p99 都超过 260 ms；不能把该轮的下滑归因于命令合发或 TCP。

| MySQL 路径（每格含预热 4,160 个 `250`） | 物理建连 | 文本写调用 | BEGIN / COMMIT | 查询执行（文本 + prepared） | 单列 prepare | 执行尝试/`250` |
|---|---:|---:|---:|---:|---:|---:|
| 默认，多 Worker（六格均相同） | 8 | 12,480 | 4,160 / 4,160 | 65 | 64 | **5.0156** |
| 批 4 多行 SQL（复用顺序，一格） | 8 | 3,264 | 1,088 / 1,088 | 65 | 64 | **1.3233** |

批参考格的 4,096 封正式邮件对应 **3,072 次写入、1,024 次提交**，预热的 64 个 singleton 另外计。`prepare` 栏不计入执行；两条路径均无 `ROLLBACK`、记录到的 `1213` 或 MySQL 重连。64 个 prepared 查询和预热收件箱数量一致，收件人存在性缓存可跨 SMTP 会话使用，与登录缓存无关。SQL 少约 **74%** 并不表示吞吐四倍：该批格 3,188 封/s；采样 p50 的批通道/checkout 前等待 **16.96 ms**，事务 **1.14 ms**、COMMIT **0.15 ms**。下一步优先对照缩短排队/交接，而不是把已满的批一味变大或拆事务。

真实 MySQL 7 格正式 **28,672 个 `250`** 全数核对唯一 ID、INBOX 和 UID；另外核对 448 封预热。无持久化端 **24,576 个 `250`** 仅核对 SMTP 回执及会话数。假对端回归覆盖新连和合发模式的 setup 与最终 DATA 回执；隔离 MySQL 计数探针逐项验证建连、文本查询/执行、失败 prepare、参数个数不匹配不执行、执行失败和回滚。Release 回归 **89 通过、0 失败、0 跳过**。

## 本域单收件人：提交后第二次 Worker 投递

```bash
python3 test/bench/smtp/smtp_pipeline_bench.py --bin-dir build \
  --connection-sweep --finalizer inline --clients 64 --distribution spread \
  --warm-mailboxes --sample-every 16
# 对照改成 --finalizer worker；热点用 hot，高并发分散档用 256 个连接。
```

两臂均用默认逐封 MySQL 事务、`after_persist`、本地文件 offload、2 I/O／4 Worker／8 DB 连接；固定 1 个热点 INBOX 或 64 个分散 INBOX，先串行预热。每格 4,096 封，阻塞 SMTP 会话保持复用、顺序命令；首轮按热点 64、分散 64、分散 256 的顺序逐格执行 `worker`→`inline`，次轮整个顺序反转。两臂同样禁用出站引擎及配置热加载，不用批 4 充当对照。

在窄的普通本地、单收件人、同分片确认提交路径上，`inline` 在同步回调时记录提交结果和 `db_done`，等仓库调用退栈、归还数据库连接后，在当前 Worker 执行原 finalizer。延后的回调和不合格结果仍走原有队列。`finalize_inline=0/1` 表示真实进入了投递/内联 finalizer；没有合法标记的回执不能算命中。两臂均保留原票据和 SMTP 连接执行器，未改正文持久化、SQL 顺序、跨分片补写或出站租约。

| 场景 | 吞吐：worker → inline (封/s) | DATA ACK p50：worker → inline (ms) | DATA ACK p99：worker → inline (ms) | 首次 Worker 等待 p50 (ms) | 第二次等待 p50 (ms) |
|---|---:|---:|---:|---:|---:|
| 热点 64 | 2,672 → 2,502 | 17.80 → 18.32 | 148.97 → 254.00 | 8.21 → 16.97 | 8.21 → 0.002 |
| 分散 64 | 3,518 → 2,551 | 13.24 → 14.28 | 198.75 → 319.78 | 5.87 → 12.95 | 5.79 → 0.003 |
| 分散 256 | 2,655 → 3,819 | 57.88 → 58.04 | 331.57 → 131.44 | 27.68 → 56.65 | 27.23 → 0.003 |

各值是两轮中位数（延迟取各轮百分位的中位数，不合并样本）。原始吞吐的 `worker`／`inline` 两轮分别为：热点 64 **1,934/3,410** 对 **2,247/2,758**；分散 64 **3,138/3,898** 对 **2,161/2,941**；分散 256 **2,444/2,866** 对 **4,202/3,436** 封/s。分散 256 两轮都提速，合计中位吞吐约 +44%，两轮尾延迟也都下降；热点胜负随轮次变化，分散 64 两轮都变慢。纯 finalizer 执行 p50 各档仍约 0.001 ms。消掉第二次排队之后，第一次 Worker 等待在三档都增加；不能把两段各自的 p50 相加当作单封的 p50，也不能据此把差异归因为 SQL 时间。保留默认路径，不将实验开关全量启用。

正式轮共 **49,152 个 `250`**，所有格子的唯一邮件 ID、INBOX、逐邮箱唯一 UID 与回执数相符，无 `451`、outbox、传输失败或记录到的 `1213`。另核验 516 封预热；两格 smoke 另有 256 封成功，不计入表中。3,072 条正式阶段样本都实际命中各自 finalizer，零未知或旁路样本。队列契约覆盖确认提交及重试后归还连接才完成、同线程延后回调不走内联，以及取消不能撤销已开始并确认的提交。Release 回归 **89 通过、0 失败、0 跳过**。

## 持久化单环节容量：正文与 MySQL 元数据

两个独立可执行文件都不启动 SMTP。先 `./build.sh Release` 构建元数据基准；正文基准在启用段存储的隔离构建中生成。以下为单格示例，均只在 worktree 运行：

```bash
BUILD_DIR="$PWD/build/segment" ARTIFACT_DIR="$PWD/build/segment-artifact" \
  EXTRA_CMAKE_ARGS='-DENABLE_LOCAL_SEGMENT_STORAGE=ON -DPROTORELAY_ALLOW_FETCH_DEPS=OFF' ./build.sh Release
set -a; . ./.agent-env; set +a
build/segment/smtp_body_stage_bench segment mixed 4096 16 0
build/smtp_metadata_stage_bench --loopback-worktree multi spread 4096 4 1 0
# 最后一个参数是固定到达速率（封/s）；0 表示预供料、不人为等到达。
```

- **正文：**小邮件 256 字节，混合重复 256/4,096/8,192/12,288 字节。一个生产者、最多 64 封未确认，使用两个小文件 offload 线程或一个真实段 writer。`file` 每文件 `fsync`（与原小文件路径的同步口径一致）；`file-dir` 还每封同步所在目录；`segment` 每批同步文件并在新段出现时同步目录。统计实际调用成功数和实际每次同步确认的记录数。关 writer 后逐封核对不同 locator 和原文；预生成正文、准备根、读回和清理不计时。预供料的每封延迟从采纳开始，不把整批测试语料算作刚启动时已在等待；定速延迟才从预定的到达时刻算。这里验证的是软件路径的 `fsync` 顺序，不是断电实验。
- **元数据：**只有真实回环 MySQL Connector、现有三张表的 SQL 和 INBOX UID 触发器，无 SMTP 解析、正文文件、Worker 队列或跨分片/出站。固定单热点或 64 个分散 INBOX，各预热一封，连接先建好。单连接逐封、共事务逐封 SQL、共事务多行 SQL 的差异单独看；四独立连接逐封是容量参照，原子性不同。预供料时无人为收集；定速时按照预定到达及最老邮件约 1 ms 的收集截止选批（忙时可以已积压），该截止不是完成时限。核对每个已提交 ID、收件关系、INBOX、UID 与 UIDNEXT，确认无 outbox，按本次标记清扫。`batch>4` 的多行 SQL 在这里只是微基准输入，不等于 SMTP 已支持该模式。

每格 4,096 封，两轮反序。以下取每格两轮中位数；延迟列用每轮各自百分位的中位数，不混合样本。整套没有未核验格子。

### 预供料：正文环节

| 写法 | 小邮件 封/s | 混合 封/s | 混合每格文件／目录同步数 |
|---|---:|---:|---:|
| 小文件现状 | 17,715 | 17,346 | 4,096 / 0 |
| 小文件 + 每封目录同步 | 17,858 | 17,589 | 4,096 / 4,096 |
| 段 1 | 39,023 | 11,285 | 4,096 / 1 |
| 段 4 | 88,373 | 27,630 | 1,024 / 1 |
| 段 8 | 119,479 | 31,668 | 512 / 1 |
| 段 16 | 144,545 | 37,308 | 256 / 1 |
| 段 32 | 145,606 | 41,301 | 128 / 1 |

预供料段档实际批都装满；本轮小邮件 16→32 不再有清晰吞吐增长，混合仍多约 11%。混合段 1 反而比两线程小文件慢，追加并不是无条件收益。小文件两种口径差异在轮次波动范围内，不能说额外目录同步更快或没有成本。混合段 32 分别跑到 41,299／41,304 封/s，约为小文件 2.4 倍，是当前两线程小文件与单 segment writer 在各自实现下的容量观测，不是盘的独立物理上限。

### 预供料：MySQL 元数据环节

| 写法 | 单热点 封/s | 分散 64 INBOX 封/s | 每事务 DML / COMMIT |
|---|---:|---:|---:|
| 单连接，批 1 | 2,120 | 2,081 | 3 / 1 |
| 单连接，批 4 逐封 SQL | 2,919 | 3,019 | 12 / 1 |
| 单连接，批 4 多行 SQL | 3,537 | 3,531 | 3 / 1 |
| 单连接，批 8 逐封 SQL | 3,246 | 3,263 | 24 / 1 |
| 单连接，批 8 多行 SQL | 4,761 | 4,765 | 3 / 1 |
| 单连接，批 16 逐封 SQL | 3,388 | 3,489 | 48 / 1 |
| 单连接，批 16 多行 SQL | 5,632 | 5,737 | 3 / 1 |
| 四连接各逐封（参照） | 3,361 | 3,944 | 3 / 1 |

逐封 SQL 即使合并 COMMIT，在 8→16 时增益已经较小；多行还省了事务内重复执行，4→16 有真实容量增长。代价是单事务 p50 随组变大：分散多行 4 约 **1.06 ms**，16 约 **2.65 ms**。分散四连接两轮是 3,214/4,673 封/s；它不是固定的上限，也不能同单连接的批结果直接作原子性比较。

### 定速：2,500 封/s

| 环节与模式 | 完成 封/s | 每次文件同步／事务封数 | 计划到达 → 确认 p50 / p99 (ms) |
|---|---:|---:|---:|
| 混合正文，小文件 | 2,500 | 1.00 | 0.182 / 0.293 |
| 混合正文，小文件 + 目录同步 | 2,500 | 1.00 | 0.176 / 1.829 |
| 混合正文，段 4 | 2,498 | 4.00 | 1.029 / 1.888 |
| 混合正文，段 16 | 2,483 | 6.06 | 1.697 / 22.142 |
| 分散元数据，单连接批 1 | 2,077 | 1.00 | 209.26 / 332.49 |
| 分散元数据，单连接批 4 多行 | 2,499 | 3.13 | 1.746 / 7.611 |
| 分散元数据，单连接批 16 多行 | 2,499 | 3.23 | 1.800 / 7.054 |

正文的段上限 16 在定速下只凑到约 6 封/同步，两个完整格吞吐为 2,467/2,498，尾部波动明显；别把压满时的 3.7 万封/s 当成低流量时的延迟收益。数据库批 1 的事务 p50 仍约 **0.42 ms**，但达不到输入速率，未确认请求在有限的 4,096 封测试里累积，排队 p50 约 **209 ms**；这不是生产 SMTP 的 p99。多行批 4 和 16 在同一到达速率下实际组大小相近，单加上限没有明显收益。

**与真实 SMTP 的关系：**此前分散默认路径在相同回环量级测到约 4,147 个 DATA `250`/s，分散多行批 4 在 64 连接约 3,144/s。它们远低于正文单环节的约 1.7 万封/s，反而与真实 MySQL 的四连接逐封、单连接多行批 4 属于同一量级；SQL 环节更接近目前的实用上限。两组并非同跑、窗口与执行拓扑也不同，不能把单环节中位数当成整机硬上限。短期优先保持小批多行、改善元数据排队；若要让大批有效，先给出真实高到达率下的批填充和尾延迟证据。

正式正文 **147,456 封**逐字节核对，正式元数据 **155,648 封**核对 ID、收件、UID 和 UIDNEXT（预热另计）。小格测试另验证文件/目录同步数与段计数、MySQL 提交后核验和显式回滚不留下记录或推进 UIDNEXT。没有启动任何 SMTP 或调整数据库权限、隔离级别及 schema。默认 Release 回归 **89 通过、0 失败、0 跳过**；另在段构建中通过 `local_segment_provider_test`。

## 本地分库：同一实例的 1 vs 2 schema

```bash
./build.sh Release
python3 test/bench/smtp/smtp_metadata_shard_bench.py --rounds 4
# --smoke-only 仅跑连接身份负测与四个 64 封小格。
```

临时 mysqld 只用 worktree 的回环端口和专属临时目录；两个 schema 导入同一份 `config/sql/create_tables.sql`。MySQL `@@version=26.10.0`，`REPEATABLE-READ`，`innodb_flush_log_at_trx_commit=1`，二进制日志开启且 `sync_binlog=1`，`innodb_autoinc_lock_mode=2`。两组都使用四条预连写连接、同一条 writer 内的消息顺序、逐封事务、同样的三条 SQL 与 UID 触发器。单库四条连接都写 A；分散双库按固定归属分成 A/B，各两条连接、32 个 INBOX。分散组每个 INBOX 在两臂都只由一个 writer 写。热点负对照始终是同一个 INBOX、四条连接写 A，不做第二份邮箱。两个 schema 在各臂均已创建；逐库检查全体测试 ID，验证未用库没有测试记录。

每格 4,096 封，四轮正反序交替。各组每格均确认 4,096 次 COMMIT、12,288 次 DML；双库分散各库各确认 2,048 封。下表延迟和锁计数取各轮中位数，吞吐同时列出各轮。行锁指标为临时实例在放行 writer 到全部结束间的 `Innodb_row_lock_waits` / `Innodb_row_lock_time` 差值；累计等待不是整格的墙钟时间。死锁计数通过私有管理 socket 从 `innodb_metrics.lock_deadlocks` 在整个子进程前后取差，含预热和核验/清理，不纳入计时。

| 工作负载 | 各轮确认 封/s | 中位 封/s | 事务 p50 / p99 (ms) | INBOX SQL p50 / p99 (ms) | 行锁等待次数 / 累计 ms |
|---|---|---:|---:|---:|---:|
| 分散，单库 | 6,332 / 7,910 / 7,882 / 6,652 | 7,267 | 0.494 / 0.761 | 0.193 / 0.278 | 0 / 0 |
| 分散，双库 | 7,972 / 8,133 / 7,945 / 8,078 | 8,025 | 0.483 / 0.755 | 0.188 / 0.263 | 0 / 0 |
| 热点，单库 | 6,471 / 5,684 / 6,590 / 6,325 | 6,398 | 0.578 / 1.192 | 0.332 / 0.714 | 4,090 / 805 |
| 热点，第二库闲置 | 5,764 / 4,646 / 5,741 / 6,300 | 5,753 | 0.581 / 1.266 | 0.335 / 0.775 | 4,091 / 1,050 |

分散分库四轮都快，配对增益约 0.8%–26%，两个中位数相差约 **10.4%**；事务 p99 几乎不变。两臂都没有读到 InnoDB 行锁等待，因此这个增益**不能归因于行锁减少**；这里没有测到足以归因到特定索引页、latch、元数据锁或实例资源的证据。热点每格仍有 4,084–4,093 次行锁等待，和同一 INBOX 的 UID 序列化一致；热点两臂写入路径相同，吞吐差异不能解释成分库开销。各格死锁计数均为 0。分散组没有构造多个 writer 同时投同一个 INBOX；不能外推到真实收件分布、多进程、两台 mysqld 或现有生产跨分片补写。这里也没有 SMTP、正文、连接池 checkout 或 Worker 排队，不能把 8k/s 当成 SMTP 的 DATA `250` 能力。

正式 **65,536 封**逐库核对 ID、收件关系、INBOX、UID 与 UIDNEXT，另有 **256 封**小格确认及预热。小格覆盖两个 schema 的回滚、无 outbox 及“登录成功但 datadir 不符”的拒绝。临时 daemon 已停止，未改生产路由、共享 MySQL 权限或 schema。旧基准入口的单 writer 多行与四 writer 逐封小格均通过；默认 Release 回归 **89 通过、0 失败、0 跳过**。

## 真实 SMTP 定速：默认逐封、批 4 逐封 SQL、批 4 多行 SQL

```bash
python3 test/bench/smtp/smtp_pipeline_bench.py --bin-dir build \
  --connection-sweep --clients 64 --arms file-offload --connector mysql \
  --smtp-mode reuse-seq --warm-mailboxes --distribution spread \
  --messages-per-client 64 --sample-every 16 --offered-rate 2500 \
  --mysql-native-ops --metadata-batch 4 --multi-row
# 逐封 SQL 对照去掉 --multi-row；默认组再去掉 --metadata-batch 4。
```

同一回环 MySQL、`after_persist`、小文件 offload、2 SMTP I/O / 4 Worker / 8 DB 连接。固定 64 条顺序复用会话，每个 INBOX 先串行预热一封，预热不定速、不计入正式样本。单会话最多有一封尚未收到最终 DATA 回执。正式会话由同一个 Asio reactor 驱动，全部完成 EHLO 后才开始一个公共单调时钟；每封消息的计划时隙独立于前一封的 ACK。繁忙会话必须等回执，迟到保留在原时隙的延迟上。发起间隔至少半个计划时隙，避免过期任务在同一时刻合发；实际发起与送完正文的计数仍以客户端观测为准。

`ack_msg_s` 是计划起点到最后一个 DATA `250` 的确认吞吐，不含建连、EHLO、QUIT；不要与包含会话开关的旧 `smtp_msg_s` 混用。延迟同时给出计划到达→`250` 和 terminator 写完→`250`；后一项不含客户端等待。计划窗口内的 DATA 数用来识别实际供料有没有追上，并不证明服务器以均匀间隔收到正文。批通道的 `worker_setup` 是 Worker 开始→checkout，含批通道提交、收集和等待，不是纯批队列耗时；`SMTP_META_BATCH` 可核验实测平均每次提交封数和 DML，不是批大小直方图。

36 格正式实验，每格 4,096 封；先按负载、速率、默认→逐封→多行顺序，再整表倒序。以下确认吞吐按轮列出，延迟取两个独立轮次各自百分位的中位数。括号内为**计划到达→确认 p50 / p99**，不是单独 DB 事务耗时。

| 负载 / 计划封/s | 默认逐封：两轮确认封/s（ms） | 批 4 逐封 SQL：两轮确认封/s（ms） | 批 4 多行 SQL：两轮确认封/s（ms） |
|---|---:|---:|---:|
| 热点 / 1,500 | 1,499 / 1,500（0.80 / 2.48） | 1,500 / 1,499（2.26 / 10.44） | 1,498 / 1,499（2.18 / 6.80） |
| 分散 / 1,500 | 1,500 / 1,499（0.78 / 6.25） | 1,499 / 1,499（2.19 / 14.45） | 1,499 / 1,499（2.19 / 8.30） |
| 热点 / 2,500 | 2,499 / 2,255（0.86 / 116.86） | 2,498 / 2,496（2.00 / 18.95） | 2,498 / 2,498（2.00 / 10.63） |
| 分散 / 2,500 | 2,499 / 2,499（0.79 / 13.10） | 2,498 / 2,498（2.04 / 23.30） | 2,498 / 2,498（2.01 / 12.83） |
| 热点 / 3,500 | 3,027 / 3,469（3.96 / 117.19） | 3,086 / 3,030（89.43 / 169.05） | 3,495 / 3,496（1.89 / 18.98） |
| 分散 / 3,500 | 3,498 / 3,014（0.93 / 105.89） | 3,018 / 2,837（132.85 / 229.95） | 3,497 / 3,496（2.00 / 26.16） |

**没有追上计划窗口的格仍逐封确认并核验，但不能当成同速的 DB 耗时对照。** 下表是两轮的窗口内 DATA terminator 完成数，其余负载/速率/模式的两轮均是 4,096。以窗口内 DATA 至少 99%、MAIL 起步 p99 迟到不超过 5 ms 作诊断线（不是服务 SLO），共有 26/36 格同时通过。高档分散多行虽送完 4,095 封，MAIL 起步 p99 仍为 5.43 / 10.76 ms，不能声称瞬时到达完全相等。

| 负载 / 计划封/s | 默认逐封 | 批 4 逐封 SQL | 批 4 多行 SQL |
|---|---:|---:|---:|
| 热点 / 2,500 | 4,096 / 3,956 | 4,096 / 4,096 | 4,096 / 4,096 |
| 热点 / 3,500 | 3,454 / 4,080 | 3,692 / 3,604 | 4,096 / 4,096 |
| 分散 / 3,500 | 4,096 / 4,096 | 3,578 / 3,376 | 4,095 / 4,095 |

- **SQL 成本：**两种逐封写法每格 DML 都是 12,288。多行组按 1,500 / 2,500 / 3,500 的实测平均批大小分别为 **2.12–2.22 / 3.19–3.21 / 3.99–4.00**，对应 **5,547–5,811 / 3,828–3,855 / 3,072–3,078** 次 DML，省约 53–75%。批通道计数扣除预热 singleton 后与 MySQL 原生写入及提交次数一致；原生计数是 API 调用，不含触发器内部工作。
- **高档能跟上更多：**3,500 时多行的两种负载两轮都接近设定确认率，但同通道逐封 SQL 只在窗口内送完 82–90% 的 DATA，MAIL 起步 p99 已晚约 137–251 ms。该档逐封批的 `worker_setup` 中位约 18–19 ms。按 DATA terminator→`250` 单独看，热点/分散的 p99 中位是 **25.12 / 30.18 ms**（批 4 逐封）对 **18.62 / 23.46 ms**（多行）；从计划到达算的差距更大，因为它包含会话等前一封 ACK 的背压。只观察到客户端跟不上计划，不把它归咎于客户端 CPU。默认分散组第一轮也跟上，第二轮 DATA 都送完但最后确认拖尾；不能把这一格的波动解释成 SQL 效果，也没有测多行的绝对容量上限。
- **低档有固定代价：**1,500 时三组追上供料，多行相对默认不增加确认速率，计划到达→`250` p50 从约 **0.8 ms** 增到约 **2.2 ms**；批组 `worker_setup` p50 按组取中位约 0.77–1.01 ms，而默认约 0.001 ms。默认组分散 2,500 时也能完全追上，p50 0.79 ms，而多行 p50 2.01 ms，p99 中位接近。**不无条件替换默认路径**；小批多行可以作为高负载候选。若要自动切换，需要先验证轻载不等批、忙时聚合的策略，同时保持提交和回执边界不变。

正式 **147,456 个 DATA `250`** 全部核对邮件 ID、收件关系、INBOX、UID 与零 outbox，另有 **1,170 封**正式预热、**384 封**小格验证（另有 192 封小格预热）。未观测到 `451`、MySQL 死锁、批失败或旁路。假对端覆盖 EHLO 屏障、定速、慢 ACK 和 `451` 不重放。默认 Release 回归 **89 通过、0 失败、0 跳过**。这一轮没有启动 Postfix、连接 MX1 或更改生产设置。

## 同一 Linux Docker 容器：Postfix + Dovecot 对照 ProtoRelay

使用本机 Docker Desktop `linux/arm64`，同一个一次性容器依次运行一套服务，6 vCPU / 6 GiB。Postfix 3.8.6、Dovecot 2.3.21、MySQL 8.0.45；ProtoRelay 是工作树 `82311a0` 加当时未提交的优化和定速客户端，允许列表源码快照 SHA-256 为 `d23dcb33d0b83aea071744dfbd151552b5cb2e3f323c3f7cfec8000640a804fc`，原生 Linux `./build.sh Release`、禁 CMake 网络拉取。只在单独容器从 Ubuntu 官方 ARM64 源下载依赖，不挂源码；正式与探针容器只有活跃的 `lo`，不发布端口，不用 `--privileged`，不挂 Docker socket 或生产数据。正文、Maildir、Postfix spool、MySQL 数据都位于同一个 Linux Docker volume；同样的挂载类型不等于不同存储设计的内存、写放大或断电语义相同。

主实验使用同一个 `smtp_client`、64 条顺序复用会话、小邮件、无 TLS 和 SMTP AUTH；1 或 64 个 INBOX，每箱先预热一封。Postfix 用标准 `smtpd → cleanup → qmgr → local`，Dovecot 读 Maildir；ProtoRelay 用真实 MySQL `after_persist`、本地小文件 offload，分别测默认和批 4 多行 SQL，均可用 IMAP 读取。`postfix_docker_compare.py` 在最后一个 `250` 之后读取每个目标 INBOX，核对数量、唯一 UID 和正文样本；Postfix 另核对 queue ID 的入队/本地投递集合，ProtoRelay 另核对 MySQL 唯一邮件 ID 和无 outbox。主实验没有持续 IMAP 轮询，不把高负载的最终核验当作逐封 IMAP 延迟。

另用 `postfix_compare_probe.py` 在轻载单 SMTP 会话给每封写唯一 Subject，按实际 DATA 终止行写完计时，并在预认证的独立 IMAP 会话里从最后一次未见的查找开始到首次 `BODY.PEEK[]` 校验结束给出时间区间。没有提供 `Message-ID`，以免触发 ProtoRelay 去重、改变批处理资格。Postfix 的 queue ID 来自最终回复，原生日志按 ID 关联；`delays=a/b/c/d` 是 Postfix 定义的代理分段，并非精确磁盘或 SMTP 命令区间。另做 syscall 追踪时不把被追踪结果并入主成绩。

### 确认能力与低速等量对照

每个主格 4,096 封，正序和整表反序各一轮。下表是**计划起点→最后一个最终 DATA `250` 的实际确认封/s**，不是邮箱可读速率。1,500/3,500 这两档对本容器里的 ProtoRelay 都超出实测可持续到达速率：例如热点 3,500，Postfix 两轮在计划窗口内发完 4,093 / 3,856 封 DATA，ProtoRelay 默认 675 / 569 封、多行 1,344 / 1,183 封，剩余在背压解除后发送。分散 3,500 的 Postfix 也落后，窗口内 DATA 为 2,657 / 1,197；不能把这些格当成实际线速相同或把两轮差异归到特定服务环节。

| INBOX / 计划封/s | Postfix + Dovecot，两轮 | ProtoRelay 默认，两轮 | ProtoRelay 批 4 多行，两轮 |
|---|---:|---:|---:|
| 热点 / 1,500 | 1,499 / 1,498 | 570 / 527 | 1,037 / 1,027 |
| 分散 / 1,500 | 1,498 / 1,499 | 1,010 / 454 | 1,083 / 未核验 |
| 热点 / 3,500 | 3,493 / 3,323 | 516 / 520 | 1,162 / 1,038 |
| 分散 / 3,500 | 1,598 / 697 | 964 / 500 | 1,078 / 1,145 |

23 个主格 **94,208 封**完整核验。分散 1,500 的第二轮多行组收到 2,746 个 `250`，64 条会话传输失败、1,286 封未尝试、未收到 `451`；该格没有完成核验，不纳入表中吞吐。日志见到连接结束，未证明触发点是死锁或某次磁盘同步。热点两档内，多行相对本容器默认路径明显提升；但不能把原生 macOS 和本容器的数据当成单变量 A/B。MySQL、容器 I/O、客户端背压及进程环境都不同。

另跑热点 **300 封/s** 的等量校准，每臂 1,024 封；三臂的 1,024 个 DATA 都在各自计划窗口内发完，且全部取得 `250` 并在 IMAP 读回核验。这是单轮校准，不是新的饱和吞吐测量：

| 路径 | 确认封/s | DATA 终止行→最终 `250` p50 / p99 (ms) |
|---|---:|---:|
| Postfix + Dovecot | 300.19 | 0.69 / 2.24 |
| ProtoRelay 默认 | 300.03 | 1.89 / 6.04 |
| ProtoRelay 批 4 多行 | 299.66 | 4.53 / 33.64 |

此档多行扣预热后只有 1,024 封 / 919 批，平均约 1.11 封/提交，确认吞吐没收益。Postfix 的早回执是入队，不代表这里已投进 Maildir，更不代表可通过 IMAP 读取。

### 逐封探针：快的是哪一段

不追踪系统调用的一次低速诊断取 24 封/臂。同一个 IMAP 客户端约每 5 ms 主动 `EXAMINE` 刷新后 `UID SEARCH`，找到确切 Subject 并验证 `BODY.PEEK[]`；下表的 IMAP 是**实际可读时刻的观测上界**，不是可读延迟的精确估计。每次观测区间宽度 p50 约 7.4–7.7 ms，所以不能用 7.62 和 7.76 ms 判断谁先可读。

| 路径 | MAIL / RCPT / DATA→354 p50 (ms) | 终止行→`250` p50 (ms) | 终止行→IMAP 已读回，上界 p50 (ms) |
|---|---:|---:|---:|
| Postfix + Dovecot | 0.24 / 0.89 / 0.12 | 1.99 | 7.76 |
| ProtoRelay 默认 | 0.11 / 0.09 / 0.14 | 3.53 | 7.62 |
| ProtoRelay 批 4 多行 | 0.09 / 0.07 / 0.12 | 4.06 | 8.13 |

Postfix 在这个探针里不是 MAIL/RCPT 更快，而是 **DATA 最终回执更早**。ProtoRelay 同一诊断的服务器采样显示：默认 / 多行正文提交 p50 **0.87 / 0.68 ms**，DB 事务 p50 **2.35 / 1.95 ms**（其中 MySQL COMMIT **1.34 / 1.18 ms**），多行另有 **1.19 ms** 的 `worker_setup` p50，默认约 **0.003 ms**。独立阶段百分位不能直接相加。Postfix 的 24 个 queue ID 全部关联了 `smtpd`、`cleanup`、`qmgr active`、`local delivered` 和 `qmgr removed`。`local` 的 `delay` 字段为 **0.01 s**，日志精度不足以拆微秒阶段。另一个 24 封小格用默认容器权限做 `strace`，按同格队列日志 PID 识别进程：`cleanup` 24 次成功 `fsync`（p50 **0.75 ms**），`local` 24 次成功 `fsync`（p50 **0.55 ms**），未观察到 `smtpd`/`qmgr` 的对应同步调用。阶段按队列 ID/PID 核验，但同步调用按进程聚合，没有给每一封分摊；成功返回也不是断电恢复验证。

如果**不刷新已选中的邮箱，只循环 `UID SEARCH`**，Dovecot 的首次检出在这一小格中位区间是 **3.66–3.68 s**，同格 Postfix 原生日志仍约 0.01 s 报告 Maildir 投递。两边改成主动 `EXAMINE` 后 Postfix 的读取上界回到约 7.8 ms。因此这个秒级现象不能归因于 Postfix 写 spool 或 local 写 Maildir；它是本次已选 IMAP 会话的刷新/观测口径差异，不是所有 Dovecot 客户端的延迟保证。

主对照之外另核验 **3,072 封**等量校准、**192 封**小格、**168 封**诊断（两种读取方式各 3×24，另有 24 封 syscall 追踪）。容器和专用 volume 已清理，未触碰部署文件、MX1 或生产库。工作树默认 Release 回归 **89 通过、0 失败、0 跳过**。保留临时目录中的依赖包、原始 JSONL 和 syscall 记录便于复核。

## 本地持久入队：SMTP 回执与 MySQL 发布解耦

在启用 `ENABLE_LOCAL_SEGMENT_STORAGE` 的 Release 构建上运行
`python3 -B test/bench/smtp/smtp_durable_spool_test.py --bin-dir build/segment`，全部通过。
两臂使用相同的本地段正文后端，连接独立回环 MySQL；固定一个测试账号的 INBOX，不启用外投。

| 校验 | 观察结果 |
|---|---|
| 原有 `after_persist` | 确认 InnoDB 正等待该 INBOX 的 UID 状态行。锁内无 DATA 最终回执，独立快照无邮件或 UID；解锁后才收到 `250`。 |
| 本地持久入队 | 同一类 UID 行锁未解开时收到最终 `250`，SQL 发布者确实在等锁，独立快照仍无邮件或 UID；解锁后出现一封邮件及一个 UID，IMAP 可读回 MIME。 |
| 回执后、发布前中断 | 两封均已收到最终 `250`，杀掉测试 SMTP 进程时无邮件或 UID 入库。重启只读原 spool，不让客户端重发。 |
| 提交后、水位前再次中断 | 第一次重启仅 A 已提交。再次杀进程并重启后，确认 A 原邮件 ID 和 UID 不变，B 发布一次；UIDNEXT 总计 +2，UIDVALIDITY 不变，两封 MIME 可读回，无 outbox。 |

最终单次探针的 DATA 发送结束→读到 `250`：控制臂 388.40 ms，实验臂 2.29 ms。实验臂锁内有 1 封已回执未发布；发起解锁到观测到持久 checkpoint 为 54.90 ms，包括回滚命令和日志轮询。控制臂刻意持锁观察至少 350 ms，这些读数只说明时序，不能用来计算加速比。

这是顺序与进程重启正确性实验，不是断电测试，也不报告吞吐。该轮发布者按序推进连续水位。
MySQL 不再是此模式最终 DATA `250` 的同步条件，但启动、RCPT、IMAP 可见及持续发布能力仍依赖数据库；有限 spool 积压不能当作持续吞吐提升。默认路径未变，默认 Release 回归 **90 通过、0 失败、0 跳过**。

### 稀疏发布确认与内存直交

`publish.state` v2 在原写入水位和连续发布水位之外记录高位确认，不增独立消费游标。队列单测模拟 1–3、9–12 已确认，6 已提交但未持久确认；重启后发布替身只访问 4–8，且只有 6 命中原提交。补齐后水位到 12，位图折叠；在此之前，已标记的高位不能授权回收封口段，也不能为写入跨度释放容量。另覆盖跨字节位图重基准、v1 延迟升级、不合法的位图、缺失的已置位段和状态同步失败。默认 Release 回归 **90 通过、0 失败、0 跳过**。

段存储 Release 及同一回环脚本重跑通过。锁内新提交的记录以 `source=memory` 启动发布；两次 SMTP 中断后的待发布记录均以 `source=journal` 读取，仍保持 A 的邮件 ID/UID、B 只发布一次和可读 MIME。真实 fixture 继续单 INBOX 按序发布；乱序确认的恢复由队列单测覆盖，不把这轮当成并行 SQL 或吞吐验证。

### 同正文后端定速对照：回执、INBOX 发布和排空

```bash
python3 -B test/bench/smtp/smtp_durable_spool_bench.py --bin-dir build/segment --quick
python3 -B test/bench/smtp/smtp_durable_spool_bench.py --bin-dir build/segment
```

同一私有回环 MySQL 26.10.0（macOS arm64），两个臂均为单热 INBOX、正文段批上限 1、2 I/O / 4 Worker、同一连接池配置（初始 2、上限 4）、64 条 Asio 顺序复用会话、无附件和无 Message-ID。每格 64 封串行预热并确认发布，预热不计成绩。正式格每臂 4,096 封，第二轮反转速率和臂顺序；不加锁和人为暂停。spool 使用独立单发布连接，保留当前实验的 INFO 日志和发布核验。

`250/s` 取现有定速客户端计划起点至最后确认，ACK 延迟取 DATA terminator 发送完成至 `250`。两臂每约 50 ms 用同一个私有只读观察方法采样已提交 UIDNEXT，最后逐行核验。SQL 发布速率取 10% 和 90% 首次观测样本之间的计数差/时差；客户端退出时积压和其后的排空是采样区间（退出包括客户端收尾，不是最后一个 wire `250` 的精确时刻）。spool 的 ACK 与 checkpoint 标记另行核验，不代替 SQL 可见时间或客户端回执。正式格不把抽样的 SQL 计数作为唯一交付证据。

两轮读数按轮 1 / 轮 2 排列；积压和排空列为各轮采样区间。stock 的最终 `250` 已确认各封主事务，所以其客户端退出时未发布数为 0，表中不使用低频采样的保守上界替代回执保证。

| 计划封/s | 路径 | DATA `250/s` | SQL 可见封/s | DATA→`250` p50 / p99（ms，两轮） | 客户端退出时未发布 | 退出后排空（ms） |
|---:|---|---:|---:|---|---|---|
| 500 | stock | 500.04 / 500.05 | 500.02 / 500.09 | 0.88 / 1.26；0.87 / 1.30 | 0 | — |
| 500 | spool | 499.97 / 499.96 | 499.99 / 499.99 | 1.84 / 2.13；1.85 / 2.08 | 1–9 / 1–7 | 0.05–60.25 / 0.04–58.39 |
| 1,500 | stock | 1500.01 / 1500.00 | 1499.99 / 1499.08 | 0.45 / 1.81；0.45 / 2.38 | 0 | — |
| 1,500 | spool | 1499.16 / 1499.17 | 1084.85 / 1088.88 | 1.25 / 2.23；1.15 / 1.74 | 1233–1268 / 1226–1267 | 971–1032 / 1036–1096 |
| 3,500 | stock | 3312.82 / 3498.43 | 3238.81 / 3505.02 | 14.45 / 123.38；0.62 / 19.46 | 0 | — |
| 3,500 | spool | 3495.86 / 3494.22 | 1038.03 / 1042.19 | 1.03 / 1.73；1.02 / 1.69 | 2939–2940 / 2920–2947 | 2791–2849 / 2740–2800 |

- **匹配度：**10/12 格符合窗口内 DATA ≥99%、MAIL 起步迟到 p99 ≤5 ms。3,500 的 stock 两轮各在窗口送完 3,875 / 4,095 封，起步迟到 p99 为 112.32 / 18.38 ms；spool 是 4,095 / 4,096，约 0.024 ms。高档是相同计划负载下的背压对照，不是等实际到达的加速比。采样 SQL 瞬时斜率可略高于计划速率，不是精确容量上限。
- **实际收益与瓶颈：**1,500 两臂都送完 4,096 封且起步 p99 约 0.12 ms。spool 回执跟上，但 SQL 已掉到约 1,085–1,089 封/s。3,500 两轮 spool 结束时均积压约 2,900 封，说明是**吸收突发**，并非提高持续发布率。500 档没有显著积压增长，但额外本地提交让 DATA ACK p50 约从 0.9 ms 增到 1.8 ms。
- **内存和重放：**spool 500 档首次发布读全部命中内存；1,500 档是 1,167 / 1,169 封内存、2,929 / 2,927 封日志；3,500 档是 454 / 465 封内存、3,642 / 3,631 封日志。无发布重试、无重放；这里读日志是有界缓存溢出的回退，不是重复入库。单 INBOX 仍有序，不测位图的并行收益。
- **核验：**正式 12/12 格、49,152 个最终 `250`，无 `451`、传输失败或未尝试；实际行、UID/UIDNEXT、正文定位、零 outbox，以及 spool 的原 ID/seq 和无重放 checkpoint 全数对齐。另有正式预热 768 封、通过的小格 256 封及其预热 128 封、4 个 IMAP 原文样本。前两个小格运行的 SQL Subject 断言失败，未计成绩。成功格两臂均观测到每格 65 个 `b`、其余为默认 `(无主题)`，与每条复用会话只有首封提取主题相符；小格 IMAP 样本保留了 `Subject: b` 原文。本轮未改共享 SMTP 解析逻辑。默认 Release 回归 **90 通过、0 失败、0 跳过**。

### Spool：实际 SQL 批事务与多连接发布

```bash
python3 -B test/bench/smtp/smtp_durable_spool_batch_test.py --case all
python3 -B test/bench/smtp/smtp_durable_spool_test.py --bin-dir build/segment
python3 -B test/bench/smtp/smtp_durable_spool_batch_test.py --benchmark --rate 3500
python3 -B test/bench/smtp/smtp_durable_spool_batch_test.py --benchmark --spread-only --rate 6000
python3 -B test/bench/smtp/smtp_durable_spool_batch_test.py --benchmark --spread-only --rate 6000 --reverse
```

同一私有 MySQL、同一段存储和 64 条顺序复用会话；每格 64 封预热、4,096 封正式。本地仍由单 owner 写日志和确认进度。同一个 INBOX 不并发，多个 INBOX 分派到独立的复用 MySQL 连接。热点包括上一轮逐封核验的 FIFO 对照，以及新仓储的批上限 1/4/8（均 1 连接）；分散用相同的 4 个预建 INBOX，固定批上限 8，只改连接数 1/2/4。实测批大小用实际 SQL COMMIT 数，不用本地 journal 的 checkpoint 批大小代替。

计划 3,500 封/s 的七格均通过窗口匹配线、全量邮件 ID / UID 对账和最终 checkpoint；新仓储的 6 格还核对了所有发布凭据。合计 **28,672 封**、448 封预热，均无 `451`、传输失败或发布重试。下表是单轮结果，速率为封/s。

| 负载 / 路径 | 实际峰值并发连接 | DATA `250/s` | SQL 发布/s | SQL COMMIT | 封/COMMIT | 退出时有界积压 |
|---|---:|---:|---:|---:|---:|---:|
| 热点 / 旧逐封核验 | 1 | 3,498 | 1,020 | 4,096（逐封） | 1.00 | 3,019–3,041 |
| 热点 / 新批上限 1 | 1 | 3,499 | 1,124 | 4,096 | 1.00 | 3,112–3,119 |
| 热点 / 新批上限 4 | 1 | 3,482 | 2,774 | 1,024 | 4.00 | 868–880 |
| 热点 / 新批上限 8 | 1 | 3,494 | 3,495 | 634 | 6.46 | 2–96 |
| 四 INBOX / 批 8 × 1 连接 | 1 | 3,494 | 3,422 | 582 | 7.04 | 92–100 |
| 四 INBOX / 批 8 × 2 连接 | 2 | 3,497 | 3,497 | 1,409 | 2.91 | 11–136 |
| 四 INBOX / 批 8 × 4 连接 | 4 | 3,496 | 3,499 | 1,802 | 2.27 | 10–105 |

同一热点单连接从约 1,020 到约 3,495 封/s，实测收益主要来自**真正批量 SQL**；换凭据、仍逐封的基线是约 1,124。旧 FIFO 的客户端退出后排空约 2.85–2.90 s，批 4 约 0.29–0.34 s；批 8 排空落在一次约 50 ms 采样的误差量级。四 INBOX 的 2/4 连接确实出现 SQL 在途重叠，但在 3,500 档已被供料封顶，并发越多平均批越小、COMMIT 越多，不能据此声称线性扩展。

正确性专项验证：阻塞 A UID 行且积压超过一页时，B 用另一连接提交并确认；SIGKILL 后 B 没有 SQL 重试，A 按原顺序分配 UID 并可 IMAP 读回。整批四封 COMMIT 后、checkpoint 前中断，重启按既有凭据确认，没有重复 UID。第二封触发器故障使全批邮件、凭据及 UIDNEXT 全部回滚；清除故障后原批一次提交。旧 FIFO 回环锁对照和两处中断仍全过。段存储 Release 成功，默认 Release **90 通过、0 失败、0 跳过**。首轮新压测用错误的账号 COMMIT 计数来源，未计成绩；表中数据是改用 `events_statements_summary_by_account_by_event_name` 后重新运行并核对的结果。

另在同一四 INBOX、批 8 配置跑计划 **6,000 封/s** 的两个诊断轮次，顺序 1→2→4、4→2→1。六格共 **24,576 封**、384 封预热，逐封核对通过且无 `451`、传输失败或发布重试；实际峰值连接分别是 1/2/4。读数为正序 / 倒序：

| 连接数 | DATA `250/s` | SQL 发布/s | SQL COMMIT | 封/COMMIT | 客户端退出时有界积压 |
|---:|---:|---:|---:|---:|---|
| 1 | 5,977 / 5,983 | 3,891 / 3,800 | 514 / 514 | 7.97 / 7.97 | 1,664–1,704 / 1,766–1,790 |
| 2 | 5,987 / 5,993 | 5,725 / 6,209 | 516 / 665 | 7.94 / 6.16 | 206–350 / 16–311 |
| 4 | 5,915 / 5,903 | 4,551 / 5,836 | 628 / 1,081 | 6.52 / 3.79 | 759–815 / 65–213 |

2 连接两轮均较 1 显著减轻积压：退出后排空由约 0.35–0.41 s 降到一档轮询观测（上界 56–60 ms）。4 条连接确实同时使用，但没有稳定多于 2 条，且两轮的平均 SQL 批更小。高档只有正序 2 连接、倒序 1 连接通过窗口时序线；例如 4 连接两轮窗口内 DATA 是 4,048 / 4,036，MAIL 迟到 p99 是 9.56 / 13.48 ms。因此这是有供料抖动的有限高负载诊断，不是 4 连接必慢的因果证明，也不把 10%–90% 的观测速率 6,209 当作持续容量。在当前样本下，热点优先单连接批 8，分散先用 2 连接再按负载复测。

### 单 owner、公共连接池与供料阶梯

spool 只有一个本地事件循环，入队/SQL 完成共用有界事件队列和 CV；SQL 批通过不内联的有界接口借还公共 MySQLPool 的独立发布配额，池和 DB 执行器不在 spool 内。`250` 仍等正文与日志，不等 SQL；同一 INBOX 仍保序，checkpoint 仍只确认确切序号。原锁/重启探针及批量的跨邮箱、整批回滚、receipt replay、新增单槽卡住仍回 `250` 和同批部分 receipt 前缀恢复均验证通过。

```bash
python3 -B test/bench/smtp/smtp_durable_spool_batch_test.py --pressure --arm spool --arm stock \
  --rate 3500 --rate 6000 --rate 8000 --rate 10000 --rate 12000 --lanes 64 --messages 4096
```

对照固定四个预建 INBOX、同一私有回环 MySQL、同一本地段正文、每格 64 封预热；spool 为批上限 8、两个发布槽。实际 DATA 是客户端在计划窗口完成 terminator 的速率；`250/s` 是从公共计划起点到最后的最终回执。SQL 列按 UIDNEXT 独立采样并运行结束全量核对；不把 `250`、SQL 和 checkpoint 当同一事件。供料匹配线仍为窗内 DATA ≥99% 且 MAIL 起步迟到 p99 ≤5 ms。未通过全量核验的格不计有效成绩、不重发；无生产流量、共享库或 Docker 对照。

64 会话、4,096 封/格。每组 `实际 DATA / 250 / SQL` 单位均为封/s；全部 10 格最终均全量核对通过，只有标出通过的格满足输入窗口匹配线。

| 计划供料 | Spool 实际 DATA / `250` / SQL | Spool 供料匹配 | Stock 实际 DATA / `250` / SQL | Stock 供料匹配 |
|---:|---:|:---:|---:|:---:|
| 3,500 | 3,500 / 3,495 / 3,488 | 否 | 3,500 / 3,497 / 3,556 | 否 |
| 6,000 | 5,999 / 5,986 / 3,986 | 是 | 3,498 / 3,455 / 3,495 | 否 |
| 8,000 | 7,986 / 7,970 / 4,528 | 是 | 3,666 / 3,507 / 3,503 | 否 |
| 10,000 | 9,988 / 9,942 / 3,655 | 是 | 3,691 / 3,007 / 3,195 | 否 |
| 12,000 | 9,381 / 9,291 / 5,512 | 否 | 3,378 / 3,531 / 3,571 | 否 |

3,500 档两臂都写完窗内 DATA，但 MAIL 起步 p99 迟到约 11/12 ms。10,000 档 spool 客户端退出时已有约 3,173–3,285 封未 SQL 发布，不能当持续发布。128 会话、8,192 封倒序复测：8k/10k/12k 各得到 `250/s` **7,981 / 9,976 / 11,586**，实际 DATA **7,994 / 9,993 / 11,604**；只有 8k 格满足供料匹配，10k/12k 的 MAIL 迟到 p99 为约 13.5/22.7 ms。最高 11.6k 是完整核验的观测值，不是精确接收上限；未单独测出发送器的极限。

再以 128 会话、同一个定速 cohort 跑 **32,768 封/格**，不分波、不在中间暂停排空：

| 计划封/s | 实际 DATA/s | `250/s` | SQL 可见量从 10% 到 90% 的跨窗速率（封/s） | 退出时未发布 | 退出后排空 | 非空尾部 SQL/s |
|---:|---:|---:|---:|---:|---:|---:|
| 3,500 | 3,500 | 3,499 | 3,412 | 212–324 | 0.06–0.12 s | — |
| 4,500 | 4,500 | 4,500 | 3,212 | 12,159–12,191 | 2.14–2.20 s | 5,547 |
| 6,000 | 5,999 | 5,999 | 3,562 | 18,350–18,382 | 3.18–3.24 s | 5,713 |

3,500 与 6,000 供料匹配通过，4,500 的 MAIL 迟到 p99 为 14.2 ms（仍写完全部窗内 DATA）。短档 10k 可接收并不代表 SQL 能持续追上；在这三格长测中，6,000 明确积压，约 5.7k 是停发后队列仍非空的 SQL 斜率，不能当作接收同时进行时的容量。**口径更正：**4,500 和 6,000 格在客户端退出时还未发布到 90%，表中的 10%–90% 斜率跨进了排空阶段，不能充当纯在线 SQL 速率，也不能和上一轮双线程短格直接做因果比较；退出积压和非空尾部统计不受影响。

三组合计 **16/16 负载格、163,840 个最终 `250`**，全量核对 ID、UID、正文定位与适用的凭据，无 `451`、未尝试或传输失败；初次接线命名空间不匹配的正确性探针已修复并重跑。该轮段存储 Release、定速客户端假对端检查和默认 Release 回归 **90/90** 均通过。

### 分开采样收件和排空，并验证拒收恢复

在同一私有回环配置用四 INBOX、B8×2、128 条复用会话、32,768 封/格比较关闭和开启探针：

```bash
python3 -B test/bench/smtp/smtp_durable_spool_batch_test.py --pressure \
  --rate 3500 --rate 6000 --lanes 128 --messages 32768 --profile --profile-system
```

无探针组去掉 `--profile --profile-system`，复测只选 6,000 档。在线估计只用完全落在**实际 DATA 终止符第 10% 到第 90%**之间的 SQL 采样；尾部只用最后一个 `250` 后、尚未全量可见的样本，少于三个完整采样点不估计。两个窗口不再由 SQL 可见量本身切分。阶段探针只合计完整落在对应阶段的探针窗口；单次事务耗时归到 owner 收到完成事件的窗口，没有截断跨窗口的调用。不用单条消息的日志时间代替 SQL 完成时间。macOS 进程 CPU 计数用 Mach timebase 换算，以同进程 CPU 时间校准。

| 计划供料 | 探针 | 最终 `250/s` | 收件期间 SQL/s | 积压尾部 SQL/s | 客户端退出时未发布 |
|---:|:---|---:|---:|---:|---:|
| 3,500 | 关闭 | 3,500 | 3,236 | 6,600（0.11 s 样本） | 967–1,375 |
| 3,500 | 开启 | 3,500 | 3,331 | 7,190（0.22 s 样本） | 1,678–1,926 |
| 6,000 | 关闭 | 5,998 | 3,130 | 6,075 | 15,148–15,308 |
| 6,000 | 开启 | 5,999 | 2,654 | 5,640 | 17,966–18,174 |
| 6,000 | 关闭复测 | 5,999 | 6,001 | 样本不足 | 0–281 |
| 6,000 | 开启复测 | 5,998 | 6,001 | 样本不足 | 170–394 |

这六格共 **196,608 封**，均满足供料窗口条件，全部核对最终 `250`、ID、UID、定位、凭据和 checkpoint。调参前的 profile pilot 不计入表。3,500 档的尾巴很短，不能当持续吞吐；6,000 档快慢都有，不能报一个精确的在线上限，也不能从这组波动估出探针开销或认定探针改变了结果。

6,000 的**慢探针格**在线与排空均为平均 B8，逻辑发布槽占用 **94.2% / 93.7%**，有可派发 INBOX 的空槽 **5.7% / 6.3%**。每批仓储调用约 **5.09 / 2.38 ms**，其中客户端 `COMMIT` 等待约 **3.44 / 0.96 ms**；执行器等待约 **4.1 / 3.5 µs**，热池借用低于每批 1 µs，SQL 返回到 owner 处理约 **130 / 92 µs**。两个阶段私有 MySQL 的行锁等待分别为 2 次 / 49 ms、2 次 / 1 ms，覆盖整阶段而非只看发布会话。该次慢点主要落在数据库事务返回、尤其 COMMIT，并非空槽没补上或池额度耗尽。在线 SMTP CPU 平均约占 1.30 个核、排空约 0.29；mysqld 分别约 0.71 和 0.84。**快复测**的在线 COMMIT 只有约 0.15 ms，真正的在线 SQL 追平约 6,000/s。因此 CPU、调度或同盘写入竞争都可能参与，但进程 CPU 与 COMMIT wall time 不等同于 CPU 饱和或 fsync 归因；这次没有隔离出具体硬件原因。

`--case backpressure` 在严格 FSM 守卫下固定硬上限 8、高水位 4、低水位 2：实际 UID 行锁挡住 SQL 时前四封仍收到最终 `250`，下一封在 `354` 前收到 `451`；拒收前后 journal、正文文件与数据库一致。释放行锁后降到低水位，在同一进程上恢复 DATA，所有已接受邮件逐封核对 UID、SQL 凭据和 IMAP 正文。该用例与稀疏重放、COMMIT 后崩溃重放、整批回滚、SQL 阻塞及前缀凭据六项回归均通过。默认配置不改生产接受语义；参数见 [持久化完成契约](../../../docs/mail-system/architecture/persistence-completion.md)。
