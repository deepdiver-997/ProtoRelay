#include "mail_system/back/bootstrap.h"

#include "framework/thread_pool/io_thread_pool.h"
#include "framework/net/native_runtime.h"
#include "framework/net/native_tls.h"
#include "framework/thread_pool/worker_thread_pool.h"
#include "framework/log/log_macros.h"
#include "framework/storage/io_error.h"
#include "mail_system/back/router/hash_shard_router.h"
#include "mail_system/back/router/static_shard_router.h"
#include "mail_system/back/router/table_shard_router.h"
#include "mail_system/back/db/distributed_mysql_pool.h"
#include "mail_system/back/db/mysql_service.h"
#include "mail_system/back/db/null_db_pool.h"
#include "mail_system/back/common/inbound_spool_config.h"
#include "mail_system/back/common/smtp_db_experiment.h"
#include "mail_system/back/common/smtp_durable_experiment.h"
#ifdef HAVE_SQLITE3
#include "mail_system/back/db/sqlite_pool.h"
#include "mail_system/back/db/sqlite_service.h"
#endif
#include "mail_system/back/storage/async_storage_provider.h"
#include "mail_system/back/storage/distributed_file_storage_provider.h"
#if PROTORELAY_ENABLE_HDFS_WEB_STORAGE
#include "mail_system/back/storage/hdfs_web_storage_provider.h"
#endif
#include "mail_system/back/storage/local_file_storage_provider.h"
#include "mail_system/back/storage/null_storage_provider.h"
#include "mail_system/back/storage/routed_local_file_provider.h"
#include "mail_system/back/storage/routed_mail_body_provider.h"
#ifdef ENABLE_S3_STORAGE
#include "mail_system/back/storage/s3_storage_provider.h"
#include "mail_system/back/storage/s3_split_mail_provider.h"
#include "mail_system/back/storage/s3_upload_batcher.h"
#endif
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
#include "mail_system/back/storage/local_segment_provider.h"
#endif
#ifdef HAVE_MARIADB
#include "mail_system/back/db/mariadb_pool.h"
#include "framework/net/asio_readiness_waiter.h"
#endif
#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mail_system {
namespace bootstrap {

// 前置声明（实现见下）：主 DB 池工厂，从原 pr::ServerBase 构造函数原样搬来
static std::shared_ptr<pr::DBPool> build_main_db_pool(
    const pr::DBPoolConfig& config, const std::shared_ptr<pr::ThreadPoolBase>& io);
static std::shared_ptr<pr::storage::IStorageProvider> build_main_storage(
    const storage::StorageConfig& config, const std::shared_ptr<pr::LocalStorageRuntime>& local_storage_runtime);

void Assembled::shutdown_local_storage() const {
    if (!local_storage_runtime) return;
    local_storage_runtime->close_admission();
    local_storage_runtime->drain();
    local_storage_runtime->shutdown();
}

ShutdownScope::~ShutdownScope() {
    try { shutdown(); }
    catch (const std::exception& error) {
        LOG_SERVER_ERROR("Composition-root shutdown failed: {}", error.what());
    } catch (...) {
        LOG_SERVER_ERROR("Composition-root shutdown failed with an unknown exception");
    }
}

void ShutdownScope::add_resources(const Assembled& resources) {
    if (stopped_) throw std::logic_error("cannot add resources after shutdown");
    resources_.push_back(resources);
}

void ShutdownScope::shutdown() {
    if (stopped_) return;
    if (std::this_thread::get_id() != owner_thread_)
        throw std::logic_error("composition-root shutdown must run on its creating non-executor thread");

    // First stop accept/session activity, without tearing down PQ/outbound or
    // shared runtimes needed by an already accepted commit's completion.
    for (auto& server : servers_) server.request_stop();
    for (auto& server : servers_) server.quiesce();
#ifdef ENABLE_S3_STORAGE
    for (const auto& resources : resources_)
        if (resources.s3_uploads) resources.s3_uploads->close();
#endif
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    for (const auto& resources : resources_)
        if (resources.local_segments) resources.local_segments->close();
#endif
    std::unordered_set<pr::LocalStorageRuntime*> storage_seen;
    for (const auto& resources : resources_)
        if (resources.local_storage_runtime)
            resources.local_storage_runtime->close_admission();
    for (const auto& resources : resources_)
        if (resources.local_storage_runtime &&
            storage_seen.insert(resources.local_storage_runtime.get()).second)
            resources.shutdown_local_storage();

    for (auto& server : servers_) server.stop();
    // Workers may post final callbacks to IO. Join workers first, then let IO
    // naturally drain canceled sessions/timers/completions, never stop(false).
    std::unordered_set<pr::ThreadPoolBase*> workers_seen, io_seen;
    for (const auto& resources : resources_)
        if (resources.worker_pool && workers_seen.insert(resources.worker_pool.get()).second)
            resources.worker_pool->stop(true);
    for (const auto& resources : resources_)
        if (resources.io_pool && io_seen.insert(resources.io_pool.get()).second)
            resources.io_pool->stop(true);
    // SessionBase and delayed callbacks can refer to the server by raw pointer.
    // Keep every server alive until its executor has finished, even on failure.
    for (auto& server : servers_) server.reset();
    resources_.clear();
    stopped_ = true;
}

namespace {
bool uses_single_main_mysql(const MailConfig& config) {
    const auto& router = config.router_config;
    return config.use_database && config.db_pool_config.achieve == "mysql" && router.shard_count == 1 &&
           (router.shards.empty() || (router.shards.front().storage_root.empty() &&
                                      router.shards.front().db_config_file.empty() &&
                                      !router.shards.front().db_pool_config));
}
} // namespace

bool routed_smtp_write_config_is_safe(const SmtpConfig& config) {
    return uses_single_main_mysql(config) && config.all_ordinary_inbound_ack_wait_for_db() &&
           !config.external_delivery_enabled && config.trusted_relay_networks.empty() &&
           !config.storage_writer.local_segment.write_smtp && !config.storage_writer.s3.split_smtp_attachments;
}

namespace {
constexpr auto kStoreMarker = ".protorelay-store-id";
constexpr auto kMinSmtpSegmentBytes = 16ULL << 20;

struct SmtpAssembly {
    const storage::SmtpStorageWriterConfig& writer;
    const std::string& source_write_id;
    bool spool_writer;
    bool db_experiment;
    bool durable_experiment;
};

bool marker_matches(std::string_view bytes, std::string_view id) {
    if (!bytes.empty() && bytes.back() == '\n') bytes.remove_suffix(1);
    return bytes == id;
}

std::string canonical_local_store_root(std::string root) {
    while (root.size() > 1 && root.back() == '/') root.pop_back();
    const auto leaf = std::filesystem::path(root).filename();
    if (leaf.empty() || leaf == "." || leaf == "..") return {};
    std::error_code error;
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(root, error)) || error) return {};
    const auto canonical = std::filesystem::canonical(root, error);
    return error ? std::string{} : canonical.string();
}

