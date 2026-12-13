#ifndef MAIL_SYSTEM_STORAGE_CONFIG_H
#define MAIL_SYSTEM_STORAGE_CONFIG_H

#include "framework/storage/local_storage_runtime.h"
#include "mail_system/back/storage/routed_mail_body_locator.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

namespace mail_system {
namespace storage {

// === 各后端的专属配置 ===
struct LocalStorageConfig {
    std::string mail_path;
    std::string attachment_path;
    // Startup-only, shared by the main local provider and all local shards.
    pr::LocalStorageRuntimeConfig runtime_config;
};

struct LocalSegmentExperimentConfig {
    std::string root;
    bool write_smtp = false;
    std::size_t max_batch_records = 16;
    std::uint64_t max_segment_bytes = 64ULL * 1024 * 1024;
    std::size_t batch_wait_ms = 2;

    bool operator!=(const LocalSegmentExperimentConfig& other) const noexcept {
        return root != other.root || write_smtp != other.write_smtp ||
               max_batch_records != other.max_batch_records || max_segment_bytes != other.max_segment_bytes ||
               batch_wait_ms != other.batch_wait_ms;
    }
};

struct S3StorageConfig {
    std::string endpoint = "http://127.0.0.1:9000";
    std::string bucket   = "protorelay";
    std::string access_key = "minioadmin";
    std::string secret_key = "minioadmin";
    std::string region     = "us-east-1";
    uint32_t timeout_ms    = 5000;
    bool use_path_style    = true;
    // 流式写入的整对象内存缓冲上限（open_write 攒到 commit 一次上传）。
    uint64_t max_write_buffer_bytes = 64ull * 1024 * 1024;
    bool split_smtp_attachments = false;
    std::size_t split_upload_concurrency = 4;

    bool operator==(const S3StorageConfig& other) const noexcept {
        return endpoint == other.endpoint && bucket == other.bucket && access_key == other.access_key &&
               secret_key == other.secret_key && region == other.region && timeout_ms == other.timeout_ms &&
               use_path_style == other.use_path_style && max_write_buffer_bytes == other.max_write_buffer_bytes &&
               split_smtp_attachments == other.split_smtp_attachments &&
               split_upload_concurrency == other.split_upload_concurrency;
    }
};

struct BodySourceConfig {
    std::string id;
    MailBodySourceKind kind = MailBodySourceKind::local_file;
    std::string root;
    LocalSegmentExperimentConfig local_segment;
    S3StorageConfig s3;

    bool operator==(const BodySourceConfig& other) const noexcept {
        return id == other.id && kind == other.kind && root == other.root &&
               !(local_segment != other.local_segment) && s3 == other.s3;
    }
};

struct BodyRoutingConfig {
    std::vector<BodySourceConfig> sources;
    std::string smtp_write_source;  // Empty means legacy SMTP writes.

    bool operator==(const BodyRoutingConfig& other) const {
        return sources == other.sources && smtp_write_source == other.smtp_write_source;
    }
    bool operator!=(const BodyRoutingConfig& other) const { return !(*this == other); }

    void validate() const {
        if (sources.empty())
            throw std::invalid_argument("storage.body_routing.sources must not be empty");
        std::unordered_set<std::string> ids;
        for (const auto& source : sources) {
            if (!valid_mail_body_store_id(source.id) || !ids.insert(source.id).second)
                throw std::invalid_argument("storage.body_routing source IDs must be valid and unique");
            switch (source.kind) {
            case MailBodySourceKind::local_segment:
                if (!source.local_segment.max_batch_records || source.local_segment.max_batch_records > 128 ||
                    !source.local_segment.max_segment_bytes || source.local_segment.max_segment_bytes > (1ULL << 30) ||
                    !source.local_segment.batch_wait_ms || source.local_segment.batch_wait_ms > 100)
                    throw std::invalid_argument("invalid storage.body_routing local_segment limits");
                [[fallthrough]];
            case MailBodySourceKind::local_file:
                if (source.root.empty() || source.root.front() != '/' || source.root.find('\0') != std::string::npos)
                    throw std::invalid_argument("storage.body_routing source root must resolve to an absolute directory");
                break;
            case MailBodySourceKind::s3_split:
                validate_s3(source.s3);
                break;
            default:
                throw std::invalid_argument("invalid storage.body_routing source kind");
            }
        }
        if (!smtp_write_source.empty() && !ids.count(smtp_write_source))
            throw std::invalid_argument("storage.body_routing.smtp_write_source must name a configured source");
    }

