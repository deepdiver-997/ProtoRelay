# Postfix + Dovecot 对照基准

[返回 SMTP 基准索引](REPORT.md)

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

[返回 SMTP 基准索引](REPORT.md)
