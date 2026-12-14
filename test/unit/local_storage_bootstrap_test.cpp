// Application composition-root tests: no database, listener or external service.
#undef NDEBUG
#include "test_temp_dir.h"
#include "mail_system/back/bootstrap.h"
#include "mail_system/back/db/null_db_pool.h"
#include "mail_system/back/mailServer/mail_server_base.h"
#include "mail_system/back/storage/routed_mail_body_provider.h"
#include "framework/storage/local_file_storage_provider.h"

#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif
#include <cassert>
#include <fstream>
#include <future>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace {
using mail_system::ServerConfig;
namespace bootstrap = mail_system::bootstrap;

ServerConfig configuration(const std::string& name, bool shards = false) {
    ServerConfig config;
    config.use_database = false;
    config.io_thread_count = 1;
    config.worker_thread_count = 1;
    config.metrics_enabled = false;
    config.log_to_console = false;
    config.log_to_file = false;
    config.log_file = test_support::temp_path(name + ".log");
    config.intrusion_detection_enabled = false;
    config.intrusion_data_file = test_support::temp_path(name + "-intrusion.json");
    config.storage.local.mail_path = test_support::temp_path(name + "/mail");
    config.storage.local.attachment_path = test_support::temp_path(name + "/attachments");
    if (shards) {
        config.router_config.shard_count = 3;
        // An empty root uses the main provider; the other roots create distinct
        // provider objects, all of which must carry the exact same runtime.
        config.router_config.shards = {{},
            {"", test_support::temp_path(name + "/shard1")},
            {"", test_support::temp_path(name + "/shard2")}};
    }
    return config;
}

std::shared_ptr<pr::storage::LocalFileStorageProvider> local_provider(
        const bootstrap::Assembled& assembled, size_t shard = 0) {
    auto provider = std::dynamic_pointer_cast<pr::storage::LocalFileStorageProvider>(
        assembled.shard_router->get_storage(shard));
    assert(provider);
    return provider;
}

class TestServer : public mail_system::MailServerBase {
public:
    using MailServerBase::MailServerBase;
    void start() override {} // Intentionally never opens a listener.
    std::shared_ptr<pr::MetricsServer> replace_metrics_registry() {
        m_metricsServer = std::make_shared<pr::MetricsServer>(
            nullptr, 0, "127.0.0.1", nullptr, [this] { refresh_metrics(); });
        return m_metricsServer;
    }
protected:
    bool should_reject_connection(std::string&, const std::string& = "") const override {
        return false;
    }
};

uint64_t sample(const std::string& text, const std::string& name) {
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line); ) {
        if (line.compare(0, name.size() + 1, name + " ") == 0)
            return std::stoull(line.substr(name.size() + 1));
    }
    throw std::runtime_error("missing metric: " + name);
}

