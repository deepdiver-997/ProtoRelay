#pragma once

#include "framework/storage/i_object_metadata_cache.h"
#include "mail_system/back/storage/i_storage_provider.h"
#include "mail_system/back/storage/mail_object_key_layout.h"
#include "mail_system/back/storage/routed_mail_body_locator.h"

#include <unordered_map>

namespace mail_system::storage {

struct MailBodySource {
    MailBodySourceKind kind;
    std::shared_ptr<pr::storage::IStorageProvider> provider;
};

using MailBodySources = std::unordered_map<std::string, MailBodySource>;

// The shard still owns its legacy provider. Explicit locators use the same
// immutable registry on every shard, independently of the current SMTP writer.
class RoutedMailBodyProvider final : public pr::storage::IStorageProvider,
                                     public IMailObjectKeyLayout,
                                     public ILocalSegmentReader,
                                     public pr::storage::IObjectMetadataCache {
public:
    RoutedMailBodyProvider(std::shared_ptr<IStorageProvider> legacy,
                           std::shared_ptr<const MailBodySources> sources,
                           std::string smtp_write_source);

    bool has_active_smtp_writer() const { return !smtp_write_source_.empty(); }
    const std::string& smtp_write_source() const { return smtp_write_source_; }
    std::shared_ptr<IStorageProvider> smtp_write_provider() const;
    std::shared_ptr<RoutedMailBodyProvider> with_inbound_spool_writer(const std::string& source) const;
    bool accepts_committed(std::string_view locator, std::uint64_t mail_id) const;
    bool has_legacy_metadata_cache() const;

    bool ensure_ready(pr::IoError& error) override;
    std::string build_mail_body_key(std::uint64_t mail_id) override;
    std::string build_smtp_mail_body_key(std::uint64_t mail_id) override;
    std::string build_attachment_key(std::uint64_t mail_id, const std::string& name) override;
    bool append_binary(const std::string& key, const char* data, std::size_t size, pr::IoError& error) override;
    std::unique_ptr<pr::IWriteStream> open_write(const std::string& key, pr::IoError& error) override;
    bool remove_object(const std::string& key, pr::IoError& error) override;
    bool read_all(const std::string& key, std::string& out, pr::IoError& error) override;
    std::unique_ptr<pr::IReadStream> open_read(const std::string& key, pr::IoError& error) override;
    std::unique_ptr<pr::IDownloadStream> open_download(const std::string& key, pr::IoError& error) override;
    bool object_size(const std::string& key, std::uint64_t& size, pr::IoError& error) override;
    void async_read_all(const std::string& key, ReadAllCallback cb) override;
    void async_open_read(const std::string& key, OpenReadCallback cb) override;
    void async_object_size(const std::string& key, ObjectSizeCallback cb) override;
    bool load_metadata(const std::string& key, const std::string& name, std::string& value) override;
    bool save_metadata(const std::string& key, const std::string& name, const std::string& value) override;

private:
    struct Resolved {
        IStorageProvider* provider = nullptr;
        std::string key;
    };
    const MailBodySource* find_source(const RoutedMailBodyLocator& locator) const;
    Resolved resolve(const std::string& locator, pr::IoError& error) const;
    pr::storage::IObjectMetadataCache* legacy_cache() const;

    std::shared_ptr<IStorageProvider> legacy_;
    std::shared_ptr<const MailBodySources> sources_;
    std::string smtp_write_source_;
};

// An unconfigured process must not hand an envelope to a legacy filesystem
// or object provider, even if it happens to contain a colliding key.
inline bool can_use_mail_body_provider(const pr::storage::IStorageProvider* provider,
                                       std::string_view locator, std::uint64_t mail_id = 0) {
    if (!is_routed_mail_body_key(locator)) return true;
    const auto* route = dynamic_cast<const RoutedMailBodyProvider*>(provider);
    return route && (mail_id == 0 || route->accepts_committed(locator, mail_id));
}

} // namespace mail_system::storage