bool local_store_marker_matches(const std::string& root, std::string_view id) {
    // Reject symlink markers and non-regular files without following them or
    // risking a blocking FIFO read. Bound the read by the expected ID length.
    std::string bytes(id.size() + 2, '\0'); // Room to detect a trailing extra byte.
    const int directory = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory < 0) return false;
    const int marker = ::openat(directory, kStoreMarker, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    ::close(directory);
    if (marker < 0) return false;
    struct stat info{};
    std::size_t count = 0;
    bool ok = ::fstat(marker, &info) == 0 && S_ISREG(info.st_mode);
    while (ok && count < bytes.size()) {
        const auto n = ::read(marker, bytes.data() + count, bytes.size() - count);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) ok = false;
        if (n <= 0) break;
        count += static_cast<std::size_t>(n);
    }
    ::close(marker);
    return ok && marker_matches(std::string_view(bytes.data(), count), id);
}

void validate_common_config(const MailConfig& config, const Options& opts = {}) {
    config.storage.local.runtime_config.validate();
    if (!opts.io_pool && config.io_thread_count == 0)
        throw std::runtime_error("bootstrap: io_thread_count must be > 0");
    if (!opts.worker_pool && config.worker_thread_count == 0)
        throw std::runtime_error("bootstrap: worker_thread_count must be > 0");
    if (config.io_backend != "asio" && config.io_backend != "native")
        throw std::runtime_error("bootstrap: io_backend must be 'asio' or 'native'");
    if (config.io_backend == "native" && config.use_database && config.db_pool_config.achieve != "sqlite")
        throw std::runtime_error("bootstrap: native io_backend supports only SQLite or use_database=false; MySQL/MariaDB require asio");
#ifndef HAVE_SQLITE3
    if (config.io_backend == "native" && config.use_database)
        throw std::runtime_error("bootstrap: native SQLite database requires SQLite3 support in this build");
#endif
    if (config.io_backend == "native") {
        for (const auto& shard : config.router_config.shards) {
            if (shard.db_config_file.empty() && !shard.db_pool_config) continue;
            if (!shard.db_pool_config || shard.db_pool_config->achieve != "sqlite")
                throw std::runtime_error("bootstrap: native io_backend supports only SQLite shard pools; MySQL/MariaDB require asio");
#ifndef HAVE_SQLITE3
            throw std::runtime_error("bootstrap: native SQLite shard pools require SQLite3 support in this build");
#endif
        }
    }

    const auto& sc = config.storage;
#ifndef ENABLE_S3_STORAGE
    if (sc.provider == "s3") throw std::runtime_error("s3 requires ENABLE_S3_STORAGE=ON");
#endif
#if !PROTORELAY_ENABLE_HDFS_WEB_STORAGE
    if (sc.provider == "hdfs_web") throw std::runtime_error("hdfs_web requires ENABLE_HDFS_WEB_STORAGE=ON");
#endif
    if (!sc.local_segment.root.empty()) {
#ifndef ENABLE_LOCAL_SEGMENT_STORAGE
        throw std::invalid_argument("storage.local_segment requires an experimental build with ENABLE_LOCAL_SEGMENT_STORAGE=ON");
#else
        if (sc.provider != "local") throw std::invalid_argument("Local segment readers require local storage");
        if (!std::filesystem::path(sc.local_segment.root).lexically_normal().has_filename())
            throw std::invalid_argument("Local segments require a root leaf in a pre-provisioned parent directory");
#endif
    }
    if (sc.body_routing) {
        sc.body_routing->validate();
        for ([[maybe_unused]] const auto& source : sc.body_routing->sources) {
#ifndef ENABLE_LOCAL_SEGMENT_STORAGE
            if (source.kind == storage::MailBodySourceKind::local_segment)
                throw std::invalid_argument("storage.body_routing local_segment requires ENABLE_LOCAL_SEGMENT_STORAGE=ON");
#endif
#ifndef ENABLE_S3_STORAGE
            if (source.kind == storage::MailBodySourceKind::s3_split)
                throw std::invalid_argument("storage.body_routing s3_split requires ENABLE_S3_STORAGE=ON");
#endif
        }
    }
}