void assemble_sharing_and_isolation() {
    auto config = configuration("assembly", true);
    bootstrap::ShutdownScope shutdown;
    auto primary = bootstrap::assemble(config);
    shutdown.add_resources(primary);
    assert(primary.local_storage_runtime);
    assert(primary.local_storage_runtime->config() == config.storage.local.runtime_config);
    assert(primary.shard_router->shard_count() == 3);
    auto main = local_provider(primary);
    for (size_t shard = 0; shard != 3; ++shard) {
        assert(local_provider(primary, shard)->local_storage_runtime() == primary.local_storage_runtime);
        assert(std::dynamic_pointer_cast<mail_system::NullDBPool>(primary.shard_router->get_db_pool(shard)));
    }
    assert(main != local_provider(primary, 1));
    assert(local_provider(primary, 1) != local_provider(primary, 2));

    bootstrap::Options options;
    options.io_pool = primary.io_pool;
    options.worker_pool = primary.worker_pool;
    // Same paths and IO pool do NOT imply storage runtime sharing.
    auto independent = bootstrap::assemble(config, options);
    shutdown.add_resources(independent);
    assert(independent.local_storage_runtime != primary.local_storage_runtime);
    assert(local_provider(independent)->local_storage_runtime() == independent.local_storage_runtime);

    options.local_storage_runtime = primary.local_storage_runtime;
    auto shared = bootstrap::assemble(config, options);
    shutdown.add_resources(shared);
    assert(shared.local_storage_runtime == primary.local_storage_runtime);
    for (size_t shard = 0; shard != 3; ++shard)
        assert(local_provider(shared, shard)->local_storage_runtime() == primary.local_storage_runtime);

    for (int field = 0; field != 4; ++field) {
        auto mismatch = config;
        auto& runtime = mismatch.storage.local.runtime_config;
        switch (field) {
        case 0: runtime.commit_mode = pr::LocalCommitMode::Inline; break;
        case 1: ++runtime.commit_threads; break;
        case 2: ++runtime.max_pending_commits; break;
        case 3: ++runtime.max_pending_commit_bytes; break;
        }
        bool rejected = false;
        try { (void)bootstrap::assemble(mismatch, options); }
        catch (const std::invalid_argument& error) {
            rejected = std::string(error.what()).find("local_storage_runtime conflicts") != std::string::npos;
        }
        assert(rejected);
    }
    auto invalid = config;
    invalid.storage.local.runtime_config.max_pending_commits = 0;
    bool invalid_rejected = false;
    try { (void)bootstrap::assemble(invalid); }
    catch (const std::invalid_argument&) { invalid_rejected = true; }
    assert(invalid_rejected);

    // An individual provider's lifetime never closes a shared runtime.
    auto provider = std::make_unique<pr::storage::LocalFileStorageProvider>(
        std::vector<std::string>{}, primary.local_storage_runtime);
    provider.reset();
    assert(primary.local_storage_runtime->snapshot().admission_open);
    primary.shutdown_local_storage();
    assert(!shared.local_storage_runtime->snapshot().admission_open);
    assert(independent.local_storage_runtime->snapshot().admission_open);
    shutdown.shutdown(); // Shared resources are deduplicated and shutdown is idempotent.
    shutdown.shutdown();
}

void reload_startup_only() {
    auto config = configuration("reload");
    bootstrap::ShutdownScope shutdown;
    auto resources = bootstrap::assemble(config);
    shutdown.add_resources(resources);
    TestServer server(config, resources.io_pool, resources.worker_pool, resources.shard_router);
    const auto original = server.config_snapshot();
    const auto path = test_support::temp_path("local-runtime-reload.json");
    auto write = [&](const nlohmann::json& local) {
        std::ofstream output(path);
        output << nlohmann::json{{"log_level", "debug"}, {"storage", {{"local", local}}}};
    };
    for (const auto& local : {
            nlohmann::json{{"commit_mode", "inline"}},
            nlohmann::json{{"commit_threads", 3}},
            nlohmann::json{{"max_pending_commits", 65}},
            nlohmann::json{{"max_pending_commit_bytes", 64ull * 1024 * 1024 + 1}},
            nlohmann::json{{"commit_mode", "invalid"}},
            nlohmann::json{{"max_pending_commits", -1}}}) {
        write(local);
        assert(!server.reload_config(path));
        assert(server.config_snapshot() == original);
        assert(resources.local_storage_runtime->config() == config.storage.local.runtime_config);
    }
    write({{"mail_path", config.storage.local.mail_path},
           {"attachment_path", config.storage.local.attachment_path}});
    assert(server.reload_config(path));
    assert(server.config_snapshot()->log_level == "debug");
    assert(std::atomic_load(&server.m_config)->storage.local.runtime_config ==
           resources.local_storage_runtime->config());
}

