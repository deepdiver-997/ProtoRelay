#ifndef PR_FRAMEWORK_SESSION_BASE_TPP
#define PR_FRAMEWORK_SESSION_BASE_TPP

#include "framework/session_base.h"
#include "framework/server_base.h"

namespace pr {

// ================================================================
// 1. 构造 / 析构
// ================================================================
template <typename ConnectionType>
SessionBase<ConnectionType>::SessionBase(
    std::unique_ptr<ConnectionType> connection, ServerBase* server)
    : connection_(std::move(connection))
    , read_buffer_(8192), use_buffer_(8192)
    , m_server(server)
{}

template <typename ConnectionType>
SessionBase<ConnectionType>::~SessionBase() {
    if (!closed_) close();
}

// ================================================================
// 2. 连接管理
// ================================================================
template <typename ConnectionType>
void SessionBase<ConnectionType>::close() {
    // 原子去重：close 可能从 IO 线程（读完成/watchdog）、worker 线程（DB 回调
    // 链）并发进入，exchange 保证关停动作只跑一份
    if (closed_.exchange(true)) return;

    // 释放 watchdog：cancel 让 async_wait 的 handler 以 operation_aborted 立即
    // 返回 → io_context 释放其捕获的 self（断 timeout_timer_ ↔ self 的引用循环）
    disarm_timeout();

    // 连接追踪：正常关闭(QUIT/LOGOUT)丢弃，异常结束落盘
    trace_maybe_save();

    auto elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - session_start_).count();
    if (m_server) {
        MetricsServer::LabelMap lbls;
        lbls["auth"] = session_authenticated_ ? "yes" : "no";
        m_server->push_metric_observe("protorelay_session_duration_seconds", lbls, elapsed);
        m_server->record_session_end(get_client_ip(), session_authenticated_,
                                     session_suspicious_);
        // 仅入站计数过的会话 decrement：出站/自建会话未 increment，若也 decrement，
        // 无符号 size_t 在 0 上 fetch_sub 下溢成 SIZE_MAX(≈18E18) → maxConnections 判满拒连
        //（2026-09-11 RackNerd 中继全部拒连根因）。对称性由 accept 路径 set_tracks_connection_count(true) 保证。
        if (tracks_connection_count_) m_server->decrement_connection_count();
    }

    // 拿 self：析构期安全网路径（~SessionBase → close）shared_from_this 不可用。
    // 该路径不可能有在途 op（op 回调都持 self，析构必然发生在全部 handler 退出
    // 之后），也无并发发起 → 直接同步关连接即可。
    std::shared_ptr<SessionBase<ConnectionType>> self;
    try {
        self = this->shared_from_this();
    } catch (const std::bad_weak_ptr&) {
        pending_write_buf_.clear();
    }

    // 连接关闭序列化到连接 executor，与所有 op 发起同队列 FIFO 串行：
    //   flush 发起（先 post）→ socket 关闭（后 post）。
    // 由此 close 与 initiate 永不并发（asio UB 点）；close 后已排队 op 以错误
    // 完成，其回调持有 self → 会话活到全部 op 走完才析构（生命周期不变量）。
    if (self && !pending_write_buf_.empty() && connection_ && connection_->is_open()) {
        auto payload = std::make_shared<std::string>(
            std::move(pending_write_buf_));
        pending_write_buf_.clear();
        auto flush_ex = connection_->executor();
        flush_ex->post(
            [self, payload] {
                if (self->connection_ && self->connection_->is_open()) {
                    self->connection_->async_write(
                        pr::net::buffer(*payload),
                        // handler 必须持 self：ssl 多阶段 op 在 socket 关闭后
                        // 仍会走错误阶段，会话必须活到本 op 全链走完
                        [self, payload](const std::error_code&,
                                        std::size_t) {});
                }
            });
    }

    try {
        if (connection_ && connection_->is_open()) {
            if (self) {
                auto close_ex = connection_->executor();
                close_ex->post([self] {
                    if (self->connection_) self->connection_->close();
                    LOG_SESSION_INFO("Session closed for {}", self->get_client_ip());
                });
            } else {
                connection_->close();
                LOG_SESSION_INFO("Session closed for {}", get_client_ip());
            }
        }
    } catch (const std::exception& e) {
        LOG_SESSION_ERROR("Error closing session: {}", e.what());
    }
}

