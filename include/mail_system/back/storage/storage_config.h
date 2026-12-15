#ifndef MAIL_SYSTEM_STORAGE_CONFIG_H
#define MAIL_SYSTEM_STORAGE_CONFIG_H

#include "framework/storage/local_storage_runtime.h"
#include "mail_system/back/config_json.h"
#include "mail_system/back/storage/routed_mail_body_locator.h"
#include <optional>
#include <tuple>
#include <unordered_set>
#include <utility>

namespace mail_system::storage {

struct LocalStorageConfig {
    std::string mail_path;
    std::string attachment_path;
    // Shared by the main local provider and all local shards, including IMAP APPEND.
    pr::LocalStorageRuntimeConfig runtime_config;

    bool operator==(const LocalStorageConfig& other) const noexcept {
        return mail_path == other.mail_path && attachment_path == other.attachment_path &&
               runtime_config == other.runtime_config;
    }
};

struct LocalSegmentReaderConfig {
    std::string root;
    bool operator==(const LocalSegmentReaderConfig& other) const noexcept { return root == other.root; }
};

struct S3StorageConfig {
    std::string endpoint = "http://127.0.0.1:9000";
    std::string bucket = "protorelay";
    std::string access_key = "minioadmin";
    std::string secret_key = "minioadmin";
    std::string region = "us-east-1";
    uint32_t timeout_ms = 5000;
    bool use_path_style = true;
    // Applies to common provider writes as well as reads of routed split mail.
    uint64_t max_write_buffer_bytes = 64ull * 1024 * 1024;

    bool operator==(const S3StorageConfig& other) const noexcept {
        return std::tie(endpoint, bucket, access_key, secret_key, region, timeout_ms,
                        use_path_style, max_write_buffer_bytes) ==
               std::tie(other.endpoint, other.bucket, other.access_key, other.secret_key, other.region,
                        other.timeout_ms, other.use_path_style, other.max_write_buffer_bytes);
    }

    static S3StorageConfig from_json(const config_json::Json& json, const std::string& path, bool routed) {
        using namespace config_json;
        fields(json, path, {"endpoint", "bucket", "access_key", "secret_key", "region", "timeout_ms",
                            "use_path_style", "max_write_buffer_bytes"});
        S3StorageConfig s3;
        if (routed) {
            s3.endpoint = nonempty(json, "endpoint", path);
            s3.bucket = nonempty(json, "bucket", path);
            s3.access_key = nonempty(json, "access_key", path);
            s3.secret_key = nonempty(json, "secret_key", path);
            bounded(json, "timeout_ms", path, s3.timeout_ms, 1, 120000);
            bounded(json, "max_write_buffer_bytes", path, s3.max_write_buffer_bytes, 1, 1ULL << 30);
        } else {
            read(json, "endpoint", path, s3.endpoint);
            read(json, "bucket", path, s3.bucket);
            read(json, "access_key", path, s3.access_key);
            read(json, "secret_key", path, s3.secret_key);
            read(json, "timeout_ms", path, s3.timeout_ms);
            read(json, "max_write_buffer_bytes", path, s3.max_write_buffer_bytes);
        }
        read(json, "region", path, s3.region);
        read(json, "use_path_style", path, s3.use_path_style);
        return s3;
    }
};

struct BodySourceConfig {
    std::string id;
    MailBodySourceKind kind = MailBodySourceKind::local_file;
    std::string root;
    S3StorageConfig s3;

    bool operator==(const BodySourceConfig& other) const noexcept {
        return id == other.id && kind == other.kind && root == other.root && s3 == other.s3;
    }
};

struct BodyRoutingConfig {
    std::vector<BodySourceConfig> sources;

    bool operator==(const BodyRoutingConfig& other) const { return sources == other.sources; }
    bool operator!=(const BodyRoutingConfig& other) const { return !(*this == other); }

