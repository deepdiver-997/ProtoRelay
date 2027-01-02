# 运维与发布操作手册

当前生产标准（2026-10-18）：在本地与服务器 ABI 一致的 Linux amd64 容器中编译和链接，
服务器只收成品二进制。仓库中的 `deploy.sh` / `link.sh` 为历史 object-only 路径，
不再作为生产首选；不要将 Homebrew 头文件和 Ubuntu 运行库混用。

实际地址/凭据仅保存在未跟踪的 `docs/local/server-credentials.md`。本文使用占位符。

## 进程与主机角色

| 主机 | 服务 | 部署内容 | 数据 |
| --- | --- | --- | --- |
| 主站 | smtpserver / imapserver | smtpsServer + imapsServer 成对升级 | 权威用户、邮件、正文、附件 |
| 出站边缘 | smtpserver | smtpsServer | 独立中继 outbox/正文，不复制主站用户库 |
| 可选 Webmail | 单独装配 | webmailServer + build-webmail | 共享权威会话库/账号路由/正文存储 |

OutboundServer 嵌在 SMTP 和默认 DB 模式的 Webmail 进程，没有独立 outbound 二进制。
升级出站边缘的 SMTP 即升级其外投内核、MX 调度、签名和租约处理。仅更新主站不能覆盖边缘。
主站 systemd WorkingDirectory 通常为 `/opt/smtpServer`，实际入口/config 以
`systemctl show -p ExecStart -p WorkingDirectory` 为准。

### 协议配置文件（v2）

- `smtpsServer`、`imapsServer`、`pop3Server` 分别默认读取 `config/smtpsConfig.json`、
  `config/imapsConfig.json`、`config/pop3Config.json`。用 `-c FILE` / `--config FILE` 或位置参数覆盖。
  `webmailServer` 默认读取 `config/webmailConfig.json`，保留 `FILE [port] [doc_root]` 位置参数。
- `mailServer` 默认分别读取上述 SMTP 和 IMAP 文件；用 `-s FILE` / `--smtp-config FILE`
  和 `-i FILE` / `--imap-config FILE` 独立覆盖。`-s` 不改变 IMAP 路径；进程日志使用 SMTP 配置。
  合并进程收到 `SIGHUP` 只尝试重载 SMTP；修改合并进程的 IMAP 配置要重启。
  独立 SMTP、IMAP、POP3 可各自重载；非法配置和启动期设置变更会被拒绝，正在运行的配置保持不变。

协议文件和其引用的资源文件都必须写 `"config_version": 2`。旧平铺格式和未知字段不接受；
`config/*Config.example.json` 及对应 `*.resources.example.json` 是结构示例，不是生产配置。
迁移现有站点时，按以下归属搬移当前有效值，不要直接用示例覆盖正在使用的文件：

| 位置 | 放置内容 |
| --- | --- |
| 协议文件根 | `protocol`（`smtp` / `imap` / `pop3` / `webmail`）、`resources_file`、`listeners`、`perf_mode`、成对的 `snowflake_worker_id` / `snowflake_datacenter_id` |
| `transport` | 绑定地址、I/O 后端、线程和超时、TLS 证书/私钥、日志、入侵检测；指标使用 `metrics: {enabled, port, bind_address}` |
| `listeners[]` | 每项的 `type` / `port`；只有 SMTP 能附带 `auth_policy`、`advertise_starttls`、`inbound_ack_mode`、`spool_role` |
| `smtp` | 显式 `inbound_ack_mode`、入站认证与中继策略、配额、`outbound`、`inbound_spool`、`storage_writer` |
| `imap` / `webmail` | `imap.idle_poll_interval_ms`；`webmail.webmail_node_id`、`webmail.secure_cookie`、`webmail.auth_origin` 以及 Webmail 自己的提交和 `outbound` 设置 |
| 资源文件根 | `use_database`、`db_config_file`、`router_type` / `router_config_file`、`system_name` / `system_domain`、`storage`（包括正文读源与存储根） |

