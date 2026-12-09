#pragma once

#include "framework/storage/i_object_metadata_cache.h"
#include "mail_system/back/storage/mail_body_key.h"
#include "mail_system/back/storage/mail_object_key_layout.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <sys/types.h>

namespace mail_system::storage {

struct LocalSegmentStorageConfig {
    std::string root; // a writer may create this leaf; its parent must exist
    bool write_smtp = false;
    std::size_t max_batch_records = 16;
    std::uint64_t max_segment_bytes = 64ULL * 1024 * 1024;
    std::size_t batch_wait_ms = 2;
    std::size_t max_mail_bytes = 10 * 1024 * 1024; // SMTP DATA limit
    std::size_t max_buffered_bytes = 64 * 1024 * 1024; // allocated payload blocks, all phases
    std::size_t max_open_streams = 256; // includes admitted commits
    std::size_t max_pending_records = 128; // queued and in-flight
    std::uint64_t max_pending_bytes = 64ULL * 1024 * 1024; // includes framing
    std::uint64_t max_batch_bytes = 16ULL * 1024 * 1024; // includes framing
};

class ILocalSegmentCommittedKey {
public:
    virtual ~ILocalSegmentCommittedKey() = default;
    virtual std::string committed_key() const = 0;
};

struct LocalSegmentStats {
    std::uint64_t records = 0;
    std::uint64_t file_syncs = 0;
    std::uint64_t dir_syncs = 0;
    std::size_t peak_buffered_bytes = 0;
    std::size_t buffered_bytes = 0;
};

// Optional seams for deterministic fault injection. Empty operations use POSIX.
// Sync is only invoked for commit barriers (not for startup/root provisioning).
struct LocalSegmentIo {
    std::function<ssize_t(int, const void*, std::size_t, off_t)> pwrite;
    std::function<int(int, bool directory)> sync;
};

class LocalSegmentProvider final : public pr::storage::IStorageProvider,
                                   public IMailObjectKeyLayout,
                                   public ILocalSegmentReader,
                                   public pr::storage::IObjectMetadataCache {
public:
    LocalSegmentProvider(std::shared_ptr<pr::storage::IStorageProvider> inner,
                         const LocalSegmentStorageConfig& config, LocalSegmentIo io = {});
    ~LocalSegmentProvider() override;
    LocalSegmentProvider(const LocalSegmentProvider&) = delete;
    LocalSegmentProvider& operator=(const LocalSegmentProvider&) = delete;

    // Close writer admission and drain accepted commits/completion handoffs. A
    // callback on the writer itself can request shutdown but cannot self-join.
    void close() noexcept;
    LocalSegmentStats stats() const;

    std::string build_mail_body_key(std::uint64_t id) override;
    std::string build_smtp_mail_body_key(std::uint64_t id) override;
    std::string build_attachment_key(std::uint64_t id, const std::string& name) override;

    bool ensure_ready(pr::IoError& error) override;
    bool load_metadata(const std::string& key, const std::string& name, std::string& value) override;
    bool save_metadata(const std::string& key, const std::string& name, const std::string& value) override;
    bool append_binary(const std::string& key, const char* data, std::size_t size, pr::IoError& error) override;
    bool remove_object(const std::string& key, pr::IoError& error) override;
    std::unique_ptr<pr::IWriteStream> open_write(const std::string& key, pr::IoError& error) override;
    std::unique_ptr<pr::IReadStream> open_read(const std::string& key, pr::IoError& error) override;
    std::unique_ptr<pr::IDownloadStream> open_download(const std::string& key, pr::IoError& error) override;
    bool read_all(const std::string& key, std::string& out, pr::IoError& error) override;
    bool object_size(const std::string& key, std::uint64_t& size, pr::IoError& error) override;

    void async_open_read(const std::string& key, OpenReadCallback cb) override;
    void async_read_all(const std::string& key, ReadAllCallback cb) override;
    void async_object_size(const std::string& key, ObjectSizeCallback cb) override;

private:
    struct State;
    std::shared_ptr<pr::storage::IStorageProvider> inner_;
    std::shared_ptr<State> state_;
};

std::shared_ptr<LocalSegmentProvider> make_local_segment_provider(
    std::shared_ptr<pr::storage::IStorageProvider> inner, const LocalSegmentStorageConfig& config);

} // namespace mail_system::storage
