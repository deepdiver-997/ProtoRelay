// STARTTLS must hand the originating TCP endpoint across the framework boundary.
// SMTP uses that endpoint to preserve its own listener authentication policy.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <memory>
#include <string>

#include <boost/asio.hpp>

#include "framework/thread_pool/io_thread_pool.h"
#include "framework/thread_pool/worker_thread_pool.h"
#include "framework/tcp_server_base.h"
#include "framework/net/asio_connection.h"
#include "mail_system/back/mailServer/smtps_server.h"
#include "mail_system/back/router/static_shard_router.h"

using namespace pr;

namespace {

int g_pass = 0, g_fail = 0;
void expect_true(bool c, const char* what) {
    if (c) { g_pass++; }
    else { g_fail++; std::printf("  FAIL %s\n", what); }
}

// 最小 TcpSession 桩：补齐模板实例化（start/accept 路径）所需的成员
struct FakeTcpSession {
    std::unique_ptr<pr::TcpConnection> connection;
    pr::TcpConnection& get_connection() { return *connection; }
    void close() { if (connection) connection->close(); }
    void set_tracks_connection_count(bool) {}
    static void start(std::shared_ptr<FakeTcpSession>) {}
};

// 记录 make_ssl_session 收到的 ListenerConfig
struct RecordingSslSession {
    std::unique_ptr<pr::SslConnection> connection;
    pr::SslConnection& get_connection() { return *connection; }
    void close() { if (connection) connection->close(); }
    void set_tracks_connection_count(bool) {}
    void set_trace_buffer(std::string) {}
    static void start(std::shared_ptr<RecordingSslSession>) {}
    static void start_after_starttls(std::shared_ptr<RecordingSslSession>) {}
};

struct HandoffTestServer : pr::TcpServerBase<FakeTcpSession, RecordingSslSession> {
    using Base = pr::TcpServerBase<FakeTcpSession, RecordingSslSession>;
    using Base::Base;
    bool ssl_session_created = false;
    ListenerConfig received_lc{};
    bool should_reject_connection(std::string& reason, const std::string&) const override {
        reason.clear();
        return false;
    }
    std::shared_ptr<FakeTcpSession> make_tcp_session(
        std::unique_ptr<pr::TcpConnection>, const ListenerConfig&) override {
        return nullptr;
    }
    std::shared_ptr<RecordingSslSession> make_ssl_session(
        std::unique_ptr<pr::SslConnection> connection, const ListenerConfig& lc) override {
        ssl_session_created = true;
        received_lc = lc;
        auto session = std::make_shared<RecordingSslSession>();
        session->connection = std::move(connection);
        return session;
    }
};

struct RecordingSmtpServer : mail_system::SmtpsServer {
    using SmtpsServer::SmtpsServer;
    mail_system::SmtpListenerConfig policy;
    bool saw_smtp_session = false;

    std::shared_ptr<mail_system::SmtpsSession<pr::SslConnection>> make_ssl_session(
        std::unique_ptr<pr::SslConnection> connection, const ListenerConfig& lc) override {
        auto session = SmtpsServer::make_ssl_session(std::move(connection), lc);
        policy = static_cast<mail_system::SmtpsContext*>(session->get_context())->listener_config;
        saw_smtp_session = true;
        return nullptr; // Only inspect the handoff; do not launch TLS I/O.
    }
};

ServerConfig make_cfg() {
    ServerConfig cfg;
    cfg.io_thread_count             = 0;
    cfg.worker_thread_count         = 0;
    cfg.metrics_enabled             = false;
    cfg.intrusion_detection_enabled = false;
    cfg.log_level                   = "off";
    cfg.log_to_file                 = false;
    cfg.address                     = "127.0.0.1";
    // 不配 listeners：避开 ctor 绑端口；测试自建 acceptor 造本地端口已知的 socket
    return cfg;
}

// Generic transport tests inject only the IO and worker runtimes.
struct DiResources {
    std::shared_ptr<pr::IOThreadPool> io;
    std::shared_ptr<pr::WorkerThreadPool> worker;
};
static DiResources make_resources() {
    auto io = std::make_shared<pr::IOThreadPool>(1);
    io->start();
    auto worker = std::make_shared<pr::WorkerThreadPool>(1);
    worker->start();
    return {io, worker};
}

} // namespace

int main() {
    std::printf("starttls_handoff_test\n");
    boost::asio::io_context io;
    using boost::asio::ip::tcp;

    // 用例 1：端口在 m_listener_configs 里 → 完整透传监听器配置
    {
        auto di = make_resources();
        HandoffTestServer server(make_cfg(), di.io, di.worker);
        tcp::acceptor acc(io, tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
        uint16_t port = acc.local_endpoint().port();

        tcp::socket client(io);
        client.connect(acc.local_endpoint());
        tcp::socket accepted(io);
        acc.accept(accepted);
        acc.close();

        ListenerConfig lc(ListenerType::TCP, port);
        server.m_listener_configs[port] = lc;

        server.handoff_starttls(
            pr::net::make_asio_tcp_connection(std::make_unique<tcp::socket>(std::move(accepted))), "");
        expect_true(server.ssl_session_created, "handoff creates ssl session");
        expect_true(server.received_lc == lc, "handoff inherits originating TCP endpoint");
    }

    // 用例 2：端口不在表里（如测试外接）→ 安全回退默认配置，不崩
    {
        auto di = make_resources();
        HandoffTestServer server(make_cfg(), di.io, di.worker);
        tcp::acceptor acc(io, tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
        (void)acc.local_endpoint().port();

        tcp::socket client(io);
        client.connect(acc.local_endpoint());
        tcp::socket accepted(io);
        acc.accept(accepted);
        acc.close();

        server.handoff_starttls(
            pr::net::make_asio_tcp_connection(std::make_unique<tcp::socket>(std::move(accepted))), "");
        expect_true(server.ssl_session_created,
                    "unknown-port handoff still creates session");
        expect_true(server.received_lc == ListenerConfig{},
                    "unknown-port handoff falls back to the default endpoint");
    }

    {
        auto di = make_resources();
        tcp::acceptor acc(io, tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
        const auto port = acc.local_endpoint().port();
        tcp::socket client(io);
        client.connect(acc.local_endpoint());
        tcp::socket accepted(io);
        acc.accept(accepted);

        mail_system::SmtpConfig cfg;
        cfg.external_delivery_enabled = false;
        mail_system::SmtpListenerConfig listener;
        listener.port = port;
        listener.auth_policy = mail_system::InboundAuthPolicy::ON;
        listener.advertise_starttls = false;
        cfg.smtp_listeners.push_back(listener);
        auto router = std::make_shared<mail_system::router::StaticShardRouter>(
            std::vector<std::pair<std::string, int>>{}, 0,
            std::vector<std::shared_ptr<pr::DBPool>>{},
            std::vector<std::shared_ptr<pr::storage::IStorageProvider>>{});
        RecordingSmtpServer server(cfg, di.io, di.worker, router);
        server.m_listener_configs.emplace(port, ListenerConfig{ListenerType::TCP, port});
        server.handoff_starttls(
            pr::net::make_asio_tcp_connection(std::make_unique<tcp::socket>(std::move(accepted))), "");
        expect_true(server.saw_smtp_session && server.policy == listener,
                    "SMTP STARTTLS preserves originating auth and advertisement policy");
    }

    std::printf("  pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