`resources_file` 写成相对于协议文件的路径。TLS、日志、SMTP journal 和 DKIM 私钥的相对路径
以协议文件目录为基准；DB/路由引用、邮件/附件、segment 和正文读源的相对路径以资源文件目录为基准。
分片路由文件内部的路径和入侵检测状态/黑名单路径仍按原有工作目录语义。移动配置文件时，要重算相对路径或用原有效绝对路径，
确保实际访问的 DB、TLS/DKIM 密钥、邮件/附件目录、正文读源 ID/挂载点和 journal 及其身份标记都不变。
`db_config_file` / `router_config_file` 指向的底层 JSON 格式未变。同一批邮箱可共享一个资源文件，
不必复制数据库或数据；合并进程要求 I/O 后端和实际共享的运行时资源一致，并且两组监听端口不冲突。
`storage.local_segment.root` 是共享路径，写入开关及批量参数移到 `smtp.storage_writer.local_segment`；
S3 分拆和正文路由写源分别移到 `smtp.storage_writer.s3` 和 `smtp.storage_writer.body_routing`。
检索配置不携带 SMTP 写入策略或持有 SMTP 写锁。旧监听项的 `inbound_spool: true` 改为
`inbound_ack_mode: "after_durable_spool"`，保留原 spool role 和 journal 配置。`after_enqueue` 和
`after_persist` 仍表示原有的确认条件，不要把它们替换成 `after_memory_enqueue` 或 `after_db_publish`。
改格式时不要顺带改变认证、中继、外投路由或存储模式。

切换前，用待发布二进制逐份核对实际协议配置及其资源引用（路径仅作示例）：

```bash
./smtpsServer --check-config -c /path/to/v2/smtpsConfig.json
./imapsServer --check-config -c /path/to/v2/imapsConfig.json
./pop3Server --check-config -c /path/to/v2/pop3Config.json
./webmailServer --check-config /path/to/v2/webmailConfig.json
./mailServer --check-config -s /path/to/v2/smtpsConfig.json -i /path/to/v2/imapsConfig.json
```

`--check-config` 校验文件、引用和静态约束，不连接数据库、不绑定监听端口、不启动服务。
检查通过不能代替切换后的 TLS、数据库、存储与投递冒烟。将版本匹配的二进制、协议配置和资源文件成套备份、切换、回滚，
不要把旧二进制与 v2 配置混用，也不要在原文件上试改后直接发 `SIGHUP`。

### Webmail 上线前检查

1. 暂存同一版本的 `webmailServer` 与完整的 `build-webmail/`（包括按需加载的 JS），不要用
   `config/web/` 的骨架页面代替前端构建。首次部署从 `webmailConfig.resources.example.json`
   建立独立的 `webmailConfig.resources_local.json`，并填写实际 DB/路由与存储引用。
2. 对暂存包运行 `./webmailServer --check-config --check-assets /path/to/config/webmailConfig.json 0 /path/to/build-webmail`。
   `--check-assets` 检查首页及其引用的本地入口 JS/CSS；`0` 保留配置里的监听。检查不启动服务，
   也不验证 DB 权限或迁移状态。
