# 持久化完成通知：共享提交服务的接受边界

## 当前接入（2026-10-18）

SMTP 的 after_persist 与 Webmail 默认 DirectSubmitter 已共用持久化完成订阅。
Webmail 通过 MailSubmissionService 写正文并移交队列，不连接本机 SMTP；AccountPolicy
统一认证、发件人绑定、配额和别名。未提供跨进程可信 listener。
详情见 [共享会话与提交服务](webmail-sessions-and-submission.md)。

## 接口及保证

`submit_owned_mail(unique_ptr<mail>)` 保留入队结果及所有权契约：

| 返回/通知 | 含义 |
| --- | --- |
| accepted=false | 未接收，rejected_mail 返还所有权，error 给出背压/关机等原因 |
| accepted=true | 已进入内存队列，得到 PersistSubmissionTicket；不表示崩溃可恢复 |
| ticket.async_wait(executor, timeout, callback) | 非阻塞等待，回调总在指定 executor 的 strand 上执行 |
| SUCCESS | 主分片元数据/outbox 事务已确认时附带 `publication=confirmed`；去重命中另带 `deduplicated=true`。仅完成文件写入仍可成功，但不表示发布 |
| FAILED / CANCELLED | 处理失败或在开始之前取消；失败事务等待 rollback 完成才发布结果 |
| timed_out=true | 该次等待结束，持久化终态可能尚未确定；不改写共享持久化状态 |

SMTP 已先经存储 provider 完成正文 commit，再移交给队列。队列接口接收的是
**正文已经提交的 mail**，不负责替调用方刷盘。无 DB 的既有文件模式保留原语义：
正文文件是事实来源，不产生 outbox。

完成状态只发布一次，支持完成之前、之后以及同时订阅；重复完成不能覆盖结果。
多个等待者可分别设置 deadline，超时只结束相应等待。过期等待不再保留 session
回调，持久化晚到完成也不触发第二次 HTTP/SMTP 应答。

## 取消、超时和关机

取消请求在任务开始之前检查。事务开始之后不撤回已提交邮件；尤其不能在 COMMIT
成功回调中因为 cancel_requested 而删除数据库和正文。async_wait 超时仅结束等待，取消由调用方显式请求。SMTP 超时会请求取消未开始
任务，但已经开始的事务仍可能提交成功；随后保留现有 451 并关闭连接，不能
将 451/断连理解为“数据库中一定没有邮件”。请求级持久化幂等与结果查询仍待实现。

队列 admission 与 shutdown 使用同一互斥门闩：先预占在途数，再将任务交给消费者；
队列满直接返还所有权。空闲消费者通过条件变量等待。shutdown 拒绝新任务，取消
尚未开始的任务，并让已开始的事务完成；析构等待在途回调收敛，避免回调访问已释放
的队列。装配根必须让 worker 和 DB 运行时在排空期间保持可用，不能先停其执行器。
事务回调同时持有 DBPool 与 ScopedConnection，rollback 完成前不归还租约。

## SMTP 接入

after_persist 不再向 worker 池提交 sleep 轮询任务。session 暂停命令处理，在连接
executor 上用 ticket 的完成通知/定时器竞争一次应答：成功后 250 并恢复读，失败或
超时后 451 关闭。已关闭的 session 忽略晚到通知。after_enqueue 仍由配置显式选择，
维持原来的内存入队后应答语义，不把它改称 durable acceptance。

DATA 收尾通过 `SmtpsSession::async_submit_mail` 交接已经提交的 MIME 定位及定稿元数据。
SMTP 的新正文布局由配置的存储 provider 决定，与选哪个发布队列无关。
回执区分内存入队、无 DB 接收、本地日志耐久和已发布；只有已发布才通知 IMAP IDLE。
明确未入队的邮件仍由 session 处理；交接后，SMTP 不因等待超时或结果不明做补偿性删除。
旧 `PersistentQueue` 仍不写本地元数据 journal，原有事务清理规则不变。

同进程 MailSubmissionService 已使用相同的事务完成通知，无需持有 SmtpsServer 指针或
再造持久化轮询。Webmail 的 Sent 关联也在主分片事务内；SMTP 的传统客户端行为不变。

## 回环实验：本地持久入队后的 SMTP 回执

