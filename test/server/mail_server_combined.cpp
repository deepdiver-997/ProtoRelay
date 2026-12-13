/**
 * ProtoRelay Combined Mail Server
 *
 * Runs SMTP(S) + IMAP(S) simultaneously, sharing thread pools and database connection pool.
 *
 * Usage:
 *   mail_server_combined -s config/smtpsConfig.json
 *
 * Flags:
 *   -s, --smtp-config   SMTP 配置文件路径（默认 config/smtpsConfig.json）
 *   -i, --imap-config   IMAP 配置文件路径（默认同 SMTP 配置）
 *   -h, --help          显示帮助
 *   -V, --version       显示版本
 */

#include "mail_system/back/mailServer/smtps_server.h"
#include "mail_system/back/mailServer/imaps_server.h"
#include "mail_system/back/cli/help_text.h"
#include "mail_system/back/bootstrap.h"
#include "mail_system/back/common/logger.h"
#include <iostream>
#include <memory>
#include <signal.h>
#include <string>
#include <cstdlib>

using namespace mail_system;

// ====================================================================
// 默认配置文件路径
// ====================================================================
namespace {
constexpr const char* kDefaultSmtpConfigPath = "config/smtpsConfig.json";
constexpr const char* kDefaultImapConfigPath = "config/smtpsConfig.json";

struct CliOptions {
    std::string smtp_config_path = kDefaultSmtpConfigPath;
    std::string imap_config_path = kDefaultImapConfigPath;
    bool show_help = false;
    bool show_version = false;
};

bool parse_cli_options(int argc, char* argv[], CliOptions& options, std::string& error) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i] ? argv[i] : "";
        if (arg.empty()) continue;

        if (arg == "-h" || arg == "--help") {
            options.show_help = true;
            return true;
        }
        if (arg == "-V" || arg == "--version") {
            options.show_version = true;
            return true;
        }
        if ((arg == "-s" || arg == "--smtp-config") && i + 1 < argc) {
            options.smtp_config_path = argv[++i];
            continue;
        }
        if ((arg == "-i" || arg == "--imap-config") && i + 1 < argc) {
            options.imap_config_path = argv[++i];
            continue;
        }
        if (!arg.empty() && arg[0] == '-') {
            error = "Unknown option: " + arg;
            return false;
        }
    }
    return true;
}

} // anonymous namespace

// 全局服务器实例（信号处理用）
std::shared_ptr<SmtpsServer> g_smtp_server = nullptr;
std::shared_ptr<ImapsServer> g_imap_server = nullptr;

sigset_t g_sigset;

