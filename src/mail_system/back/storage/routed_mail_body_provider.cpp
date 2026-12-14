#include "mail_system/back/storage/routed_mail_body_provider.h"

#include <stdexcept>

namespace mail_system::storage {

RoutedMailBodyProvider::RoutedMailBodyProvider(std::shared_ptr<IStorageProvider> legacy,
                                               std::shared_ptr<const MailBodySources> sources,
                                               std::string smtp_write_source)
    : legacy_(std::move(legacy)), sources_(std::move(sources)), smtp_write_source_(std::move(smtp_write_source)) {
    if (!legacy_ || !sources_ || (has_active_smtp_writer() && !smtp_write_provider()))
        throw std::invalid_argument("incomplete mail body source routing");
}

std::shared_ptr<pr::storage::IStorageProvider> RoutedMailBodyProvider::smtp_write_provider() const {
    if (!has_active_smtp_writer()) return {};
    const auto pos = sources_->find(smtp_write_source_);
    return pos == sources_->end() ? nullptr : pos->second.provider;
}

const MailBodySource* RoutedMailBodyProvider::find_source(const RoutedMailBodyLocator& locator) const {
    const auto pos = sources_->find(std::string(locator.store_id));
    if (pos == sources_->end() || pos->second.kind != locator.kind || !pos->second.provider) return nullptr;
    return &pos->second;
}

std::shared_ptr<RoutedMailBodyProvider> RoutedMailBodyProvider::with_inbound_spool_writer(const std::string& source) const {
    if (has_active_smtp_writer()) return {};
    const auto it = sources_->find(source);
    if (it == sources_->end() || it->second.kind != MailBodySourceKind::local_file || !it->second.provider) return {};
    return std::make_shared<RoutedMailBodyProvider>(legacy_, sources_, source);
}

bool RoutedMailBodyProvider::accepts_committed(std::string_view locator, std::uint64_t mail_id) const {
    RoutedMailBodyLocator parsed;
    return parse_routed_mail_body_locator(locator, parsed) && parsed.mail_id == mail_id && find_source(parsed);
}

RoutedMailBodyProvider::Resolved RoutedMailBodyProvider::resolve(const std::string& locator, pr::IoError& error) const {
    if (!is_routed_mail_body_key(locator)) {
        if (!is_local_segment_key(locator) || dynamic_cast<ILocalSegmentReader*>(legacy_.get()))
            return {legacy_.get(), locator};
        error = pr::IoError::permanent("legacy segment reader is unavailable");
        return {};
    }
    RoutedMailBodyLocator parsed;
    if (parse_routed_mail_body_locator(locator, parsed)) {
        if (const auto* source = find_source(parsed)) return {source->provider.get(), std::string(parsed.key)};
    }
    error = pr::IoError::permanent("invalid or unavailable mail body source");
    return {};
}

bool RoutedMailBodyProvider::ensure_ready(pr::IoError& error) { return legacy_->ensure_ready(error); }

std::string RoutedMailBodyProvider::build_mail_body_key(std::uint64_t id) {
    return storage::build_mail_body_key(legacy_, id);
}

std::string RoutedMailBodyProvider::build_smtp_mail_body_key(std::uint64_t id) {
    if (has_active_smtp_writer()) throw std::logic_error("routed SMTP writer must pin its source");
    if (auto* layout = dynamic_cast<IMailObjectKeyLayout*>(legacy_.get())) return layout->build_smtp_mail_body_key(id);
    return {};
}

std::string RoutedMailBodyProvider::build_attachment_key(std::uint64_t id, const std::string& name) {
    return storage::build_attachment_key(legacy_, id, name);
}

bool RoutedMailBodyProvider::append_binary(const std::string& key, const char* data, std::size_t size,
                                           pr::IoError& error) {
    if (!is_routed_mail_body_key(key)) return legacy_->append_binary(key, data, size, error);
    error = pr::IoError::permanent("cannot append to a routed mail body");
    return false;
}

std::unique_ptr<pr::IWriteStream> RoutedMailBodyProvider::open_write(const std::string& key, pr::IoError& error) {
    if (!is_routed_mail_body_key(key)) return legacy_->open_write(key, error);
    error = pr::IoError::permanent("cannot reopen a routed mail body for writing");
    return nullptr;
}

bool RoutedMailBodyProvider::remove_object(const std::string& key, pr::IoError& error) {
    if (!is_routed_mail_body_key(key)) return legacy_->remove_object(key, error);
    RoutedMailBodyLocator parsed;
    if (!has_active_smtp_writer() || !parse_routed_mail_body_locator(key, parsed) || parsed.store_id != smtp_write_source_) {
        error = pr::IoError::permanent("routed mail body is not owned by this writer");
        return false;
    }
    auto target = resolve(key, error);
    return target.provider && target.provider->remove_object(target.key, error);
}

bool RoutedMailBodyProvider::read_all(const std::string& key, std::string& out, pr::IoError& error) {
    auto source = resolve(key, error);
    if (source.provider) return source.provider->read_all(source.key, out, error);
    out.clear();
    return false;
}

std::unique_ptr<pr::IReadStream> RoutedMailBodyProvider::open_read(const std::string& key, pr::IoError& error) {
    auto source = resolve(key, error);
    return source.provider ? source.provider->open_read(source.key, error) : nullptr;
}

std::unique_ptr<pr::IDownloadStream> RoutedMailBodyProvider::open_download(const std::string& key, pr::IoError& error) {
    auto source = resolve(key, error);
    if (!source.provider) return nullptr;
    if (is_routed_mail_body_key(key) && is_split_mail_key(source.key)) {
        error = pr::IoError::permanent("split mail does not support bounded downloads");
        return nullptr;
    }
    return source.provider->open_download(source.key, error);
}

bool RoutedMailBodyProvider::object_size(const std::string& key, std::uint64_t& size, pr::IoError& error) {
    auto source = resolve(key, error);
    return source.provider && source.provider->object_size(source.key, size, error);
}

void RoutedMailBodyProvider::async_read_all(const std::string& key, ReadAllCallback cb) {
    pr::IoError error;
    auto source = resolve(key, error);
    if (source.provider) source.provider->async_read_all(source.key, std::move(cb));
    else if (cb) cb(false, {}, error);
}

void RoutedMailBodyProvider::async_open_read(const std::string& key, OpenReadCallback cb) {
    pr::IoError error;
    auto source = resolve(key, error);
    if (source.provider) source.provider->async_open_read(source.key, std::move(cb));
    else if (cb) cb(nullptr, error);
}

void RoutedMailBodyProvider::async_object_size(const std::string& key, ObjectSizeCallback cb) {
    pr::IoError error;
    auto source = resolve(key, error);
    if (source.provider) source.provider->async_object_size(source.key, std::move(cb));
    else if (cb) cb(false, 0, error);
}

pr::storage::IObjectMetadataCache* RoutedMailBodyProvider::legacy_cache() const {
    return dynamic_cast<pr::storage::IObjectMetadataCache*>(legacy_.get());
}

bool RoutedMailBodyProvider::has_legacy_metadata_cache() const { return legacy_cache() != nullptr; }

bool RoutedMailBodyProvider::load_metadata(const std::string& key, const std::string& name, std::string& value) {
    auto* cache = legacy_cache();
    return cache && !is_routed_mail_body_key(key) && cache->load_metadata(key, name, value);
}

bool RoutedMailBodyProvider::save_metadata(const std::string& key, const std::string& name, const std::string& value) {
    auto* cache = legacy_cache();
    return cache && !is_routed_mail_body_key(key) && cache->save_metadata(key, name, value);
}

} // namespace mail_system::storage