    void validate() const {
        using namespace config_json;
        const std::string path = "storage.body_routing.sources";
        if (sources.empty()) fail(path, "must not be empty");
        std::unordered_set<std::string> ids;
        for (size_t i = 0; i < sources.size(); ++i) {
            const auto& source = sources[i];
            const auto entry = index(path, i);
            if (!valid_mail_body_store_id(source.id) || !ids.insert(source.id).second)
                fail(entry + ".id", "source IDs must be valid and unique");
            switch (source.kind) {
            case MailBodySourceKind::local_segment:
            case MailBodySourceKind::local_file:
                if (source.root.empty() || source.root.front() != '/' || source.root.find('\0') != std::string::npos)
                    fail(entry + ".root", "must resolve to an absolute directory");
                break;
            case MailBodySourceKind::s3_split:
                validate_s3(source.s3, entry + ".s3");
                break;
            default:
                fail(entry + ".kind", "invalid source kind");
            }
        }
    }

    static BodyRoutingConfig from_json(const config_json::Json& json, const std::string& base_dir) {
        using namespace config_json;
        const std::string path = "storage.body_routing";
        fields(json, path, {"sources"});
        const auto& entries = array(require(json, "sources", path), path + ".sources");
        BodyRoutingConfig config;
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& entry = entries[i];
            const auto source_path = index(path + ".sources", i);
            if (!entry.is_object()) fail(source_path, "expected object");
            BodySourceConfig source;
            source.id = nonempty(entry, "id", source_path);
            const auto kind = nonempty(entry, "kind", source_path);
            if (kind == "local_file" || kind == "local_segment") {
                fields(entry, source_path, {"id", "kind", "root"});
                source.kind = kind == "local_file" ? MailBodySourceKind::local_file : MailBodySourceKind::local_segment;
                source.root = resolve(base_dir, nonempty(entry, "root", source_path), source_path + ".root");
            } else if (kind == "s3_split") {
                fields(entry, source_path, {"id", "kind", "s3"});
                source.kind = MailBodySourceKind::s3_split;
                source.s3 = S3StorageConfig::from_json(require(entry, "s3", source_path), source_path + ".s3", true);
            } else {
                fail(source_path + ".kind", "invalid source kind");
            }
            config.sources.push_back(std::move(source));
        }
        config.validate();
        return config;
    }

private:
    static void validate_s3(const S3StorageConfig& s3, const std::string& path) {
        const auto printable = [](std::string_view value) {
            return !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char c) {
                return c > 0x20 && c < 0x7f;
            });
        };
        std::string_view endpoint(s3.endpoint);
        if (endpoint.substr(0, 8) == "https://") endpoint.remove_prefix(8);
        else if (endpoint.substr(0, 7) == "http://") endpoint.remove_prefix(7);
        else endpoint = {};
        const auto slash = endpoint.find('/');
        const auto host = endpoint.substr(0, slash);
        if (!printable(endpoint) || host.empty() || endpoint.find_first_of("@?#\\%") != std::string_view::npos ||
            (slash != std::string_view::npos && endpoint.find_first_not_of('/', slash) != std::string_view::npos))
            config_json::fail(path + ".endpoint", "invalid S3 endpoint");
        if (s3.bucket.size() < 3 || s3.bucket.size() > 63 ||
            s3.bucket.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") != std::string::npos)
            config_json::fail(path + ".bucket", "invalid S3 bucket");
        if (!printable(s3.access_key) || s3.access_key.find_first_of("/,") != std::string::npos)
            config_json::fail(path + ".access_key", "invalid S3 access key");
        if (!printable(s3.secret_key)) config_json::fail(path + ".secret_key", "invalid S3 secret key");
        if (!printable(s3.region) || s3.region.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos)
            config_json::fail(path + ".region", "invalid S3 region");
        if (!s3.timeout_ms || s3.timeout_ms > 120000) config_json::fail(path + ".timeout_ms", "integer out of range");
        if (!s3.max_write_buffer_bytes || s3.max_write_buffer_bytes > (1ULL << 30))
            config_json::fail(path + ".max_write_buffer_bytes", "integer out of range");
    }
};