int main(int argc, char* argv[]) {
    CliOptions options;
    std::string parse_error;
    if (!parse_cli_options(argc, argv, options, parse_error)) {
        std::cerr << parse_error << "\n\n";
        std::cerr << cli::render_help_text(argv[0]);
        return 2;
    }

    if (options.show_help) {
        std::cout << cli::render_help_text(argv[0]);
        std::cout << "\nCombined server options:\n"
                  << "  -s, --smtp-config FILE   SMTP config path (default: "
                  << kDefaultSmtpConfigPath << ")\n"
                  << "  -i, --imap-config FILE   IMAP config path (default: "
                  << kDefaultImapConfigPath << ")\n";
        return 0;
    }

    if (options.show_version) {
        std::cout << cli::render_version_text();
        return 0;
    }

    sigemptyset(&g_sigset);
    sigaddset(&g_sigset, SIGINT);
    sigaddset(&g_sigset, SIGTERM);
    sigaddset(&g_sigset, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &g_sigset, nullptr);

#ifdef GNU_LINUX
    std::cout << "Remember to execute 'sudo setcap 'cap_net_bind_service=+ep' " << argv[0]
              << "' to allow binding to privileged ports without running as root." << std::endl;
#endif

    std::cout << "ProtoRelay Combined Mail Server starting..." << std::endl;

    bootstrap::ShutdownScope shutdown;
    shutdown.add_server(g_smtp_server);
    shutdown.add_server(g_imap_server);
    try {
        // ================================================================
        // 1. 加载 SMTP 配置（作为主配置，用于初始化日志和线程池）
        // ================================================================
        ServerConfig smtp_config;
        if (!smtp_config.loadFromFile(options.smtp_config_path)) {
            std::cerr << "Failed to load SMTP config: " << options.smtp_config_path << std::endl;
            return 1;
        }

        // ================================================================
        // 2. 加载 IMAP 配置
        // ================================================================
        ServerConfig imap_config;
        if (!imap_config.loadFromFile(options.imap_config_path)) {
            std::cerr << "Failed to load IMAP config: " << options.imap_config_path << std::endl;
            return 1;
        }

#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
        // SMTP owns segment writes; the independently assembled IMAP provider
        // must read the same root without taking the exclusive writer lock.
        if (smtp_config.storage.local_segment.root != imap_config.storage.local_segment.root)
            throw std::runtime_error("Combined server requires matching storage.local_segment roots");
        imap_config.storage.local_segment.write_smtp = false;
#endif

        // Both listeners use one process-wide sequence. An omitted identity can
        // inherit its peer's explicit identity, but two explicit IDs must agree.
        smtp_config.inherit_snowflake_identity(imap_config);
        imap_config.inherit_snowflake_identity(smtp_config);
        if (smtp_config.snowflake_identity() != imap_config.snowflake_identity()) {
            throw std::runtime_error("Combined server requires matching snowflake_worker_id/"
                                     "snowflake_datacenter_id values in SMTP and IMAP configs");
        }
        algorithm::initialize_snowflake_generator(smtp_config.snowflake_worker_id,
                                                  smtp_config.snowflake_datacenter_id);

        // ================================================================
        // 3. 初始化日志系统（使用 SMTP 配置中的日志设置）
        // ================================================================
        Logger::get_instance().init(
            smtp_config.log_file,
            1024 * 1024 * 5,
            3,
            Logger::string_to_level(smtp_config.log_level),
            smtp_config.log_to_console,
            smtp_config.log_to_file
        );

        LOG_SERVER_INFO("=== ProtoRelay Combined Server ===");
        LOG_SERVER_INFO("SMTP config: {}", options.smtp_config_path);
        LOG_SERVER_INFO("IMAP config: {}", options.imap_config_path);

        // ================================================================
        // 4. 创建共享基础设施
        //    线程池和数据库连接池在两个服务器间共享
        // ================================================================
        if (smtp_config.io_backend != imap_config.io_backend)
            throw std::runtime_error("Combined server requires matching io_backend values");
        mail_system::bootstrap::Options smtp_options;
        smtp_options.enable_routed_smtp_writes = true;
        auto smtp_res = mail_system::bootstrap::assemble(smtp_config, smtp_options);
        shutdown.add_resources(smtp_res);
        auto io_pool = smtp_res.io_pool;
        auto work_pool = smtp_res.worker_pool;

        // ================================================================
        // 5. 创建 SMTP 服务器
        //    内部会创建 PersistentQueue + OutboundClient
        // ================================================================
        LOG_SERVER_INFO("Creating SMTP server...");
        mail_system::bootstrap::Options shared_pools;
        shared_pools.io_pool = io_pool;
        shared_pools.worker_pool = work_pool;
        // Explicit composition-root sharing; differing storage.local runtime
        // settings in the IMAP config are rejected by assemble, never guessed.
        shared_pools.local_storage_runtime = smtp_res.local_storage_runtime;
        g_smtp_server = std::make_shared<SmtpsServer>(
            smtp_config, smtp_res.io_pool, smtp_res.worker_pool, smtp_res.shard_router);
        g_smtp_server->m_configFilePath = options.smtp_config_path;
        LOG_SERVER_INFO("SMTP server created with {} listener(s)", smtp_config.mail_listeners.size());

        LOG_SERVER_INFO("Creating IMAP server...");
        auto imap_res = mail_system::bootstrap::assemble(imap_config, shared_pools);
        shutdown.add_resources(imap_res);
        g_imap_server = std::make_shared<ImapsServer>(
            imap_config, imap_res.io_pool, imap_res.worker_pool, imap_res.shard_router);
        g_imap_server->m_configFilePath = options.imap_config_path;
        LOG_SERVER_INFO("IMAP server created with {} listener(s)", imap_config.mail_listeners.size());

        LOG_SERVER_INFO("Starting SMTP server...");
        g_smtp_server->start();

        LOG_SERVER_INFO("Starting IMAP server...");
        g_imap_server->start();

        LOG_SERVER_INFO("");
        LOG_SERVER_INFO("=== ProtoRelay Combined Server is RUNNING ===");
        for (auto& l : smtp_config.mail_listeners)
            LOG_SERVER_INFO("  SMTP: {}:{} auth={}", listener_type_to_string(l.type), l.port,
                           inbound_auth_policy_to_string(l.auth_policy));
        for (auto& l : imap_config.mail_listeners)
            LOG_SERVER_INFO("  IMAP: {}:{} auth={}", listener_type_to_string(l.type), l.port,
                           inbound_auth_policy_to_string(l.auth_policy));
        if (smtp_config.metrics_enabled) {
            LOG_SERVER_INFO("  Metrics:  http://{}:{}", smtp_config.metrics_bind_address, smtp_config.metrics_port);
        }
        LOG_SERVER_INFO("Press Ctrl+C to stop all servers.");

        // 8. 主循环：sigwait 阻塞等信号
        int sig = 0;
        while (g_smtp_server || g_imap_server) {
            sigwait(&g_sigset, &sig);
            if (sig == SIGHUP) {
                LOG_SERVER_INFO("SIGHUP reload (SMTP only)");
                if (g_smtp_server)
                    g_smtp_server->reload_config(g_smtp_server->m_configFilePath);
                continue;
            }
            break;
        }

        LOG_SERVER_INFO("Shutting down...");
        // One owner closes admission, drains commits AND their connection-executor
        // completions, then tears down servers/pools. No arbitrary sleep barrier.
        shutdown.shutdown();
        LOG_SERVER_INFO("All servers and shared runtimes stopped");

        // 关闭日志
        Logger::get_instance().shutdown();
        LOG_SERVER_INFO("ProtoRelay Combined Server shut down cleanly");

    } catch (const std::exception& e) {
        std::cerr << "Fatal exception: " << e.what() << std::endl;
        // ShutdownScope keeps the same server/storage/worker/IO ordering on failure.
        return 1;
    } catch (...) {
        std::cerr << "Fatal unknown exception" << std::endl;
        return 1;
    }

    return 0;
}