`PROTORELAY_SMTP_DURABLE_ROOT` 只在启用本地段的实验构建和受限 worktree fixture
生效。正文先完成段文件及必要目录同步；SMTP 定稿的邮件 ID、收件关系 ID、信封和
固定 INBOX 身份写入独立 `DurablePublishQueue`。日志写入者确认本地持久化后才在
连接 executor 发 `250`，不等待 MySQL 发布、不复用原 DB 成功票据、不发送提前的
IMAP 通知。超时或丢掉回复不撤回已持久的任务；段内容不因结果不明而被删除。

追加确认后，日志写入者把有序号的已持久元数据交给有界内存缓存；缓存满不撤回
持久入队或 `250`。发布者以日志的未完成序号为准，缓存命中不读对应段帧，漏收或
重启才从日志读。生产侧写入水位与消费侧「连续发布水位 + 稀疏完成位图」共存在
`publish.state`，没有额外的派发游标；只有确认提交后才记发布位，只有连续水位能
授权回收已封口元数据段。

原回环对照仍对固定 INBOX 按序逐封提交，在无独立 SQL 发布凭据的情况下用同一
写库的邮件、收件关系、INBOX 和 UID 作为重放证据。这条路径要求没有删除、改归属、
迁移或其他写入者改动证据。

额外设置 `PROTORELAY_SMTP_DURABLE_BATCH=1|4|8`、`PROTORELAY_SMTP_DURABLE_CONNECTIONS=1|2|4`
以及 `PROTORELAY_SMTP_DURABLE_RECIPIENTS`（固定回环账号列表）启用批量实验，不能与
旧的单收件人变量混用。每封仍只允许一个已固定的 INBOX。单个 spool owner 同时做日志
追加、回执、派发和 checkpoint；新邮件、SQL 完成和合批/重试到期是唤醒条件。入口和
完成共享有界事件队列，给每个在途槽保留完成空间。发布通过不内联的整批异步接口借还
公共 `MySQLPool` 租约；独立发布池配额不与 RCPT 共用，当前 DB 执行器可以用阻塞驱动，
spool 不持有连接或 SQL 线程。调度者只允许每个 INBOX 一个在途批次，以日志顺序写入
多行 SQL；不同 INBOX 可乱序确认。恢复从日志分页重建，不另存消费游标。记录中的
`body_locator` 是已经提交的 `local-segment-v1` 定位，发布时原样写入现有的
`mails.body_path`；历史单文件收件走旧队列，不产生这种日志。日志命名空间绑定规范化正文根、
MySQL 实例 UUID、schema 和发布 profile（批量路径有独立后缀）。启动会在接收之前校验
未发布记录的命名空间、mail ID、固定 INBOX 和 UIDVALIDITY；不能把未排空的日志指给另一组
根目录、库或收件路径。命名空间是重放校验，不能代替备份恢复时对正文实际存在的核验。

批事务对固定 INBOX 校验 UIDVALIDITY，使用共享的 schema 就绪锁、该 INBOX 的排他锁
和现有 UID 触发器。私有 fixture 的 InnoDB 凭据与邮件、收件关系、INBOX 和 UID 在
同事务提交；凭据绑定稳定 ID、序号、记录摘要和 UID。已确认提交才在 `publish.state`
置位，结果不明丢弃连接并核验凭据后再确认。失败不确认局部新写入，冲突不跳过队头。
该凭据表只由隔离测试创建；生产 rollout、凭据保留期和正文生命周期不在本实验中。

另一个批量 fixture 入口 `PROTORELAY_SMTP_DURABLE_ROUTED_ROOT` 与原 `ROOT` 互斥。预建
私有根及其 `routed-batch-v1/` 子目录；同一日志可引用多个已配置的 `store_id`。日志自身的
namespace 固定到私有日志路径、DB 实例、schema 和发布 profile，而不是当前正文写入来源。
重启可以切换新邮件的写入来源，之前未发布的记录仍按原 ID 校验和重放；缺原来源时拒绝启动，
不跳过队头。SQL 原样保存 `mail-store-v1/<store_id>/<committed-key>`；凭据仍绑定同一事务中
写入的定位和 UID。正文小文件必须同步文件及目录，段要完成原有耐久提交，S3 要确认根对象
提交；然后才写同一格式的变长 journal 帧并等待其耐久 ACK。DB 发布、位图 checkpoint 和 DATA
回执仍是不同边界。不要把两种 fixture 的日志目录互换，也不需要迁移旧日志。

这里解耦的是 **DATA 最终回执与 SQL 发布**。启动固定 INBOX、RCPT 解析及后续
IMAP 可读性仍依赖数据库；`250` 速率不代表最终发布容量。该 fixture 由独立 SMTP
进程启动，IMAP 单独读取同一私有实例和正文段，不支持在 combined runner 中启用。

