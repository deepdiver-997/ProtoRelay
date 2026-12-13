// SMTP benchmark client: blocking by default, optional loopback Asio multiplexing.
// Usage: smtp_client [--seq|--pipe] [--reuse] [--t SESSIONS] [--msgs M]
//   [--client-io-threads N]  (loopback, --seq --reuse)
//   [--offered-rate N] [--time-paced-progress]  (paced arrivals, one Asio reactor)
//   [--connection-stats]
//   [--host IPv4] [--port N|--ports N,N,...] [--local-ips IPv4,IPv4,...]
//   [--sender ADDRESS] [--recipients ADDRESS,ADDRESS,...] [--attachment-kib N]
//   [--time-data-ack] [--time-connection-setup]  (setup timing: blocking mode)
//   ./smtp_client                       # pipeline, per-conn, 4 threads, 50000 msgs
//   ./smtp_client --seq --reuse --t 4   # sequential, reuse, 4 threads
//   ./smtp_client --pipe --reuse --ports 20400,20401 --attachment-kib 512

#include <algorithm>
#include <array>
#include <atomic>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

static int tcp_connect(const char* local_ip, const char* host, int port, int timeout_sec) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    const auto fail = [fd] { close(fd); return -1; };
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    // Bind a loopback source IP so each IP has its own ephemeral port range.
    if (local_ip && local_ip[0]) {
        struct sockaddr_in local{};
        local.sin_family = AF_INET;
        if (inet_pton(AF_INET, local_ip, &local.sin_addr) != 1 ||
            bind(fd, (struct sockaddr*)&local, sizeof(local)) < 0) return fail();
    }

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) return fail();
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return fail();
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        if (errno != EINPROGRESS) return fail();
        struct pollfd ready{fd, POLLOUT, 0};
        if (poll(&ready, 1, timeout_sec * 1000) <= 0) return fail();
        int err = 0;
        socklen_t len = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0 || err) return fail();
    }
    if (fcntl(fd, F_SETFL, flags) < 0) return fail();
    const struct timeval timeout{timeout_sec, 0};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0) return fail();
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return fd;
}

class UnexpectedReply : public std::runtime_error {
public:
    UnexpectedReply(int expected, int actual)
        : std::runtime_error("unexpected SMTP reply: wanted " + std::to_string(expected) +
                             ", got " + std::to_string(actual)), code(actual) {}
    const int code;
};

static bool reply_continues(std::string_view reply, int code) {
    if (reply.empty() || reply.back() != '\n' || reply.find('\0') != std::string_view::npos)
        throw std::runtime_error("incomplete SMTP reply");
    reply.remove_suffix(1);
    if (!reply.empty() && reply.back() == '\r') reply.remove_suffix(1);
    if (reply.size() < 3 || !std::all_of(reply.begin(), reply.begin() + 3,
                                        [](char c) { return c >= '0' && c <= '9'; }))
        throw std::runtime_error("invalid SMTP status");
    const int actual = (reply[0] - '0') * 100 + (reply[1] - '0') * 10 + (reply[2] - '0');
    if (actual != code) throw UnexpectedReply(code, actual);
    if (reply.size() == 3 || reply[3] == ' ') return false;
    if (reply[3] != '-') throw std::runtime_error("invalid SMTP reply separator");
    return true;
}

struct ActiveConnections {
    std::atomic<std::size_t> live{0}, peak{0};
    void open() {
        const auto n = ++live;
        auto previous = peak.load();
        while (n > previous && !peak.compare_exchange_weak(previous, n)) {}
    }
    void close() { --live; }
};

class Connection {
public:
    Connection(const char* local_ip, const char* host, int port, int timeout_sec, ActiveConnections* stats)
        : fd_(tcp_connect(local_ip, host, port, timeout_sec)), stats_(stats) {
        if (fd_ < 0) throw std::runtime_error("connect failed");
        auto* file = fdopen(fd_, "r");
        if (!file) {
            close(fd_);
            throw std::runtime_error("fdopen failed");
        }
        input_.reset(file); // fclose owns the fd from here on
        if (stats_) stats_->open();
    }

    ~Connection() { if (stats_) stats_->close(); }

    void send(std::string_view data) const {
        while (!data.empty()) {
            const auto n = write(fd_, data.data(), data.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) throw std::runtime_error("write failed");
            data.remove_prefix(static_cast<std::size_t>(n));
        }
    }

    void expect(int code) const {
        char line[4096];
        for (;;) {
            if (!std::fgets(line, sizeof(line), input_.get())) {
                throw std::runtime_error("read failed");
            }
            if (!reply_continues(line, code)) return;
        }
    }

private:
    int fd_;
    std::unique_ptr<FILE, decltype(&std::fclose)> input_{nullptr, &std::fclose};
    ActiveConnections* stats_;
};

struct Message {
    std::string mail_from;
    std::string rcpt_to;
    std::string pipeline;
    std::string data_prefix;
};

