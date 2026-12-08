#pragma once

#include "mail_system/back/storage/mail_object_key_layout.h"

#include <functional>
#include <string_view>

namespace mail_system::storage {

inline constexpr std::string_view kSplitMailKeyPrefix = "mail-split-v1/";
inline bool is_split_mail_key(std::string_view key) {
    return key.substr(0, kSplitMailKeyPrefix.size()) == kSplitMailKeyPrefix;
}

class S3UploadBatcher;

// The inner provider handles opaque S3 objects; this adapter translates logical mail keys.
class S3SplitMailProvider final : public pr::storage::IStorageProvider, public IMailObjectKeyLayout {
public:
    using Put = std::function<bool(const std::string&, std::string_view, pr::IoError&)>;

    S3SplitMailProvider(std::shared_ptr<pr::storage::IStorageProvider> inner, Put put,
                        std::shared_ptr<S3UploadBatcher> uploads, std::size_t max_mail_bytes);

    std::string build_mail_body_key(std::uint64_t id) override;
    std::string build_smtp_mail_body_key(std::uint64_t id) override;
    std::string build_attachment_key(std::uint64_t id, const std::string& original_filename) override;

    bool ensure_ready(pr::IoError& error) override;
    bool append_binary(const std::string& key, const char* data, std::size_t size, pr::IoError& error) override;
    bool remove_object(const std::string& key, pr::IoError& error) override;
    std::unique_ptr<pr::IWriteStream> open_write(const std::string& key, pr::IoError& error) override;
    std::unique_ptr<pr::IDownloadStream> open_download(const std::string& key, pr::IoError& error) override;
    bool read_all(const std::string& key, std::string& out, pr::IoError& error) override;
    bool object_size(const std::string& key, std::uint64_t& size, pr::IoError& error) override;

    void async_open_read(const std::string& key, OpenReadCallback cb) override;
    void async_read_all(const std::string& key, ReadAllCallback cb) override;
    void async_object_size(const std::string& key, ObjectSizeCallback cb) override;

private:
    std::shared_ptr<pr::storage::IStorageProvider> inner_;
    Put put_;
    std::shared_ptr<S3UploadBatcher> uploads_;
    std::size_t max_mail_bytes_;
};

} // namespace mail_system::storage
