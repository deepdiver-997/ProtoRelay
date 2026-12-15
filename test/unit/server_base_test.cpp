#include "test_temp_dir.h"
// pr::ServerBase 单元测试：生命周期状态、连接计数、入侵检测集成、配置热重载、
// DNS 注入、metrics 端到端。
//
// Inject small test pools and a router; reload tests exercise full typed-config parsing
// without creating any storage, database resources, or protocol listeners.
#undef NDEBUG
#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "framework/thread_pool/worker_thread_pool.h"
#include "framework/db/db_pool.h"
#include "mail_system/back/router/static_shard_router.h"
#include "mail_system/back/storage/i_storage_provider.h"
#include "framework/metrics_server.h"
#include "framework/net/dns_resolver.h"
#include "framework/net/server_transport.h"
#include "mail_system/back/mailServer/mail_server_base.h"
#include "mail_system/back/server_config.h"
#include "framework/session_base.h"
#include "framework/connection/tcp_connection.h"
#include "framework/thread_pool/io_thread_pool.h"

using namespace mail_system;

namespace {

// IDnsResolver 最小空实现 — A2 DNS 注入测试要注入一个具体子类
struct StubDnsResolver : pr::IDnsResolver {
    void async_resolve_mx(const std::string&, pr::MxCallback cb) override  { cb({}); }
    void async_resolve_host(const std::string&, pr::AddrCallback cb) override { cb({}); }
    void async_resolve_txt(const std::string&, pr::TxtCallback cb) override { cb({}); }
    void async_resolve_ptr(const std::string&, pr::PtrCallback cb) override { cb({}); }
};

int g_pass = 0, g_fail = 0;
void expect_true(bool c, const char* what) {
    if (c) { g_pass++; }
    else { g_fail++; std::printf("  FAIL %s\n", what); }
}

std::filesystem::path tmp_dir() {
    return test_support::temp_root() / "protorelay_server_base_test";
}

// pr::ServerBase 是抽象基类：实现纯虚接口的最小具体子类
struct TestServerBase : TypedMailServerBase<ImapConfig> {
    TestServerBase(const ImapConfig& c,
                   std::shared_ptr<pr::ThreadPoolBase> io,
                   std::shared_ptr<pr::ThreadPoolBase> worker,
                   std::shared_ptr<router::IShardRouter> router)
        : TypedMailServerBase(c, io, worker, router) {}
    void start() override {}
    bool should_reject_connection(std::string& reason, const std::string&) const override {
        reason.clear();
        return false;
    }
    // 暴露 protected 启动方法供测试调
    using pr::ServerBase::start_metrics_server;
    using pr::ServerBase::stop_metrics_server;
};

// Deterministic lifecycle probe: no sockets or IO threads are created.
struct MetricsStopProbeTransport : pr::net::IServerTransport {
    std::shared_ptr<bool> stopped;
    std::vector<pr::ListenerConfig> configured;
    MetricsStopProbeTransport(std::shared_ptr<bool> state, std::vector<pr::ListenerConfig> listeners)
        : stopped(std::move(state)), configured(std::move(listeners)) {}
    const std::vector<pr::ListenerConfig>& listeners() const override { return configured; }
    void start(AcceptHandler) override {}
    void stop() override { *stopped = true; }
    void configure_tls(const pr::net::TlsConfig&) override {}
    std::unique_ptr<pr::IConnection> upgrade_tls(std::unique_ptr<pr::IConnection> connection) override {
        return connection;
    }
};
struct MetricsStopProbeRuntime : pr::ThreadPoolBase, pr::net::IServerTransportProvider {
    std::shared_ptr<bool> stopped = std::make_shared<bool>(false);
    void start() override {}
    void stop(bool = true) override {}
    size_t thread_count() const override { return 1; }
    bool is_running() const override { return true; }
    void post_impl(std::function<void()> task) override { task(); }
    std::unique_ptr<pr::net::IServerTransport> make_server_transport(
            const pr::net::ServerTransportConfig& config) override {
        return std::make_unique<MetricsStopProbeTransport>(stopped, config.listeners);
    }
};
struct MetricsLifetimeRouter : router::IShardRouter {
    std::shared_ptr<bool> stopped, released_after_stop;
    MetricsLifetimeRouter(std::shared_ptr<bool> stop, std::shared_ptr<bool> released)
        : stopped(std::move(stop)), released_after_stop(std::move(released)) {}
    ~MetricsLifetimeRouter() override { *released_after_stop = *stopped; }
    int route(const std::string&) override { return -1; }
    size_t shard_count() const override { return 0; }
    const char* name() const override { return "lifetime-probe"; }
    std::shared_ptr<pr::DBPool> get_db_pool(size_t) override { return {}; }
    std::shared_ptr<pr::storage::IStorageProvider> get_storage(size_t) override { return {}; }
};

// 手写 HTTP GET：拼 HTTP/1.1 请求 + 解析 body。不用 libcurl。
// 返回 HTTP 响应体（剥离 status line + headers），连接失败返空。
std::string http_get(const std::string& host, uint16_t port, const std::string& path) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return {};
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, host.c_str(), &addr.sin_addr);

    timeval tv{3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return {};
    }

    std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n\r\n";
    if (::send(fd, req.data(), req.size(), 0) <= 0) { ::close(fd); return {}; }

    std::string raw;
    char buf[4096];
    while (true) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);

    auto hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string::npos) return {};
    return raw.substr(hdr_end + 4);
}