// close_after_flush:见 session_base.h 注释。post 到连接 executor 排队,
// 与 do_async_write 的发起 post 同队列 FIFO —— 末条响应先上 wire,close 后行。
// 注意此处不能提前置 closed_(否则排在队列里的写 post 会被 closed_ 检查丢弃);
// 幂等去重由 post 内 close() 的 exchange 保证,与并发直呼 close() 竞态亦安全。
template <typename ConnectionType>
void SessionBase<ConnectionType>::close_after_flush() {
    if (closed_.load(std::memory_order_acquire)) return;   // 已关:快速返回
    if (!connection_) { close(); return; }                 // 析构期安全网路径
    auto self = this->shared_from_this();
    auto ex = connection_->executor();
    ex->post([self]() mutable { self->close(); });
}

template <typename ConnectionType>
std::string SessionBase<ConnectionType>::get_client_ip() const {
    if (client_address_.empty() && connection_) {
        try {
            client_address_ = connection_->get_remote_ip();
        } catch (const std::exception& e) {
            LOG_SESSION_ERROR("Error getting client IP: {}", e.what());
        }
    }
    return client_address_;
}

template <typename ConnectionType>
ConnectionType& SessionBase<ConnectionType>::get_connection() {
    return *connection_;
}

template <typename ConnectionType>
const ConnectionType& SessionBase<ConnectionType>::get_connection() const {
    return *connection_;
}

template <typename ConnectionType>
std::unique_ptr<ConnectionType> SessionBase<ConnectionType>::release_connection() {
    return std::move(connection_);
}

template <typename ConnectionType>
ServerBase* SessionBase<ConnectionType>::get_server() const {
    return m_server;
}

template <typename ConnectionType>
void SessionBase<ConnectionType>::set_server(ServerBase* server) {
    m_server = server;
}

template <typename ConnectionType>
bool SessionBase<ConnectionType>::is_closed() const {
    return closed_;
}

// ================================================================
// 3. 异步 I/O
// ================================================================
template <typename ConnectionType>
void SessionBase<ConnectionType>::handle_error(const std::error_code& error) {
    LOG_SESSION_ERROR("SessionBase Error: {}", error.message());
    close();
}

template <typename ConnectionType>
void SessionBase<ConnectionType>::do_async_read() {
    if (closed_ || !connection_) return;

    // 缓冲区已有完整行 → 返回，由外层 while 循环统一消费
    if (has_buffered_input()) return;

    // 发起序列化：asio 允许"close 有 pending op 的 socket"（取消语义），但
    // **禁止 initiate 与 close 并发**（未定义行为）。do_async_read 可能从
    // worker 线程（DB 回调续跑）进入，直接发起会与 IO 线程的 close 竞争；
    // post 到连接自己的 executor 与关闭动作同队列串行，post 内复查 closed_
    // 拦住"check 时还活着、排队期间被 close"的发起。
    auto self = this->shared_from_this();
    auto ex = connection_->executor();
    ex->post([self] {
        if (self->closed_ || !self->connection_) return;
        if (self->has_buffered_input()) return;
        if (self->read_in_progress_.exchange(true)) return;
        self->connection_->async_read(
            pr::net::buffer(self->read_buffer_),
            [self](
                const std::error_code& error, std::size_t bytes) mutable {
                self->read_in_progress_.store(false);
                if (self->closed_) return;

                // watchdog 回收点：timer 到期已置 close_requested_ 并 cancel 本读 → 这里
                // 以 operation_aborted 完成 → 见标志即正常 close（对端断电时唯一观察点）。
                if (self->close_requested_) { self->close(); return; }

                if (error) {
                    LOG_SESSION_ERROR("Error reading data: {}", error.message());
                    self->handle_error(error);
                    return;
                }

                if (bytes == 0) {
                    self->do_async_read();
                    return;
                }

                self->last_bytes_transferred_ = bytes;
                // 原始 TCP 数据追加到命令缓冲区（可能包含多行 + 不完整尾行）
                self->command_read_buffer_.append(
                    self->read_buffer_.data(), bytes);

                // 无换行数据的无界累积防线：单次 read() 受 read_buffer_（8KB）约束，
                // 内核侧由 TCP 接收窗口兜底，但应用层若永远等不到换行符，缓冲会
                // 随发送持续增长（SMTP DATA 单行无 CRLF 的 200MB 就从这里过）。
                // 超上限直接断开：超限数据不可能是合法命令/合法邮件。
                if (self->command_read_buffer_.size() > self->max_command_buffer_bytes()) {
                    LOG_SESSION_ERROR("Command buffer {} bytes without a complete line (limit {}), closing",
                                      self->command_read_buffer_.size(),
                                      self->max_command_buffer_bytes());
                    self->close();
                    return;
                }

                // 流水线消费：paused 时停止消费，等待 DB 回调排空
                bool dispatched_input = false;
                while (self->has_buffered_input() && !self->is_paused()) {
                    std::string line = self->extract_one_line();
                    self->trace_append_inbound(line);   // 连接追踪：在"移除点"记录收到的行
                    self->handle_read(line);
                    dispatched_input = true;
                    self->process_read();
                }
                // 半行尚未交给协议处理，没有响应回调会恢复读取。TCP/TLS 分片
                // （如 imaplib 分开发送 SASL 内容与 CRLF）必须继续读到完整输入。
                // 已分发命令仍尊重协议的响应驱动模式，避免重复发起读。
                if ((!dispatched_input || self->auto_continue_read()) &&
                    !self->is_paused() && !self->is_closed())
                    self->do_async_read();
            });
    });
}