void validate_smtp_config(const SmtpConfig& config) {
    config.storage_writer.validate(config.storage);
    validate_inbound_spool_config(config);
    if (config.any_ordinary_inbound_ack(inbound_ack_requires_queue) && !config.use_database)
        throw std::invalid_argument("Explicit SMTP ACK modes require the ordinary persistence queue");

    const auto& sc = config.storage;
    const auto& writer = config.storage_writer;
    const auto& routed = writer.body_routing;
    if (!routed.smtp_write_source.empty()) {
        if (!routed_smtp_write_config_is_safe(config))
            throw std::invalid_argument("Routed SMTP writes require after_persist or after_db_publish, one main MySQL shard without overrides, "
                                        "and no external delivery, trusted relay, or legacy experimental writes");
        const auto& sources = sc.body_routing->sources;
        const auto active = std::find_if(sources.begin(), sources.end(), [&](const auto& source) {
            return source.id == routed.smtp_write_source;
        });
        if (active->kind == storage::MailBodySourceKind::local_segment &&
            routed.local_segment.max_segment_bytes < kMinSmtpSegmentBytes)
            throw std::invalid_argument("Routed local segment SMTP writes require segments of at least 16 MiB");
    }
    if (!sc.local_segment.root.empty()) {
        if (!uses_single_main_mysql(config))
            throw std::invalid_argument("Local segments require local storage and a single main MySQL shard without overrides");
        if (writer.local_segment.write_smtp && (!config.all_ordinary_inbound_ack_wait_for_db() ||
            config.external_delivery_enabled || writer.local_segment.max_segment_bytes < kMinSmtpSegmentBytes))
            throw std::invalid_argument("Local segment SMTP writes require after_persist or after_db_publish, external delivery disabled, and segments of at least 16 MiB");
    }
    if (writer.s3.split_smtp_attachments && (sc.provider != "s3" || !uses_single_main_mysql(config) ||
                                           !config.all_ordinary_inbound_ack_wait_for_db()))
        throw std::invalid_argument("S3 SMTP split writes require S3, a main MySQL DB, after_persist or after_db_publish, and a single shard without overrides");
}