    static BodyRoutingConfig from_json(const nlohmann::json& json, const std::string& base_dir) {
        require_fields(json, {"sources", "smtp_write_source"});
        if (!json.contains("sources") || !json.at("sources").is_array())
            throw std::invalid_argument("storage.body_routing.sources must be an array");
        BodyRoutingConfig config;
        if (json.contains("smtp_write_source"))
            config.smtp_write_source = required_string(json, "smtp_write_source");

        for (const auto& entry : json.at("sources")) {
            if (!entry.is_object())
                throw std::invalid_argument("storage.body_routing source must be an object");
            BodySourceConfig source;
            source.id = required_string(entry, "id");
            const auto kind = required_string(entry, "kind");
            if (kind == "local_file") {
                require_fields(entry, {"id", "kind", "root"});
                source.kind = MailBodySourceKind::local_file;
            } else if (kind == "local_segment") {
                require_fields(entry, {"id", "kind", "root", "max_batch_records", "max_segment_bytes", "batch_wait_ms"});
                source.kind = MailBodySourceKind::local_segment;
                auto& segment = source.local_segment;
                segment.max_batch_records = positive_limit(entry, "max_batch_records", segment.max_batch_records, 128);
                segment.max_segment_bytes = positive_limit(entry, "max_segment_bytes", segment.max_segment_bytes, 1ULL << 30);
                segment.batch_wait_ms = positive_limit(entry, "batch_wait_ms", segment.batch_wait_ms, 100);
            } else if (kind == "s3_split") {
                require_fields(entry, {"id", "kind", "s3"});
                source.kind = MailBodySourceKind::s3_split;
                if (!entry.contains("s3"))
                    throw std::invalid_argument("storage.body_routing s3_split source requires s3 options");
                source.s3 = parse_s3(entry.at("s3"));
            } else {
                throw std::invalid_argument("invalid storage.body_routing source kind");
            }
            if (source.kind != MailBodySourceKind::s3_split) {
                source.root = required_string(entry, "root");
                if (source.root.front() != '/' && !base_dir.empty())
                    source.root = base_dir + "/" + source.root;
            }
            config.sources.push_back(std::move(source));
        }
        config.validate();
        return config;
    }

private:
    // Report only known field names; neither keys nor values from untrusted
    // config (notably S3 credentials) belong in startup/reload errors.
    static void require_fields(const nlohmann::json& json, std::initializer_list<std::string_view> allowed) {
        if (!json.is_object())
            throw std::invalid_argument("storage.body_routing configuration must be an object");
        for (auto it = json.begin(); it != json.end(); ++it) {
            if (std::find(allowed.begin(), allowed.end(), std::string_view(it.key())) == allowed.end())
                throw std::invalid_argument("unknown storage.body_routing option");
        }
    }

    static std::string required_string(const nlohmann::json& json, const char* field) {
        const auto it = json.find(field);
        if (it == json.end() || !it->is_string() || it->get_ref<const std::string&>().empty())
            throw std::invalid_argument(std::string("invalid or missing storage.body_routing option: ") + field);
        return it->get<std::string>();
    }

    static std::uint64_t positive_limit(const nlohmann::json& json, const char* field,
                                        std::uint64_t fallback, std::uint64_t max) {
        const auto it = json.find(field);
        if (it == json.end()) return fallback;
        if (!it->is_number_integer() || (!it->is_number_unsigned() && it->get<std::int64_t>() < 1) ||
            it->get<std::uint64_t>() < 1 || it->get<std::uint64_t>() > max)
            throw std::invalid_argument(std::string("invalid storage.body_routing option: ") + field);
        return it->get<std::uint64_t>();
    }

    static S3StorageConfig parse_s3(const nlohmann::json& json) {
        require_fields(json, {"endpoint", "bucket", "access_key", "secret_key", "region", "timeout_ms",
                              "use_path_style", "max_write_buffer_bytes", "split_upload_concurrency"});
        S3StorageConfig s3;
        s3.endpoint = required_string(json, "endpoint");
        s3.bucket = required_string(json, "bucket");
        s3.access_key = required_string(json, "access_key");
        s3.secret_key = required_string(json, "secret_key");
        if (json.contains("region")) s3.region = required_string(json, "region");
        if (json.contains("use_path_style")) {
            const auto& value = json.at("use_path_style");
            if (!value.is_boolean()) throw std::invalid_argument("invalid storage.body_routing s3.use_path_style");
            s3.use_path_style = value.get<bool>();
        }
        s3.timeout_ms = static_cast<std::uint32_t>(positive_limit(json, "timeout_ms", s3.timeout_ms, 120000));
        s3.max_write_buffer_bytes = positive_limit(json, "max_write_buffer_bytes", s3.max_write_buffer_bytes, 1ULL << 30);
        s3.split_upload_concurrency = positive_limit(json, "split_upload_concurrency", s3.split_upload_concurrency, 32);
        return s3;
    }