struct HdfsStorageConfig {
    std::string endpoint = "http://127.0.0.1:9870";
    std::string base_path = "/mail-system";
    std::string user = "hdfs";
    uint32_t timeout_ms = 5000;
    size_t replication = 1;
    uint64_t max_write_buffer_bytes = 64ull * 1024 * 1024;

    bool operator==(const HdfsStorageConfig& other) const noexcept {
        return std::tie(endpoint, base_path, user, timeout_ms, replication, max_write_buffer_bytes) ==
               std::tie(other.endpoint, other.base_path, other.user, other.timeout_ms, other.replication,
                        other.max_write_buffer_bytes);
    }
};

struct DistributedStorageConfig {
    std::vector<std::string> roots;
    size_t replica_count = 1;

    bool operator==(const DistributedStorageConfig& other) const {
        return roots == other.roots && replica_count == other.replica_count;
    }
};

enum class StorageProviderType { Local, Null, S3, HdfsWeb, Distributed };

inline StorageProviderType provider_type_from_string(const std::string& s) {
    if (s == "distributed") return StorageProviderType::Distributed;
    if (s == "hdfs_web") return StorageProviderType::HdfsWeb;
    if (s == "null") return StorageProviderType::Null;
    if (s == "s3") return StorageProviderType::S3;
    return StorageProviderType::Local;
}

struct StorageConfig {
    std::string provider = "local";
    LocalStorageConfig local;
    LocalSegmentReaderConfig local_segment;
    S3StorageConfig s3;
    HdfsStorageConfig hdfs;
    DistributedStorageConfig distributed;
    std::optional<BodyRoutingConfig> body_routing;

    bool operator==(const StorageConfig& other) const {
        return std::tie(provider, local, local_segment, s3, hdfs, distributed, body_routing) ==
               std::tie(other.provider, other.local, other.local_segment, other.s3, other.hdfs,
                        other.distributed, other.body_routing);
    }
    bool operator!=(const StorageConfig& other) const { return !(*this == other); }