std::shared_ptr<const storage::MailBodySources> build_body_sources(
        const storage::BodyRoutingConfig& routing, const SmtpAssembly* smtp, Assembled& out) {
    auto sources = std::make_shared<storage::MailBodySources>();
    std::unordered_map<std::string, std::string> local_roots;
#ifdef ENABLE_S3_STORAGE
    std::unordered_map<std::string, std::shared_ptr<storage::S3StorageProvider>> remote_sources;
#endif
    // Verify every physical identity before opening any writer or creating any
    // source-owned subdirectories. Never create a missing marker.
    for (const auto& source : routing.sources) {
        bool matches = false;
        if (source.kind != storage::MailBodySourceKind::s3_split) {
            auto root = canonical_local_store_root(source.root);
            matches = !root.empty() && local_store_marker_matches(root, source.id);
            if (matches) local_roots.emplace(source.id, std::move(root));
        }
#ifdef ENABLE_S3_STORAGE
        else {
            const auto& s3 = source.s3;
            auto remote = std::make_shared<storage::S3StorageProvider>(
                s3.endpoint, s3.bucket, s3.access_key, s3.secret_key, s3.region,
                static_cast<long>(s3.timeout_ms), s3.use_path_style, s3.max_write_buffer_bytes);
            pr::IoError error;
            std::uint64_t marker_size = 0;
            std::string bytes;
            matches = remote->object_size(kStoreMarker, marker_size, error) &&
                      (marker_size == source.id.size() || marker_size == source.id.size() + 1) &&
                      remote->read_all(kStoreMarker, bytes, error) && marker_matches(bytes, source.id);
            remote_sources.emplace(source.id, std::move(remote));
        }
#endif
        if (!matches)
            throw std::runtime_error("Missing, unreadable, or mismatched storage.body_routing marker for source " + source.id);
    }

    for (const auto& source : routing.sources) {
        const bool writable = smtp && source.id == smtp->source_write_id;
        std::shared_ptr<pr::storage::IStorageProvider> provider;
        try {
            switch (source.kind) {
            case storage::MailBodySourceKind::local_file:
                provider = storage::make_routed_local_file_provider(local_roots.at(source.id), writable, out.local_storage_runtime);
                break;
            case storage::MailBodySourceKind::local_segment:
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
                {
                    storage::LocalSegmentStorageConfig options;
                    options.root = local_roots.at(source.id);
                    options.write_smtp = writable;
                    if (writable) {
                        const auto& limits = smtp->writer.body_routing.local_segment;
                        options.max_batch_records = limits.max_batch_records;
                        options.max_segment_bytes = limits.max_segment_bytes;
                        options.batch_wait_ms = limits.batch_wait_ms;
                    }
                    auto segment = storage::make_local_segment_provider(
                        std::make_shared<storage::NullStorageProvider>(), options);
                    if (writable) out.local_segments = segment;
                    provider = std::move(segment);
                }
#endif
                break;
            case storage::MailBodySourceKind::s3_split:
#ifdef ENABLE_S3_STORAGE
                {
                    auto remote = remote_sources.at(source.id);
                    auto async = std::make_shared<storage::AsyncStorageProvider>(remote,
                        [worker = out.worker_pool](std::function<void()> task) {
                            worker->post(std::move(task));
                        });
                    storage::S3SplitMailProvider::Put put;
                    if (writable) {
                        storage::S3UploadBatcher::Limits limits;
                        limits.max_active_uploads = smtp->writer.body_routing.split_upload_concurrency;
                        out.s3_uploads = std::make_shared<storage::S3UploadBatcher>(limits);
                        put = [remote](const std::string& key, std::string_view bytes, pr::IoError& error) {
                            return remote->put_object(key, bytes.data(), bytes.size(), error);
                        };
                    }
                    provider = std::make_shared<storage::S3SplitMailProvider>(std::move(async),
                        std::move(put), writable ? out.s3_uploads : nullptr, source.s3.max_write_buffer_bytes);
                }
#endif
                break;
            }
            pr::IoError error;
            if (provider && !provider->ensure_ready(error)) provider.reset();
        } catch (const std::exception&) {
            // Providers may include a path, endpoint, or remote response in an error.
            throw std::runtime_error("Failed to initialize storage.body_routing source " + source.id);
        }
        if (!provider)
            throw std::runtime_error("Failed to initialize storage.body_routing source " + source.id);
        sources->emplace(source.id, storage::MailBodySource{source.kind, std::move(provider)});
    }
    return sources;
}