struct BenchConfig {
    const char* host = "127.0.0.1";
    std::vector<int> ports = {25};
    int timeout = 5;
    int messages = 50000;
    int threads = 4; // Connection slots, and also thread count in blocking mode.
    int io_threads = 0;
    int offered_rate = 0;
    bool connection_stats = false;
    bool pipeline = true;
    bool reuse = false;
    bool continue_on_failure = false;
    bool time_data_ack = false;
    bool time_connection_setup = false;
    bool time_paced_progress = false;
    std::vector<std::string> local_ips = {"127.0.0.1"};
    std::vector<Message> mail;
    std::string attachment;
};

static int parse_int(std::string_view value, std::string_view option, int min, int max) {
    int number = 0;
    const auto end = value.data() + value.size();
    const auto result = std::from_chars(value.data(), end, number);
    if (result.ec != std::errc{} || result.ptr != end || number < min || number > max) {
        throw std::invalid_argument(std::string(option) + " requires an integer in " +
                                    std::to_string(min) + ".." + std::to_string(max));
    }
    return number;
}

static std::vector<std::string> parse_csv(std::string_view value, std::string_view option) {
    std::vector<std::string> items;
    for (;;) {
        const auto comma = value.find(',');
        const auto item = value.substr(0, comma);
        if (item.empty()) {
            throw std::invalid_argument(std::string(option) + " requires a comma-separated list with no empty entries");
        }
        items.emplace_back(item);
        if (comma == std::string_view::npos) return items;
        value.remove_prefix(comma + 1);
    }
}

static void validate_ipv4(const char* value, std::string_view option) {
    struct in_addr addr{};
    if (inet_pton(AF_INET, value, &addr) != 1) {
        throw std::invalid_argument(std::string(option) + " requires an IPv4 address");
    }
}

static void validate_mailbox(std::string_view value, std::string_view option) {
    constexpr std::string_view alnum = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    constexpr std::string_view local_chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!#$%&'*+-/=?^_`{|}~.";
    const auto at = value.find('@');
    if (at != std::string_view::npos && at != 0 && at <= 64 && at + 1 < value.size() && value.size() <= 254) {
        const auto local = value.substr(0, at);
        auto domain = value.substr(at + 1);
        if (local.front() != '.' && local.back() != '.' && local.find("..") == std::string_view::npos &&
            local.find_first_not_of(local_chars) == std::string_view::npos) {
            for (;;) {
                const auto dot = domain.find('.');
                const auto label = domain.substr(0, dot);
                if (label.empty() || label.size() > 63 || alnum.find(label.front()) == std::string_view::npos ||
                    alnum.find(label.back()) == std::string_view::npos ||
                    label.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-") != std::string_view::npos) {
                    break;
                }
                if (dot == std::string_view::npos) return;
                domain.remove_prefix(dot + 1);
            }
        }
    }
    throw std::invalid_argument(std::string(option) + " requires an unquoted ASCII mailbox (user@domain)");
}

static std::size_t parse_attachment_kib(std::string_view value) {
    std::size_t kib = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), kib);
    if (result.ec != std::errc{} || result.ptr != value.data() + value.size() ||
        kib > std::numeric_limits<std::size_t>::max() / 1024) {
        throw std::invalid_argument("--attachment-kib requires a non-negative integer size in KiB");
    }
    return kib;
}

static std::string build_attachment(std::size_t bytes) {
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    // The Base64 alphabet has no hyphens, so it cannot collide with the MIME delimiter.
    std::string body =
        "Date: Thu, 01 Jan 1970 00:00:00 +0000\r\n"
        "MIME-Version: 1.0\r\n"
        "Content-Type: multipart/mixed; boundary=\"smtp-bench-attachment\"\r\n"
        "\r\n"
        "--smtp-bench-attachment\r\n"
        "Content-Type: text/plain; charset=us-ascii\r\n"
        "\r\n"
        "hi\r\n"
        "--smtp-bench-attachment\r\n"
        "Content-Type: application/octet-stream; name=\"bench.bin\"\r\n"
        "Content-Disposition: attachment; filename=\"bench.bin\"\r\n"
        "Content-Transfer-Encoding: base64\r\n"
        "\r\n";
    // Generate deterministic bytes (offset modulo 256), up to 57 bytes per
    // line so the encoded lines are at most 76 characters, per MIME Base64.
    for (std::size_t offset = 0; offset < bytes;) {
        for (auto left = std::min(bytes - offset, std::size_t{57}); left != 0;) {
            const auto count = std::min(left, std::size_t{3});
            const unsigned a = offset & 0xff;
            const unsigned b = count >= 2 ? (offset + 1) & 0xff : 0;
            const unsigned c = count == 3 ? (offset + 2) & 0xff : 0;
            body += alphabet[a >> 2];
            body += alphabet[((a & 3) << 4) | (b >> 4)];
            body += count >= 2 ? alphabet[((b & 15) << 2) | (c >> 6)] : '=';
            body += count == 3 ? alphabet[c & 63] : '=';
            offset += count;
            left -= count;
        }
        body += "\r\n";
    }
    body += "--smtp-bench-attachment--\r\n.\r\n";
    return body;
}

