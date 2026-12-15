/**
 * ProtoRelay Combined Mail Server
 *
 * Runs SMTP(S) + IMAP(S) with separate config paths and shared thread pools
 * and local storage runtime.
 */

#include "mail_system/back/mailServer/smtps_server.h"
#include "mail_system/back/mailServer/imaps_server.h"
#include "mail_system/back/cli/help_text.h"
#include "startup_config.h"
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
constexpr const char* kDefaultImapConfigPath = "config/imapsConfig.json";

void print_help(std::ostream& out, const char* program) {
    out << "ProtoRelay - Combined SMTP and IMAP server\n\n"
        << "Usage: " << program << " [options]\n\n"
        << "  -h, --help                Show this help and exit\n"
        << "  -V, --version             Show version/build information and exit\n"
        << "  --check-config            Validate both configs without starting services\n"
        << "  -s, --smtp-config FILE    SMTP config path (default: " << kDefaultSmtpConfigPath << ")\n"
        << "  -i, --imap-config FILE    IMAP config path (default: " << kDefaultImapConfigPath << ")\n";
}

struct CliOptions {
    std::string smtp_config_path = kDefaultSmtpConfigPath;
    std::string imap_config_path = kDefaultImapConfigPath;
    bool show_help = false;
    bool show_version = false;
    bool check_config = false;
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
        if (arg == "--check-config") {
            options.check_config = true;
            continue;
        }
        const bool smtp = arg == "-s" || arg == "--smtp-config";
        if (smtp || arg == "-i" || arg == "--imap-config") {
            if (i + 1 >= argc || argv[i + 1][0] == '-') {
                error = "Missing config path after " + arg;
                return false;
            }
            (smtp ? options.smtp_config_path : options.imap_config_path) = argv[++i];
            continue;
        }
        error = "Unknown argument: " + arg;
        return false;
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
        print_help(std::cerr, argv[0]);
        return 2;
    }

    if (options.show_help) {
        print_help(std::cout, argv[0]);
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
    if (!options.check_config) std::cout << "Remember to execute 'sudo setcap 'cap_net_bind_service=+ep' " << argv[0]
              << "' to allow binding to privileged ports without running as root." << std::endl;
#endif

    if (!options.check_config) std::cout << "ProtoRelay Combined Mail Server starting..." << std::endl;

    bootstrap::ShutdownScope shutdown;
    shutdown.add_server(g_smtp_server);
    shutdown.add_server(g_imap_server);
    try {
        // ================================================================
        // 1. 加载 SMTP 配置（作为主配置，用于初始化日志和线程池）
        // ================================================================
        auto smtp_config = cli::load_startup_config<SmtpConfig>(options.smtp_config_path);
        auto imap_config = cli::load_startup_config<ImapConfig>(options.imap_config_path);

#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
        // SMTP owns segment writes; the independently assembled IMAP provider
        // must read the same root without taking the exclusive writer lock.
        if (smtp_config.storage.local_segment.root != imap_config.storage.local_segment.root)
            throw std::runtime_error("Combined server requires matching storage.local_segment roots");
#endif

        // Both listeners use one process-wide sequence. An omitted identity can
        // inherit its peer's explicit identity, but two explicit IDs must agree.
        smtp_config.inherit_snowflake_identity(imap_config);
        imap_config.inherit_snowflake_identity(smtp_config);
        if (smtp_config.snowflake_identity() != imap_config.snowflake_identity()) {
            throw std::runtime_error("Combined server requires matching snowflake_worker_id/"
                                     "snowflake_datacenter_id values in SMTP and IMAP configs");
        }
        if (smtp_config.io_backend != imap_config.io_backend)
            throw std::runtime_error("Combined server requires matching io_backend values");
        if (smtp_config.storage.local.runtime_config != imap_config.storage.local.runtime_config)
            throw std::runtime_error("Combined server requires matching local storage runtime settings");
        if (smtp_config.address == imap_config.address) {
            for (const auto& listener : smtp_config.listeners) {
                if (imap_config.find_listener(listener.port))
                    throw std::runtime_error("Combined server has conflicting SMTP and IMAP listener ports");
            }
        }
        if (options.check_config) {
            std::cout << "Config OK: " << options.smtp_config_path << ", " << options.imap_config_path << '\n';
            return 0;
        }
        algorithm::initialize_snowflake_generator(smtp_config.snowflake_worker_id,
                                                  smtp_config.snowflake_datacenter_id);

        // ================================================================
        // 3. 初始化日志系统（使用 SMTP 配置中的日志设置）
        // ================================================================
        cli::initialize_startup_logging(smtp_config);

        LOG_SERVER_INFO("=== ProtoRelay Combined Server ===");
        LOG_SERVER_INFO("SMTP config: {}", options.smtp_config_path);
        LOG_SERVER_INFO("IMAP config: {}", options.imap_config_path);

        // ================================================================
        // 4. 创建共享基础设施
        //    两个服务器共享线程池和本地存储运行时
        // ================================================================
        auto smtp_res = bootstrap::assemble(smtp_config);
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
        g_smtp_server->set_config_file_path(options.smtp_config_path);
        LOG_SERVER_INFO("SMTP server created with {} listener(s)", smtp_config.listeners.size());

        LOG_SERVER_INFO("Creating IMAP server...");
        auto imap_res = mail_system::bootstrap::assemble(imap_config, shared_pools);
        shutdown.add_resources(imap_res);
        g_imap_server = std::make_shared<ImapsServer>(
            imap_config, imap_res.io_pool, imap_res.worker_pool, imap_res.shard_router);
        g_imap_server->set_config_file_path(options.imap_config_path);
        LOG_SERVER_INFO("IMAP server created with {} listener(s)", imap_config.listeners.size());

        LOG_SERVER_INFO("Starting SMTP server...");
        g_smtp_server->start();

        LOG_SERVER_INFO("Starting IMAP server...");
        g_imap_server->start();

        LOG_SERVER_INFO("");
        LOG_SERVER_INFO("=== ProtoRelay Combined Server is RUNNING ===");
        for (const auto& listener : smtp_config.smtp_listeners)
            LOG_SERVER_INFO("  SMTP: {}:{} auth={}", listener_type_to_string(listener.type), listener.port,
                            inbound_auth_policy_to_string(listener.auth_policy));
        for (const auto& listener : imap_config.listeners)
            LOG_SERVER_INFO("  IMAP: {}:{}", listener_type_to_string(listener.type), listener.port);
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
                    g_smtp_server->reload_config();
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
