#include "mail_system/back/mailServer/smtps_server.h"
#include "mail_system/back/cli/help_text.h"
#include "mail_system/back/bootstrap.h"
#include "mail_system/back/common/logger.h"
#include <iostream>
#include <memory>
#include <signal.h>
#include <string>
#if ENABLE_DATABASE_QUERY_DEBUG_LOG
#define ENABLE_DATABASE_QUERY_DEBUG_LOG 0
#endif
#if ENABLE_SMTP_DETAIL_DEBUG_LOG
#undef ENABLE_SMTP_DETAIL_DEBUG_LOG
#define ENABLE_SMTP_DETAIL_DEBUG_LOG 1
#endif


using namespace mail_system;

namespace {
constexpr const char* kDefaultConfigPath = "config/smtpsConfig.json";

struct CliOptions {
    std::string config_path = kDefaultConfigPath;
    bool show_help = false;
    bool show_version = false;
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

        // Backward-compatible: first positional arg is config path.
        options.config_path = arg;
        positional_config_set = true;
    }

    return true;
}
}

// 全局服务器指针，用于信号处理
std::unique_ptr<SmtpsServer> g_server = nullptr;
// sigwait 信号集——main 线程阻塞等信号，零竞态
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
        return 0;
    }

    if (options.show_version) {
        std::cout << cli::render_version_text();
        return 0;
    }

    // 注册信号处理
    // 阻塞信号 → sigwait 接管
    sigemptyset(&g_sigset);
    sigaddset(&g_sigset, SIGINT);
    sigaddset(&g_sigset, SIGTERM);
    sigaddset(&g_sigset, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &g_sigset, nullptr);

    #ifdef GNU_LINUX
    std::cout << "Remember to execute 'sudo setcap 'cap_net_bind_service=+ep' " << argv[0] << "' to allow binding to privileged ports without running as root." << std::endl;
    #endif

    std::cout << "ProtoRelay starting..." << std::endl;

    bootstrap::ShutdownScope shutdown;
    shutdown.add_server(g_server);
    try {
        std::string config_path = options.config_path;

        // 加载配置
        ServerConfig config;
        if (!config.loadFromFile(config_path)) {
            std::cerr << "Failed to load config file: " << config_path << std::endl;
            return 1;
        }

        algorithm::initialize_snowflake_generator(config.snowflake_worker_id, config.snowflake_datacenter_id);

        // Initialize logger from config so runtime log path/level are respected.
        Logger::get_instance().init(
            config.log_file,
            1024 * 1024 * 5,
            3,
            Logger::string_to_level(config.log_level),
            config.log_to_console,
            config.log_to_file
        );
        LOG_SERVER_INFO("Loaded config file: {}", config_path);
        std::cout << "config:\n";
        config.show();
        std::cout << std::endl;

        // 创建服务器
        mail_system::bootstrap::Options bootstrap_options;
        bootstrap_options.enable_routed_smtp_writes = true;
        auto res = mail_system::bootstrap::assemble(config, bootstrap_options);
        shutdown.add_resources(res);
        g_server = std::make_unique<SmtpsServer>(config, res.io_pool, res.worker_pool, res.shard_router);
        g_server->m_configFilePath = config_path;

        // 启动服务器
        g_server->start();

        LOG_SERVER_INFO("SMTPS Server is running");
        LOG_SERVER_INFO("Press Ctrl+C to stop");

        // 主循环：sigwait 阻塞等信号，零 CPU 开销
        int sig = 0;
        while (g_server) {
            sigwait(&g_sigset, &sig);
            if (sig == SIGHUP) {
                LOG_SERVER_INFO("SIGHUP reload");
                g_server->reload_config(g_server->m_configFilePath);
                continue;
            }
            break;  // SIGINT / SIGTERM
        }

        LOG_SERVER_INFO("Shutting down...");
        // Shared storage completions run while server/IO/workers are still alive.
        // The same guard performs this sequence if startup or the signal loop throws.
        shutdown.shutdown();

        // 现在可以安全关闭日志系统了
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