ImapConfig make_cfg() {
    ImapConfig cfg;
    cfg.use_database                = false;
    cfg.storage.provider            = "null";       // 不写盘
    cfg.io_thread_count             = 1;
    cfg.worker_thread_count         = 1;
    cfg.metrics_enabled             = false;
    cfg.system_domain               = "test.local";
    cfg.intrusion_detection_enabled = false;
    cfg.log_level                   = "off";
    cfg.log_to_file                 = false;   // 避免空 log_file 触发 spdlog 打开失败噪音
    cfg.listeners.emplace_back(pr::ListenerType::TCP, 25);
    return cfg;
}

void write_reload_config(const std::filesystem::path& path, const nlohmann::json& overrides = nlohmann::json::object(),
                         uint16_t port = 25, const nlohmann::json& imap = nlohmann::json::object(),
                         const char* storage_provider = "null") {
    using nlohmann::json;
    // Use a different resources file for each candidate so concurrent reloads do not
    // race fixture setup, and each one can be checked against the assembled resources.
    const auto resources = path.filename().string() + ".resources.json";
    std::ofstream(path.parent_path() / resources) << json{
        {"config_version", 2}, {"use_database", false}, {"system_domain", "test.local"},
        {"storage", {{"provider", storage_provider}}}};
    json transport = {{"io_thread_count", 1}, {"worker_thread_count", 1}, {"log_to_file", false}};
    transport.update(overrides);
    std::ofstream(path) << json{
        {"config_version", 2}, {"protocol", "imap"}, {"resources_file", resources},
        {"transport", transport}, {"listeners", {{{"type", "tcp"}, {"port", port}}}}, {"imap", imap}};
}

} // namespace

