#include "framework/server_base.h"
#include "framework/net/server_transport.h"
#include "framework/log/log_macros.h"
#include <iostream>
#include <fstream>
#include <stdexcept>

namespace pr {

std::shared_ptr<net::IExecutor> ServerBase::get_executor() const {
    auto provider = std::dynamic_pointer_cast<net::IExecutorProvider>(m_ioThreadPool);
    if (!provider) throw std::invalid_argument("ServerBase: IO runtime must provide executors");
    auto executor = provider->next_executor();
    if (!executor) throw std::runtime_error("ServerBase: IO runtime returned an empty executor");
    return executor;
}

ServerBase::ServerBase(const Config& config,
                       std::shared_ptr<ThreadPoolBase> ioThreadPool,
                       std::shared_ptr<ThreadPoolBase> workerThreadPool)
    : ServerBase(ApplicationConfig{}, config, std::move(ioThreadPool), std::move(workerThreadPool)) {
    framework_config_ = std::make_shared<const Config>(config);
}

ServerBase::ServerBase(ApplicationConfig, const Config& config,
                       std::shared_ptr<ThreadPoolBase> ioThreadPool,
                       std::shared_ptr<ThreadPoolBase> workerThreadPool)
    : m_ioThreadPool(std::move(ioThreadPool)),
      m_workerThreadPool(std::move(workerThreadPool)) {
    if (!m_ioThreadPool || !m_workerThreadPool)
        throw std::invalid_argument("ServerBase: IO and worker runtimes are required");
    if (!m_ioThreadPool->is_running() || !m_workerThreadPool->is_running())
        throw std::invalid_argument("ServerBase: thread pools must be started before construction");
    apply_intrusion_config(config);
    LOG_SERVER_INFO("Server initialized with {} listener(s)", config.listeners.size());
    m_state = ServerState::Paused;
}

ServerBase::~ServerBase() {
    try { stop(); } catch (...) {}
}

void ServerBase::run() {
    while (m_state.load() == ServerState::Running || m_state.load() == ServerState::Paused)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

void ServerBase::stop(ServerState state) {
    auto cur = m_state.load();
    if (cur != ServerState::Running && cur != ServerState::Pausing) return;
    m_state.store(state);

    stop_metrics_server();

    // 纯 DI（2026-10-18）：io/worker 池是调用方注入的资源，所有权在装配方
    // （bootstrap / main / 测试 fixture），ServerBase 析构与 stop() 都不碰它们
    // ——共享注入场景（mailServer 合并入口两 server 共池、测试多用例共池）下，
    // 第一个 server 析构就把池停掉，后续构造直接拿到"已停止"的池。
    // 池的关闭顺序归装配方：main 持 Assembled 资源，作用域结束时自行 stop。

    m_intrusionDetector.persist();
    LOG_SERVER_INFO("Server stopped");
}

ServerState ServerBase::get_state() const { return m_state.load(); }

void ServerBase::start_metrics_server() {
    auto cfg = config_snapshot();
    if (!cfg->metrics_enabled || m_metricsServer) return;
    try {
        auto provider = std::dynamic_pointer_cast<net::IServerTransportProvider>(m_ioThreadPool);
        m_metricsServer = std::make_shared<MetricsServer>(
            std::move(provider),
            cfg->metrics_port, cfg->metrics_bind_address,
            [this]() -> std::string {
                if (config_file_path().empty()) return "config file path not set";
                return reload_config() ? "OK" : "reload failed";
            },
            [this]() { refresh_metrics(); });
        m_metricsServer->start();
        refresh_metrics();
        LOG_SERVER_INFO("Metrics server started on {}:{}",
                        cfg->metrics_bind_address, cfg->metrics_port);
    } catch (const std::exception& e) {
        LOG_SERVER_ERROR("Failed to start metrics server: {}", e.what());
        m_metricsServer.reset();
    }
}

void ServerBase::stop_metrics_server() {
    if (m_metricsServer) { m_metricsServer->stop(); m_metricsServer.reset(); }
}

void ServerBase::push_metric_gauge(const std::string& name,
                                     const MetricsServer::LabelMap& labels, double v) {
    if (auto m = m_metricsServer) m->set_gauge(name, labels, v);
}
void ServerBase::push_metric_counter(const std::string& name,
                                       const MetricsServer::LabelMap& labels, uint64_t v) {
    if (auto m = m_metricsServer) m->inc_counter(name, labels, v);
}
void ServerBase::push_metric_observe(const std::string& name,
                                       const MetricsServer::LabelMap& labels, double v) {
    if (auto m = m_metricsServer) m->observe(name, labels, v);
}

void ServerBase::increment_connection_count() {
    active_connections_.fetch_add(1, std::memory_order_relaxed);
    push_metric_gauge("protorelay_active_connections", {}, active_connections_.load());
}
void ServerBase::decrement_connection_count() {
    active_connections_.fetch_sub(1, std::memory_order_relaxed);
    push_metric_gauge("protorelay_active_connections", {}, active_connections_.load());
}
// 2026-08-27 fix: 之前把 fetch_add 返回的累计值 v 当 delta 传给 inc_counter
// （c.value += delta），结果 N 次调用后 counter map 累加 1+2+...+N = N*(N+1)/2
// （三角形数），不是 N。inc_counter 语义是"additive delta"，应传 1。
// 修法：fetch_add 后传 delta=1，保留 ServerBase 自己的 atomic 累计值供其他用途。
void ServerBase::increment_connections_total() {
    connections_total_.fetch_add(1, std::memory_order_relaxed);
    push_metric_counter("protorelay_connections_total", {}, 1);
}
void ServerBase::increment_connections_rejected() {
    connections_rejected_total_.fetch_add(1, std::memory_order_relaxed);
    push_metric_counter("protorelay_connections_rejected_total", {}, 1);
}
void ServerBase::refresh_metrics() {}

bool ServerBase::validate_reload_structure(const Config& replacement) const {
    auto old = config_snapshot();
    if (old->address != replacement.address || old->listeners.size() != replacement.listeners.size()) {
        LOG_SERVER_WARN("Config reload rejected: structural fields changed (requires restart)");
        return false;
    }
    for (size_t i = 0; i < old->listeners.size(); ++i) {
        if (old->listeners[i].port != replacement.listeners[i].port ||
            old->listeners[i].type != replacement.listeners[i].type) {
            LOG_SERVER_WARN("Config reload rejected: listener structure changed");
            return false;
        }
    }
    return true;
}

void ServerBase::set_config_file_path(std::string path) {
    std::lock_guard lock(config_reload_mutex_);
    config_file_path_.swap(path);
}

std::string ServerBase::config_file_path() const {
    std::lock_guard lock(config_reload_mutex_);
    return config_file_path_;
}

bool ServerBase::reload_config() {
    std::lock_guard lock(config_reload_mutex_);
    return !config_file_path_.empty() && reload_config_locked(config_file_path_);
}

bool ServerBase::reload_config(const std::string& json_file) {
    std::lock_guard lock(config_reload_mutex_);
    auto path = json_file;
    if (!reload_config_locked(path)) return false;
    config_file_path_.swap(path);
    return true;
}

bool ServerBase::reload_config_locked(const std::string& json_file) {
    Config replacement = *config_snapshot();
    if (!replacement.loadFromFile(json_file) || !validate_reload_structure(replacement)) return false;
    auto snapshot = std::make_shared<const Config>(std::move(replacement));
    apply_intrusion_config(*snapshot);
    Logger::get_instance().set_level(Logger::string_to_level(snapshot->log_level));
    std::atomic_store(&framework_config_, snapshot);
    LOG_SERVER_INFO("Config reloaded: log_level={}", snapshot->log_level);
    return true;
}

void ServerBase::apply_intrusion_config() { apply_intrusion_config(*config_snapshot()); }

void ServerBase::apply_intrusion_config(const Config& config) {
    const auto* cfg = &config;
    auto& d = m_intrusionDetector;
    d.apply({cfg->intrusion_detection_enabled,
             static_cast<size_t>(cfg->intrusion_max_records), cfg->intrusion_ban_threshold,
             cfg->intrusion_fail_window_sec, cfg->intrusion_ban_duration_sec,
             cfg->intrusion_persist_interval_sec, cfg->intrusion_persist_dirty_threshold,
             cfg->ip_whitelist, cfg->ip_blacklist_file, cfg->intrusion_data_file});
    // 封禁记录跨重启：仅首次应用时从 data_file 恢复，热重载不覆盖内存态
    if (!m_intrusion_restored) {
        d.restore();
        m_intrusion_restored = true;
        if (d.is_enabled())
            LOG_SERVER_WARN("IntrusionDetector enabled: threshold={} fail_window={}s "
                            "ban_duration={}s blacklist_entries={}",
                            cfg->intrusion_ban_threshold, cfg->intrusion_fail_window_sec,
                            cfg->intrusion_ban_duration_sec, d.blacklist_size());
    }
}

void ServerBase::log_ip_auto_banned(const std::string& ip) {
    auto rec = m_intrusionDetector.query(ip);
    LOG_SERVER_WARN("IntrusionDetector: IP {} auto-banned after {} failed sessions",
                    ip, rec.failed_count);
}

// deprecated stubs
std::string ServerBase::build_metrics_response() const { return ""; }
std::string ServerBase::build_status_response() const { return ""; }

} // namespace pr