3. 在隔离环境验证 DB 模式。权威 shard 0 必须有新会话表；升级旧多会话表前先停旧 Webmail
   写入节点，按[会话迁移说明](../mail-system/architecture/webmail-sessions-and-submission.md#迁移配置与验证)
   执行对应 SQL。各写入实例的 `webmail_node_id` 不重复，且账号路由与正文/附件存储对相应节点可见。
4. 公网入口用同一 HTTPS 来源提供页面及 `/api/`，上游 HTTP 只绑定本机回环且不对公网暴露。
   启用 `webmail.secure_cookie`，并设置 `webmail.auth_origin` 为浏览器访问的来源（如 `https://mail.scut.email`）；
   两项启动时生效。代理应保留 `Origin` 和 `Sec-Fetch-Site`，不要给认证路由开启 CORS。验收登录及退出的
   `Set-Cookie` 带 `Secure`、来源不符返回 403，并实测会话、读信及受控发信；`/api/health` 只代表进程存活。

## SSH 与网络不佳时的跳板

出站边缘 SSH 已改为 **2222**；不要与 SMTP 中继监听端口混淆。优先使用阿里云主站作跳板：

```bash
# 本地有目标机私钥时，SSH ProxyJump
ssh -J root@<MAIN_HOST> -p 2222 root@<RELAY_HOST>

# 目标机密钥只配置在主站时，使用主站已有密钥；不复制私钥、不需要 agent forwarding
ssh root@<MAIN_HOST> 'ssh -p 2222 root@<RELAY_HOST>'
```

文件可以先传到主站暂存目录，再由主站 `scp -P 2222` 发到边缘（scp 的端口参数是大写 P）。
保留主机密钥校验；网络差时改用跳板，不关闭校验。只读检查先核对服务、版本、磁盘、内存、
DB schema 和 outbox 状态，再进入替换步骤。

## 本地容器构建

> **2026-12-28 用户决定：以后发布一律走本节容器路线。**
> `deploy.sh` 的主机交叉编译（cross-x64）已弃用：Homebrew `openssl@4`（`/opt/homebrew/opt/openssl`）
> 与 sysroot boost 的 SSL 实现头不兼容（`ASN1_STRING` incomplete type，asio 翻译单元全挂），
> build.sh 的 Homebrew 屏蔽只覆盖 spdlog/fmt，不管 openssl。
> 当天事故实战补充：容器若继承 Docker Desktop 的全局代理配置（已失效的 127.0.0.1:7897），
> `docker exec` 需显式 `-e http_proxy=http://host.docker.internal:<本机代理端口>`
> 覆盖后再 apt；`smtps.finish_data_end_after_commit` 是静态成员，取 worker 池要
> 经 `session->get_server()->m_workerThreadPool`（76118d5）。

持久容器 `relay-build` 基于 `ubuntu:22.04`、`--platform linux/amd64`，源码挂载 `/src:ro`，
成品目录可挂载 `/out`，构建目录在容器 `/build`。首次准备可用：

```bash
mkdir -p artifacts/linux-release
docker run -d --name relay-build --platform linux/amd64 \
  -v "$PWD:/src:ro" -v "$PWD/artifacts/linux-release:/out" ubuntu:22.04 sleep infinity
docker exec relay-build bash -lc 'apt-get update && apt-get install -y \
  build-essential cmake git pkg-config libssl-dev libspdlog-dev libc-ares-dev \
  libmysqlclient-dev libboost-dev libboost-system-dev libboost-thread-dev \
  nlohmann-json3-dev libcurl4-openssl-dev && git config --global --add safe.directory /src'
```

使用 `achieve=mariadb` 时另装 MariaDB Connector/C 开发包并确认 CMake 检测成功；
不要只修改 DB 配置而部署一个没有该驱动的二进制。生产 `achieve=mysql` 不要求该可选驱动。

```bash
docker exec relay-build bash -lc 'cmake -S /src -B /build \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_OBJECT_ONLY=OFF -DBUILD_TESTS=ON \
  -DENABLE_HDFS_WEB_STORAGE=ON -DENABLE_S3_STORAGE=ON \
  -DCMAKE_CXX_FLAGS_RELEASE="-O3 -DNDEBUG -march=x86-64-v2" && \
  cmake --build /build --target smtpsServer imapsServer -j4 && \
  mkdir -p /out/release && cp /build/smtpsServer /build/imapsServer /out/release/'
```

**版本戳只在 `cmake -S`（configure）时抓取 git HEAD**：提交后只跑 `cmake --build`
会得到 stale 的 `Commit:`（2026-12-30 实测踩坑）。发版前必须重新 configure 再 build，
使戳与将要部署的 commit 一致。

若旧容器的 `/out` 对应已被删除的宿主临时目录，不要把复制失败误判为编译失败。
可直接从容器取成品，再核对版本/哈希：

```bash
mkdir -p artifacts/linux-release/release
docker cp relay-build:/build/smtpsServer artifacts/linux-release/release/
docker cp relay-build:/build/imapsServer artifacts/linux-release/release/
```

必须显式使用服务器 CPU 支持的 ISA，旧边缘 CPU 不含 AVX2。不要在小内存服务器编译/链接。
构建前记录工作区是否干净，产物 `--version` 应有真实 commit，不能接受 `Commit: unknown`
而声称已核对版本。用 `sha256sum`/`shasum -a256` 留下两份成品指纹。

## 发布检查与迁移

- 本地 CTest、前端构建/格式和真实浏览器 fixture 通过；发布 SMTP 内核同时检查 IMAP，避免版本漂移。
- **推送前跑一次全量目标编译**：CI 的 `full-build` 用 `cmake --build build`（默认 all，含
  `test/bench` 基准），而 `./build.sh Release` 只链接服务器/测试主目标，会漏编 bench。
  2027-01 API 改名后正是 `fsm_bench` 漏改在 CI 才暴露。本地至少 `cmake -B build -DCMAKE_BUILD_TYPE=Release
  && cmake --build build -j` 兜底（容器/CI 环境跑，别在生产机编）。
- 对照迁移检查 subject 长度、mailbox_uidnext、mail_aliases、quota 和当前代码引用的表/列。
  只应用缺失且已审阅的迁移，备份相关表。Webmail 会话迁移只在部署 Webmail 时需要，
  多会话表迁移必须先停旧 Webmail 写入节点。
- 上传到独立 release 暂存目录，先运行 `ldd` / `--version` / 校验和；不覆盖生产配置、
  数据库凭据、证书、DKIM 私钥、mail 或 attachments。不要对这些目录使用 rsync --delete。
- 主站备份并成对替换 SMTP/IMAP 的二进制与匹配配置；边缘只切换 SMTP。保留上一完整版本用于快速回滚。

### 现有主站库首次迁移至 IMAP UID32

主站已于 2026-12-06 随 `93e79c3f` 完成迁移。从该版本滚动升级且 UID32 状态健康时，
**不重跑迁移、不执行 `create_tables.sql`、不重置 `AUTO_INCREMENT`**。仅中继且不提供 IMAP
的边缘库不需要本次迁移。下面的步骤仅用于仍使用旧 UID 的现有主站库。

1. 核对目标库及分片清单，确认 MySQL 8.0.29+。先用与生产同版本的 MySQL 和恢复副本演练，
   记录 `mailboxes`、`mail_mailbox` 数量、邮箱自增状态和备份恢复耗时。
2. 按下节暂停入口并排空 SMTP 持久化队列，停止所有会写目标库的服务和作业，以及所有 IMAP
   读取节点。确认无写入后，备份各库的结构、数据、触发器和存储过程，并保留对应的正文、
   附件和版本快照。确认备份可恢复后才执行 SQL。
3. 对每个现有分片逐一开专用 MySQL 批处理会话，用具备所需 DDL、DML、触发器和存储过程权限
   的运维账号运行。不要使用 `--force`，也不要从 `initialize_script` 执行：

   ```bash
   # SCHEMA 为已核对的目标库；SQL 来自待发布提交
   mysql --database="$SCHEMA" < config/sql/migration_imap_uid32.sql
   ```

4. 每库须退出码为 0、输出 `IMAP UID32 ready`，且 `imap_uid_schema` 中 `id=1` 的 `ready=1`。
   核实 `after_mailbox_insert_imap_uid32`、`after_mail_mailbox_insert_imap_uid32` 都存在，
   每个 `mailboxes` 行都有相应的 `imap_mailbox_state`，每个 `mail_mailbox` 行都有同一邮箱下
   的 `imap_mailbox_uid`。启动兼容版本后，用测试账号验证历史信件可读、新邮件分配 UID，
   并核对重启前后 `UIDVALIDITY`、`UIDNEXT` 和历史 UID 不变。
5. 失败或中断时保持停服。DDL 不随数据事务回滚，表或触发器存在不等于可开流量；修正失败原因后，
   仍在停服状态下重跑脚本。脚本对已发布的 UID 做校验，不重新分配。迁移成功后不能只换回不支持
   UID32 的旧 IMAP 二进制，否则会发布旧 epoch；需要恢复时，由运维按备份与数据恢复方案处理。

迁移脚本已在 MySQL 8.0.46 上用生产同形 DDL 与合成数据演练，覆盖首次迁移、重跑、校验失败、
并发拒绝及中途断开后重跑。

### SMTP DATA 结束后，`250` 确认了什么

下表仅指 DATA 终止符之后的最终回复，不是 `MAIL FROM` 或 `RCPT TO` 的 `250`。各路径都先提交正文，再决定是否确认；**磁盘上有正文文件，不等于磁盘上有一条可重放的任务**。

| `inbound_ack_mode` 或运行路径 | 回 `250` 前必须完成 | 不保证 |
| --- | --- | --- |
| `after_memory_enqueue`；旧 `after_enqueue` 有普通队列时同样早回 | 正文提交成功，待持久化任务被普通**内存队列**接收 | 数据库提交；进程崩溃或停机时重放待处理任务 |
| `after_db_publish` | 正文提交成功，并确认主分片数据库发布，或确认数据库去重命中 | 外域已送达；所有其他分片的副本成功 |
| `after_persist`（旧配置未指定时的有效行为） | 等待持久化结果；既接受数据库发布或去重，也兼容仅正文成功 | 每次成功都已发布到数据库 |
| 普通无队列路径（仅旧模式允许） | 正文提交成功 | 任何数据库发布或可重放任务 |
| `after_durable_spool`（只可在指定 SMTP 监听器开启） | 单文件正文已提交，待发布任务已持久化到本机 journal 并可在重启后重放 | 回 `250` 时数据库已发布；外域已送达 |
| 实验性 durable spool（独立夹具开关） | 正文及实验 journal 已提交 | 可直接用于生产环境 |

`smtp.inbound_ack_mode` 必填，是未覆盖监听器的普通默认；SMTP 的 `listeners[].inbound_ack_mode` 可设 `after_memory_enqueue`、`after_db_publish` 或 `after_durable_spool`。`after_memory_enqueue` 和 `after_db_publish` 要求资源文件中 `use_database: true` 和普通持久化队列，后者还要求各 SMTP 分片有真实数据库池。数据库结果不明、超时或仅正文成功不能拿到严格 DB 模式的 `250`。监听器覆盖是启动期选择，TCP、隐式 TLS、STARTTLS 使用同一策略，不因换 ACK 改变认证或中继权限。启动日志输出 `SMTP inbound ACK: policy=… path=…`，混合配置还逐端口报告有效值。`after_persistence_result` 和 `after_body_commit` 只是路径标识。**回滚到不认识新值的二进制前，先恢复原配置**，包括显式端口策略；旧二进制可能忽略新键或静默使用兼容等待路径。

`storage.local.commit_mode: inline / offload` 只决定在哪个执行线程完成本地正文提交，不改变确认条件。普通本地文件提交同步文件，但不额外同步父目录；整机断电时不能把 `250` 当成所有存储层都已耐久的保证。实验 spool 仍不是生产模式，内存入队也不是它的别名。有库且要求发布后再确认时，优先选择 `after_db_publish`；切换前单独演练数据库压力及超时重投。`451` 不证明一个已经开始的数据库事务最终没有提交。

### 生产 spool（每个监听器默认为关闭）

- 主站本地入站：指定 `inbound_ack_mode: after_durable_spool`、`auth_policy: off`，省略 `spool_role` 或设置为 `local_inbound`。旧监听器上的 `inbound_spool: true` 不接受，迁移时用显式 `inbound_ack_mode: after_durable_spool`。该入口不接受 AUTH 或外域中继。一封发给多个本地收件人的邮件共同受理。
- 主站认证提交：指定 `inbound_ack_mode: after_durable_spool`、`spool_role: authenticated_submission`、`auth_policy: on`。保留登录、发件人和配额校验；需要外投的收件人还要求 `external_delivery_enabled: true`。本地 INBOX、外域 outbox 和回执在同一 Oracle MySQL 事务提交，不能把 `250` 当作外域送达。
- MariaDB 边缘：仅在独立的受信中继监听器上设置 `inbound_ack_mode: after_durable_spool`、`spool_role: trusted_relay`、`auth_policy: off`。用 `trusted_relay_networks` 和防火墙限制来源，开启外投；不为该配置加 UID32。另应用 `config/sql/migration_smtp_relay_spool_mariadb.sql`，在独立中继库预置 `smtp_relay_spool_writer_identity` 的 `id=1`、唯一非零小写十六进制 `writer_uuid`，并在 `smtp.inbound_spool.mariadb_writer_uuid` 指定同一值。数据库克隆或恢复不能冒用原 writer 标识跳过对账。启用前确认已停用只按旧文件路径清理的 `outbox_sweeper.py`；回收正文前必须同时确认 journal 和全部投递引用已安全。
- `smtp.inbound_spool` 配置包含 `journal_root`、`journal_uuid`、`write_source`。在独立的已挂载目录预先写 `.protorelay-inbound-spool-id`，内容是与配置一致、唯一且非零的 32 位小写十六进制 UUID；不要复制该标记到替换卷来绕开缺失状态。`write_source` 选择 `storage.body_routing.sources` 中具有正确 `.protorelay-store-id` 的 `local_file`，不设置 `smtp.storage_writer.body_routing.smtp_write_source`。确认 SMTP/IMAP 的读源配置一致，旧正文仍可读。
- **启用 spool 和只升级二进制是两件事。** 启用前，在唯一的写库审核并应用 `config/sql/migration_smtp_inbound_spool_receipts.sql`。应用账号必须能检查并读写回执和对应发布事务涉及的表；主站还须能检查 UID32 触发器并确认 UID32 健康。写库要求 `innodb_flush_log_at_trx_commit=1`，启用 binlog 时 `sync_binlog=1`。回执证明原事务，不随正常 EXPUNGE 或终态外投清理删除；原 writer 身份不匹配或未确认的回执不得推进检查点。完整 MIME 附件验收不替代 Webmail 独立附件下载验收。
- 切换、关闭或回退前，先从入口停收，等正在收信和提交的会话完成，保持兼容进程继续发布。核对 `protorelay_inbound_spool_pending`、`_staged`、`_inflight`、`_uploads` 为 0，`_drained` 为 1，且没有 `_blocked` 告警。这里的后缀都接在 `protorelay_inbound_spool` 后。若有未确认的记录，不能靠重启或切回内存 ACK 跳过；先保留日志、回执和正文源，恢复原写库或核对该停滞记录。关闭进程本身不证明已排空。旧二进制无法识别引用时不能回退到它。
- 局部故障可触发临时拒收，而不是改投或提前确认：单封正文上限 10 MiB，并限制同时写入及可用空间。独立清理仍在 SQL 或备份中被引用的正文前必须有另外的引用核对；回收 journal 段不删除已发布邮件。进程强杀和同步故障测试不等于物理掉电验收。

## 原子替换、冒烟与回滚

1. **暂存。** 两站分别核对成品 `sha256sum -c`、`ldd` 和 `--version`，备份当前可执行文件并
   核对指纹。边缘只替换 SMTP，确认运行库及 MariaDB 连接兼容。备份原协议配置及资源引用，保留私钥、正文和附件。
2. **排空并停服。** 先从入口暂停接收新的 SMTP 事务（让上游暂缓或重试，不返回成功），保持进程
   运行，等现有 SMTP 会话结束及持久化队列归零。启用指标时核对
   `protorelay_queue_depth` 和 `protorelay_queue_inflight` 均为 0；未启用指标时，须用可核验的
   入队与落库记录确认最后一批受理邮件已提交，无法确认就不切换。**仅看 TCP 连接数为零不够。**
   `after_enqueue` 可能在落库前回复 `250`，此时 SIGTERM 会丢弃尚未持久化的受理邮件。
   单独记录 outbox 的到期任务和在途租约，避免中断正在外投的 SMTP 事务。
3. **按站点替换。** 切换前确认是否有 IMAP 看门狗或定时器会重启服务；暂停会干预窗口的定时器，
   记下原状态，并在验证条件仍有效后恢复。主站 `systemctl stop smtpserver imapserver`，
   边缘只停 `smtpserver`，确认目标进程均已退出。将已校验的文件准备在与目标相同的文件系统，
   成套切换已校验的二进制和匹配配置，再启动对应单元。同一文件系统用 `mv` 替换，
   不要直接 `cp` 覆盖正在执行的 inode。
4. **冒烟后恢复入口。** 核对 systemd 状态、进程版本、监听及日志。验证 SMTP EHLO、465/587
   TLS+AUTH、IMAPS 登录/SELECT/FETCH、旧 UID 不变及新信落库；边缘检查队列领取、静态路由、
   外域实际送达和 DKIM 验签。逐站验证，不把两站同时停下。
5. **回滚。** 若冒烟失败，继续暂停入口，排空再停服，将上一版本的二进制及匹配的配置、资源文件
   或配置引用一起恢复，再启动并复查。若本次同时做了
   UID32 首次迁移，上一个版本必须支持 UID32，不能把二进制回滚当作数据库回滚。

从 `93e79c3f` 到 `b130e81` 不涉及 schema 变更，主站继续使用现有 UID32 状态，不需运行迁移脚本。

## 附件与实际送达验收

生成已知 SHA-256 的文本/二进制附件，经真实 SMTP 发送，IMAP FETCH 原始 MIME，
使用独立 email 解析器解码并核对文件名、长度和哈希。还须用独立 IMAP 客户端按
BODYSTRUCTURE 字段发现附件，再 FETCH 对应 section 核对内容；仅检查结构存在或整封
MIME 可下载不足以证明手机能识别附件。Webmail 另验附件存储元数据。外域投递再核对
边缘队列、对端 SMTP 最终响应及收件方实际附件。

对端 250 只证明对方接受，不证明进入收件箱；收件箱/垃圾箱归类须由收件人确认。
个人 QQ 的一两次成功不能替代其他提供商、企业网关和长期运行的送达验证。

```bash
journalctl -u smtpserver -u imapserver --since '10 minutes ago' --no-pager
systemctl show -p MainPID -p ExecStart -p WorkingDirectory smtpserver imapserver
```

认证日志、邮件正文、收件人地址、生产凭据和 DKIM 私钥不能作为公开发布记录提交。
公开记录保留版本、检查项目和脱敏结论；真实地址/测试凭据放未跟踪的本地运维记录。

## IMAP 异常退出对话

所有非正常 LOGOUT 的会话均在有效 `log_file` 的父目录 `traces/` 下留存，认证成功不会
停止记录。STARTTLS 前后沿用同一 trace；文件头 `auth: yes/no` 在认证成功时立即同步。
IMAP LOGIN/SASL 凭据在写入缓冲前脱敏，入站 literal 只记长度；服务端响应和 UID/FETCH
请求继续保留。单连接上限 64 KiB，最多 300 份，超限淘汰最旧。目录 0700、文件 0600，
历史文件也应由运维收紧权限；不要把原始对话公开贴到 issue。
正常 LOGOUT 丢弃记录；保存失败应有日志警告。细节见
[异常追踪复盘](../bugfixes/2026-10-18-imap-abnormal-trace.md)。

## 2026-10-18 发布验证

主站 SMTP/IMAP 与边缘 SMTP 已更新到代码提交 `360b27ab9580`，未部署 Webmail。
完成 TLS/AUTH、QQ 外发与公网回投、IMAP MIME/section 附件哈希和独立 DKIM 验签。
手机补测修正多 section、异常 trace 与附件 BODYSTRUCTURE；旧 MIME sidecar 自动从
原文重建，独立客户端在 993/143 上对旧、新邮件均识别并下载三个附件，哈希一致。
验收同时确认了 Webmail 独立附件提取/索引及 DATA_END 验证结果应用的既有缺口；
不能把这次 SMTP/IMAP 成功扩大为完整 Webmail 收件附件或完整入站 hard 策略验收。
详情与成品指纹见 [发布验证](../reports/release-2026-10-18.md)。
