// ──────────────────────────────────────────────────────────────────
// webmail_main — webmail API 服务器入口（第四协议前端，kickoff §三）
//
// 用法: webmailServer [--check-config] [--check-assets] [config_json] [port] [doc_root]
//       默认 config=config/webmailConfig.json（文件缺失 → 程序化最小配置，
//       DB 走 NullDBPool：health/me 可用，login 一律 503 fail-closed）
//       默认 port=8081  doc_root=./build-webmail
// 装配同 mail_server_combined：bootstrap::assemble 按配置建 DB/存储/路由。
// ──────────────────────────────────────────────────────────────────
#include "startup_config.h"
#include "framework/http/http_parser.h"
#include "mail_system/back/webmail/webmail_server.h"
#include "mail_system/back/common/logger.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <regex>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace mail_system;

namespace {
namespace fs = std::filesystem;

std::ifstream open_asset(const fs::path& root, const fs::path& path) {
    const auto fail = [&](const char* reason) {
        throw std::runtime_error("Webmail asset " + path.string() + ": " + reason);
    };
    std::error_code error;
    const auto resolved = fs::canonical(path, error);
    if (error) fail("missing or unreadable");
    // Unlike the server's URL resolver alone, this also checks symlink targets.
    if (std::mismatch(root.begin(), root.end(), resolved.begin(), resolved.end()).first != root.end())
        fail("resolves outside doc_root");
    if (!fs::is_regular_file(resolved, error)) fail("not a regular file");
    std::ifstream file(resolved, std::ios::binary);
    if (!file) fail("unreadable");
    if (file.peek() == std::char_traits<char>::eof()) fail(file.bad() ? "unreadable" : "empty");
    return file;
}

std::string lowercase(std::string value) {
    for (auto& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return value;
}

void check_webmail_assets(const std::string& doc_root) {
    std::error_code error;
    const auto root = fs::canonical(doc_root, error);
    if (error || !fs::is_directory(root, error))
        throw std::runtime_error("Webmail doc_root " + doc_root + ": missing or not a readable directory");
    const auto index_path = root / "index.html";
    auto index = open_asset(root, index_path);
    const std::string html{std::istreambuf_iterator<char>(index), {}};

    // Recognize Vite's generated script, stylesheet and modulepreload tags.
    // Consume whole tags and comments so attribute text and commented tags aren't matches.
    static const std::regex tag(R"re(<!--[\s\S]*?(?:-->|$)|<([a-z][a-z0-9:-]*)(?=[\s/>])((?:[^"'<>]|"[^"]*"|'[^']*')*)>)re",
                                std::regex::icase);
    static const std::regex attr(R"re(([a-z_][a-z0-9_:-]*)(?:\s*=\s*(?:"([^"]*)"|'([^']*)'|([^\s"'=<>`]+)))?)re",
                                 std::regex::icase);
    bool vite_entry = false;
    for (auto t = std::sregex_iterator(html.begin(), html.end(), tag); t != std::sregex_iterator(); ++t) {
        const auto name = lowercase((*t)[1].str());
        if (name != "script" && name != "link") continue;
        const auto attrs = (*t)[2].str();
        std::string url, type, rel;
        for (auto a = std::sregex_iterator(attrs.begin(), attrs.end(), attr); a != std::sregex_iterator(); ++a) {
            const auto key = lowercase((*a)[1].str());
            const auto value = (*a)[2].matched ? (*a)[2].str() : (*a)[3].matched ? (*a)[3].str() : (*a)[4].str();
            if ((name == "script" && key == "src") || (name == "link" && key == "href")) url = value;
            if (key == "type") type = lowercase(value);
            if (key == "rel") rel = lowercase(value);
        }
        if (name == "link" && rel != "stylesheet" && rel != "modulepreload") continue;
        const auto start = url.find_first_not_of(" \t\n\r\f");
        if (start == std::string::npos) continue;
        url = url.substr(start, url.find_last_not_of(" \t\n\r\f") - start + 1);
        const auto scheme_end = url.find(':');
        if (url.compare(0, 2, "//") == 0 ||
            (scheme_end != std::string::npos && scheme_end < url.find_first_of("/?#"))) continue;
        url.resize(std::min(url.size(), url.find_first_of("?#")));
        if (url.empty()) continue;
        std::string full;
        if (url.find('\\') != std::string::npos || !pr::http::resolve_safe_path(root.string(), url, full))
            throw std::runtime_error("Webmail index.html: invalid or outside doc_root asset URL: " + url);
        open_asset(root, full);
        const auto asset = fs::path(full).lexically_relative(root);
        if (name == "script" && type == "module" && *asset.begin() == "assets" &&
            (asset.extension() == ".js" || asset.extension() == ".mjs")) vite_entry = true;
    }
    if (!vite_entry)
        throw std::runtime_error("Webmail asset " + index_path.string() + ": no Vite entry script under assets/");
}
} // namespace

static sigset_t g_sigset;
static std::unique_ptr<webmail::WebmailServer> g_server;

int main(int argc, char* argv[]) {
    bool check_config = false;
    bool check_assets = false;
    std::vector<std::string_view> positional;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: webmailServer [--check-config] [--check-assets] [config_json] [port] [doc_root]\n"
                         "Defaults: config/webmailConfig.json, 8081, ./build-webmail\n"
                         "--check-config validates the specified config and its referenced files.\n"
                         "--check-assets validates the Vite build in doc_root (config not read unless requested).\n"
                         "Both checks are offline and can be combined; use port 0 to keep the configured port.\n"
                         "Use a distinct webmail.webmail_node_id (0..1023, default 1) per writer.\n"
                         "Shared DB sessions and direct durable submission require use_database=true in resources.\n";
            return 0;
        }
        if (arg == "--check-config") check_config = true;
        else if (arg == "--check-assets") check_assets = true;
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

    if (check_config || check_assets) {
        try {
            if (check_config) cli::load_startup_config<WebmailConfig>(config_path);
            if (check_assets) check_webmail_assets(doc_root);
            if (check_config) std::cout << "Config OK: " << config_path << '\n';
            if (check_assets) std::cout << "Assets OK: " << doc_root << '\n';
            return 0;
        } catch (const std::exception& e) {
            std::cerr << "Fatal: " << e.what() << '\n';
            return 1;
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
        const bool minimal = positional.empty() && !std::filesystem::exists(config_path);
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