static void prepare_messages(BenchConfig& cfg, std::size_t attachment_kib,
                             const std::string& sender_override, const std::vector<std::string>& recipients) {
    if (attachment_kib != 0) cfg.attachment = build_attachment(attachment_kib * 1024);
    constexpr std::size_t legacy_count = 10;
    const auto sender_count = sender_override.empty() ? legacy_count : 1;
    const auto recipient_count = recipients.empty() ? legacy_count : recipients.size();
    // Cache one complete cycle so overriding one side does not change the other side's rotation.
    cfg.mail.resize(std::lcm(sender_count, recipient_count));
    for (std::size_t i = 0; i < cfg.mail.size(); ++i) {
        const auto sender = sender_override.empty() ? "user" + std::to_string(i % legacy_count) + "@test.local"
                                                   : sender_override;
        const auto recipient = recipients.empty() ? "dest" + std::to_string(i % legacy_count) + "@test.local"
                                                  : recipients[i % recipient_count];
        auto& mail = cfg.mail[i];
        mail.mail_from = "MAIL FROM:<" + sender + ">\r\n";
        mail.rcpt_to = "RCPT TO:<" + recipient + ">\r\n";
        mail.pipeline = mail.mail_from + mail.rcpt_to + "DATA\r\n";
        mail.data_prefix = "From: " + sender + "\r\nTo: " + recipient + "\r\nSubject: b\r\n";
        if (cfg.attachment.empty()) mail.data_prefix += "\r\nhi\r\n.\r\n";
    }
}

using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::duration<double, std::milli>;

static void send_mail(const Connection& conn, const Message& mail, const BenchConfig& cfg,
                      Clock::time_point* data_end) {
    if (cfg.pipeline) {
        conn.send(mail.pipeline);
        conn.expect(250); // MAIL FROM
        conn.expect(250); // RCPT TO
    } else {
        conn.send(mail.mail_from);
        conn.expect(250);
        conn.send(mail.rcpt_to);
        conn.expect(250);
        conn.send("DATA\r\n");
    }
    conn.expect(354); // even in pipeline mode, only send the body after DATA is accepted
    conn.send(mail.data_prefix);
    conn.send(cfg.attachment);
    // Start after the complete DATA terminator has been handed to the socket.
    if (data_end) *data_end = Clock::now();
    conn.expect(250); // final DATA reply is the only confirmation of mail acceptance
}

struct WorkerStats {
    std::vector<double> accepted_ms;
    std::vector<double> data_ack_ms;
    std::vector<double> tcp_ms, greeting_ms;
    std::size_t failed = 0;
    std::size_t smtp_451 = 0;
    std::size_t other_smtp = 0;
    std::size_t transport_fail = 0;
    std::size_t unattempted = 0;
    std::size_t quit_errors = 0;
};

static int messages_for_worker(int idx, const BenchConfig& cfg) {
    return cfg.messages / cfg.threads + (idx < cfg.messages % cfg.threads ? 1 : 0);
}

static const Message& message_for(int lane, int index, const BenchConfig& cfg) {
    return cfg.mail[(static_cast<std::size_t>(lane) + index) % cfg.mail.size()];
}

static void record_failure(WorkerStats& stats, int reply, int skipped) {
    if (reply == 451) ++stats.smtp_451;
    else if (reply >= 0) ++stats.other_smtp;
    else ++stats.transport_fail;
    stats.failed += 1 + skipped;
    stats.unattempted += skipped;
}

static void record_acceptance(WorkerStats& stats, const BenchConfig& cfg, Clock::time_point started,
                              Clock::time_point data_end) {
    const auto accepted = Clock::now();
    stats.accepted_ms.push_back(Milliseconds(accepted - started).count());
    if (cfg.time_data_ack) stats.data_ack_ms.push_back(Milliseconds(accepted - data_end).count());
}