Assembled assemble_common(const MailConfig& config, const Options& opts, const SmtpAssembly* smtp) {
    const auto& segment = config.storage.local_segment;
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    if (!segment.root.empty()) {
        // Check before the regular provider can create paths: segment startup
        // only synchronizes the new root's immediate parent.
        const auto root = std::filesystem::path(segment.root).lexically_normal();
        if (!std::filesystem::is_directory(root.parent_path()))
            throw std::invalid_argument("Local segments require a root leaf in a pre-provisioned parent directory");
    }
#endif
    if (opts.local_storage_runtime &&
        opts.local_storage_runtime->config() != config.storage.local.runtime_config)
        throw std::invalid_argument("bootstrap: injected local_storage_runtime conflicts with storage.local configuration");
    if (opts.io_pool) {
        const bool is_native = static_cast<bool>(std::dynamic_pointer_cast<pr::net::native::NativeRuntime>(opts.io_pool));
        if (is_native != (config.io_backend == "native"))
            throw std::runtime_error("bootstrap: injected io_pool does not match io_backend");
    }
    if (config.io_backend == "native" && !pr::net::native::enable_native_tls())
        throw std::runtime_error("bootstrap: native TLS support is unavailable");

    Assembled out;
    out.local_storage_runtime = opts.local_storage_runtime;
    if (!out.local_storage_runtime)
        out.local_storage_runtime = std::make_shared<pr::LocalStorageRuntime>(config.storage.local.runtime_config);

    // ---- 1. 线程池 ----
    out.io_pool = opts.io_pool;
    if (!out.io_pool) {
        if (config.io_backend == "native")
            out.io_pool = std::make_shared<pr::net::native::NativeRuntime>(config.io_thread_count);
        else
            out.io_pool = std::make_shared<pr::IOThreadPool>(config.io_thread_count);
        out.io_pool->start();
    }
    out.worker_pool = opts.worker_pool;
    if (!out.worker_pool) {
        out.worker_pool = std::make_shared<pr::WorkerThreadPool>(
            static_cast<size_t>(config.worker_thread_count));
        out.worker_pool->start();
    }
    LOG_SERVER_INFO("Thread pools ready (io={} worker={})",
                    out.io_pool->thread_count(), out.worker_pool->thread_count());

    // ---- 2. 主 DB 池 ----
    auto main_db_pool = [&]() -> std::shared_ptr<pr::DBPool> {
        if (!config.use_database) return nullptr;
        if (!smtp || !smtp->spool_writer) return build_main_db_pool(config.db_pool_config, out.io_pool);
        auto bounded = config.db_pool_config;
        bounded.read_timeout_seconds = 10;
        bounded.write_timeout_seconds = 10;
        return build_main_db_pool(bounded, out.io_pool);
    }();
    if (smtp && !main_db_pool) {
        if (smtp->spool_writer)
            throw std::runtime_error("inbound_spool requires a live database writer");
        if (smtp->db_experiment)
            throw std::runtime_error("SMTP DB experiment requires the real configured database pool");
        if (smtp->durable_experiment)
            throw std::runtime_error("SMTP durable spool requires the real isolated database pool");
        if (!segment.root.empty())
            throw std::runtime_error("Local segments require an available MySQL pool");
        if (!smtp->writer.body_routing.smtp_write_source.empty())
            throw std::runtime_error("Routed SMTP writes require an available MySQL pool");
        if (smtp->writer.s3.split_smtp_attachments)
            throw std::runtime_error("S3 SMTP split writes require an available MySQL pool");
    }
    if (!main_db_pool) {
        main_db_pool = std::make_shared<NullDBPool>();
        LOG_SERVER_INFO("Null database pool created");
    } else {
        LOG_SERVER_INFO("Database pool initialized successfully");
    }

    // ---- 3. 主存储 ----
    const auto& sc = config.storage;
    auto main_storage = build_main_storage(sc, out.local_storage_runtime);
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    if (!segment.root.empty()) {
        storage::LocalSegmentStorageConfig options;
        options.root = segment.root;
        if (smtp && smtp->writer.local_segment.write_smtp) {
            const auto& writer = smtp->writer.local_segment;
            options.write_smtp = true;
            options.max_batch_records = writer.max_batch_records;
            options.max_segment_bytes = writer.max_segment_bytes;
            options.batch_wait_ms = writer.batch_wait_ms;
        }
        out.local_segments = storage::make_local_segment_provider(std::move(main_storage), options);
        main_storage = out.local_segments;
    }
#endif
    {
        pr::storage::IoError err;
        if (!main_storage->ensure_ready(err))
            throw std::runtime_error("Storage init failed: " + err.message);
    }

    // ---- 3b. 远程后端套真异步装饰器 ----
    // S3/WebHDFS 的 PUT/GET 是毫秒~百毫秒级阻塞网络操作：commit_async 与三个 async
    // 读投递到 worker 线程池执行，io 线程不再被卡（调用点已按 pause 独占约定改造）。
    // 本地流的 write/read 仍同步；只有 commit_async 按独立 local runtime 配置
    // offload/inline，不使用通用 worker 池，也不在队列满额时回退到内联 I/O。
    // 纯 DI 红利：装配此刻 worker 池已就绪，直接捕获 shared_ptr，
    // 不再需要原 pr::ServerBase 版本的"惰性取池"间接层。
#ifdef ENABLE_S3_STORAGE
    const auto s3 = std::dynamic_pointer_cast<storage::S3StorageProvider>(main_storage);
#endif
    if (sc.provider == "s3" || sc.provider == "hdfs_web") {
        auto worker = out.worker_pool;
        main_storage = std::make_shared<storage::AsyncStorageProvider>(
            main_storage,
            [worker = std::move(worker)](std::function<void()> task) {
                if (worker) worker->post(std::move(task));
                else task();
            });
    }

#ifdef ENABLE_S3_STORAGE
    if (s3) {
        storage::S3SplitMailProvider::Put put;
        if (smtp && smtp->writer.s3.split_smtp_attachments) {
            storage::S3UploadBatcher::Limits limits;
            limits.max_active_uploads = smtp->writer.s3.split_upload_concurrency;
            out.s3_uploads = std::make_shared<storage::S3UploadBatcher>(limits);
            put = [s3](const std::string& key, std::string_view bytes, pr::IoError& error) {
                return s3->put_object(key, bytes.data(), bytes.size(), error);
            };
        }
        // Historical split locators still need reconstruction when no writer is active.
        main_storage = std::make_shared<storage::S3SplitMailProvider>(
            std::move(main_storage), std::move(put), out.s3_uploads, sc.s3.max_write_buffer_bytes);
    }
#endif

    // Share one source registry across all shard wrappers. Their untagged keys
    // still resolve against their original providers, including local overrides.
    const auto sources = sc.body_routing ? build_body_sources(*sc.body_routing, smtp, out) : nullptr;
    const auto attach_routing = [&](std::shared_ptr<pr::storage::IStorageProvider> legacy)
        -> std::shared_ptr<pr::storage::IStorageProvider> {
        if (!sources) return legacy;
        // A production spool source is writable only through the spool's
        // private facade, not through the shard router's default SMTP writer.
        return std::make_shared<storage::RoutedMailBodyProvider>(std::move(legacy), sources,
            smtp ? smtp->writer.body_routing.smtp_write_source : std::string{});
    };
    main_storage = attach_routing(std::move(main_storage));

    // ---- 4. Shard Router ----
    auto& rc = config.router_config;
    std::vector<std::shared_ptr<pr::DBPool>> shard_db_pools;
    std::vector<std::shared_ptr<pr::storage::IStorageProvider>> shard_storages;

    if (!rc.shards.empty()) {
        for (size_t i = 0; i < rc.shards.size() && i < rc.shard_count; ++i) {
            auto& se = rc.shards[i];
            std::shared_ptr<pr::DBPool> sdb;
            if (se.db_pool_config) {
                const auto& scfg = *se.db_pool_config;
#ifdef HAVE_SQLITE3
                if (scfg.achieve == "sqlite")
                    sdb = SQLitePoolFactory::get_instance().create_pool(
                        scfg, make_sqlite_service());
                else
#endif
                if (scfg.achieve == "mysql_distributed")
                    sdb = DistributedMySQLPoolFactory::get_instance().create_pool(
                        scfg, std::make_shared<MySQLService>());
                else
                    sdb = MySQLPoolFactory::get_instance().create_pool(
                        scfg, std::make_shared<MySQLService>());
            }
            shard_db_pools.push_back(sdb ? sdb : main_db_pool);

            std::shared_ptr<pr::storage::IStorageProvider> sst;
            if (!se.storage_root.empty()) {
                auto mail_dir = se.storage_root + "/mail";
                auto att_dir  = se.storage_root + "/attachments";
                if (!std::filesystem::exists(mail_dir))
                    std::filesystem::create_directories(mail_dir);
                if (!std::filesystem::exists(att_dir))
                    std::filesystem::create_directories(att_dir);
                sst = std::make_shared<storage::LocalFileStorageProvider>(
                    mail_dir, att_dir, out.local_storage_runtime);
            }
            shard_storages.push_back(sst ? attach_routing(std::move(sst)) : main_storage);
        }
    } else {
        shard_db_pools = {main_db_pool};
        shard_storages = {main_storage};
    }

    if (rc.type == "table") {
        out.shard_router = std::make_shared<router::TableShardRouter>(
            main_db_pool,
            rc.table_name, rc.email_column, rc.shard_column,
            rc.shard_count, rc.cache_capacity,
            shard_db_pools, shard_storages);
    } else if (rc.type == "static") {
        out.shard_router = std::make_shared<router::StaticShardRouter>(
            rc.static_mappings, rc.default_shard,
            shard_db_pools, shard_storages);
    } else {
        out.shard_router = std::make_shared<router::HashShardRouter>(
            rc.shard_count, shard_db_pools, shard_storages);
    }
    LOG_SERVER_INFO("Shard router initialized: type={} shard_count={}",
                    out.shard_router->name(), out.shard_router->shard_count());

    return out;
}

} // namespace