    static void validate_s3(const S3StorageConfig& s3) {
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
            (slash != std::string_view::npos && endpoint.find_first_not_of('/', slash) != std::string_view::npos) ||
            s3.bucket.size() < 3 || s3.bucket.size() > 63 ||
            s3.bucket.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") != std::string::npos ||
            !printable(s3.access_key) || s3.access_key.find_first_of("/,") != std::string::npos ||
            !printable(s3.secret_key) || !printable(s3.region) ||
            s3.region.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos ||
            !s3.timeout_ms || s3.timeout_ms > 120000 ||
            !s3.max_write_buffer_bytes || s3.max_write_buffer_bytes > (1ULL << 30) ||
            !s3.split_upload_concurrency || s3.split_upload_concurrency > 32)
            throw std::invalid_argument("invalid storage.body_routing s3 options");
    }
};

struct HdfsStorageConfig {
    std::string endpoint    = "http://127.0.0.1:9870";
    std::string base_path   = "/mail-system";
    std::string user        = "hdfs";
    uint32_t timeout_ms     = 5000;
    size_t replication      = 1;
    // 同 S3StorageConfig::max_write_buffer_bytes。
    uint64_t max_write_buffer_bytes = 64ull * 1024 * 1024;
};

struct DistributedStorageConfig {
    std::vector<std::string> roots;
    size_t replica_count = 1;
};

// === 统一存储配置 ===
enum class StorageProviderType { Local, Null, S3, HdfsWeb, Distributed };

inline StorageProviderType provider_type_from_string(const std::string& s) {
    if (s == "distributed") return StorageProviderType::Distributed;
    if (s == "hdfs_web")    return StorageProviderType::HdfsWeb;
    if (s == "null")        return StorageProviderType::Null;
    if (s == "s3")          return StorageProviderType::S3;
    return StorageProviderType::Local;
}

struct StorageConfig {
    std::string provider = "local";  // "local" | "null" | "s3" | "hdfs_web" | "distributed"

    LocalStorageConfig local;
    LocalSegmentExperimentConfig local_segment;
    S3StorageConfig s3;
    HdfsStorageConfig hdfs;
    DistributedStorageConfig distributed;
    std::optional<BodyRoutingConfig> body_routing;

