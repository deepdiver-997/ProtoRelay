# ProtoRelay SMTP 性能基准索引

## 历史轮次（不要混成同口径排名）

- [2026-06：四象限基线与空后端天花板](historical-june-2026.md) — 包含早期 Python 结果的更正；72,303 封/s 是空存储 + 空 DB 的回环结果，不是纯 FSM 单测或持久化吞吐。
- [2026-07：重构后四象限与 FSM Mock](historical-july-2026.md) — 本地文件、无 DB；18,278 封/s 是 `seq+reuse` 的历史结果，不是空后端对照。
- [2026-10-26：FSM 引擎与持久化接收](fsm-durable-ingest-2026-10-26.md) — 正文同步纳入 `250` 前的等待，与六月、七月的弱持久化口径不可直接比较；含 ACK、背压和回环别名复测。

## 专题实验

- [存储后端](storage-backends.md) — 共享 MySQL/S3 替身下的 SMTP 扩展与 IMAP 混跑、本地小文件与段文件。
- [SMTP 流水线](smtp-pipeline.md) — 分段采样、Connector、事务/SQL 批量、客户端并发与提交后收尾。
- [持久化容量](persistence-capacity.md) — 正文与元数据单环节、分库、真实 SMTP 定速对照。
- [Postfix + Dovecot 对照](postfix-dovecot-comparison.md) — 同一 Linux 容器的对照，分别看 DATA 回执与 IMAP 可见；不和原生 macOS 数字直接比较。
- [本地持久入队](durable-spool.md) — 正文与 spool 先持久化，再异步发布 MySQL；含重放、批量、积压排空和背压验证。

## 本轮结论

本地耐久 spool 把 MySQL 提交移出最终 DATA 回执的关键路径，不提高数据库本身的持续容量。
私有 macOS 回环短测：供料匹配的格达到 **9,942 个 `250/s`**，最高观测 **11,586 个 `250/s`**
的格未完全喂到目标速率。32,768 封、目标 6,000/s 的后续格中，收件期间 SQL 可见速率
约 **2,654–6,001/s**，并不稳定。不要把尾部排空或历史同容器对照混成当前持续吞吐。
发布策略不选择正文布局；启用本地段时旧队列和 spool 共用写入器，历史单文件仍可读。
这些能力保持默认关闭；[启用边界](../../../docs/mail-system/architecture/persistence-completion.md#启用边界)
与生产迁移、回收、恢复的验证要求单独记录。

## 运行方法

从仓库根目录运行。先用 `./build.sh Release` 生成服务端和压测客户端。将 `BENCH_CONFIG` 设为独占测试配置的路径，其中监听与存储均与其他服务隔离；`BENCH_PORT` 设为其首个 TCP 监听端口。只在测试 worktree、回环地址及独立测试库运行。

```bash
CONFIG="${BENCH_CONFIG:?指定隔离测试配置}" bash test/bench/smtp/round.sh
bash test/bench/smtp/profile.sh --server ./build/smtpsServer \
  --config "${BENCH_CONFIG:?指定隔离测试配置}" \
  --load-args "--t 16 --msgs 8000 --pipe --reuse --port ${BENCH_PORT:?指定测试监听端口}"
```

- [round.sh](round.sh) 跑四象限并向标准输出打印结果；可用 `QUADRANTS` 选择象限，或用 `ACK_MODE`、`INFLIGHT_CAP` 覆盖配置。**它会清空配置里的 `storage.local.mail_path`**，只用可删除的数据目录；`per-conn` 大并发先看十月记录中的回环别名指引（`LOCAL_IPS`）。
- [profile.sh](profile.sh) 会实际写入邮件，在 macOS 用 `sample`、Linux 用 `perf`，每次将热点 Markdown 写到独立且被 Git 忽略的 `build/smtp-profiles/run.XXXXXX/report.md`（`XXXXXX` 由 `mktemp` 替换）；不改本索引或专题记录。其他实验的命令、构建开关和夹具条件见各专题。

## 指标与比较限制

- `seq` 逐命令等待响应，`pipe` 合发命令；`per-conn` 每封新建连接，`reuse` 在同一连接顺序投递多封。回环单 IP 的临时端口与 `TIME_WAIT` 可限制 `per-conn`，不能把端口耗尽算成服务端吞吐上限。
- `250/s` 计的是客户端收到的最终 DATA 成功回执，不等于 MySQL 已发布、IMAP 已可读或积压已排空。`after_enqueue`、`after_persist` 要按该轮正文与队列契约解读；本地持久 spool 的 `250` 等正文与日志，不等 SQL 发布。
- 对比时先对齐构建、回执边界、正文与元数据后端、报文、连接与并发。定速实验要区分计划供料、实际 DATA 与最后的 `250`，延迟要区分计划起点、DATA 终止行、回执和读回。短时回执峰值不是持续发布能力，进程重启验证也不等于断电保证；这些记录不是生产 SLA。