void validate_static(const MailConfig& config) {
    validate_common_config(config);
}

void validate_static(const SmtpConfig& config) {
    validate_common_config(config);
    validate_smtp_config(config);
}

Assembled assemble(const MailConfig& config, const Options& opts) {
    validate_common_config(config, opts);
    return assemble_common(config, opts, nullptr);
}

Assembled assemble(const SmtpConfig& config, const Options& opts) {
    validate_common_config(config, opts);
    validate_smtp_config(config);
    // Experiments are runtime opt-ins, not part of static config validation.
    // Reject them before starting pools or checking storage readiness.
    const bool db_experiment = !read_smtp_db_experiment(config).mode.empty();
    const bool durable_experiment = read_smtp_durable_experiment(config).has_value();
    if (config.inbound_spool && (durable_experiment || db_experiment))
        throw std::invalid_argument("Production inbound_spool cannot share an SMTP process with experimental modes");
    if (config.has_inbound_ack_overrides() && (durable_experiment || db_experiment))
        throw std::invalid_argument("listener ACK overrides cannot use experimental SMTP persistence");
    const auto& writer = config.storage_writer;
    if (!writer.body_routing.smtp_write_source.empty() && db_experiment)
        throw std::invalid_argument("Routed SMTP writes are incompatible with SMTP DB experiments");
    const SmtpAssembly smtp{writer,
        config.inbound_spool ? config.inbound_spool->write_source : writer.body_routing.smtp_write_source,
        config.inbound_spool.has_value(), db_experiment, durable_experiment};
    return assemble_common(config, opts, &smtp);
}