template <typename ConnectionType>
void SessionBase<ConnectionType>::do_async_write(
    const std::string& data, WriteCallback callback)
{
    if (closed_ || !connection_) return;

    trace_append_outbound(data);   // 连接追踪：记录发出的响应

    // 还有流水线命令 → 累积响应，同步调用回调（回调中 do_async_read
    // 会取下一行 + process_read，链式消费直到缓冲区空）
    if (has_buffered_input()) {
        pending_write_buf_ += data;
        if (callback) {
            callback(this->shared_from_this(), std::error_code());
        }
        return;
    }

    // 发起序列化：同 do_async_read —— initiate 与 close 并发是 asio UB，
    // post 到连接 executor 串行，post 内复查 closed_（close 可能先到）。
    auto self = this->shared_from_this();
    auto payload = std::make_shared<std::string>(
        std::move(pending_write_buf_) + data);
    auto ex = connection_->executor();
    ex->post(
        [self, payload, cb = std::move(callback)]() mutable {
            if (self->closed_ || !self->connection_) return;
            self->connection_->async_write_with_delay(
                pr::net::buffer(*payload),
                self->compute_reply_delay(),
                [self, payload, cb = std::move(cb)](
                    const std::error_code& ec, std::size_t) mutable {
                    if (self->closed_) return;
                    if (ec) { self->handle_error(ec); return; }
                    if (cb) cb(self, ec);
                    else    self->do_async_read();
                });
        });
}

// ================================================================
// 3b. Watchdog 阶段/闲置超时
// ================================================================
template <typename ConnectionType>
std::chrono::milliseconds SessionBase<ConnectionType>::config_read_timeout() const {
    auto config = m_server ? m_server->config_snapshot() : nullptr;
    return std::chrono::milliseconds(config && config->read_timeout
                                    ? config->read_timeout * 1000u : 60000u);
}

// rearm 线程安全：把改 timer 的动作 post 到 io 线程执行。SMTP/IMAP 的
// handle_read 会从 worker 线程续跑路径（drain_buffered_commands，DB/commit 回调）
// 被调用，直接碰 timer 会和 io 线程 dispatch 竞态 → 一律经 post 收敛到 io。
template <typename ConnectionType>
void SessionBase<ConnectionType>::rearm(std::chrono::milliseconds timeout) {
    if (closed_ || !connection_) return;
    auto exec = connection_->executor();
    exec->post([self = this->shared_from_this(), timeout] {
        if (self->closed_ || !self->connection_) return;
        self->rearm_impl(timeout);
    });
}

template <typename ConnectionType>
void SessionBase<ConnectionType>::rearm_impl(std::chrono::milliseconds timeout) {
    if (!timeout_timer_)
        timeout_timer_ = connection_->executor()->make_timer();
    // expires_after 重排：旧的 async_wait 因到期时间改变而自发 operation_aborted，
    // 只剩最后一次 rearm 真正会触发 → 天然实现"单定时器、后设取代先设"。
    timeout_timer_->expires_after(timeout);
    timeout_timer_->async_wait(
        [self = this->shared_from_this()](const std::error_code& ec) {
            if (ec) return;                 // operation_aborted：被 rearm / close 取代
            if (self->closed_) return;
            self->on_watchdog_fire();
        });
}