    static StorageConfig from_json(const config_json::Json& json, const std::string& base_dir = "") {
        using namespace config_json;
        const std::string path = "storage";
        fields(json, path, {"provider", "local", "local_segment", "s3", "hdfs", "distributed", "body_routing"});
        StorageConfig cfg;
        read(json, "provider", path, cfg.provider);
        if (cfg.provider != "local" && cfg.provider != "null" && cfg.provider != "s3" &&
            cfg.provider != "hdfs_web" && cfg.provider != "distributed")
            fail("storage.provider", "invalid provider");

        if (json.contains("local")) {
            const auto& l = json.at("local");
            const std::string p = "storage.local";
            fields(l, p, {"mail_path", "attachment_path", "commit_mode", "commit_threads",
                          "max_pending_commits", "max_pending_commit_bytes"});
            read(l, "mail_path", p, cfg.local.mail_path);
            read(l, "attachment_path", p, cfg.local.attachment_path);
            cfg.local.mail_path = resolve(base_dir, cfg.local.mail_path, p + ".mail_path");
            cfg.local.attachment_path = resolve(base_dir, cfg.local.attachment_path, p + ".attachment_path");
            auto& runtime = cfg.local.runtime_config;
            std::string mode = "offload";
            read(l, "commit_mode", p, mode);
            if (mode == "offload") runtime.commit_mode = pr::LocalCommitMode::Offload;
            else if (mode == "inline") runtime.commit_mode = pr::LocalCommitMode::Inline;
            else fail(p + ".commit_mode", "expected inline or offload");
            bounded(l, "commit_threads", p, runtime.commit_threads, 1, std::numeric_limits<size_t>::max());
            bounded(l, "max_pending_commits", p, runtime.max_pending_commits, 1, std::numeric_limits<size_t>::max());
            bounded(l, "max_pending_commit_bytes", p, runtime.max_pending_commit_bytes, 1,
                    std::numeric_limits<uint64_t>::max());
            runtime.validate();
        }
        if (json.contains("local_segment")) {
            const auto& segment = json.at("local_segment");
            const std::string p = "storage.local_segment";
            fields(segment, p, {"root"});
            cfg.local_segment.root = resolve(base_dir, nonempty(segment, "root", p), p + ".root");
            if (cfg.local_segment.root.front() != '/') fail(p + ".root", "must resolve to an absolute directory");
        }
        if (json.contains("s3")) cfg.s3 = S3StorageConfig::from_json(json.at("s3"), "storage.s3", false);
        if (json.contains("hdfs")) {
            const auto& h = json.at("hdfs");
            const std::string p = "storage.hdfs";
            fields(h, p, {"endpoint", "base_path", "user", "timeout_ms", "replication", "max_write_buffer_bytes"});
            read(h, "endpoint", p, cfg.hdfs.endpoint);
            read(h, "base_path", p, cfg.hdfs.base_path);
            read(h, "user", p, cfg.hdfs.user);
            read(h, "timeout_ms", p, cfg.hdfs.timeout_ms);
            read(h, "replication", p, cfg.hdfs.replication);
            read(h, "max_write_buffer_bytes", p, cfg.hdfs.max_write_buffer_bytes);
        }
        if (json.contains("distributed")) {
            const auto& d = json.at("distributed");
            const std::string p = "storage.distributed";
            fields(d, p, {"roots", "replica_count"});
            read(d, "replica_count", p, cfg.distributed.replica_count);
            read(d, "roots", p, cfg.distributed.roots);
            for (size_t i = 0; i < cfg.distributed.roots.size(); ++i) {
                auto& root = cfg.distributed.roots[i];
                const auto root_path = index(p + ".roots", i);
                root = resolve(base_dir, root, root_path);
                if (root.empty()) fail(root_path, "expected nonempty path");
            }
        }
        if (json.contains("body_routing"))
            cfg.body_routing = BodyRoutingConfig::from_json(json.at("body_routing"), base_dir);
        return cfg;
    }
};

struct SegmentWriterLimits {
    size_t max_batch_records = 16;
    uint64_t max_segment_bytes = 64ULL * 1024 * 1024;
    size_t batch_wait_ms = 2;

    bool operator==(const SegmentWriterLimits& other) const noexcept {
        return std::tie(max_batch_records, max_segment_bytes, batch_wait_ms) ==
               std::tie(other.max_batch_records, other.max_segment_bytes, other.batch_wait_ms);
    }

    void read_json(const config_json::Json& json, const std::string& path) {
        config_json::bounded(json, "max_batch_records", path, max_batch_records, 1, 128);
        config_json::bounded(json, "max_segment_bytes", path, max_segment_bytes, 1, 1ULL << 30);
        config_json::bounded(json, "batch_wait_ms", path, batch_wait_ms, 1, 100);
    }

    void validate(const std::string& path) const {
        if (!max_batch_records || max_batch_records > 128)
            config_json::fail(path + ".max_batch_records", "integer out of range");
        if (!max_segment_bytes || max_segment_bytes > (1ULL << 30))
            config_json::fail(path + ".max_segment_bytes", "integer out of range");
        if (!batch_wait_ms || batch_wait_ms > 100)
            config_json::fail(path + ".batch_wait_ms", "integer out of range");
    }
};