static std::shared_ptr<pr::DBPool> build_main_db_pool(
    const pr::DBPoolConfig& config, const std::shared_ptr<pr::ThreadPoolBase>& io) {
#ifdef HAVE_SQLITE3
    if (config.achieve == "sqlite")
        return SQLitePoolFactory::get_instance().create_pool(config, make_sqlite_service());
#endif
    if (config.achieve.find("mysql") == 0) {
        try {
            if (config.achieve == "mysql_distributed")
                return DistributedMySQLPoolFactory::get_instance().create_pool(
                    config, std::make_shared<MySQLService>());
            return MySQLPoolFactory::get_instance().create_pool(
                config, std::make_shared<MySQLService>(config));
        } catch (const std::exception& e) {
            LOG_SERVER_ERROR("Failed to create MySQL pool: {}", e.what());
            return nullptr;
        }
    }
#ifdef HAVE_MARIADB
    if (config.achieve == "mariadb") {
        try {
            auto provider = std::dynamic_pointer_cast<pr::net::IExecutorProvider>(io);
            if (!provider) throw std::runtime_error("MariaDB runtime must provide executors");
            auto waiter = [provider] { return pr::net::make_asio_readiness_waiter(provider->next_executor()); };
            auto service = (config.read_timeout_seconds || config.write_timeout_seconds)
                ? make_mariadb_service(config, waiter) : make_mariadb_service(waiter);
            return MariaDBPoolFactory::get_instance().create_pool(config, service);
        } catch (const std::exception& e) {
            LOG_SERVER_ERROR("Failed to create MariaDB pool: {}", e.what());
            return nullptr;
        }
    }
#else
    if (config.achieve == "mariadb") {
        LOG_SERVER_ERROR("achieve=mariadb 但本构建未启用 MariaDB 引擎（缺 mariadb-connector-c 头文件）");
        return nullptr;
    }
#endif
    return nullptr;
}