static void worker(int idx, const BenchConfig& cfg, WorkerStats& stats, ActiveConnections* active) {
    const auto& lip = cfg.local_ips[idx % cfg.local_ips.size()];
    // Keep all connections from one worker on the same node.
    const int port = cfg.ports[idx % cfg.ports.size()];
    const int n = messages_for_worker(idx, cfg);
    std::optional<Connection> conn;
    for (int i = 0; i < n; ++i) {
        const auto started = Clock::now();
        Clock::time_point data_end;
        try {
            if (!conn) {
                conn.emplace(lip.c_str(), cfg.host, port, cfg.timeout, active);
                const auto connected = cfg.time_connection_setup ? Clock::now() : Clock::time_point{};
                conn->expect(220);
                conn->send("EHLO t\r\n");
                conn->expect(250);
                if (cfg.time_connection_setup) {
                    const auto ready = Clock::now();
                    stats.tcp_ms.push_back(Milliseconds(connected - started).count());
                    stats.greeting_ms.push_back(Milliseconds(ready - connected).count());
                }
            }
            send_mail(*conn, message_for(idx, i, cfg), cfg, cfg.time_data_ack ? &data_end : nullptr);
        } catch (const std::exception& error) {
            const auto* reply = dynamic_cast<const UnexpectedReply*>(&error);
            const bool abort = cfg.reuse && !cfg.continue_on_failure;
            record_failure(stats, reply ? reply->code : -1, abort ? n - i - 1 : 0);
            if (abort) return;
            // A failed attempt is not retried here. Reconnect just for the next message.
            conn.reset();
            continue;
        }
        record_acceptance(stats, cfg, started, data_end);
        if (!cfg.reuse || i == n - 1) {
            try {
                conn->send("QUIT\r\n");
                conn->expect(221);
            } catch (const std::exception&) {
                // A bad QUIT is a session error, not a reversal of mail acceptance.
                ++stats.quit_errors;
            }
            conn.reset();
        }
    }
}

namespace asio = boost::asio;
using Tcp = asio::ip::tcp;
using Error = boost::system::error_code;

// Owned by the single paced reactor. The virtual arrival schedule never
// moves when a session is busy; only the actual dispatch can be delayed.
struct PacedRun {
    explicit PacedRun(const BenchConfig& config) : cfg(config) {
        if (!cfg.offered_rate) return;
        mail_lag.reserve(cfg.messages);
        due_data.reserve(cfg.messages);
        due_ack.reserve(cfg.messages);
        if (cfg.time_paced_progress) {
            data_us.reserve(cfg.messages);
            ack_us.reserve(cfg.messages);
        }
    }

    void start_schedule() {
        auto anchor = Clock::now();
        if (cfg.time_paced_progress) {
            const auto wall = std::chrono::system_clock::now();
            anchor += (Clock::now() - anchor) / 2;
            const auto unix_epoch = wall + std::chrono::milliseconds(1);
            epoch_us = std::chrono::duration_cast<std::chrono::microseconds>(unix_epoch.time_since_epoch()).count();
        }
        epoch = anchor + std::chrono::milliseconds(1);
    }

    Clock::time_point due(int ordinal) const {
        return epoch + std::chrono::nanoseconds(1'000'000'000LL * ordinal / cfg.offered_rate);
    }
    Clock::time_point end() const { return due(cfg.messages); }

    void start_mail(Clock::time_point scheduled, Clock::time_point now) {
        // Recover ordinary timer jitter without releasing an overdue burst
        // all at once. Window counters still expose any accumulated lag.
        next_start = now + std::chrono::nanoseconds(500'000'000LL / cfg.offered_rate);
        mail_lag.push_back(Milliseconds(now - scheduled).count());
        if (now < end()) ++mail_in_window;
    }
    void data_written(Clock::time_point scheduled, Clock::time_point now) {
        due_data.push_back(Milliseconds(now - scheduled).count());
        if (cfg.time_paced_progress) data_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(now - epoch).count());
        if (now < end()) ++data_in_window;
    }
    void ack(Clock::time_point scheduled, Clock::time_point now) {
        due_ack.push_back(Milliseconds(now - scheduled).count());
        if (cfg.time_paced_progress) ack_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(now - epoch).count());
        last_ack = now;
        if (now < end()) ++accepted_in_window;
    }

    const BenchConfig& cfg;
    Clock::time_point epoch{}, next_start{}, last_ack{};
    int connected_lanes = 0;
    int mail_in_window = 0, data_in_window = 0, accepted_in_window = 0;
    std::vector<double> mail_lag, due_data, due_ack;
    std::int64_t epoch_us = 0;
    std::vector<std::int64_t> data_us, ack_us;
};

// One reactor thread owns each lane. At most one socket operation and one
// message are outstanding per lane; timer callbacks never advance the SMTP FSM.
class AsyncLane {
public:
    AsyncLane(asio::io_context& io, int lane, const BenchConfig& cfg, WorkerStats& stats,
              ActiveConnections& active, PacedRun* paced)
        : socket_(io), timer_(io), cfg_(cfg), stats_(stats), active_(active), paced_(paced),
          lane_(lane), quota_(messages_for_worker(lane, cfg)),
          local_(asio::ip::make_address_v4(cfg.local_ips[lane % cfg.local_ips.size()]), 0),
          remote_(asio::ip::make_address_v4(cfg.host), cfg.ports[lane % cfg.ports.size()]) {
        if (paced_) launch_timer_.emplace(io);
    }

    void start() {
        if (!quota_) return;
        if (paced_) connect();
        else begin_mail();
    }

    void start_paced() { if (quota_) schedule_mail(); }

    void abort_paced() {
        if (index_ < quota_) {
            if (paced_inflight_) record_failure(stats_, -1, quota_ - index_ - 1);
            else stats_.unattempted += quota_ - index_;
            index_ = quota_;
        } else if (connected_ && reply_ == Reply::quit) {
            ++stats_.quit_errors;
        }
        close_socket();
    }

private:
    enum class Reply { greeting, ehlo, mail, rcpt, data, accepted, quit };