struct SmtpStorageWriterConfig {
    struct LocalSegment : SegmentWriterLimits {
        bool write_smtp = false;
        bool operator==(const LocalSegment& other) const noexcept {
            return write_smtp == other.write_smtp && SegmentWriterLimits::operator==(other);
        }
    } local_segment;
    struct S3 {
        bool split_smtp_attachments = false;
        size_t split_upload_concurrency = 4;
        bool operator==(const S3& other) const noexcept {
            return split_smtp_attachments == other.split_smtp_attachments &&
                   split_upload_concurrency == other.split_upload_concurrency;
        }
    } s3;
    struct BodyRouting {
        std::string smtp_write_source;  // Empty means no ordinary routed SMTP writer.
        SegmentWriterLimits local_segment;
        size_t split_upload_concurrency = 4;
        bool operator==(const BodyRouting& other) const noexcept {
            return smtp_write_source == other.smtp_write_source && local_segment == other.local_segment &&
                   split_upload_concurrency == other.split_upload_concurrency;
        }
    } body_routing;

    bool operator==(const SmtpStorageWriterConfig& other) const {
        return local_segment == other.local_segment && s3 == other.s3 && body_routing == other.body_routing;
    }
    bool operator!=(const SmtpStorageWriterConfig& other) const { return !(*this == other); }

    void validate(const StorageConfig& storage) const {
        local_segment.validate("smtp.storage_writer.local_segment");
        body_routing.local_segment.validate("smtp.storage_writer.body_routing.local_segment");
        if (!s3.split_upload_concurrency || s3.split_upload_concurrency > 32)
            config_json::fail("smtp.storage_writer.s3.split_upload_concurrency", "integer out of range");
        if (!body_routing.split_upload_concurrency || body_routing.split_upload_concurrency > 32)
            config_json::fail("smtp.storage_writer.body_routing.split_upload_concurrency", "integer out of range");
        if (local_segment.write_smtp && storage.local_segment.root.empty())
            config_json::fail("smtp.storage_writer.local_segment", "requires storage.local_segment.root");
        const auto& id = body_routing.smtp_write_source;
        if (!id.empty() && (!storage.body_routing || std::none_of(storage.body_routing->sources.begin(),
                storage.body_routing->sources.end(), [&](const BodySourceConfig& source) { return source.id == id; })))
            config_json::fail("smtp.storage_writer.body_routing.smtp_write_source", "must name a configured source");
    }

    static SmtpStorageWriterConfig from_json(const config_json::Json& json) {
        using namespace config_json;
        const std::string path = "smtp.storage_writer";
        fields(json, path, {"local_segment", "s3", "body_routing"});
        SmtpStorageWriterConfig result;
        if (json.contains("local_segment")) {
            const auto& segment = json.at("local_segment");
            const auto p = path + ".local_segment";
            fields(segment, p, {"write_smtp", "max_batch_records", "max_segment_bytes", "batch_wait_ms"});
            read(segment, "write_smtp", p, result.local_segment.write_smtp);
            result.local_segment.read_json(segment, p);
        }
        if (json.contains("s3")) {
            const auto& s3 = json.at("s3");
            const auto p = path + ".s3";
            fields(s3, p, {"split_smtp_attachments", "split_upload_concurrency"});
            read(s3, "split_smtp_attachments", p, result.s3.split_smtp_attachments);
            bounded(s3, "split_upload_concurrency", p, result.s3.split_upload_concurrency, 1, 32);
        }
        if (json.contains("body_routing")) {
            const auto& routing = json.at("body_routing");
            const auto p = path + ".body_routing";
            fields(routing, p, {"smtp_write_source", "local_segment", "split_upload_concurrency"});
            if (routing.contains("smtp_write_source"))
                result.body_routing.smtp_write_source = nonempty(routing, "smtp_write_source", p);
            bounded(routing, "split_upload_concurrency", p, result.body_routing.split_upload_concurrency, 1, 32);
            if (routing.contains("local_segment")) {
                const auto& segment = routing.at("local_segment");
                const auto segment_path = p + ".local_segment";
                fields(segment, segment_path, {"max_batch_records", "max_segment_bytes", "batch_wait_ms"});
                result.body_routing.local_segment.read_json(segment, segment_path);
            }
        }
        return result;
    }
};

} // namespace mail_system::storage
#endif