// disarm 把 cancel post 回 io 线程，靠捕获 timer 自身 shared_ptr（而非 this/session）。
// 这样同时躲开两个坑：
//   1) 直接同步 cancel：close() 可能来自 ~SessionBase() 所在线程 ≠ 定时器 io 线程 → 在
//      别的线程改 io 对象，与 io 线程 dispatch 竞争 = 跨线程 UAF（ASan 实测于此崩）。
//   2) shared_from_this() + post：析构期对象已无 owner，shared_from_this 抛 bad_weak_ptr。
// 捕获 timer（shared_ptr 原子拷贝、不依赖 session owner）→ 定时器在 post 运行期间被
// 保活 → cancel 在它自己的 io 线程执行 → 都安全。析构期也成立：析构前先拷贝 timer 即可。
template <typename ConnectionType>
void SessionBase<ConnectionType>::disarm_timeout() {
    if (!timeout_timer_) return;
    auto timer = timeout_timer_;                       // 拷贝共享所有权（不依赖 session）
    auto ex = timer->executor();
    ex->post([timer]() { timer->cancel(); });
}

// io 线程触发（steady_timer handler 绑连接 executor）。
template <typename ConnectionType>
void SessionBase<ConnectionType>::on_watchdog_fire() {
    close_requested_.store(true, std::memory_order_release);
    // 强制挂起读完成：对端断电时读永不返回，cancel 制造一个 io 完成点；
    // do_async_read 完成回调看到 close_requested_ 即走正常 close。
    if (connection_ && connection_->is_open()) connection_->cancel();
}

// ================================================================
// 4. 命令缓冲与流水线
// ================================================================
template <typename ConnectionType>
std::string SessionBase<ConnectionType>::pop_buffered_line() {
    size_t nl = command_read_buffer_.find('\n');
    if (nl == std::string::npos) return "";
    std::string line = command_read_buffer_.substr(0, nl + 1);
    command_read_buffer_.erase(0, nl + 1);
    return line;
}

template <typename ConnectionType>
void SessionBase<ConnectionType>::drain_buffered_commands() {
    paused_ = false;
    while (has_buffered_input() && !paused_) {
        std::string line = extract_one_line();
        trace_append_inbound(line);   // 连接追踪：同上，在移除点记录
        handle_read(line);
        process_read();
    }
    // 注意: drain 只负责消费已缓冲的命令，不启动新的异步读。
    // 调用方必须在 drain 返回后自行判断是否需要 do_async_read()。
    //
    // 2026-10-21（IMAP APPEND 后会话挂死，缺陷3 根因之二）：响应写入时若命令
    // 缓冲非空，do_async_write 会把响应暂存 pending_write_buf_，等"下一次写入"
    // 合并冲刷。若缓冲随后被排空（典型：APPEND literal 之后的孤立 CRLF）且再无
    // 命令触发写入，暂存响应被永久扣住 —— 客户端等 tagged 响应，服务器读循环
    // 又未被武装，双向死等（生产 30s 无响应、journal 无 SELECT 日志的时序）。
    // 排空后缓冲已空且仍有暂存 → 立即冲刷；写完成回调顺带重新武装读。
    if (!paused_ && !closed_ && !has_buffered_input() && !pending_write_buf_.empty()) {
        do_async_write("", nullptr);
    }
}

template <typename ConnectionType>
bool SessionBase<ConnectionType>::has_buffered_input() const {
    // 默认检查 \r\n（IMAP）。SMTP 重载为检查 \n。
    return command_read_buffer_.find("\r\n") != std::string::npos;
}

template <typename ConnectionType>
std::string SessionBase<ConnectionType>::extract_one_line() {
    // 默认使用 \r\n。SMTP 重载为 \n（兼容仅发 LF 的客户端）。
    auto pos = command_read_buffer_.find("\r\n");
    if (pos == std::string::npos) return {};
    std::string line = command_read_buffer_.substr(0, pos + 2);
    command_read_buffer_.erase(0, pos + 2);
    return line;
}

template <typename ConnectionType>
std::string SessionBase<ConnectionType>::take_buffered_input() {
    std::string s = std::move(command_read_buffer_);
    command_read_buffer_.clear();
    return s;
}

// ================================================================
// 5. 认证与安全
// ================================================================
template <typename ConnectionType>
bool SessionBase<ConnectionType>::is_authenticated() const {
    return session_authenticated_;
}

template <typename ConnectionType>
void SessionBase<ConnectionType>::set_authenticated(bool v) {
    session_authenticated_ = v;
}

template <typename ConnectionType>
bool SessionBase<ConnectionType>::record_auth_failure_and_check() {
    auth_attempt_count_++;
    mark_session_suspicious();   // 认证失败是攻击信号，收尾未认证时计入 failed
    size_t max_attempts = 3;
    if (m_server) {
        auto cfg = m_server->config_snapshot();
        if (cfg) max_attempts = cfg->max_auth_attempts;
    }
    if (static_cast<size_t>(auth_attempt_count_) >= max_attempts) {
        LOG_SESSION_WARN("AUTH failures exceeded ({}/{}), closing session from {}",
            auth_attempt_count_, max_attempts, get_client_ip());
        return true;
    }
    return false;
}