    void arm_timeout() {
        const auto generation = ++generation_;
        expired_ = false;
        timer_.expires_after(std::chrono::seconds(cfg_.timeout));
        timer_.async_wait([this, generation](const Error& error) {
            if (error || generation != generation_) return;
            expired_ = true;
            Error ignored;
            socket_.close(ignored); // The outstanding socket callback owns completion.
        });
    }

    bool finished_io(const Error& error) {
        ++generation_;
        timer_.cancel();
        return !error && !expired_;
    }

    void close_socket() {
        Error ignored;
        socket_.close(ignored);
        if (connected_) active_.close();
        connected_ = false;
        received_ = 0;
    }

    void failed(int reply = -1) {
        close_socket();
        if (reply_ == Reply::quit) {
            ++stats_.quit_errors;
            return;
        }
        if (paced_ && !paced_inflight_) return; // Failed before any scheduled attempt.
        ++index_;
        record_failure(stats_, reply, cfg_.continue_on_failure ? 0 : quota_ - index_);
        if (paced_) index_ = quota_; // Never replay; the remaining slots were not attempted.
        if (cfg_.continue_on_failure && index_ < quota_)
            asio::post(socket_.get_executor(), [this] { begin_mail(); });
    }

    const Message& message() const { return message_for(lane_, index_, cfg_); }

    void schedule_mail() {
        scheduled_ = paced_->due(index_ * cfg_.threads + lane_);
        launch_timer_->expires_at(std::max(scheduled_, paced_->next_start));
        launch_timer_->async_wait([this](const Error& error) {
            if (error) return;
            const auto now = Clock::now();
            if (now < std::max(scheduled_, paced_->next_start)) return schedule_mail();
            paced_->start_mail(scheduled_, now);
            started_ = now;
            paced_inflight_ = true;
            send(message().mail_from, Reply::mail);
        });
    }

    void begin_mail() {
        started_ = Clock::now();
        if (connected_) return send(message().mail_from, Reply::mail);
        connect();
    }

    void connect() {
        reply_ = Reply::greeting;
        Error error, ignored;
        socket_.open(Tcp::v4(), error);
        if (error) return failed();
        socket_.set_option(Tcp::socket::reuse_address(true), ignored);
        socket_.bind(local_, error);
        if (error) return failed();
        arm_timeout();
        socket_.async_connect(remote_, [this](const Error& ec) {
            if (!finished_io(ec)) return failed();
            Error ignored;
            socket_.set_option(Tcp::no_delay(true), ignored);
            connected_ = true;
            active_.open();
            read_reply();
        });
    }

    void send(std::string_view bytes, Reply reply, std::string_view tail = {}) {
        reply_ = reply;
        write_ = bytes;
        tail_ = tail;
        write_some();
    }

    void write_some() {
        if (write_.empty()) {
            write_ = tail_;
            tail_ = {};
        }
        if (write_.empty()) {
            if (reply_ == Reply::accepted) {
                data_end_ = Clock::now();
                if (paced_) paced_->data_written(scheduled_, data_end_);
            }
            read_reply();
            return;
        }
        // As with SO_SNDTIMEO/SO_RCVTIMEO, restart the timeout after progress.
        arm_timeout();
        socket_.async_write_some(asio::buffer(write_.data(), write_.size()), [this](const Error& ec, std::size_t n) {
            if (!finished_io(ec) || n == 0) return failed();
            write_.remove_prefix(n);
            write_some();
        });
    }

    int expected() const {
        switch (reply_) {
        case Reply::greeting: return 220;
        case Reply::data: return 354;
        case Reply::quit: return 221;
        default: return 250;
        }
    }

    void read_reply() {
        auto begin = input_.begin();
        for (;;) {
            const auto end = begin + received_;
            const auto line_end = std::find(begin, end, '\n');
            if (line_end == end) break;
            const auto len = static_cast<std::size_t>(line_end - begin + 1);
            bool more;
            try { more = reply_continues({input_.data(), len}, expected()); }
            catch (const UnexpectedReply& error) { return failed(error.code); }
            catch (const std::runtime_error&) { return failed(); }
            received_ -= len;
            if (received_) std::memmove(input_.data(), input_.data() + len, received_);
            if (!more) return next();
        }
        if (received_ == input_.size()) return failed();
        arm_timeout();
        socket_.async_read_some(asio::buffer(input_.data() + received_, input_.size() - received_),
            [this](const Error& ec, std::size_t n) {
                if (!finished_io(ec) || n == 0) return failed();
                received_ += n;
                read_reply();
            });
    }

