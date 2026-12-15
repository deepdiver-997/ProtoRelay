// ──────────────────────────────────────────────────────────────────
// webmail_main — webmail API 服务器入口（第四协议前端，kickoff §三）
//
// 用法: webmailServer [config_json] [port] [doc_root]
//       默认 config=config/webmailConfig.json（文件缺失 → 程序化最小配置，
//       DB 走 NullDBPool：health/me 可用，login 一律 503 fail-closed）
//       默认 port=8081  doc_root=./build-webmail
// 装配同 mail_server_combined：bootstrap::assemble 按配置建 DB/存储/路由。
// ──────────────────────────────────────────────────────────────────
#include "startup_config.h"
#include "mail_system/back/webmail/webmail_server.h"
#include "mail_system/back/common/logger.h"

#include <charconv>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace mail_system;

static sigset_t g_sigset;
static std::unique_ptr<webmail::WebmailServer> g_server;

int main(int argc, char* argv[]) {
    bool check_config = false;
    std::vector<std::string_view> positional;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: webmailServer [--check-config] [config_json] [port] [doc_root]\n"
                         "Defaults: config/webmailConfig.json, 8081, ./build-webmail\n"
                         "--check-config validates the specified file without starting services.\n"
                         "Use a distinct webmail.webmail_node_id (0..1023, default 1) per writer.\n"
                         "Shared DB sessions and direct durable submission require use_database=true in resources.\n";
            return 0;
        }
        if (arg == "--check-config") check_config = true;
        else if ((!arg.empty() && arg.front() == '-') || positional.size() == 3) {
            std::cerr << "Invalid Webmail arguments; see --help\n";
            return 2;
        } else positional.push_back(arg);
    }
    const std::string config_path(positional.empty() ? "config/webmailConfig.json" : positional[0]);
    const std::string doc_root(positional.size() < 3 ? "./build-webmail" : positional[2]);
    unsigned port = 0;
    if (positional.size() >= 2) {
        const auto arg = positional[1];
        const auto end = arg.data() + arg.size();
        const auto parsed = std::from_chars(arg.data(), end, port);
        if (parsed.ec != std::errc{} || parsed.ptr != end || port > 65535) {
            std::cerr << "Invalid Webmail port; expected 0..65535\n";
            return 2;
        }
    }

    sigemptyset(&g_sigset);
    sigaddset(&g_sigset, SIGINT);
    sigaddset(&g_sigset, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &g_sigset, nullptr);

    bootstrap::ShutdownScope shutdown;
    shutdown.add_server(g_server);
    try {
        WebmailConfig config;
        const bool minimal = !check_config && positional.empty() && !std::filesystem::exists(config_path);
        if (minimal) {
            LOG_SERVER_WARN("Config {} not found — minimal in-memory config (DB off)", config_path);
            config.maxConnections = 10000;
            config.storage.local.mail_path = "config/storage/mail";
            config.storage.local.attachment_path = "config/storage/attachments";
        } else {
            config = cli::load_startup_config<WebmailConfig>(config_path);
        }
        if (port > 0 || config.listeners.empty()) {
            if (port == 0) port = 8081;
            config.listeners.clear();
            config.listeners.emplace_back(pr::ListenerType::TCP, static_cast<uint16_t>(port));
        }
        if (check_config) {
            std::cout << "Config OK: " << config_path << '\n';
            return 0;
        }
        if (port == 0) port = config.listeners.front().port;
        cli::initialize_startup_logging(config);

        std::cout << "Starting webmail API server on :" << port
                  << "  doc_root=" << doc_root << "\n";

        auto res = bootstrap::assemble(config);
        shutdown.add_resources(res);

        g_server = std::make_unique<webmail::WebmailServer>(
            config, doc_root, res.io_pool, res.worker_pool, res.shard_router,
            nullptr, nullptr, nullptr, config.webmail_node_id);
        // A CLI port override is not represented in the file and cannot be reloaded.
        if (!minimal && positional.size() < 2) g_server->set_config_file_path(config_path);
        g_server->start();

        LOG_SERVER_INFO("webmail API ready. try: curl http://localhost:{}/api/health", port);

        int sig = 0;
        while (g_server) {
            sigwait(&g_sigset, &sig);
            break;   // SIGINT / SIGTERM
        }

        LOG_SERVER_INFO("Shutting down webmail server...");
        shutdown.shutdown();
        pr::Logger::get_instance().shutdown();
    } catch (const std::exception& e) {
        std::cerr << "Fatal: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