    static StorageConfig from_json(const nlohmann::json& j, const std::string& base_dir = "") {
        StorageConfig cfg;
        cfg.provider = j.value("provider", cfg.provider);

        auto resolve = [&](const std::string& path) {
            if (path.empty() || path[0] == '/' || base_dir.empty()) return path;
            return base_dir + "/" + path;
        };

        if (j.contains("local")) {
            auto& l = j["local"];
            cfg.local.mail_path       = resolve(l.value("mail_path", ""));
            cfg.local.attachment_path = resolve(l.value("attachment_path", ""));
            auto& runtime = cfg.local.runtime_config;
            const auto mode = l.value("commit_mode", std::string("offload"));
            if (mode == "offload") runtime.commit_mode = pr::LocalCommitMode::Offload;
            else if (mode == "inline") runtime.commit_mode = pr::LocalCommitMode::Inline;
            else throw std::invalid_argument("storage.local.commit_mode must be 'inline' or 'offload'");

            // json::get<unsigned>() silently wraps negative integers. Validate the
            // JSON type and range before conversion, including size_t on 32-bit.
            auto positive_limit = [&](const char* field, uint64_t fallback, uint64_t maximum) {
                if (!l.contains(field)) return fallback;
                const auto& value = l.at(field);
                if (!value.is_number_integer() ||
                    (!value.is_number_unsigned() && value.get<int64_t>() <= 0))
                    throw std::invalid_argument(std::string("storage.local.") + field +
                                                " must be a positive integer");
                const auto number = value.get<uint64_t>();
                if (number == 0 || number > maximum)
                    throw std::invalid_argument(std::string("storage.local.") + field +
                                                " is out of range");
                return number;
            };
            runtime.commit_threads = static_cast<size_t>(positive_limit(
                "commit_threads", runtime.commit_threads, std::numeric_limits<size_t>::max()));
            runtime.max_pending_commits = static_cast<size_t>(positive_limit(
                "max_pending_commits", runtime.max_pending_commits, std::numeric_limits<size_t>::max()));
            runtime.max_pending_commit_bytes = positive_limit(
                "max_pending_commit_bytes", runtime.max_pending_commit_bytes,
                std::numeric_limits<uint64_t>::max());
            runtime.validate();
        }

        if (j.contains("local_segment")) {
            const auto& segment = j.at("local_segment");
            auto& experiment = cfg.local_segment;
            experiment.root = resolve(segment.at("root").get<std::string>());
            if (experiment.root.empty() || experiment.root.front() != '/')
                throw std::invalid_argument("storage.local_segment.root must resolve to an absolute directory");
            experiment.write_smtp = segment.value("write_smtp", false);
            auto limit = [&](const char* field, std::uint64_t fallback, std::uint64_t max) {
                if (!segment.contains(field)) return fallback;
                const auto& value = segment.at(field);
                if (!value.is_number_integer() ||
                    (!value.is_number_unsigned() && value.get<std::int64_t>() <= 0) ||
                    value.get<std::uint64_t>() == 0 || value.get<std::uint64_t>() > max)
                    throw std::invalid_argument(std::string("invalid storage.local_segment.") + field);
                return value.get<std::uint64_t>();
            };
            experiment.max_batch_records = static_cast<std::size_t>(limit("max_batch_records", experiment.max_batch_records, 128));
            experiment.max_segment_bytes = limit("max_segment_bytes", experiment.max_segment_bytes, 1ULL << 30);
            experiment.batch_wait_ms = static_cast<std::size_t>(limit("batch_wait_ms", experiment.batch_wait_ms, 100));
        }

        if (j.contains("s3")) {
            auto& s = j["s3"];
            cfg.s3.endpoint       = s.value("endpoint", cfg.s3.endpoint);
            cfg.s3.bucket         = s.value("bucket", cfg.s3.bucket);
            cfg.s3.access_key     = s.value("access_key", cfg.s3.access_key);
            cfg.s3.secret_key     = s.value("secret_key", cfg.s3.secret_key);
            cfg.s3.region         = s.value("region", cfg.s3.region);
            cfg.s3.timeout_ms     = s.value("timeout_ms", cfg.s3.timeout_ms);
            cfg.s3.use_path_style = s.value("use_path_style", cfg.s3.use_path_style);
            cfg.s3.split_smtp_attachments = s.value("split_smtp_attachments", cfg.s3.split_smtp_attachments);
            if (s.contains("split_upload_concurrency")) {
                const auto& value = s.at("split_upload_concurrency");
                if (!value.is_number_integer() ||
                    (!value.is_number_unsigned() && value.get<int64_t>() < 1) ||
                    value.get<uint64_t>() < 1 || value.get<uint64_t>() > 32)
                    throw std::invalid_argument("storage.s3.split_upload_concurrency must be an integer from 1 to 32");
                cfg.s3.split_upload_concurrency = value.get<std::size_t>();
            }
            cfg.s3.max_write_buffer_bytes = s.value("max_write_buffer_bytes",
                                                    cfg.s3.max_write_buffer_bytes);
        }

        if (j.contains("hdfs")) {
            auto& h = j["hdfs"];
            cfg.hdfs.endpoint    = h.value("endpoint", cfg.hdfs.endpoint);
            cfg.hdfs.base_path   = h.value("base_path", cfg.hdfs.base_path);
            cfg.hdfs.user        = h.value("user", cfg.hdfs.user);
            cfg.hdfs.timeout_ms  = h.value("timeout_ms", cfg.hdfs.timeout_ms);
            cfg.hdfs.replication = h.value("replication", cfg.hdfs.replication);
            cfg.hdfs.max_write_buffer_bytes = h.value("max_write_buffer_bytes",
                                                      cfg.hdfs.max_write_buffer_bytes);
        }

        if (j.contains("distributed")) {
            auto& d = j["distributed"];
            cfg.distributed.replica_count = d.value("replica_count", cfg.distributed.replica_count);
            if (d.contains("roots") && d["roots"].is_array()) {
                for (auto& r : d["roots"]) {
                    std::string p = resolve(r.get<std::string>());
                    if (!p.empty()) cfg.distributed.roots.push_back(p);
                }
            }
        }

        if (j.contains("body_routing"))
            cfg.body_routing = BodyRoutingConfig::from_json(j.at("body_routing"), base_dir);

        return cfg;
    }
};

} // namespace storage
} // namespace mail_system
#endif