void reload_preserves_snowflake_identity() {
    auto config = configuration("snowflake-reload");
    config.snowflake_worker_id = 17;
    config.snowflake_datacenter_id = 31;
    config.snowflake_identity_explicit = true;
    bootstrap::ShutdownScope shutdown;
    auto resources = bootstrap::assemble(config);
    shutdown.add_resources(resources);
    TestServer explicit_server(config, resources.io_pool, resources.worker_pool, resources.shard_router);
    auto inherited = configuration("snowflake-inherited");
    inherited.inherit_snowflake_identity(config);
    TestServer inherited_server(inherited, resources.io_pool, resources.worker_pool, resources.shard_router);

    const auto path = test_support::temp_path("snowflake-reload.json");
    auto write = [&](const nlohmann::json& json) {
        std::ofstream output(path);
        output << json;
    };
    const auto original = explicit_server.config_snapshot();
    write({{"snowflake_worker_id", 17}, {"snowflake_datacenter_id", 30}});
    assert(!explicit_server.reload_config(path));
    assert(!inherited_server.reload_config(path));
    write({{"log_level", "debug"}});
    assert(!explicit_server.reload_config(path));
    assert(explicit_server.config_snapshot() == original);
    assert(inherited_server.reload_config(path));
    assert(std::atomic_load(&inherited_server.m_config)->snowflake_identity() == config.snowflake_identity());
    write({{"snowflake_worker_id", 17}, {"snowflake_datacenter_id", 31}, {"log_level", "debug"}});
    assert(explicit_server.reload_config(path));
    assert(explicit_server.config_snapshot()->log_level == "debug");
    assert(std::atomic_load(&explicit_server.m_config)->snowflake_identity() == config.snowflake_identity());
}

namespace storage = mail_system::storage;
using nlohmann::json;

json routed_profile(const std::string& root, const std::string& kind = "local_file") {
    return {{"sources", json::array({{{"id", "fixture"}, {"kind", kind}, {"root", root}}})},
            {"smtp_write_source", "fixture"}};
}

void routed_config_parsing() {
    assert(!storage::StorageConfig::from_json(json::object()).body_routing);
    auto profile = routed_profile("new-storage");
    auto& sources = profile.at("sources");
    sources.push_back({{"id", "segments"}, {"kind", "local_segment"}, {"root", "/segments"},
                       {"max_batch_records", 32}, {"max_segment_bytes", 32ULL << 20}, {"batch_wait_ms", 5}});
    sources.push_back({{"id", "objects"}, {"kind", "s3_split"}, {"s3", {
        {"endpoint", "http://127.0.0.1:9000"}, {"bucket", "mail-fixture"}, {"access_key", "test-key"},
        {"secret_key", "test-secret"}, {"timeout_ms", 2500}, {"split_upload_concurrency", 8},
        {"use_path_style", false}, {"max_write_buffer_bytes", 32ULL << 20}}}});
    auto config = storage::StorageConfig::from_json({{"body_routing", profile}}, "/config");
    assert(config.body_routing && config.body_routing->smtp_write_source == "fixture");
    const auto& parsed = config.body_routing->sources;
    assert(parsed.size() == 3 && parsed[0].root == "/config/new-storage");
    assert(parsed[1].kind == storage::MailBodySourceKind::local_segment);
    assert(parsed[1].local_segment.max_batch_records == 32 && parsed[1].local_segment.batch_wait_ms == 5);
    assert(parsed[2].kind == storage::MailBodySourceKind::s3_split);
    assert(parsed[2].s3.timeout_ms == 2500 && parsed[2].s3.split_upload_concurrency == 8 && !parsed[2].s3.use_path_style);

    auto rejects = [](const json& bad) {
        try {
            (void)storage::StorageConfig::from_json({{"body_routing", bad}}, "/config");
        } catch (const std::invalid_argument& error) {
            assert(std::string(error.what()).find("test-secret") == std::string::npos);
            return;
        }
        assert(false && "malformed body routing config was accepted");
    };
    rejects(nullptr);
    rejects(json::object());
    rejects({{"sources", json::array()}});
    for (const auto& selection : {json(nullptr), json(1), json(""), json("missing")}) {
        auto bad = profile;
        bad["smtp_write_source"] = selection;
        rejects(bad);
    }
    for (const auto& id : {"segments", "bad/id", "UPPER", "", "this-is-a-store-id-that-is-too-long"}) {
        auto bad = profile;
        bad["sources"][0]["id"] = id;
        rejects(bad);
    }
    for (const auto& root : {json(1), json(""), json(std::string("/root\0other", 11))}) {
        auto bad = profile;
        bad["sources"][0]["root"] = root;
        rejects(bad);
    }
    auto bad = profile;
    bad["sources"][0]["kind"] = "other";
    rejects(bad);
    bad = profile;
    bad["sources"][0]["s3"] = json::object();
    rejects(bad);
    bad = profile;
    bad["sources"][1]["write_smtp"] = true;
    rejects(bad);
    bad = profile;
    bad["sources"][1]["max_batch_records"] = -1;
    rejects(bad);
    bad = profile;
    bad["sources"][2]["s3"]["split_upload_concurrency"] = 33;
    rejects(bad);
    bad = profile;
    bad["sources"][2]["s3"]["endpoint"] = "http://test-secret:password@127.0.0.1";
    rejects(bad);
    bad = profile;
    bad["sources"][2]["s3"].erase("secret_key");
    rejects(bad);
}