static std::shared_ptr<pr::storage::IStorageProvider> build_main_storage(
    const storage::StorageConfig& sc, const std::shared_ptr<pr::LocalStorageRuntime>& local_storage_runtime) {
    switch (storage::provider_type_from_string(sc.provider)) {
    case storage::StorageProviderType::Distributed:
        return std::make_shared<storage::DistributedFileStorageProvider>(
            sc.distributed.roots, sc.distributed.replica_count);
    case storage::StorageProviderType::HdfsWeb:
#if PROTORELAY_ENABLE_HDFS_WEB_STORAGE
        return std::make_shared<storage::HdfsWebStorageProvider>(
            sc.hdfs.endpoint, sc.hdfs.base_path, sc.hdfs.user,
            sc.hdfs.replication, static_cast<long>(sc.hdfs.timeout_ms),
            sc.hdfs.max_write_buffer_bytes);
#else
        throw std::runtime_error("hdfs_web requires ENABLE_HDFS_WEB_STORAGE=ON");
#endif
    case storage::StorageProviderType::Null:
        return std::make_shared<storage::NullStorageProvider>();
    case storage::StorageProviderType::S3:
#ifdef ENABLE_S3_STORAGE
        return std::make_shared<storage::S3StorageProvider>(
            sc.s3.endpoint, sc.s3.bucket,
            sc.s3.access_key, sc.s3.secret_key,
            sc.s3.region, static_cast<long>(sc.s3.timeout_ms),
            sc.s3.use_path_style, sc.s3.max_write_buffer_bytes);
#else
        throw std::runtime_error("s3 requires ENABLE_S3_STORAGE=ON");
#endif
    case storage::StorageProviderType::Local:
    default:
        if (!std::filesystem::exists(sc.local.mail_path))
            std::filesystem::create_directories(sc.local.mail_path);
        if (!std::filesystem::exists(sc.local.attachment_path))
            std::filesystem::create_directories(sc.local.attachment_path);
        return std::make_shared<storage::LocalFileStorageProvider>(
            sc.local.mail_path, sc.local.attachment_path, local_storage_runtime);
    }
}

} // namespace bootstrap
} // namespace mail_system