    void next() {
        switch (reply_) {
        case Reply::greeting: return send("EHLO t\r\n", Reply::ehlo);
        case Reply::ehlo:
            if (paced_) { ++paced_->connected_lanes; return; }
            return send(message().mail_from, Reply::mail);
        case Reply::mail: return send(message().rcpt_to, Reply::rcpt);
        case Reply::rcpt: return send("DATA\r\n", Reply::data);
        case Reply::data: return send(message().data_prefix, Reply::accepted, cfg_.attachment);
        case Reply::accepted:
            if (paced_) {
                paced_->ack(scheduled_, Clock::now());
                paced_inflight_ = false;
            }
            record_acceptance(stats_, cfg_, started_, data_end_);
            if (++index_ < quota_) {
                if (paced_) return schedule_mail();
                return begin_mail();
            }
            return send("QUIT\r\n", Reply::quit);
        case Reply::quit: return close_socket();
        }
    }

    Tcp::socket socket_;
    asio::steady_timer timer_;
    const BenchConfig& cfg_;
    WorkerStats& stats_;
    ActiveConnections& active_;
    PacedRun* const paced_;
    std::optional<asio::steady_timer> launch_timer_;
    bool paced_inflight_ = false;
    Clock::time_point scheduled_{};
    const int lane_, quota_;
    const Tcp::endpoint local_, remote_;
    int index_ = 0;
    Reply reply_ = Reply::greeting;
    bool connected_ = false, expired_ = false;
    std::uint64_t generation_ = 0;
    std::array<char, 4095> input_{};
    std::size_t received_ = 0;
    std::string_view write_, tail_;
    Clock::time_point started_, data_end_;
};

static void multiplex(int shard, const BenchConfig& cfg, std::vector<WorkerStats>& stats,
                      ActiveConnections& active, PacedRun* paced) {
    asio::io_context io(1);
    std::vector<std::unique_ptr<AsyncLane>> lanes;
    for (int lane = shard; lane < cfg.threads; lane += cfg.io_threads) {
        lanes.push_back(std::make_unique<AsyncLane>(io, lane, cfg, stats[lane], active, paced));
        lanes.back()->start();
    }
    if (!paced) { io.run(); return; }
    const auto grace = std::chrono::seconds(2 * cfg.timeout);
    io.run_for(grace);
    if (!io.stopped() || paced->connected_lanes != std::min(cfg.threads, cfg.messages)) {
        for (auto& lane : lanes) lane->abort_paced();
        return;
    }
    // No session can start MAIL until every participating lane finished EHLO.
    paced->start_schedule();
    io.restart();
    for (auto& lane : lanes) lane->start_paced();
    io.run_until(paced->end() + grace);
    if (!io.stopped()) for (auto& lane : lanes) lane->abort_paced();
}

static void latency_percentiles(std::vector<double>& samples, double& p50_ms, double& p99_ms) {
    p50_ms = p99_ms = 0;
    const auto n = samples.size();
    if (n == 0) return;
    // Nearest ranks without rounding or overflow.
    const auto p99 = samples.begin() + (n - n / 100 - 1);
    std::nth_element(samples.begin(), p99, samples.end());
    p99_ms = *p99;
    const auto p50 = samples.begin() + (n - n / 2 - 1);
    if (p50 != p99) std::nth_element(samples.begin(), p50, p99);
    p50_ms = *p50;
}

