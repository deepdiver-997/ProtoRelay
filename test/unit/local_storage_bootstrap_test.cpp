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
#include <cstdlib>
#include <fstream>
#include <future>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace {
using mail_system::ImapConfig;
using mail_system::MailConfig;
using mail_system::Pop3Config;
using mail_system::SmtpConfig;
using nlohmann::json;
namespace bootstrap = mail_system::bootstrap;
namespace storage = mail_system::storage;

template <typename Config = ImapConfig>
Config configuration(const std::string& name, bool shards = false) {
    Config config;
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

template <typename Config>
class TestServerOf : public mail_system::TypedMailServerBase<Config> {
public:
    using mail_system::TypedMailServerBase<Config>::TypedMailServerBase;
    void start() override {} // Intentionally never opens a listener.
    std::shared_ptr<pr::MetricsServer> replace_metrics_registry() {
        this->m_metricsServer = std::make_shared<pr::MetricsServer>(
            nullptr, 0, "127.0.0.1", nullptr, [this] { this->refresh_metrics(); });
        return this->m_metricsServer;
    }
protected:
    bool should_reject_connection(std::string&, const std::string& = "") const override {
        return false;
    }
};
using TestServer = TestServerOf<ImapConfig>;

// The parser loads a versioned protocol envelope and a separate resource file.
// For reload assertions, keep all startup-only settings unchanged by default.
struct ReloadFixture {
    std::string config_path;
    std::string resources_path;
    json config;
    json resources;

    ReloadFixture(const std::string& name, const char* protocol, const MailConfig& initial)
        : config_path(test_support::temp_path(name + "-config.json")),
          resources_path(test_support::temp_path(name + "-resources.json")),
          config{{"config_version", 2}, {"protocol", protocol}, {"resources_file", resources_path},
                 {"listeners", json::array({{{"type", "tcp"}, {"port", 20515}}})},
                 {"transport", {{"io_thread_count", initial.io_thread_count},
                                {"worker_thread_count", initial.worker_thread_count},
                                {"log_level", initial.log_level}, {"log_to_console", initial.log_to_console},
                                {"log_to_file", initial.log_to_file}, {"log_file", initial.log_file},
                                {"intrusion_data_file", initial.intrusion_data_file}}}},
          resources{{"config_version", 2}, {"use_database", initial.use_database},
                    {"storage", {{"local", {{"mail_path", initial.storage.local.mail_path},
                                            {"attachment_path", initial.storage.local.attachment_path}}}}}} {}

    void write() const {
        std::ofstream(resources_path) << resources;
        std::ofstream(config_path) << config;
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
    SmtpConfig smtp_config;
    static_cast<MailConfig&>(smtp_config) = config;
    bootstrap::ShutdownScope shutdown;
    auto primary = bootstrap::assemble(smtp_config);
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
    ReloadFixture fixture("reload", "imap", config);
    fixture.write();
    assert(config.loadFromFile(fixture.config_path));
    bootstrap::ShutdownScope shutdown;
    auto resources = bootstrap::assemble(config);
    shutdown.add_resources(resources);
    TestServer server(config, resources.io_pool, resources.worker_pool, resources.shard_router);
    const auto original = server.typed_config_snapshot();
    const auto original_local = fixture.resources["storage"]["local"];
    auto write = [&](const json& local) {
        fixture.config["transport"]["log_level"] = "debug";
        fixture.resources["storage"]["local"] = original_local;
        fixture.resources["storage"]["local"].update(local);
        fixture.write();
    };
    for (const auto& local : {
            nlohmann::json{{"commit_mode", "inline"}},
            nlohmann::json{{"commit_threads", 3}},
            nlohmann::json{{"max_pending_commits", 65}},
            nlohmann::json{{"max_pending_commit_bytes", 64ull * 1024 * 1024 + 1}},
            nlohmann::json{{"commit_mode", "invalid"}},
            nlohmann::json{{"max_pending_commits", -1}}}) {
        write(local);
        assert(!server.reload_config(fixture.config_path));
        assert(server.typed_config_snapshot() == original);
        assert(resources.local_storage_runtime->config() == config.storage.local.runtime_config);
    }
    write(json::object());
    assert(server.reload_config(fixture.config_path));
    assert(server.config_snapshot()->log_level == "debug");
    assert(server.typed_config_snapshot()->storage.local.runtime_config == resources.local_storage_runtime->config());
}

void reload_preserves_snowflake_identity() {
    auto config = configuration("snowflake-reload");
    ReloadFixture fixture("snowflake-reload", "imap", config);
    fixture.config["snowflake_worker_id"] = 17;
    fixture.config["snowflake_datacenter_id"] = 31;
    fixture.write();
    assert(config.loadFromFile(fixture.config_path));
    bootstrap::ShutdownScope shutdown;
    auto resources = bootstrap::assemble(config);
    shutdown.add_resources(resources);
    TestServer explicit_server(config, resources.io_pool, resources.worker_pool, resources.shard_router);

    auto inherited = config;
    inherited.snowflake_worker_id = 0;
    inherited.snowflake_datacenter_id = 0;
    inherited.snowflake_identity_explicit = false;
    inherited.inherit_snowflake_identity(config);
    TestServer inherited_server(inherited, resources.io_pool, resources.worker_pool, resources.shard_router);

    const auto original = explicit_server.config_snapshot();
    fixture.config["snowflake_datacenter_id"] = 30;
    fixture.write();
    assert(!explicit_server.reload_config(fixture.config_path));
    assert(!inherited_server.reload_config(fixture.config_path));
    fixture.config.erase("snowflake_worker_id");
    fixture.config.erase("snowflake_datacenter_id");
    fixture.config["transport"]["log_level"] = "debug";
    fixture.write();
    assert(!explicit_server.reload_config(fixture.config_path));
    assert(explicit_server.config_snapshot() == original);
    assert(inherited_server.reload_config(fixture.config_path));
    assert(inherited_server.typed_config_snapshot()->snowflake_identity() == config.snowflake_identity());
    fixture.config["snowflake_worker_id"] = 17;
    fixture.config["snowflake_datacenter_id"] = 31;
    fixture.write();
    assert(explicit_server.reload_config(fixture.config_path));
    assert(explicit_server.config_snapshot()->log_level == "debug");
    assert(explicit_server.typed_config_snapshot()->snowflake_identity() == config.snowflake_identity());
}

json routed_profile(const std::string& root, const std::string& kind = "local_file") {
    return {{"sources", json::array({{{"id", "fixture"}, {"kind", kind}, {"root", root}}})}};
}

class ScopedEnvironment {
public:
    ScopedEnvironment(const char* name, const char* value) : name_(name) {
        if (const auto* previous = std::getenv(name_)) previous_ = previous;
        assert(::setenv(name_, value, 1) == 0);
    }
    ~ScopedEnvironment() {
        if (previous_) assert(::setenv(name_, previous_->c_str(), 1) == 0);
        else assert(::unsetenv(name_) == 0);
    }
    ScopedEnvironment(const ScopedEnvironment&) = delete;
    ScopedEnvironment& operator=(const ScopedEnvironment&) = delete;
private:
    const char* name_;
    std::optional<std::string> previous_;
};

void static_smtp_spool_validation_does_not_open_storage() {
    auto config = configuration<SmtpConfig>("static-smtp-spool");
    config.use_database = true;
    config.db_pool_config.achieve = "mysql";
    config.external_delivery_enabled = false;
    auto& listener = config.smtp_listeners.emplace_back();
    listener.port = 20515;
    listener.inbound_ack_override = mail_system::InboundAckMode::AFTER_DURABLE_SPOOL;
    const auto root = test_support::temp_path("unprovisioned-spool-body-root");
    const auto journal = test_support::temp_path("unprovisioned-spool-journal");
    config.storage.body_routing = storage::BodyRoutingConfig::from_json(routed_profile(root), "");
    config.inbound_spool = mail_system::InboundSpoolConfig{journal, std::string(32, 'a'), "fixture", {}};
    bootstrap::validate_static(config);
    assert(!std::filesystem::exists(root) && !std::filesystem::exists(journal));
    assert(!std::filesystem::exists(config.storage.local.mail_path));
}

void retrieval_assembly_ignores_smtp_experiments_and_can_append() {
    const ScopedEnvironment db("PROTORELAY_SMTP_DB_EXPERIMENT", "invalid-mode");
    const ScopedEnvironment durable("PROTORELAY_SMTP_DURABLE_ROOT", "unused");
    const ScopedEnvironment durable_routed("PROTORELAY_SMTP_DURABLE_ROUTED_ROOT", "unused");
    auto smtp = configuration<SmtpConfig>("smtp-assembly-invalid-experiment");
    bootstrap::validate_static(smtp);
    bool rejected = false;
    try { (void)bootstrap::assemble(smtp); }
    catch (const std::invalid_argument& e) {
        rejected = std::string(e.what()).find("Unknown SMTP DB experiment") != std::string::npos;
    }
    assert(rejected && !std::filesystem::exists(smtp.storage.local.mail_path));

    auto config = configuration("retrieval-assembly");

    const auto root = test_support::temp_path("retrieval-store");
    std::filesystem::create_directory(root);
    std::ofstream(root + "/.protorelay-store-id") << "fixture\n";
    const std::string nonce(32, 'a');
    std::ofstream(root + "/42-" + nonce) << "existing body";
    config.storage.body_routing = storage::BodyRoutingConfig::from_json(routed_profile(root), "");

#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    auto& segment = config.storage.local_segment;
    segment.root = test_support::temp_path("retrieval-legacy-segment");
    std::filesystem::create_directory(segment.root);
    const int writer = ::open((segment.root + "/.writer.lock").c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    assert(writer >= 0 && ::flock(writer, LOCK_EX | LOCK_NB) == 0);
#endif
    bootstrap::ShutdownScope shutdown;
    auto resources = bootstrap::assemble(config);
    shutdown.add_resources(resources);
    assert(!resources.s3_uploads);
#ifdef ENABLE_LOCAL_SEGMENT_STORAGE
    assert(resources.local_segments); // Attach the historical reader without taking the held lock.
    ::close(writer);
#endif
    auto route = std::dynamic_pointer_cast<storage::RoutedMailBodyProvider>(resources.shard_router->get_storage(0));
    assert(route && !route->has_active_smtp_writer());
    const auto locator = storage::make_routed_mail_body_locator("fixture", "file-v1/42/" + nonce);
    std::string body;
    pr::IoError error;
    assert(route->read_all(locator, body, error) && body == "existing body");

    // Generic writes (IMAP APPEND) still use the legacy provider and its key layout.
    const auto key = route->build_mail_body_key(43);
    assert(!key.empty() && !storage::is_routed_mail_body_key(key));
    auto stream = route->open_write(key, error);
    assert(stream && stream->write_at(0, "append", 6, error) && stream->commit(error));
    assert(route->read_all(key, body, error) && body == "append");
}

void retrieval_reload_preserves_role_and_readers() {
    auto config = configuration<Pop3Config>("retrieval-reload");
    const auto root = test_support::temp_path("retrieval-reload-store");
    std::filesystem::create_directory(root);
    std::ofstream(root + "/.protorelay-store-id") << "fixture\n";
    const std::string nonce(32, 'b');
    std::ofstream(root + "/42-" + nonce) << "stored before reload";
    ReloadFixture fixture("retrieval-reload", "pop3", config);
    fixture.resources["storage"]["body_routing"] = routed_profile(root);
    fixture.write();
    assert(config.loadFromFile(fixture.config_path));
    bootstrap::ShutdownScope shutdown;
    auto resources = bootstrap::assemble(config);
    shutdown.add_resources(resources);
    TestServerOf<Pop3Config> server(config, resources.io_pool, resources.worker_pool, resources.shard_router);

    fixture.config["transport"]["log_level"] = "debug";
    fixture.write();
    assert(server.reload_config(fixture.config_path));
    const auto accepted = server.typed_config_snapshot();
    assert(accepted == server.config_snapshot() && accepted->log_level == "debug");
    const auto locator = storage::make_routed_mail_body_locator("fixture", "file-v1/42/" + nonce);
    std::string body;
    pr::IoError error;
    assert(resources.shard_router->get_storage(0)->read_all(locator, body, error) && body == "stored before reload");

    auto reject_reload = [&] {
        fixture.write();
        assert(!server.reload_config(fixture.config_path));
        assert(server.typed_config_snapshot() == accepted);
    };
    fixture.config["protocol"] = "imap";
    reject_reload();
    fixture.config["protocol"] = "pop3";
    fixture.config["listeners"][0]["inbound_spool"] = true;
    reject_reload();
    fixture.config["listeners"][0].erase("inbound_spool");
    fixture.config["listeners"][0]["port"] = 20516;
    reject_reload();
    fixture.config["listeners"][0]["port"] = 20515;
    fixture.resources["storage"]["body_routing"]["sources"][0]["root"] = root + "/other";
    reject_reload();
}

void routed_config_parsing() {
    assert(!storage::StorageConfig::from_json(json::object()).body_routing);
    auto profile = routed_profile("new-storage");
    auto& sources = profile.at("sources");
    sources.push_back({{"id", "segments"}, {"kind", "local_segment"}, {"root", "/segments"}});
    sources.push_back({{"id", "objects"}, {"kind", "s3_split"}, {"s3", {
        {"endpoint", "http://127.0.0.1:9000"}, {"bucket", "mail-fixture"}, {"access_key", "test-key"},
        {"secret_key", "test-secret"}, {"timeout_ms", 2500},
        {"use_path_style", false}, {"max_write_buffer_bytes", 32ULL << 20}}}});
    auto config = storage::StorageConfig::from_json({{"body_routing", profile}}, "/config");
    assert(config.body_routing);
    const auto& parsed = config.body_routing->sources;
    assert(parsed.size() == 3 && parsed[0].root == "/config/new-storage");
    assert(parsed[1].kind == storage::MailBodySourceKind::local_segment);
    assert(parsed[2].kind == storage::MailBodySourceKind::s3_split);
    assert(parsed[2].s3.timeout_ms == 2500 && !parsed[2].s3.use_path_style);

    const json writer_profile{{"body_routing", {{"smtp_write_source", "segments"},
        {"local_segment", {{"max_batch_records", 32}, {"max_segment_bytes", 32ULL << 20}, {"batch_wait_ms", 5}}},
        {"split_upload_concurrency", 8}}}};
    const auto writer = storage::SmtpStorageWriterConfig::from_json(writer_profile);
    writer.validate(config);
    assert(writer.body_routing.smtp_write_source == "segments");
    assert(writer.body_routing.local_segment.max_batch_records == 32 && writer.body_routing.local_segment.batch_wait_ms == 5);
    assert(writer.body_routing.split_upload_concurrency == 8);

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
    auto misplaced_writer = profile;
    misplaced_writer["smtp_write_source"] = "fixture";
    rejects(misplaced_writer);
    auto rejects_writer = [&](const json& bad) {
        try {
            storage::SmtpStorageWriterConfig::from_json(bad).validate(config);
        } catch (const std::invalid_argument&) {
            return;
        }
        assert(false && "malformed SMTP storage writer was accepted");
    };
    for (const auto& selection : {json(nullptr), json(1), json(""), json("missing")}) {
        auto bad = writer_profile;
        bad["body_routing"]["smtp_write_source"] = selection;
        rejects_writer(bad);
    }
    auto bad_writer = writer_profile;
    bad_writer["body_routing"]["local_segment"]["max_batch_records"] = -1;
    rejects_writer(bad_writer);
    bad_writer = writer_profile;
    bad_writer["body_routing"]["split_upload_concurrency"] = 33;
    rejects_writer(bad_writer);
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
    bootstrap::validate_static(config); // The missing marker is a live-storage concern.
    assert(!std::filesystem::exists(config.storage.local.mail_path));
    assert(!std::filesystem::exists(config.storage.local.attachment_path));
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

    auto expect_write_rejection = [&](const SmtpConfig& candidate) {
        for (bool static_only : {false, true}) {
            bool rejected = false;
            try {
                if (static_only) bootstrap::validate_static(candidate);
                else (void)bootstrap::assemble(candidate);
            } catch (const std::invalid_argument& error) {
                rejected = std::string(error.what()).find("Routed SMTP writes require") != std::string::npos;
            }
            assert(rejected);
        }
    };
    auto approved = configuration<SmtpConfig>("routing-writer-gate");
    approved.storage.body_routing = config.storage.body_routing;
    approved.storage_writer.body_routing.smtp_write_source = "fixture";
    approved.external_delivery_enabled = false;
    expect_write_rejection(approved); // Not a MySQL writer yet.
    approved.use_database = true;
    approved.db_pool_config.achieve = "mysql";
    assert(bootstrap::routed_smtp_write_config_is_safe(approved));
    bootstrap::validate_static(approved); // Does not connect or create paths.
    assert(!std::filesystem::exists(approved.storage.local.mail_path));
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
    unsafe.storage_writer.local_segment.write_smtp = true;
    assert(!bootstrap::routed_smtp_write_config_is_safe(unsafe));
    unsafe = approved;
    unsafe.storage_writer.s3.split_smtp_attachments = true;
    expect_write_rejection(unsafe);
}

void explicit_smtp_ack_requires_restart() {
    auto config = configuration<SmtpConfig>("smtp-ack-reload");
    ReloadFixture fixture("smtp-ack-reload", "smtp", config);
    const auto db = test_support::temp_path("smtp-ack-reload-db.json");
    std::ofstream(db) << json{{"achieve", "mysql"}, {"host", "127.0.0.1"}, {"database", "mail_fixture"}};
    auto write = [&](const char* mode, bool use_db) {
        fixture.config["smtp"]["inbound_ack_mode"] = mode;
        fixture.resources["use_database"] = use_db;
        if (use_db) fixture.resources["db_config_file"] = db;
        else fixture.resources.erase("db_config_file");
        fixture.write();
    };
    write("after_persist", false);
    assert(config.loadFromFile(fixture.config_path));
    bootstrap::ShutdownScope shutdown;
    auto resources = bootstrap::assemble(config);
    shutdown.add_resources(resources);
    TestServerOf<SmtpConfig> legacy(config, resources.io_pool, resources.worker_pool, resources.shard_router);
    write("after_enqueue", false);
    assert(legacy.reload_config(fixture.config_path));
    const auto legacy_snapshot = legacy.config_snapshot();
    for (auto* mode : {"after_memory_enqueue", "after_db_publish"}) {
        write(mode, true);
        assert(!legacy.reload_config(fixture.config_path));
        assert(legacy.config_snapshot() == legacy_snapshot);
    }
    // Test the snapshot gate in isolation, without starting a strict SMTP listener.
    auto strict = config;
    assert(strict.loadFromFile(fixture.config_path));
    TestServerOf<SmtpConfig> configured_strict(strict, resources.io_pool, resources.worker_pool, resources.shard_router);
    const auto strict_snapshot = configured_strict.config_snapshot();
    write("after_persist", true);
    assert(!configured_strict.reload_config(fixture.config_path));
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
    auto reader = configuration("routed-reload");
    const auto root = test_support::temp_path("routed-reload-store");
    const auto profile = routed_profile(root);
    std::filesystem::create_directory(root);
    std::ofstream(root + "/.protorelay-store-id") << "fixture";
    reader.storage.body_routing = storage::BodyRoutingConfig::from_json(profile, "");
    bootstrap::ShutdownScope shutdown;
    auto resources = bootstrap::assemble(reader);
    shutdown.add_resources(resources);

    // Exercise the typed SMTP snapshot gate without starting a MySQL pool or SMTP listener.
    ReloadFixture fixture("routed-reload", "smtp", reader);
    const auto db = test_support::temp_path("routed-reload-db.json");
    std::ofstream(db) << json{{"achieve", "mysql"}, {"host", "127.0.0.1"}, {"database", "mail_fixture"}};
    const json writer{{"body_routing", {{"smtp_write_source", "fixture"}}}};
    fixture.resources["use_database"] = true;
    fixture.resources["db_config_file"] = db;
    fixture.resources["storage"]["body_routing"] = profile;
    fixture.config["smtp"] = {{"inbound_ack_mode", "after_persist"}, {"external_delivery_enabled", false},
                             {"storage_writer", writer}};
    fixture.write();
    SmtpConfig config;
    assert(config.loadFromFile(fixture.config_path));
    TestServerOf<SmtpConfig> server(config, resources.io_pool, resources.worker_pool, resources.shard_router);
    const auto original = server.config_snapshot();
    auto reject_reload = [&] {
        fixture.write();
        assert(!server.reload_config(fixture.config_path));
        assert(server.config_snapshot() == original);
    };
    fixture.config["transport"]["log_level"] = "debug";
    fixture.config["smtp"].erase("storage_writer");
    reject_reload();
    fixture.resources["storage"].erase("body_routing");
    reject_reload();
    fixture.config["smtp"]["storage_writer"] = writer;
    fixture.resources["storage"]["body_routing"] = profile;
    fixture.resources["storage"]["body_routing"]["sources"][0]["root"] = root + "/other";
    reject_reload();
    fixture.resources["storage"]["body_routing"] = profile;
    fixture.write();
    assert(server.reload_config(fixture.config_path));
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
    ShutdownProbeServer(const ImapConfig& config, const bootstrap::Assembled& resources,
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
        TestServer::stop(state);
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
    static_smtp_spool_validation_does_not_open_storage();
    retrieval_assembly_ignores_smtp_experiments_and_can_append();
    retrieval_reload_preserves_role_and_readers();
    explicit_smtp_ack_requires_restart();
    routed_segment_reader_does_not_lock();
    routed_reload_is_startup_only();
    metrics_are_per_exporter_and_deduplicated();
    shutdown_keeps_completion_executor_alive(false);
    shutdown_keeps_completion_executor_alive(true);
    std::cout << "local_storage_bootstrap_test passed\n";
}
