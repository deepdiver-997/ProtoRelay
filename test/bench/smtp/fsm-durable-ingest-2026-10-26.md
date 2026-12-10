# FSM 与持久化接收基准（2026-10-26）

[返回 SMTP 基准索引](REPORT.md)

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

[返回 SMTP 基准索引](REPORT.md)