int main(int argc, char* argv[]) try {
    BenchConfig cfg;
    std::size_t attachment_kib = 0;
    std::string sender;
    std::vector<std::string> recipients;
    std::string_view port_option;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        const auto value = [&]() -> const char* {
            if (i + 1 == argc) throw std::invalid_argument("missing value for " + std::string(a));
            return argv[++i];
        };
        if (a == "--seq") cfg.pipeline = false;
        else if (a == "--pipe") cfg.pipeline = true;
        else if (a == "--reuse") cfg.reuse = true;
        else if (a == "--continue-on-failure") cfg.continue_on_failure = true;
        else if (a == "--time-data-ack") cfg.time_data_ack = true;
        else if (a == "--time-connection-setup") cfg.time_connection_setup = true;
        else if (a == "--time-paced-progress") cfg.time_paced_progress = true;
        else if (a == "--connection-stats") cfg.connection_stats = true;
        else if (a == "--client-io-threads") cfg.io_threads = parse_int(value(), a, 1, 8);
        else if (a == "--offered-rate") cfg.offered_rate = parse_int(value(), a, 1, 100000);
        else if (a == "--t") cfg.threads = parse_int(value(), a, 1, std::numeric_limits<int>::max());
        else if (a == "--msgs") cfg.messages = parse_int(value(), a, 0, std::numeric_limits<int>::max());
        else if (a == "--port" || a == "--ports") {
            if (!port_option.empty() && port_option != a) {
                throw std::invalid_argument("--port and --ports are mutually exclusive");
            }
            port_option = a;
            if (a == "--port") {
                cfg.ports = {parse_int(value(), a, 1, 65535)};
            } else {
                cfg.ports.clear();
                std::unordered_set<int> seen;
                for (const auto& item : parse_csv(value(), a)) {
                    const auto port = parse_int(item, a, 1, 65535);
                    if (!seen.insert(port).second) throw std::invalid_argument("--ports requires distinct ports");
                    cfg.ports.push_back(port);
                }
            }
        } else if (a == "--host") {
            cfg.host = value();
            validate_ipv4(cfg.host, a);
        } else if (a == "--attachment-kib") {
            attachment_kib = parse_attachment_kib(value());
        } else if (a == "--local-ips") {
            cfg.local_ips = parse_csv(value(), a);
            for (const auto& ip : cfg.local_ips) validate_ipv4(ip.c_str(), a);
        } else if (a == "--sender") {
            sender = value();
            validate_mailbox(sender, a);
        } else if (a == "--recipients") {
            recipients = parse_csv(value(), a);
            for (const auto& recipient : recipients) validate_mailbox(recipient, a);
        } else {
            throw std::invalid_argument("unknown option: " + std::string(a));
        }
    }
    if (cfg.ports.size() > static_cast<std::size_t>(cfg.threads)) {
        throw std::invalid_argument("--t must provide at least one worker per port");
    }
    if (cfg.time_connection_setup && cfg.io_threads) {
        throw std::invalid_argument("--time-connection-setup requires the blocking client");
    }
    if (cfg.io_threads) {
        const auto loopback = [](const auto& ip) { return asio::ip::make_address_v4(ip).is_loopback(); };
        if (cfg.pipeline || !cfg.reuse || cfg.threads > 256 || cfg.io_threads > cfg.threads || !loopback(cfg.host) ||
            !std::all_of(cfg.local_ips.begin(), cfg.local_ips.end(), loopback)) {
            throw std::invalid_argument("--client-io-threads requires loopback, --seq --reuse, and 1..256 sessions");
        }
        cfg.connection_stats = true;
    }
    if (cfg.time_paced_progress && !cfg.offered_rate) {
        throw std::invalid_argument("--time-paced-progress requires --offered-rate");
    }
    // The larger pressure cohort is for the tiny built-in DATA body only.
    const int paced_message_cap = attachment_kib == 0 ? 32768 : 8192;
    if (cfg.offered_rate && (cfg.io_threads != 1 || cfg.continue_on_failure || cfg.ports.size() != 1 ||
                             cfg.messages < 1 || cfg.messages > paced_message_cap ||
                             cfg.messages > 60 * cfg.offered_rate || attachment_kib > 64)) {
        throw std::invalid_argument("--offered-rate requires one literal loopback reactor and port, no continue-on-failure, "
                                    "at most 60 seconds of arrivals, and 1..32768 messages without an attachment "
                                    "or 1..8192 with a <=64 KiB attachment");
    }
    // A peer may close early after rejecting a command; handle it as a write failure.
    std::signal(SIGPIPE, SIG_IGN);
    prepare_messages(cfg, attachment_kib, sender, recipients);

    std::vector<WorkerStats> stats(cfg.threads);
    ActiveConnections active;
    PacedRun paced(cfg);
    const int thread_count = cfg.io_threads ? cfg.io_threads : cfg.threads;
    std::vector<std::thread> threads;
    std::vector<std::exception_ptr> errors(cfg.io_threads);
    threads.reserve(thread_count);
    for (int i = 0; i < cfg.threads; ++i) {
        const auto n = messages_for_worker(i, cfg);
        stats[i].accepted_ms.reserve(n);
        if (cfg.time_data_ack) stats[i].data_ack_ms.reserve(n);
        if (cfg.time_connection_setup) {
            stats[i].tcp_ms.reserve(cfg.reuse ? std::min(n, 1) : n);
            stats[i].greeting_ms.reserve(cfg.reuse ? std::min(n, 1) : n);
        }
    }
    const auto t0 = Clock::now();
    try {
        for (int i = 0; i < thread_count; ++i) {
            if (cfg.io_threads) {
                threads.emplace_back([&, i] {
                    try { multiplex(i, cfg, stats, active, cfg.offered_rate ? &paced : nullptr); }
                    catch (...) { errors[i] = std::current_exception(); }
                });
            } else {
                threads.emplace_back(worker, i, std::cref(cfg), std::ref(stats[i]), cfg.connection_stats ? &active : nullptr);
            }
        }
    } catch (...) {
        for (auto& t : threads) t.join();
        throw;
    }
    for (auto& t : threads) t.join();
    for (const auto& error : errors) if (error) std::rethrow_exception(error);
    const double elapsed = std::chrono::duration<double>(Clock::now() - t0).count();

    std::vector<double> accepted_ms, data_ack_ms, tcp_ms, greeting_ms;
    std::size_t failed = 0, smtp_451 = 0, other_smtp = 0, transport_fail = 0, unattempted = 0, quit_errors = 0;
    for (const auto& part : stats) {
        accepted_ms.insert(accepted_ms.end(), part.accepted_ms.begin(), part.accepted_ms.end());
        if (cfg.time_data_ack) data_ack_ms.insert(data_ack_ms.end(), part.data_ack_ms.begin(), part.data_ack_ms.end());
        if (cfg.time_connection_setup) {
            tcp_ms.insert(tcp_ms.end(), part.tcp_ms.begin(), part.tcp_ms.end());
            greeting_ms.insert(greeting_ms.end(), part.greeting_ms.begin(), part.greeting_ms.end());
        }
        failed += part.failed;
        smtp_451 += part.smtp_451;
        other_smtp += part.other_smtp;
        transport_fail += part.transport_fail;
        unattempted += part.unattempted;
        quit_errors += part.quit_errors;
    }
    const auto accepted = accepted_ms.size();
    double p50_ms, p99_ms;
    latency_percentiles(accepted_ms, p50_ms, p99_ms);
    std::cout << "pipe=" << (cfg.pipeline ? 'Y' : 'N')
              << " reuse=" << (cfg.reuse ? 'Y' : 'N')
              << " threads=" << thread_count
              << " total=" << (accepted + failed) << " ok=" << accepted << " fail=" << failed
              << " elapsed=" << elapsed << "s rate="
              << (elapsed > 0 ? static_cast<std::size_t>(accepted / elapsed) : 0)
              << " msg/s p99_ms=" << p99_ms << " p50_ms=" << p50_ms << " quit_errors=" << quit_errors
              << " smtp_451=" << smtp_451 << " other_smtp=" << other_smtp
              << " transport_fail=" << transport_fail << " unattempted=" << unattempted << '\n';
    if (cfg.time_data_ack) {
        double data_ack_p50_ms, data_ack_p99_ms;
        latency_percentiles(data_ack_ms, data_ack_p50_ms, data_ack_p99_ms);
        std::cout << "data_ack_n=" << data_ack_ms.size() << " data_ack_p50_ms=" << data_ack_p50_ms
                  << " data_ack_p99_ms=" << data_ack_p99_ms << '\n';
    }
    if (cfg.time_connection_setup) {
        double tcp_p50, tcp_p99, greeting_p50, greeting_p99;
        latency_percentiles(tcp_ms, tcp_p50, tcp_p99);
        latency_percentiles(greeting_ms, greeting_p50, greeting_p99);
        std::cout << "setup_n=" << tcp_ms.size() << " tcp_p50_ms=" << tcp_p50 << " tcp_p99_ms=" << tcp_p99
                  << " greeting_p50_ms=" << greeting_p50 << " greeting_p99_ms=" << greeting_p99 << '\n';
    }
    if (cfg.connection_stats) {
        std::cout << "client_transport=" << (cfg.io_threads ? "multiplex" : "blocking")
                  << " sessions=" << cfg.threads << " peak_live=" << active.peak.load() << '\n';
    }
    if (cfg.offered_rate) {
        double mail_p50, mail_p99, data_p50, data_p99, ack_p50, ack_p99;
        latency_percentiles(paced.mail_lag, mail_p50, mail_p99);
        latency_percentiles(paced.due_data, data_p50, data_p99);
        latency_percentiles(paced.due_ack, ack_p50, ack_p99);
        std::cout << "SMTP_PACED_V1 offered_rate=" << cfg.offered_rate << " scheduled=" << cfg.messages
                  << " connected_lanes=" << paced.connected_lanes << " mail_started=" << paced.mail_lag.size()
                  << " data_written=" << paced.due_data.size() << " accepted=" << paced.due_ack.size()
                  << " mail_in_window=" << paced.mail_in_window << " data_in_window=" << paced.data_in_window
                  << " accepted_in_window=" << paced.accepted_in_window
                  << " schedule_ms=" << Milliseconds(paced.end() - paced.epoch).count()
                  << " confirm_elapsed_ms=" << (accepted ? Milliseconds(paced.last_ack - paced.epoch).count() : 0)
                  << " mail_lag_p50_ms=" << mail_p50 << " mail_lag_p99_ms=" << mail_p99
                  << " due_data_p50_ms=" << data_p50 << " due_data_p99_ms=" << data_p99
                  << " due_ack_p50_ms=" << ack_p50 << " due_ack_p99_ms=" << ack_p99 << '\n';
        if (cfg.time_paced_progress) {
            const auto print_ticks = [](const auto& ticks) {
                const char* sep = "";
                for (auto tick : ticks) { std::cout << sep << tick; sep = ","; }
            };
            // The reactor records chronological callbacks; writing only after it
            // has finished avoids driving the fixture with per-event stdio.
            std::cout << "SMTP_PACED_PROGRESS_V1 epoch_us=" << paced.epoch_us << " data_us=";
            print_ticks(paced.data_us);
            std::cout << " ack_us=";
            print_ticks(paced.ack_us);
            std::cout << '\n';
        }
    }
    return failed != 0 || quit_errors != 0 || (cfg.offered_rate && unattempted != 0) ? 1 : 0;
} catch (const std::exception& error) {
    std::cerr << "smtp_client: " << error.what() << '\n';
    return 2;
}