void routed_registry_and_markers() {
    auto config = configuration("routing-read", true);
    const auto root = test_support::temp_path("routed-store");
    const auto marker = root + "/.protorelay-store-id";
    const auto profile = routed_profile(root);
    config.storage.body_routing = storage::BodyRoutingConfig::from_json(profile, "");
    std::filesystem::create_directory(root);

    auto reject_marker = [&] {
        bool failed = false;
        try { (void)bootstrap::assemble(config); }
        catch (const std::runtime_error& error) {
            const std::string message(error.what());
            failed = message.find("body_routing marker") != std::string::npos;
            assert(message.find(root) == std::string::npos);
            assert(message.find("wrong-secret") == std::string::npos);
        }
        assert(failed);
    };
    reject_marker();
    assert(!std::filesystem::exists(marker));
    for (const auto* bytes : {"wrong-secret", "fixture\r\n", "fixture\n\n", "fixture "}) {
        std::ofstream(marker, std::ios::binary) << bytes;
        reject_marker();
    }
    std::filesystem::remove(marker);
    const auto other = test_support::temp_path("different-store-marker");
    std::ofstream(other) << "fixture";
    std::filesystem::create_symlink(other, marker);
    reject_marker();
    std::filesystem::remove(marker);

    const std::string nonce(32, 'a');
    const auto key = storage::make_routed_mail_body_locator("fixture", "file-v1/42/" + nonce);
    assert(!key.empty());
    std::ofstream(root + "/42-" + nonce) << "routed body";
    for (const auto* bytes : {"fixture", "fixture\n"}) {
        std::ofstream(marker) << bytes;
        bootstrap::ShutdownScope shutdown;
        auto resources = bootstrap::assemble(config);  // Shared profile is read-only without SMTP role.
        shutdown.add_resources(resources);
        for (std::size_t shard = 0; shard < 3; ++shard) {
            auto routed = std::dynamic_pointer_cast<storage::RoutedMailBodyProvider>(resources.shard_router->get_storage(shard));
            assert(routed && !routed->has_active_smtp_writer());
            std::string body;
            pr::IoError error;
            assert(routed->read_all(key, body, error) && body == "routed body");
            assert(routed->build_mail_body_key(42) == routed->build_smtp_mail_body_key(42));
        }
    }

    bootstrap::Options smtp;
    smtp.enable_routed_smtp_writes = true;
    auto expect_write_rejection = [&](const ServerConfig& candidate) {
        bool rejected = false;
        try { (void)bootstrap::assemble(candidate, smtp); }
        catch (const std::invalid_argument& error) {
            rejected = std::string(error.what()).find("Routed SMTP writes require") != std::string::npos;
        }
        assert(rejected);
    };
    expect_write_rejection(config); // Not a MySQL writer.
    auto approved = configuration("routing-writer-gate");
    approved.storage.body_routing = config.storage.body_routing;
    approved.use_database = true;
    approved.db_pool_config.achieve = "mysql";
    approved.external_delivery_enabled = false;
    assert(bootstrap::routed_smtp_write_config_is_safe(approved));
    auto unsafe = approved;
    unsafe.external_delivery_enabled = true;
    expect_write_rejection(unsafe);
    unsafe = approved;
    unsafe.inbound_ack_mode = mail_system::InboundAckMode::AFTER_ENQUEUE;
    expect_write_rejection(unsafe);
    unsafe.inbound_ack_mode = mail_system::InboundAckMode::AFTER_MEMORY_ENQUEUE;
    expect_write_rejection(unsafe);
    auto strict_db = approved;
    strict_db.inbound_ack_mode = mail_system::InboundAckMode::AFTER_DB_PUBLISH;
    assert(bootstrap::routed_smtp_write_config_is_safe(strict_db));
    unsafe = approved;
    unsafe.router_config.shard_count = 2;
    expect_write_rejection(unsafe);
    unsafe = approved;
    unsafe.trusted_relay_networks = {"127.0.0.1"};
    expect_write_rejection(unsafe);
    unsafe = approved;
    unsafe.router_config.shards = {{"", root}};
    expect_write_rejection(unsafe);
    unsafe = approved;
    unsafe.storage.local_segment.write_smtp = true;
    expect_write_rejection(unsafe);
    unsafe = approved;
    unsafe.storage.s3.split_smtp_attachments = true;
    expect_write_rejection(unsafe);
}

