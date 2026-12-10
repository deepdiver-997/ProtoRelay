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
#include <functional>
#include <stdexcept>
#include <unordered_set>

namespace mail_system {
namespace bootstrap {

// 前置声明（实现见下）：主 DB 池工厂，从原 pr::ServerBase 构造函数原样搬来
static std::shared_ptr<pr::DBPool> build_main_db_pool(const ServerConfig& config, const std::shared_ptr<pr::ThreadPoolBase>& io);
static std::shared_ptr<pr::storage::IStorageProvider> build_main_storage(
    const ServerConfig& config, const std::shared_ptr<pr::LocalStorageRuntime>& local_storage_runtime);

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

Assembled assemble(const ServerConfig& config, const Options& opts) {
    const auto db_experiment = read_smtp_db_experiment(config);
    (void)read_smtp_durable_experiment(config);
    Assembled out;
    const auto& segment = config.storage.local_segment;
    if (!segment.root.empty()) {
#ifndef ENABLE_LOCAL_SEGMENT_STORAGE
        throw std::invalid_argument("storage.local_segment requires an experimental build with ENABLE_LOCAL_SEGMENT_STORAGE=ON");
#else
        const auto& router = config.router_config;
        if (config.storage.provider != "local" || !config.use_database ||
            config.db_pool_config.achieve != "mysql" || router.shard_count != 1 ||
            (!router.shards.empty() && (!router.shards.front().storage_root.empty() ||
                                        !router.shards.front().db_config_file.empty()))) {
            throw std::invalid_argument("Local segments require local storage and a single main MySQL shard without overrides");
        }
        if (segment.write_smtp && (config.inbound_ack_mode != InboundAckMode::AFTER_PERSIST ||
                                   config.external_delivery_enabled || segment.max_segment_bytes < (16ULL << 20))) {
            throw std::invalid_argument("Local segment SMTP writes require after_persist, external delivery disabled, and segments of at least 16 MiB");
        }
        // The regular provider can create its own paths. Check before doing so:
        // segment startup only synchronizes the new root's immediate parent.
        const auto root = std::filesystem::path(segment.root).lexically_normal();
        if (!root.has_filename() || !std::filesystem::is_directory(root.parent_path()))
            throw std::invalid_argument("Local segments require a root leaf in a pre-provisioned parent directory");
#endif
    }
    config.storage.local.runtime_config.validate();
    if (opts.local_storage_runtime &&
        opts.local_storage_runtime->config() != config.storage.local.runtime_config)
        throw std::invalid_argument("bootstrap: injected local_storage_runtime conflicts with storage.local configuration");
    out.local_storage_runtime = opts.local_storage_runtime;
    if (!out.local_storage_runtime)
        out.local_storage_runtime = std::make_shared<pr::LocalStorageRuntime>(config.storage.local.runtime_config);

    if (config.io_backend != "asio" && config.io_backend != "native")
        throw std::runtime_error("bootstrap: io_backend must be 'asio' or 'native'");
    if (config.io_backend == "native" && config.use_database &&
        config.db_pool_config.achieve != "sqlite")
        throw std::runtime_error("bootstrap: native io_backend supports only SQLite or use_database=false; MySQL/MariaDB require asio");
#ifndef HAVE_SQLITE3
    if (config.io_backend == "native" && config.use_database)
        throw std::runtime_error("bootstrap: native SQLite database requires SQLite3 support in this build");
#endif
    if (config.io_backend == "native") {
        for (const auto& shard : config.router_config.shards) {
            if (shard.db_config_file.empty()) continue;
            pr::DBPoolConfig shard_db;
            if (!shard_db.loadFromJson(shard.db_config_file) || shard_db.achieve != "sqlite")
                throw std::runtime_error("bootstrap: native io_backend supports only SQLite shard pools; MySQL/MariaDB require asio");
        }
    }
    if (opts.io_pool) {
        const bool is_native = static_cast<bool>(std::dynamic_pointer_cast<pr::net::native::NativeRuntime>(opts.io_pool));
        if (is_native != (config.io_backend == "native"))
            throw std::runtime_error("bootstrap: injected io_pool does not match io_backend");
    }
    if (config.io_backend == "native" && !pr::net::native::enable_native_tls())
        throw std::runtime_error("bootstrap: native TLS support is unavailable");

    pr::Logger::get_instance().init(config.log_file, 5 * 1024 * 1024, 3,
        pr::Logger::string_to_level(config.log_level), config.log_to_console, config.log_to_file);

    // ---- 1. 线程池 ----
    out.io_pool = opts.io_pool;
    if (!out.io_pool) {
        if (config.io_thread_count <= 0)
            throw std::runtime_error("bootstrap: io_thread_count must be > 0");
        if (config.io_backend == "native")
            out.io_pool = std::make_shared<pr::net::native::NativeRuntime>(config.io_thread_count);
        else
            out.io_pool = std::make_shared<pr::IOThreadPool>(config.io_thread_count);
        out.io_pool->start();
    }
    out.worker_pool = opts.worker_pool;
    if (!out.worker_pool) {
        if (config.worker_thread_count <= 0)
            throw std::runtime_error("bootstrap: worker_thread_count must be > 0");
        out.worker_pool = std::make_shared<pr::WorkerThreadPool>(
            static_cast<size_t>(config.worker_thread_count));
        out.worker_pool->start();
    }
    LOG_SERVER_INFO("Thread pools ready (io={} worker={})",
                    out.io_pool->thread_count(), out.worker_pool->thread_count());

    // ---- 2. 主 DB 池 ----
    auto main_db_pool = build_main_db_pool(config, out.io_pool);
    if (!db_experiment.mode.empty() && !main_db_pool)
        throw std::runtime_error("SMTP DB experiment requires the real configured database pool");
    if (!segment.root.empty() && !main_db_pool)
        throw std::runtime_error("Local segments require an available MySQL pool");
    if (config.storage.s3.split_smtp_attachments) {
        const auto& router = config.router_config;
        if (config.storage.provider != "s3" || !main_db_pool ||
            config.db_pool_config.achieve != "mysql" ||
            config.inbound_ack_mode != InboundAckMode::AFTER_PERSIST || router.shard_count != 1 ||
            (!router.shards.empty() && (!router.shards.front().storage_root.empty() ||
                                        !router.shards.front().db_config_file.empty()))) {
            throw std::invalid_argument("S3 SMTP split writes require S3, a main MySQL DB, after_persist, and a single shard without overrides");
        }
    }
    if (!main_db_pool) {
        main_db_pool = std::make_shared<NullDBPool>();
        LOG_SERVER_INFO("Null database pool created");
    } else {
        LOG_SERVER_INFO("Database pool initialized successfully");
    }

    // ---- 3. 主存储 ----
    auto main_storage = build_main_storage(config, out.local_storage_runtime);
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    if (!segment.root.empty()) {
        storage::LocalSegmentStorageConfig options;
        options.root = segment.root;
        options.write_smtp = segment.write_smtp;
        options.max_batch_records = segment.max_batch_records;
        options.max_segment_bytes = segment.max_segment_bytes;
        options.batch_wait_ms = segment.batch_wait_ms;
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
    const auto& sc = config.storage;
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
        if (sc.s3.split_smtp_attachments) {
            storage::S3UploadBatcher::Limits limits;
            limits.max_active_uploads = sc.s3.split_upload_concurrency;
            out.s3_uploads = std::make_shared<storage::S3UploadBatcher>(limits);
        }
        main_storage = std::make_shared<storage::S3SplitMailProvider>(
            std::move(main_storage),
            [s3](const std::string& key, std::string_view bytes, pr::IoError& error) {
                return s3->put_object(key, bytes.data(), bytes.size(), error);
            }, out.s3_uploads, sc.s3.max_write_buffer_bytes);
    }
#endif

    // ---- 4. Shard Router ----
    auto& rc = config.router_config;
    std::vector<std::shared_ptr<pr::DBPool>> shard_db_pools;
    std::vector<std::shared_ptr<pr::storage::IStorageProvider>> shard_storages;

    if (!rc.shards.empty()) {
        for (size_t i = 0; i < rc.shards.size() && i < rc.shard_count; ++i) {
            auto& se = rc.shards[i];
            std::shared_ptr<pr::DBPool> sdb;
            if (!se.db_config_file.empty()) {
                pr::DBPoolConfig scfg;
                if (scfg.loadFromJson(se.db_config_file)) {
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
            shard_storages.push_back(sst ? sst : main_storage);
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

static std::shared_ptr<pr::DBPool> build_main_db_pool(const ServerConfig& config, const std::shared_ptr<pr::ThreadPoolBase>& io) {
    if (!config.use_database) return nullptr;
#ifdef HAVE_SQLITE3
    if (config.db_pool_config.achieve == "sqlite")
        return SQLitePoolFactory::get_instance().create_pool(
            config.db_pool_config, make_sqlite_service());
#endif
    if (config.db_pool_config.achieve.find("mysql") == 0) {
        try {
            if (config.db_pool_config.achieve == "mysql_distributed")
                return DistributedMySQLPoolFactory::get_instance().create_pool(
                    config.db_pool_config, std::make_shared<MySQLService>());
            return MySQLPoolFactory::get_instance().create_pool(
                config.db_pool_config, std::make_shared<MySQLService>());
        } catch (const std::exception& e) {
            LOG_SERVER_ERROR("Failed to create MySQL pool: {}", e.what());
            return nullptr;
        }
    }
#ifdef HAVE_MARIADB
    if (config.db_pool_config.achieve == "mariadb") {
        try {
            auto provider = std::dynamic_pointer_cast<pr::net::IExecutorProvider>(io);
            if (!provider) throw std::runtime_error("MariaDB runtime must provide executors");
            auto service = make_mariadb_service([provider] {
                return pr::net::make_asio_readiness_waiter(provider->next_executor());
            });
            return MariaDBPoolFactory::get_instance().create_pool(config.db_pool_config, service);
        } catch (const std::exception& e) {
            LOG_SERVER_ERROR("Failed to create MariaDB pool: {}", e.what());
            return nullptr;
        }
    }
#else
    if (config.db_pool_config.achieve == "mariadb") {
        LOG_SERVER_ERROR("achieve=mariadb 但本构建未启用 MariaDB 引擎（缺 mariadb-connector-c 头文件）");
        return nullptr;
    }
#endif
    return nullptr;
}

static std::shared_ptr<pr::storage::IStorageProvider> build_main_storage(
    const ServerConfig& config, const std::shared_ptr<pr::LocalStorageRuntime>& local_storage_runtime) {
    const auto& sc = config.storage;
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