### 积压背压（仅回环 fixture，启动时生效）

下列环境变量均使用 `PROTORELAY_SMTP_DURABLE_` 前缀，不改变生产 SMTP 配置：

| 后缀 | 默认 | 含义 |
| --- | ---: | --- |
| `MAX_STAGED` | 128 | 已入暂存、尚未确认追加结果的任务数；可下调，不占用 SQL 完成事件的预留空间 |
| `MAX_SPAN` | 65,536 | 日志序号跨度的硬上限；按 `written - published` 计，包含连续水位之上的稀疏完成 |
| `MAX_JOURNAL_BYTES` | 128 MiB | 保留日志段字节硬上限，至少两个 16 MiB 段；不含 MIME、状态文件或 DB |
| `HIGH_SPAN` / `LOW_SPAN` | 49,152 / 32,768 | 达高水位暂停新 DATA，降到低水位恢复；默认从 `MAX_SPAN` 推导，要求 `0 ≤ LOW < HIGH ≤ MAX` |
| `MIN_FREE_BYTES` | 0（关闭） | 可选的正文、日志卷可用空间门槛；owner 周期采样，另留 1 MiB 给 checkpoint，不是配额或磁盘空间预留 |
| `PROFILE` | 0（关闭） | `1` 启用时间窗口汇总，不更改 SQL 或同步语义 |

SMTP 在发 `354` 之前读取内存压力状态。不足时返回临时 `451`，不创建正文 writer；
这一步不预留容量。最终暂存和日志追加仍检查实时状态和实际编码字节，所以并发 DATA
也可能在正文落盘后被拒绝。段存储无法删除单帧；不因为拒绝或连接断开去删除整段。
压力只限制新收件，不阻止 SQL 排空、checkpoint 或元数据回收；调低上限后重启可以先
处理已有积压。明确无追加与结果不明分别处理，任何已回 `250` 的记录都不撤销。

## 启用边界

当前可合入的是默认关闭的实验实现，不是生产发布模式。启用前需要验证多收件人和出站、
长时间积压与拒收恢复、凭据保留和正文回收，以及 DB/正文/journal 的一致备份与恢复。
合并不会迁移历史文件，也不会改变已有 SMTP ACK 策略。性能结果见 [SMTP 基准总览](../../../test/bench/smtp/REPORT.md)
和 [durable spool 实验](../../../test/bench/smtp/durable-spool.md)。

## 验证

`test/bench/smtp/smtp_durable_spool_test.py --case mixed` 在同一隔离 INBOX 依次写入历史单文件、
普通队列的段正文及 spool 的段正文。后两封只产生段 locator，没有单文件副本；只有 spool
写发布日志。最后通过同一个 IMAP 读取端逐封比较原始 MIME 字节，并核对 UID 和 UIDNEXT。

专项测试为 `persist_submission_test` 和 `smtp_persist_ack_test`，覆盖受控的单 worker
饥饿时序、提交前无 250、提交与取消竞争、超时后晚到成功、回滚完成边界、完成前后
订阅、并发通知、关机及背压。负验证和根因见
[专项复盘](../../bugfixes/2026-10-18-persist-completion-callback.md)。

```sh
./build.sh Release && bash test/run_all_tests.sh --no-build
# 以下入口要求已有段存储实验构建，并且只使用分配的私有回环夹具。
python3 -B test/bench/smtp/smtp_durable_spool_test.py --bin-dir build/segment --case all
python3 -B test/bench/smtp/smtp_durable_spool_batch_test.py --bin-dir build/segment --case all --pop3
```

新增负例验证临时定位、错误 mail ID、日志定位与 payload 不一致，以及重启时错误命名空间或
邮箱代次；拒绝后仍能用原配置恢复同一条未发布记录。

2026-10-18 历史验收：Release 全构建及 34/34 CTest 通过；`persist_submission_test`、
`smtp_persist_ack_test`、`smtps_fsm_concurrency_test` 在 ASan/UBSan 下通过
（macOS 使用 ASAN_OPTIONS=detect_leaks=0）。真实本机 HTTP 登录→SMTP AUTH→
持久化→To/Cc 收件箱与正文读取、配额及注销闭环通过，未向外部账号发信。
SMTP 专项还验证关闭的 session 不再应答、超时只回一次 451、正文包含实际输入内容；
两个观察者的独立 deadline 不会互相取消后台任务。