int main() {
    std::printf("server_base_test\n");
    // 纯 DI：全部用例共享一套最小资源（池已 start + 空 router）
    auto io_pool = std::make_shared<pr::IOThreadPool>(1);
    io_pool->start();
    auto wk_pool = std::make_shared<pr::WorkerThreadPool>(1);
    wk_pool->start();
    auto null_router = std::make_shared<router::StaticShardRouter>(
        std::vector<std::pair<std::string, int>>{}, 0,
        std::vector<std::shared_ptr<pr::DBPool>>{},
        std::vector<std::shared_ptr<storage::IStorageProvider>>{});

    // 纯 DI 契约：缺资源必须响亮抛 invalid_argument，绝不悄悄自建（2026-10-18）
    {
        int threw = 0;
    try { TestServerBase b(make_cfg(), nullptr, wk_pool, null_router); (void)b; }
        catch (const std::invalid_argument&) { ++threw; }
    try { TestServerBase b(make_cfg(), io_pool, nullptr, null_router); (void)b; }
        catch (const std::invalid_argument&) { ++threw; }
    try { TestServerBase b(make_cfg(), io_pool, wk_pool, nullptr); (void)b; }
        catch (const std::invalid_argument&) { ++threw; }
        expect_true(threw == 3, "null resource -> loud invalid_argument (x3)");
    }

    auto dir = tmp_dir();
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    // Mail reload must publish one snapshot to protocol and generic session code.
    {
        TestServerBase server(make_cfg(), io_pool, wk_pool, null_router);
        auto path = dir / "snapshot.json";
        const auto old = server.typed_config_snapshot();
        write_reload_config(path, {{"read_timeout", 17}, {"log_level", "off"}}, 25, {{"idle_poll_interval_ms", 2400}});
        expect_true(server.reload_config(path.string()), "mail reload succeeds");
        pr::ServerBase& generic = server;
        expect_true(generic.config_snapshot()->read_timeout == 17,
                    "generic sessions see the published mail configuration");
        const auto typed = server.typed_config_snapshot();
        const auto generic_snapshot = generic.config_snapshot();
        expect_true(generic_snapshot.get() == typed.get() &&
                    !generic_snapshot.owner_before(typed) && !typed.owner_before(generic_snapshot),
                    "mail and framework share the same configuration snapshot and ownership");
        expect_true(typed->idle_poll_interval_ms == 2400 && old->idle_poll_interval_ms == 1000 &&
                    old->read_timeout == 60,
                    "IMAP reads the latest generation and old snapshots stay immutable");
        write_reload_config(path);
        expect_true(server.reload_config() && server.typed_config_snapshot()->read_timeout == 60 &&
                    server.typed_config_snapshot()->idle_poll_interval_ms == 1000,
                    "omitted live settings reset to fresh defaults");
    }

    // The mail layer must quiesce metrics before releasing router/config state,
    // including a server whose lifecycle is still Paused.
    {
        auto runtime = std::make_shared<MetricsStopProbeRuntime>();
        auto released_after_stop = std::make_shared<bool>(false);
        auto cfg = make_cfg();
        cfg.metrics_enabled = true;
        {
            auto router = std::make_shared<MetricsLifetimeRouter>(runtime->stopped, released_after_stop);
            TestServerBase server(cfg, runtime, wk_pool, std::move(router));
            server.start_metrics_server();
            expect_true(!*runtime->stopped, "metrics started while server paused");
        }
        expect_true(*runtime->stopped && *released_after_stop,
                    "metrics stopped before mail router destruction");
        expect_true(runtime->is_running() && wk_pool->is_running(), "shared runtimes remain running");
    }

    // 1. 构造 + 生命周期状态
    {
        TestServerBase server(make_cfg(), io_pool, wk_pool, null_router);
        expect_true(server.get_state() == pr::ServerState::Paused,
                    "ctor leaves server Paused");
        expect_true(server.m_domain == "test.local", "domain from config");
        expect_true(server.get_shard_router() != nullptr, "shard router built");
        expect_true(server.get_dns_resolver() == nullptr, "no dns resolver by default");
        expect_true(server.get_mailbox_cache() == nullptr, "no mailbox cache by default");

        server.request_stop();
        expect_true(server.get_state() == pr::ServerState::Pausing,
                    "request_stop -> Pausing");
    }

    // 2. 连接计数
    {
        TestServerBase server(make_cfg(), io_pool, wk_pool, null_router);
        server.increment_connection_count();
        expect_true(server.active_connections_.load() == 1, "active +1");
        server.decrement_connection_count();
        expect_true(server.active_connections_.load() == 0, "active back to 0");
        server.increment_connections_total();
        server.increment_connections_rejected();
        server.increment_mails_accepted();
        expect_true(server.connections_total_.load() == 1, "total connections");
        expect_true(server.connections_rejected_total_.load() == 1, "rejected total");
        expect_true(server.mails_accepted_total_.load() == 1, "mails accepted total");
    }

    // 3. metrics 缺失时 push_* 安全 no-op
    {
        TestServerBase server(make_cfg(), io_pool, wk_pool, null_router);
        server.push_metric_gauge("g", {}, 1.0);
        server.push_metric_counter("c", {}, 1);
        server.push_metric_observe("o", {}, 1.0);
        expect_true(server.get_metrics().expired() || server.get_metrics().lock() == nullptr,
                    "no metrics server when disabled");
    }

    // 4. 入侵检测集成：会话结束记录 → 达标封禁
    {
        auto cfg = make_cfg();
        cfg.intrusion_detection_enabled = true;
        cfg.intrusion_ban_threshold      = 3;
        // ctor 会 restore data_file（默认相对 CWD），指向测试临时目录保证隔离
        cfg.intrusion_data_file = (dir / "intrusion_reload_state.json").string();
        TestServerBase server(cfg, io_pool, wk_pool, null_router);
        server.m_intrusionDetector.set_enabled(true);
        server.m_intrusionDetector.set_ban_threshold(3);

        for (int i = 0; i < 3; i++) server.record_session_end("8.8.8.8", false);
        expect_true(server.is_ip_banned("8.8.8.8"), "3 auth failures -> banned");

        server.record_session_end("1.1.1.1", true);   // 认证成功不算失败
        expect_true(!server.is_ip_banned("1.1.1.1"), "authenticated session not banned");
        expect_true(!server.is_ip_banned("9.9.9.9"), "unknown ip not banned");
    }

    // 5. reload_config：合法热重载
    {
        TestServerBase server(make_cfg(), io_pool, wk_pool, null_router);
        auto good = dir / "good.json";
        write_reload_config(good, {{"log_level", "debug"}});
        expect_true(server.reload_config(good.string()), "valid reload accepted");
        auto cfg2 = server.typed_config_snapshot();
        expect_true(cfg2->log_level == "debug", "reload applied log_level");
    }

    // 6. reload_config：结构变化（监听器端口）→ 拒绝
    {
        TestServerBase server(make_cfg(), io_pool, wk_pool, null_router);
        auto bad = dir / "bad-structure.json";
        write_reload_config(bad, nlohmann::json::object(), 465);
        expect_true(!server.reload_config(bad.string()), "listener change rejected");
    }

    // 7. reload_config：地址变化 → 拒绝
    {
        TestServerBase server(make_cfg(), io_pool, wk_pool, null_router);
        auto bad = dir / "bad-addr.json";
        write_reload_config(bad, {{"address", "127.0.0.1"}});
        expect_true(!server.reload_config(bad.string()), "address change rejected");
    }

    // 8. reload_config：文件不存在 → false
    {
        TestServerBase server(make_cfg(), io_pool, wk_pool, null_router);
        expect_true(!server.reload_config((dir / "nope.json").string()),
                    "missing config file -> false");
    }

    // 9. Reload live detector settings without replacing its records.
    //    注：is_ip_banned 同时要求 cfg 启用 + detector 有记录，缺一不可。
    {
        auto cfg = make_cfg();
        cfg.intrusion_detection_enabled = true;
        cfg.intrusion_ban_threshold      = 3;
        // ctor 会 restore data_file（默认相对 CWD），指向测试临时目录保证隔离
        cfg.intrusion_data_file = (dir / "intrusion_reload_state9.json").string();
        TestServerBase server(cfg, io_pool, wk_pool, null_router);
        server.m_intrusionDetector.set_enabled(true);
        server.m_intrusionDetector.set_ban_threshold(3);

        for (int i = 0; i < 3; i++) server.record_session_end("8.8.8.8", false);
        expect_true(server.is_ip_banned("8.8.8.8"), "3 failures -> banned");

        auto good = dir / "after_ban.json";
        write_reload_config(good, {{"intrusion_detection_enabled", true}, {"intrusion_ban_threshold", 4},
                                   {"intrusion_data_file", cfg.intrusion_data_file}});
        expect_true(server.reload_config(good.string()), "reload detector settings after ban");

        expect_true(server.m_intrusionDetector.size() == 1, "detector records survive reload");
        expect_true(server.m_intrusionDetector.query("8.8.8.8").failed_count == 3,
                    "detector record count preserved");
        expect_true(!server.is_ip_banned("8.8.8.8"), "new detector threshold is effective");
        server.record_session_end("8.8.8.8", false);
        expect_true(server.is_ip_banned("8.8.8.8"), "retained records count toward new threshold");
    }

    // 10. reload_config：幂等 — 同一文件 reload 两次结果一致
    {
        TestServerBase server(make_cfg(), io_pool, wk_pool, null_router);
        auto cfg_path = dir / "idempotent.json";
        write_reload_config(cfg_path, {{"log_level", "warn"}});
        expect_true(server.reload_config(cfg_path.string()),  "first reload ok");
        expect_true(server.reload_config(cfg_path.string()),  "second reload ok (idempotent)");
        expect_true(server.typed_config_snapshot()->log_level == "warn",
                    "log_level stable across reloads");
    }

    // 11. reload_config：第二次 reload 失败不影响第一次的 config
    {
        TestServerBase server(make_cfg(), io_pool, wk_pool, null_router);
        auto good = dir / "good2.json";
        write_reload_config(good, {{"log_level", "trace"}});
        expect_true(server.reload_config(good.string()), "first reload");
        expect_true(server.typed_config_snapshot()->log_level == "trace", "first applied");

        auto bad = dir / "bad2.json";
        write_reload_config(bad, {{"log_level", "error"}}, 25, nlohmann::json::object(), "local");
        const auto before_rejection = server.typed_config_snapshot();
        expect_true(!server.reload_config(bad.string()), "second reload rejects assembled storage change");
        expect_true(server.typed_config_snapshot() == before_rejection && server.config_file_path() == good.string(),
                    "failed reload preserves both snapshot and previous successful path");
        expect_true(server.reload_config() && server.typed_config_snapshot()->log_level == "trace",
                    "reload without path uses previous successful path");
    }

    // 12. request_stop 后连接计数仍可递增（不变性：状态机转换不阻塞计数器）
    {
        TestServerBase server(make_cfg(), io_pool, wk_pool, null_router);
        server.request_stop();
        expect_true(server.get_state() == pr::ServerState::Pausing, "stop requested");
        server.increment_connection_count();
        server.increment_mails_accepted();
        expect_true(server.active_connections_.load() == 1,
                    "connection counter still works after request_stop");
        expect_true(server.mails_accepted_total_.load() == 1,
                    "mails_accepted counter still works after request_stop");
        server.decrement_connection_count();
        expect_true(server.active_connections_.load() == 0, "decrement still works");
    }

    // 13. A2：DNS 注入 — 注入后 get_dns_resolver() 返注入的实例（剧情 invariant）
    {
        TestServerBase server(make_cfg(), io_pool, wk_pool, null_router);
        expect_true(server.get_dns_resolver() == nullptr, "no resolver by default");
        auto stub = std::make_shared<StubDnsResolver>();
        server.m_dnsResolver = stub;
        expect_true(server.get_dns_resolver() == stub,
                    "injected resolver returned by get_dns_resolver");
        // 替换后旧 stub 引用计数减 1，新 stub 持 1 → shared_ptr 一致
        expect_true(server.m_dnsResolver.use_count() == 2,  // m_dnsResolver + 局部 stub
                    "shared refcount balanced after inject");
    }

    // 14. B1：metrics 端到端 — start_metrics_server → HTTP GET /metrics → 看到 push 的数据
    {
        auto cfg = make_cfg();
        cfg.metrics_enabled     = true;
        cfg.metrics_port        = 0;   // OS 自动分配
        cfg.metrics_bind_address = "127.0.0.1";

        auto io_pool = std::make_shared<pr::IOThreadPool>(1);
        io_pool->start();
        std::thread io_thread([&] { io_pool->get_io_context().run(); });

        TestServerBase server(cfg, io_pool, wk_pool, null_router);
        server.start_metrics_server();

        // wait for bound_port to be set (start() in ctor path is sync, but be defensive)
        uint16_t port = 0;
        for (int i = 0; i < 50; i++) {
            if (auto m = server.get_metrics().lock()) { port = m->bound_port(); }
            if (port != 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        expect_true(port != 0, "metrics server bound a port");

        // 推一些指标
        server.push_metric_counter("mails_accepted_total", {}, 42);
        server.push_metric_gauge("active_connections", {}, 7);
        server.push_metric_observe("request_latency_ms", {}, 12.5);

        // 端到端：HTTP GET /metrics
        std::string body = http_get("127.0.0.1", port, "/metrics");
        expect_true(!body.empty(), "GET /metrics returns non-empty body");
        // Prometheus text format 检查
        expect_true(body.find("mails_accepted_total 42") != std::string::npos,
                    "body contains counter value 42");
        expect_true(body.find("active_connections 7") != std::string::npos,
                    "body contains gauge value 7");
        // histogram 输出 sum + count 两行
        expect_true(body.find("request_latency_ms_sum") != std::string::npos,
                    "body contains histogram _sum line");
        expect_true(body.find("request_latency_ms_count 1") != std::string::npos,
                    "body contains histogram _count=1 line");

        // /health/live 端点
        std::string health = http_get("127.0.0.1", port, "/health/live");
        expect_true(health == "OK", "/health/live returns OK");

        // 404 路径
        std::string notfound = http_get("127.0.0.1", port, "/nope");
        expect_true(notfound == "Not Found", "unknown path returns Not Found body");

        server.stop_metrics_server();
        io_pool->get_io_context().stop();
        if (io_thread.joinable()) io_thread.join();
        io_pool->stop();
    }

    std::filesystem::remove_all(dir);
    // 15. 连接计数下溢守卫：出站/自建会话(tracks=false) close() 不得 decrement
    //     未 increment 的计数——无符号 size_t 在 0 上 fetch_sub 下溢成 SIZE_MAX(≈18E18),
    //     使 `active >= maxConnections` 恒真 → 整机拒绝所有连接（2026-09-11 RackNerd 事故）。
    {
        struct TestSession : pr::SessionBase<pr::TcpConnection> {
            explicit TestSession(pr::ServerBase* s) : pr::SessionBase<pr::TcpConnection>(nullptr, s) {}
            std::chrono::milliseconds compute_reply_delay() const override { return std::chrono::milliseconds(0); }
            void    handle_read(const std::string&) override {}
            void    process_read() override {}
            void    set_current_state(int) override {}
            void    set_next_event(int) override {}
            int     get_current_state() const override { return 0; }
            int     get_next_event() const override { return 0; }
            void*   get_fsm() const override { return nullptr; }
            void*   get_context() override { return nullptr; }
            std::string get_last_command_args() const override { return ""; }
        };
        TestServerBase server(make_cfg(), io_pool, wk_pool, null_router);
        // 出站型：tracks_connection_count_ 默认 false → close() 不能 decrement
        {
            auto s = std::make_shared<TestSession>(&server);
            expect_true(server.active_connections_.load() == 0, "before outbound close, count 0");
            s->close();
            expect_true(server.active_connections_.load() == 0,
                        "outbound close does NOT underflow (was SIZE_MAX before fix)");
        }
        // 入站型：tracks=true（accept 路径置位）→ close() 恰 decrement 一次
        {
            auto s = std::make_shared<TestSession>(&server);
            s->set_tracks_connection_count(true);
            server.increment_connection_count();
            expect_true(server.active_connections_.load() == 1, "accept-counted session: +1");
            s->close();
            expect_true(server.active_connections_.load() == 0, "accept-counted close decrements to 0");
        }
    }

    io_pool->stop();
    wk_pool->stop();

    std::printf("  pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
