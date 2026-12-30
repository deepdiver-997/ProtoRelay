#include "mail_system/back/mailServer/mail_server_base.h"
#include "framework/storage/local_file_storage_provider.h"
#include "mail_system/back/bootstrap.h"
#include "mail_system/back/common/inbound_spool_config.h"
#include "mail_system/back/storage/routed_mail_body_provider.h"
#include "mail_system/back/submission/outbound_config_factory.h"
#include <algorithm>
#include <tuple>
#include <type_traits>
#include <stdexcept>
#include <unordered_set>

namespace mail_system {
namespace {
// Compare the values consumed by assembled resources, not just their filenames.
// Never log these values: DB and storage configurations may contain credentials.
bool same_transport_resources(const MailConfig& a, const MailConfig& b) {
    const auto key = [](const MailConfig& c) {
        return std::tie(c.io_backend, c.io_thread_count, c.worker_thread_count,
                        c.certFile, c.keyFile, c.dhFile, c.enable_tls1_3,
                        c.log_file, c.log_to_file, c.log_to_console, c.metrics_enabled);
    };
    return key(a) == key(b) && (!a.metrics_enabled ||
        std::tie(a.metrics_port, a.metrics_bind_address) == std::tie(b.metrics_port, b.metrics_bind_address));
}

bool same_submission_resources(const SubmissionConfig& a, const SubmissionConfig& b) {
    return std::tie(a.persist_max_inflight_mails, a.persist_min_available_memory_mb,
                    a.persist_min_db_available_connections) ==
           std::tie(b.persist_max_inflight_mails, b.persist_min_available_memory_mb,
                    b.persist_min_db_available_connections) &&
           submission::outbound_config(a) == submission::outbound_config(b);
}

bool reload_rejected(const char* what) {
    LOG_SERVER_WARN("Config reload rejected: {} is startup-only; requires restart", what);
    return false;
}

bool smtp_reload_is_safe(const SmtpConfig& current, const SmtpConfig& replacement,
                         router::IShardRouter& router) {
    if (current.inbound_spool || replacement.inbound_spool ||
        has_inbound_spool_listener(current) || has_inbound_spool_listener(replacement))
        return reload_rejected("inbound_spool");
    if (!same_inbound_ack_overrides(current, replacement))
        return reload_rejected("listener inbound_ack_mode");
    if (replacement.inbound_ack_mode != current.inbound_ack_mode &&
        (inbound_ack_requires_queue(current.inbound_ack_mode) ||
         inbound_ack_requires_queue(replacement.inbound_ack_mode)))
        return reload_rejected("entering or leaving an explicit SMTP ACK mode");
    if (current.smtp_listeners != replacement.smtp_listeners)
        return reload_rejected("SMTP listener policy");
    if (current.storage_writer != replacement.storage_writer)
        return reload_rejected("SMTP storage writer configuration");

    if (current.use_database && !same_submission_resources(current, replacement))
        return reload_rejected("SMTP queue and outbound configuration");
    if (!current.use_database && !current.perf_mode &&
        (replacement.external_delivery_enabled != current.external_delivery_enabled ||
         (current.external_delivery_enabled &&
          !(submission::outbound_config(current) == submission::outbound_config(replacement)))))
        return reload_rejected("SMTP direct outbound configuration");

    // The config gate also covers an injected router with an already-running writer.
    if (router.shard_count() != 0) {
        const auto routed = std::dynamic_pointer_cast<storage::RoutedMailBodyProvider>(router.get_storage(0));
        if (routed && routed->has_active_smtp_writer() && !bootstrap::routed_smtp_write_config_is_safe(replacement)) {
            LOG_SERVER_WARN("Config reload rejected: running with routed SMTP writes requires the startup safety settings");
            return false;
        }
    }
    return true;
}
} // namespace

MailServerBase::MailServerBase(const MailConfig& config, std::shared_ptr<pr::ThreadPoolBase> io,
                               std::shared_ptr<pr::ThreadPoolBase> workers,
                               std::shared_ptr<router::IShardRouter> router)
    : pr::ServerBase(ApplicationConfig{}, config, std::move(io), std::move(workers)),
      m_shardRouter(std::move(router)),
      m_domain(config.system_domain.empty() ? "example.com" : config.system_domain) {
    if (!m_shardRouter) throw std::invalid_argument("MailServerBase: shard router is required");
}

MailServerBase::~MailServerBase() {
    // Metrics render/reload callbacks reference mail members. Quiesce them while
    // those members still exist, even for a paused or maintenance-only server.
    // Shared application runtimes remain owned by the composition root.
    try { stop_metrics_server(); } catch (...) {}
}

void MailServerBase::increment_mails_accepted() {
    mails_accepted_total_.fetch_add(1, std::memory_order_relaxed);
    push_metric_counter("protorelay_mails_accepted_total", {}, 1);
}

template<class C>
bool TypedMailServerBase<C>::reload_config_locked(const std::string& filename) {
    const auto current = typed_config_snapshot();
    std::shared_ptr<const C> snapshot;
    try {
        C replacement;
        if (!replacement.loadFromFile(filename) || !replacement.validate()) return false;
        bootstrap::validate_static(replacement);
        if (!validate_reload_structure(replacement)) return false;

        // A combined listener may have inherited its peer's explicit startup
        // identity. Preserve its original origin across all successful reloads.
        if (!current->snowflake_identity_explicit) replacement.inherit_snowflake_identity(*current);
        if (replacement.snowflake_identity() != current->snowflake_identity())
            return reload_rejected("snowflake_worker_id/snowflake_datacenter_id");
        replacement.snowflake_identity_explicit = current->snowflake_identity_explicit;

        if (!same_transport_resources(*current, replacement))
            return reload_rejected("transport runtime, TLS, log destinations or metrics configuration");
        if (replacement.use_database != current->use_database ||
            (current->use_database && !(replacement.db_pool_config == current->db_pool_config)) ||
            !(replacement.router_config == current->router_config))
            return reload_rejected("database and shard router configuration");
        if (!(replacement.storage == current->storage))
            return reload_rejected("storage configuration");
        if (replacement.system_domain != current->system_domain ||
            !(replacement.local_domains == current->local_domains) ||
            replacement.perf_mode != current->perf_mode)
            return reload_rejected("system_domain/local_domains and perf_mode");

        if constexpr (std::is_same_v<C, SmtpConfig>) {
            if (!smtp_reload_is_safe(*current, replacement, *m_shardRouter)) return false;
        } else if constexpr (std::is_same_v<C, WebmailConfig>) {
            if (current->webmail_node_id != replacement.webmail_node_id)
                return reload_rejected("webmail_node_id");
            if (current->secure_cookie != replacement.secure_cookie)
                return reload_rejected("webmail.secure_cookie");
            if (current->auth_origin != replacement.auth_origin)
                return reload_rejected("webmail.auth_origin");
            if (current->use_database &&
                (!same_submission_resources(*current, replacement) ||
                 current->external_delivery_enabled != replacement.external_delivery_enabled ||
                 current->smtp_daily_send_limit != replacement.smtp_daily_send_limit ||
                 current->inbound_persist_wait_timeout_ms != replacement.inbound_persist_wait_timeout_ms))
                return reload_rejected("webmail submission configuration");
        }

        snapshot = std::make_shared<const C>(std::move(replacement));
        const auto log_level = pr::Logger::string_to_level(snapshot->log_level);
        apply_intrusion_config(*snapshot);
        pr::Logger::get_instance().set_level(log_level);
    } catch (const std::exception& error) {
        LOG_SERVER_ERROR("Config reload failed: {}", error.what());
        return false;
    }
    publish_typed_config(snapshot);
    LOG_SERVER_INFO("Config reloaded: log_level={}", snapshot->log_level);
    return true;
}

template class TypedMailServerBase<SmtpConfig>;
template class TypedMailServerBase<ImapConfig>;
template class TypedMailServerBase<Pop3Config>;
template class TypedMailServerBase<WebmailConfig>;

void MailServerBase::refresh_metrics() {
    std::lock_guard<std::mutex> lock(local_storage_metrics_mutex_);
    auto metrics = m_metricsServer;
    if (!metrics) return;
    if (local_storage_metrics_registry_.lock() != metrics) {
        local_storage_metrics_registry_ = metrics;
        local_storage_metrics_last_.clear();
    }
    // Only local stream write/commit accounting: not all disk activity, replica
    // traffic, mmap, sidecars or kernel dirty-page statistics.
    using Snapshot = pr::LocalStorageRuntimeSnapshot;
    struct Field { const char* name; uint64_t Snapshot::*value; };
    static constexpr Field counters[] = {
        {"protorelay_local_storage_writes_total", &Snapshot::writes_total},
        {"protorelay_local_storage_writes_completed_total", &Snapshot::writes_completed},
        {"protorelay_local_storage_writes_failed_total", &Snapshot::writes_failed},
        {"protorelay_local_storage_write_bytes_requested_total", &Snapshot::write_bytes_requested},
        {"protorelay_local_storage_write_bytes_written_total", &Snapshot::write_bytes_written},
        {"protorelay_local_storage_write_elapsed_count", &Snapshot::write_elapsed_count},
        {"protorelay_local_storage_commits_accepted_total", &Snapshot::commits_accepted},
        {"protorelay_local_storage_commits_completed_total", &Snapshot::commits_completed},
        {"protorelay_local_storage_commits_failed_total", &Snapshot::commits_failed},
        {"protorelay_local_storage_commits_rejected_total", &Snapshot::commits_rejected},
        {"protorelay_local_storage_commit_dispatch_failures_total", &Snapshot::commit_dispatch_failures},
        {"protorelay_local_storage_commit_callback_exceptions_total", &Snapshot::commit_callback_exceptions},
        {"protorelay_local_storage_commit_queue_elapsed_count", &Snapshot::queue_elapsed_count},
        {"protorelay_local_storage_commit_service_elapsed_count", &Snapshot::service_elapsed_count},
    };
    static constexpr Field gauges[] = {
        {"protorelay_local_storage_writes_in_flight", &Snapshot::writes_in_flight},
        {"protorelay_local_storage_write_bytes_in_flight", &Snapshot::write_bytes_in_flight},
        {"protorelay_local_storage_uncommitted_bytes", &Snapshot::uncommitted_bytes},
        {"protorelay_local_storage_commits_queued", &Snapshot::commits_queued},
        {"protorelay_local_storage_commit_bytes_queued", &Snapshot::commit_bytes_queued},
        {"protorelay_local_storage_commits_running", &Snapshot::commits_running},
        {"protorelay_local_storage_commit_bytes_running", &Snapshot::commit_bytes_running},
        {"protorelay_local_storage_commits_completion_pending", &Snapshot::commits_completion_pending},
        {"protorelay_local_storage_commit_bytes_completion_pending", &Snapshot::commit_bytes_completion_pending},
        {"protorelay_local_storage_commits_outstanding", &Snapshot::commits_outstanding},
        {"protorelay_local_storage_commit_bytes_outstanding", &Snapshot::commit_bytes_outstanding},
    };
    std::unordered_set<const pr::LocalStorageRuntime*> seen;
    std::map<std::string, uint64_t> totals;
    if (m_shardRouter) {
        size_t n = m_shardRouter->shard_count();
        for (size_t i = 0; i < n; ++i) {
            pr::MetricsServer::LabelMap labels{{"shard", std::to_string(i)}};
            auto db = m_shardRouter->get_db_pool(i);
            if (db) {
                metrics->set_gauge("protorelay_db_pool_size", labels, db->get_pool_size());
                metrics->set_gauge("protorelay_db_available", labels, db->get_available_connections());
                metrics->set_gauge("protorelay_db_active", labels, db->get_active_connections());
                metrics->set_gauge("protorelay_db_pool_max", labels, db->get_max_pool_size());
            }
            auto st = m_shardRouter->get_storage(i);
            metrics->set_gauge("protorelay_storage_ready", labels, st ? 1 : 0);
            auto local = std::dynamic_pointer_cast<pr::storage::LocalFileStorageProvider>(st);
            if (!local) continue;
            auto runtime = local->local_storage_runtime();
            if (!runtime || !seen.insert(runtime.get()).second) continue;
            const auto current = runtime->snapshot();
            auto& previous = local_storage_metrics_last_[runtime.get()];
            for (const auto& field : counters) {
                const auto value = current.*field.value;
                const auto last = previous.*field.value;
                metrics->inc_counter(field.name, {}, value >= last ? value - last : value);
            }
            auto elapsed = [&](const char* name, std::chrono::nanoseconds value,
                               std::chrono::nanoseconds last) {
                metrics->inc_counter(name, {}, static_cast<uint64_t>((value >= last ? value - last : value).count()));
            };
            elapsed("protorelay_local_storage_write_elapsed_nanoseconds_total",
                    current.write_elapsed_total, previous.write_elapsed_total);
            elapsed("protorelay_local_storage_commit_queue_elapsed_nanoseconds_total",
                    current.queue_elapsed_total, previous.queue_elapsed_total);
            elapsed("protorelay_local_storage_commit_service_elapsed_nanoseconds_total",
                    current.service_elapsed_total, previous.service_elapsed_total);
            for (const auto& field : gauges) totals[field.name] += current.*field.value;
            ++totals["protorelay_local_storage_runtimes"];
            totals["protorelay_local_storage_admission_open_runtimes"] += current.admission_open ? 1 : 0;
            totals["protorelay_local_storage_commit_threads"] += runtime->config().commit_threads;
            totals["protorelay_local_storage_max_pending_commits"] += runtime->config().max_pending_commits;
            totals["protorelay_local_storage_max_pending_commit_bytes"] += runtime->config().max_pending_commit_bytes;
            auto maximum = [&](const char* name, std::chrono::nanoseconds value) {
                auto& total = totals[name];
                total = std::max(total, static_cast<uint64_t>(value.count()));
            };
            maximum("protorelay_local_storage_write_elapsed_nanoseconds_max", current.write_elapsed_max);
            maximum("protorelay_local_storage_commit_queue_elapsed_nanoseconds_max", current.queue_elapsed_max);
            maximum("protorelay_local_storage_commit_service_elapsed_nanoseconds_max", current.service_elapsed_max);
            maximum("protorelay_local_storage_commit_oldest_queue_age_nanoseconds", current.oldest_queue_age);
            previous = current;
        }
    }
    for (const auto& [name, value] : totals) metrics->set_gauge(name, {}, static_cast<double>(value));
}

} // namespace mail_system
