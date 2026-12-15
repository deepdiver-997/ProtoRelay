#include "mail_system/back/mailServer/imaps_server.h"
#include "mail_system/back/cli/help_text.h"
#include "startup_config.h"
#include "mail_system/back/common/logger.h"
#include <iostream>
#include <memory>
#include <signal.h>
#include <string>
#include <cstdlib>

#if ENABLE_DATABASE_QUERY_DEBUG_LOG
#define ENABLE_DATABASE_QUERY_DEBUG_LOG 0
#endif
#if ENABLE_IMAP_DETAIL_DEBUG_LOG
#undef ENABLE_IMAP_DETAIL_DEBUG_LOG
#define ENABLE_IMAP_DETAIL_DEBUG_LOG 1
#endif

using namespace mail_system;

namespace {
constexpr const char* kDefaultConfigPath = "config/imapsConfig.json";

void print_help(std::ostream& out, const char* program) {
    out << "ProtoRelay - IMAP server\n\n"
        << "Usage: " << program << " [options] [config_path]\n\n"
        << "  -h, --help          Show this help and exit\n"
        << "  -V, --version       Show version/build information and exit\n"
        << "  --check-config     Validate config without starting services\n"
        << "  -c, --config FILE   Config file path (default: " << kDefaultConfigPath << ")\n";
}

struct CliOptions {
    std::string config_path = kDefaultConfigPath;
    bool show_help = false;
    bool show_version = false;
    bool check_config = false;
};

bool parse_cli_options(int argc, char* argv[], CliOptions& options, std::string& error) {
    bool positional_config_set = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i] ? argv[i] : "";
        if (arg.empty()) {
            continue;
        }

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
        if (arg == "-c" || arg == "--config") {
            if (i + 1 >= argc || argv[i + 1] == nullptr) {
                error = "Missing config path after " + arg;
                return false;
            }
            options.config_path = argv[++i];
            positional_config_set = true;
            continue;
        }

        if (!arg.empty() && arg[0] == '-') {
            error = "Unknown option: " + arg;
            return false;
        }

        if (positional_config_set) {
            error = "Only one config path is allowed";
            return false;
        }

        options.config_path = arg;
        positional_config_set = true;
    }

    return true;
}
} // anonymous namespace

// 全局服务器指针，用于信号处理
std::unique_ptr<ImapsServer> g_server = nullptr;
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

    // 注册信号处理
    sigemptyset(&g_sigset);
    sigaddset(&g_sigset, SIGINT);
    sigaddset(&g_sigset, SIGTERM);
    sigaddset(&g_sigset, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &g_sigset, nullptr);

#ifdef GNU_LINUX
    if (!options.check_config) std::cout << "Remember to execute 'sudo setcap 'cap_net_bind_service=+ep' " << argv[0]
              << "' to allow binding to privileged ports without running as root." << std::endl;
#endif

    if (!options.check_config) std::cout << "ProtoRelay IMAP Server starting..." << std::endl;

    bootstrap::ShutdownScope shutdown;
    shutdown.add_server(g_server);
    try {
        std::string config_path = options.config_path;

        // 加载配置
        auto config = cli::load_startup_config<ImapConfig>(config_path);
        if (options.check_config) {
            std::cout << "Config OK: " << config_path << '\n';
            return 0;
        }

        algorithm::initialize_snowflake_generator(config.snowflake_worker_id, config.snowflake_datacenter_id);

        // 初始化日志系统
        cli::initialize_startup_logging(config);
        LOG_SERVER_INFO("Loaded config file: {}", config_path);
        LOG_SERVER_INFO("IMAP Server configuration:");
        LOG_SERVER_INFO("  System domain: {}", config.system_domain);
        LOG_SERVER_INFO("  Storage: {} @ {}", config.storage.provider, config.storage.local.mail_path);
        for (const auto& listener : config.listeners)
            LOG_SERVER_INFO("  Listener: {}:{}", listener_type_to_string(listener.type), listener.port);

        auto res = mail_system::bootstrap::assemble(config);
        shutdown.add_resources(res);
        g_server = std::make_unique<ImapsServer>(config, res.io_pool, res.worker_pool, res.shard_router);
        g_server->set_config_file_path(config_path);
        g_server->start();

        LOG_SERVER_INFO("IMAPS Server running with {} listener(s)", config.listeners.size());
        LOG_SERVER_INFO("Press Ctrl+C to stop, SIGHUP to reload config");

        // 主循环：sigwait 阻塞等信号，零 CPU
        int sig = 0;
        while (g_server) {
            sigwait(&g_sigset, &sig);
            if (sig == SIGHUP) {
                LOG_SERVER_INFO("SIGHUP reload");
                g_server->reload_config();
                continue;
            }
            break;
        }

        LOG_SERVER_INFO("Shutting down...");
        shutdown.shutdown();
        LOG_SERVER_INFO("IMAPS Server stopped");

        // 关闭日志系统
        Logger::get_instance().shutdown();

    } catch (const std::exception& e) {
        LOG_SERVER_ERROR("Error: {}", e.what());
        std::cerr << "Exception caught in main: " << e.what() << std::endl;
        return 1;
    } catch (...) {
        LOG_SERVER_ERROR("Unknown exception caught in main");
        std::cerr << "Unknown exception in main()" << std::endl;
        return 1;
    }

    return 0;
}