// ── 5b. 错误码 ─────────────────────────────────────────────────
template <typename ConnectionType>
void SessionBase<ConnectionType>::set_error(SessionError e, const std::string& detail) {
    last_error_ = e;
    last_error_detail_ = detail;
}

template <typename ConnectionType>
SessionError SessionBase<ConnectionType>::get_error() const {
    return last_error_;
}

template <typename ConnectionType>
const std::string& SessionBase<ConnectionType>::get_error_detail() const {
    return last_error_detail_;
}

template <typename ConnectionType>
std::string SessionBase<ConnectionType>::error_message(SessionError e) const {
    switch (e) {
        case SessionError::None:           return "";
        case SessionError::AuthFailed:     return "Authentication failed";
        case SessionError::InvalidCommand: return "Invalid command";
        case SessionError::Timeout:        return "Connection timeout";
        case SessionError::Internal:       return "Internal server error";
    }
    return "Unknown error";
}

// ================================================================
// 连接追踪（诊断）：正常关闭丢弃，异常结束落盘
// ================================================================
template <typename ConnectionType>
void SessionBase<ConnectionType>::trace_maybe_save() {
    if (m_trace_buf.empty()) return;
    if (m_trace_clean_close) { m_trace_buf.clear(); return; }  // 正常关闭 → 丢弃

    // 异常结束 → 落盘到 <log_dir>/traces/
    try {
        std::filesystem::path dir;
        if (m_server) {
            auto cfg = m_server->config_snapshot();
            if (cfg && !cfg->log_file.empty())
                dir = std::filesystem::path(cfg->log_file).parent_path();
        }
        if (dir.empty()) dir = std::filesystem::path("/tmp/logs");
        dir /= "traces";
        std::filesystem::create_directories(dir);
        std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace);

        // 诊断期可能大量异常连接（如垃圾扫描器），限制文件数防磁盘膨胀：超 300 删最旧
        constexpr size_t kMaxTraceFiles = 300;
        try {
            std::vector<std::filesystem::path> files;
            for (auto& e : std::filesystem::directory_iterator(dir)) {
                if (e.is_regular_file() && e.path().extension() == ".txt")
                    files.push_back(e.path());
            }
            if (files.size() >= kMaxTraceFiles) {
                std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
                    return std::filesystem::last_write_time(a) < std::filesystem::last_write_time(b);
                });
                for (size_t i = 0; i + kMaxTraceFiles <= files.size(); ++i)
                    std::filesystem::remove(files[i]);
            }
        } catch (...) {}

        auto t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
        std::tm tm{};
        gmtime_r(&t, &tm);
        char ts[32];
        std::snprintf(ts, sizeof(ts), "%04d%02d%02d-%02d%02d%02d",
                      tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                      tm.tm_hour, tm.tm_min, tm.tm_sec);

        static std::atomic<uint64_t> seq{0};
        uint16_t lport = 0;
        if (connection_) {
            try { lport = connection_->get_local_port(); } catch (...) {}
        }
        std::string fname = "trace-" + std::string(ts) + "-" + get_client_ip()
                          + "-" + std::to_string(lport) + "-"
                          + std::to_string(seq.fetch_add(1)) + ".txt";
        std::ofstream of(dir / fname, std::ios::trunc);
        if (of.is_open()) {
            std::filesystem::permissions(dir / fname,
                std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                std::filesystem::perm_options::replace);
            of << "=== abnormal connection trace ===\n"
               << "client_ip: " << get_client_ip() << "\n"
               << "local_port: " << lport << "\n"
               << "auth: " << (session_authenticated_ ? "yes" : "no") << "\n"
               << "error: " << error_message(last_error_);
            if (!last_error_detail_.empty()) of << " (" << last_error_detail_ << ")";
            of << "\n--- conversation ---\n" << m_trace_buf << "\n";
            if (!of) LOG_SESSION_WARN("Failed to write abnormal connection trace: {}", fname);
        } else {
            LOG_SESSION_WARN("Failed to open abnormal connection trace: {}", fname);
        }
    } catch (const std::exception& e) {
        LOG_SESSION_WARN("Failed to save abnormal connection trace: {}", e.what());
    } catch (...) {
        LOG_SESSION_WARN("Failed to save abnormal connection trace: unknown error");
    }
    m_trace_buf.clear();
}

} // namespace pr

#endif // PR_FRAMEWORK_SESSION_BASE_TPP