void explicit_smtp_ack_requires_restart() {
    using mail_system::InboundAckMode;
    auto config = configuration("smtp-ack-reload");
    bootstrap::ShutdownScope shutdown;
    auto resources = bootstrap::assemble(config);
    shutdown.add_resources(resources);
    auto strict = config;
    strict.use_database = true;
    strict.inbound_ack_mode = InboundAckMode::AFTER_DB_PUBLISH;
    const auto path = test_support::temp_path("smtp-ack-reload.json");
    const auto db = test_support::temp_path("smtp-ack-reload-db.json");
    std::ofstream(db) << "{}";
    auto write = [&](const char* mode, bool use_db) {
        std::ofstream(path) << json{{"inbound_ack_mode", mode}, {"use_database", use_db}, {"db_config_file", db}};
    };
    TestServer legacy(config, resources.io_pool, resources.worker_pool, resources.shard_router);
    write("after_enqueue", false);
    assert(legacy.reload_config(path));
    const auto legacy_snapshot = legacy.config_snapshot();
    for (auto* mode : {"after_memory_enqueue", "after_db_publish"}) {
        write(mode, true);
        assert(!legacy.reload_config(path));
        assert(legacy.config_snapshot() == legacy_snapshot);
    }
    // Test the snapshot gate in isolation, without starting a strict SMTP listener.
    TestServer configured_strict(strict, resources.io_pool, resources.worker_pool, resources.shard_router);
    const auto strict_snapshot = configured_strict.config_snapshot();
    write("after_persist", true);
    assert(!configured_strict.reload_config(path));
    assert(configured_strict.config_snapshot() == strict_snapshot);
}

void routed_segment_reader_does_not_lock() {
    auto config = configuration("routing-segment-reader");
    const auto root = test_support::temp_path("routed-segments");
    config.storage.body_routing = storage::BodyRoutingConfig::from_json(routed_profile(root, "local_segment"), "");
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    std::filesystem::create_directory(root);
    std::ofstream(root + "/.protorelay-store-id") << "fixture\n";
    const int writer = ::open((root + "/.writer.lock").c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    assert(writer >= 0 && ::flock(writer, LOCK_EX | LOCK_NB) == 0);
    bootstrap::ShutdownScope shutdown;
    auto resources = bootstrap::assemble(config);
    shutdown.add_resources(resources);
    const auto route = std::dynamic_pointer_cast<storage::RoutedMailBodyProvider>(resources.shard_router->get_storage(0));
    assert(route && !route->has_active_smtp_writer() && !resources.local_segments);
    ::close(writer);
#else
    bool rejected = false;
    try { (void)bootstrap::assemble(config); }
    catch (const std::invalid_argument& error) {
        rejected = std::string(error.what()).find("ENABLE_LOCAL_SEGMENT_STORAGE") != std::string::npos;
    }
    assert(rejected);
#endif
}

void routed_reload_is_startup_only() {
    auto config = configuration("routed-reload");
    const auto root = test_support::temp_path("routed-reload-store");
    const auto profile = routed_profile(root);
    std::filesystem::create_directory(root);
    std::ofstream(root + "/.protorelay-store-id") << "fixture";
    config.storage.body_routing = storage::BodyRoutingConfig::from_json(profile, "");
    bootstrap::ShutdownScope shutdown;
    auto resources = bootstrap::assemble(config);
    shutdown.add_resources(resources);
    TestServer server(config, resources.io_pool, resources.worker_pool, resources.shard_router);
    const auto original = server.config_snapshot();
    const auto path = test_support::temp_path("routed-reload.json");
    auto write = [&](const json& body_routing) {
        json storage_json{{"local", {{"mail_path", config.storage.local.mail_path},
                                     {"attachment_path", config.storage.local.attachment_path}}}};
        if (!body_routing.is_null()) storage_json["body_routing"] = body_routing;
        std::ofstream output(path);
        output << json{{"log_level", "debug"}, {"storage", storage_json}};
    };
    write(nullptr);  // Removal of the registry needs a restart, too.
    assert(!server.reload_config(path));
    auto changed = profile;
    changed.erase("smtp_write_source");
    write(changed);
    assert(!server.reload_config(path));
    changed = profile;
    changed["sources"][0]["root"] = root + "/other";
    write(changed);
    assert(!server.reload_config(path));
    assert(server.config_snapshot() == original);
    write(profile);
    assert(server.reload_config(path));
    assert(server.config_snapshot()->log_level == "debug");
}

void metrics_are_per_exporter_and_deduplicated() {
    auto config = configuration("metrics", true);
    bootstrap::ShutdownScope shutdown;
    auto resources = bootstrap::assemble(config);
    shutdown.add_resources(resources);
    TestServer first(config, resources.io_pool, resources.worker_pool, resources.shard_router);
    TestServer second(config, resources.io_pool, resources.worker_pool, resources.shard_router);
    auto first_registry = first.replace_metrics_registry();
    auto second_registry = second.replace_metrics_registry();

    pr::IoError error;
    auto stream = local_provider(resources)->open_write(config.storage.local.mail_path + "/metric.eml", error);
    assert(stream && stream->write_at(0, "hello", 5, error));
    assert(resources.local_storage_runtime->snapshot().uncommitted_bytes == 5);
    auto before = first_registry->scrape_text();
    assert(sample(before, "protorelay_local_storage_uncommitted_bytes") == 5);
    assert(sample(before, "protorelay_local_storage_runtimes") == 1); // Not 3 shards.
    auto executor = first.get_executor();
    std::promise<void> completed;
    auto ready = completed.get_future();
    stream->commit_async_on([executor](std::function<void()> completion) {
        executor->post(std::move(completion));
    }, [&completed](bool ok, const pr::IoError&) { assert(ok); completed.set_value(); });
    ready.get();
    resources.local_storage_runtime->drain();
    const auto once = first_registry->scrape_text();
    assert(sample(once, "protorelay_local_storage_writes_total") == 1);
    assert(sample(once, "protorelay_local_storage_write_bytes_written_total") == 5);
    assert(sample(once, "protorelay_local_storage_commits_accepted_total") == 1);
    assert(sample(once, "protorelay_local_storage_commits_completed_total") == 1);
    assert(sample(once, "protorelay_local_storage_commits_outstanding") == 0);
    assert(sample(once, "protorelay_local_storage_uncommitted_bytes") == 0);
    for (unsigned i = 0; i != 5; ++i) assert(first_registry->scrape_text() == once);
    assert(sample(second_registry->scrape_text(), "protorelay_local_storage_writes_total") == 1);
    assert(sample(second_registry->scrape_text(), "protorelay_local_storage_commits_completed_total") == 1);

    // A restarted exporter starts from the lifetime snapshot, not an old baseline.
    first_registry = first.replace_metrics_registry();
    assert(sample(first_registry->scrape_text(), "protorelay_local_storage_writes_total") == 1);
    auto aborted = local_provider(resources, 1)->open_write(
        test_support::temp_path("metrics/shard1/mail/abort.eml"), error);
    assert(aborted && aborted->write_at(0, "new", 3, error));
    aborted->abort();
    std::vector<std::future<std::string>> scrapes;
    for (unsigned i = 0; i != 4; ++i)
        scrapes.push_back(std::async(std::launch::async, [first_registry] { return first_registry->scrape_text(); }));
    for (auto& scrape : scrapes)
        assert(sample(scrape.get(), "protorelay_local_storage_writes_total") == 2);
    assert(sample(second_registry->scrape_text(), "protorelay_local_storage_writes_total") == 2);
    assert(sample(first_registry->scrape_text(), "protorelay_local_storage_write_bytes_written_total") == 8);
}

struct ShutdownProbe {
    std::promise<void> quiesced;
    std::atomic<bool> sessions_closed{false}, completion{false}, stopped{false}, destroyed{false};
};
class ShutdownProbeServer final : public TestServer {
public:
    ShutdownProbeServer(const ServerConfig& config, const bootstrap::Assembled& resources,
                        std::shared_ptr<ShutdownProbe> probe)
        : TestServer(config, resources.io_pool, resources.worker_pool, resources.shard_router),
          runtime_(resources.local_storage_runtime), probe_(std::move(probe)) {}
    ~ShutdownProbeServer() override {
        assert(probe_->completion && probe_->stopped);
        assert(!m_ioThreadPool->is_running() && !m_workerThreadPool->is_running());
        probe_->destroyed = true;
    }
    void quiesce_sessions() {
        assert(get_state() == pr::ServerState::Pausing);
        if (!probe_->sessions_closed.exchange(true)) probe_->quiesced.set_value();
    }
protected:
    void stop(pr::ServerState state = pr::ServerState::Pausing) override {
        assert(probe_->sessions_closed && probe_->completion);
        assert(runtime_->snapshot().commits_outstanding == 0);
        assert(!runtime_->snapshot().admission_open);
        assert(m_ioThreadPool->is_running() && m_workerThreadPool->is_running());
        probe_->stopped = true;
        MailServerBase::stop(state);
    }
private:
    std::shared_ptr<pr::LocalStorageRuntime> runtime_;
    std::shared_ptr<ShutdownProbe> probe_;
};

void shutdown_keeps_completion_executor_alive(bool fail_startup) {
    auto config = configuration(fail_startup ? "exception-shutdown" : "shutdown");
    auto probe = std::make_shared<ShutdownProbe>();
    bool exception_seen = false;
    try {
        // The slot outlives its guard (the application entries use global slots).
        std::unique_ptr<ShutdownProbeServer> server;
        bootstrap::ShutdownScope shutdown;
        shutdown.add_server(server);
        auto resources = bootstrap::assemble(config);
        shutdown.add_resources(resources);
        server = std::make_unique<ShutdownProbeServer>(config, resources, probe);
        auto executor = server->get_executor();
        auto quiesced = probe->quiesced.get_future().share();
        auto* live_server = server.get();
        assert(resources.local_storage_runtime->submit_commit(1,
            [quiesced](pr::IoError&) { quiesced.wait(); return true; },
            [probe, live_server](bool ok, const pr::IoError&) {
                assert(ok && probe->sessions_closed && !probe->destroyed);
                assert(live_server->get_state() == pr::ServerState::Pausing);
                probe->completion = true;
            }, [executor](std::function<void()> completion) { executor->post(std::move(completion)); }));
        if (fail_startup) throw std::runtime_error("simulated startup failure after assembly");
        shutdown.shutdown();
        assert(!server);
    } catch (const std::runtime_error&) {
        assert(fail_startup);
        exception_seen = true;
    }
    assert(exception_seen == fail_startup);
    assert(probe->sessions_closed && probe->completion && probe->stopped && probe->destroyed);
}
} // namespace

int main() {
    assemble_sharing_and_isolation();
    reload_startup_only();
    reload_preserves_snowflake_identity();
    routed_config_parsing();
    routed_registry_and_markers();
    explicit_smtp_ack_requires_restart();
    routed_segment_reader_does_not_lock();
    routed_reload_is_startup_only();
    metrics_are_per_exporter_and_deduplicated();
    shutdown_keeps_completion_executor_alive(false);
    shutdown_keeps_completion_executor_alive(true);
    std::cout << "local_storage_bootstrap_test passed\n";
}
