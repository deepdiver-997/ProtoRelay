#include "mail_system/back/storage/s3_split_mail_provider.h"

#include "mail_system/back/storage/s3_upload_batcher.h"
#include "mail_system/back/storage/split_mail_format.h"

#include <openssl/rand.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <future>
#include <limits>
#include <stdexcept>

namespace mail_system::storage {
namespace {

using pr::IoError;
using pr::storage::IStorageProvider;

std::string body_key(std::uint64_t id) {
    std::array<unsigned char, 16> nonce{};
    if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1)
        throw std::runtime_error("cannot generate unique split-mail object key");
    constexpr char hex[] = "0123456789abcdef";
    std::string key = std::string(kSplitMailKeyPrefix) + std::to_string(id) + '-';
    for (const auto byte : nonce) {
        key += hex[byte >> 4];
        key += hex[byte & 15];
    }
    return key;
}

std::string part_key(const std::string& key, std::size_t index) {
    return key + "/part-" + std::to_string(index);
}

bool read_layout(std::string_view root, SplitMailLayout& layout, std::string_view& skeleton,
                 IoError& error) {
    if (decode_split_mail_root(root, layout, skeleton)) return true;
    error = IoError::retryable("missing or damaged split-mail root", EIO);
    return false;
}

bool read_split(IStorageProvider& inner, const std::string& key, std::string_view root,
                std::string& out, IoError& error) {
    SplitMailLayout layout;
    std::string_view skeleton;
    if (!read_layout(root, layout, skeleton, error)) return false;
    std::vector<std::string> parts(layout.parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (!inner.read_all(part_key(key, i), parts[i], error)) return false;
        if (parts[i].size() != layout.parts[i].length) {
            error = IoError::retryable("missing or truncated split-mail part", EIO);
            return false;
        }
    }
    if (restore_split_mail(layout, skeleton, parts, out)) return true;
    error = IoError::retryable("split-mail payload verification failed", EIO);
    return false;
}

struct PendingUpload {
    std::shared_ptr<IStorageProvider> inner;
    S3SplitMailProvider::Put put;
    std::string key;
    std::string raw;
    std::string root;
    std::vector<unsigned char> uploaded;
    std::atomic<bool> aborted{false};
    bool root_attempted = false;
    bool root_uploaded = false;

    bool send(const std::string& object, std::string_view bytes, IoError& error) const {
        if (aborted.load()) {
            error = IoError::retryable("split-mail upload canceled", ECANCELED);
            return false;
        }
        if (put(object, bytes, error)) return true;
        // Retry the same immutable, attempt-owned key and bytes, never another mail's key.
        return error.retryable() && !aborted.load() && put(object, bytes, error);
    }

    void clean_unpublished() const noexcept {
        // Once a root PUT has an unknown outcome, keep the objects for reconciliation.
        if (root_attempted && !root_uploaded) return;
        try {
            IoError ignored;
            if (root_uploaded && !inner->remove_object(key, ignored)) return;
            for (std::size_t i = 0; i < uploaded.size(); ++i)
                if (uploaded[i]) inner->remove_object(part_key(key, i), ignored);
        } catch (...) {
            // The attempt is not visible in the DB. Any remaining object is an orphan.
        }
    }
};

class SplitMailWriteStream final : public pr::IWriteStream {
public:
    SplitMailWriteStream(std::shared_ptr<IStorageProvider> inner, S3SplitMailProvider::Put put,
                         std::weak_ptr<S3UploadBatcher> uploads, std::string key, std::size_t limit)
        : uploads_(std::move(uploads)), limit_(limit), pending_(std::make_shared<PendingUpload>()) {
        pending_->inner = std::move(inner);
        pending_->put = std::move(put);
        pending_->key = std::move(key);
    }

    bool write_at(std::uint64_t offset, const char* data, std::size_t size, IoError& error) override {
        if (started_ || pending_->aborted.load() || offset != pending_->raw.size()) {
            error = IoError::permanent("invalid split-mail stream write");
            return false;
        }
        if (size > limit_ - pending_->raw.size()) {
            error = IoError::permanent("split-mail write buffer limit exceeded", EFBIG);
            return false;
        }
        if (size != 0) pending_->raw.append(data, size);
        return true;
    }

    bool commit(IoError& error) override {
        auto promise = std::make_shared<std::promise<std::pair<bool, IoError>>>();
        auto done = promise->get_future();
        commit_async([promise](bool ok, const IoError& err) { promise->set_value({ok, err}); });
        auto result = done.get();
        error = std::move(result.second);
        return result.first;
    }

    void commit_async(CommitCallback cb) override {
        auto uploads = uploads_.lock();
        if (!uploads || started_ || pending_->aborted.load()) {
            if (cb) cb(false, IoError::retryable("split-mail commit is not available"));
            return;
        }
        started_ = true;
        auto& raw = pending_->raw;
        const auto layout = plan_split_mail(raw);
        pending_->root = encode_split_mail_root(raw, layout);
        if (pending_->root.empty()) {
            if (cb) cb(false, IoError::retryable("cannot encode split-mail root", EIO));
            return;
        }
        // A raw-format root is the only payload in that variant.
        if (layout.parts.empty()) std::string{}.swap(raw);
        pending_->uploaded.resize(layout.parts.size());
        S3UploadBatcher::Request request;
        request.retained_bytes = raw.capacity() + pending_->root.capacity();
        for (std::size_t i = 0; i < layout.parts.size(); ++i) {
            const auto& part = layout.parts[i];
            request.parts.push_back([pending = pending_, i, offset = part.offset, length = part.length](IoError& err) {
                const auto bytes = std::string_view(pending->raw).substr(offset, length);
                const bool ok = pending->send(part_key(pending->key, i), bytes, err);
                pending->uploaded[i] = ok;
                return ok;
            });
        }
        request.publish = [pending = pending_](IoError& err) {
            if (pending->aborted.load()) {
                err = IoError::retryable("split-mail publication canceled", ECANCELED);
                return false;
            }
            pending->root_attempted = true;
            return pending->root_uploaded = pending->send(pending->key, pending->root, err);
        };
        request.complete = [pending = pending_, cb](bool ok, const IoError& error) {
            const bool canceled = pending->aborted.load();
            if (!ok || canceled) pending->clean_unpublished();
            // The next stages only need the logical key, not the buffered payloads.
            std::string{}.swap(pending->raw);
            std::string{}.swap(pending->root);
            if (cb) {
                if (canceled) cb(false, IoError::retryable("split-mail commit canceled", ECANCELED));
                else cb(ok, error);
            }
        };
        if (!uploads->try_submit(std::move(request))) {
            std::string{}.swap(pending_->raw);
            std::string{}.swap(pending_->root);
            if (cb) cb(false, IoError::retryable("split-mail upload queue is full or closed", EBUSY));
        }
    }

    void abort() noexcept override { pending_->aborted.store(true); }

private:
    std::weak_ptr<S3UploadBatcher> uploads_;
    std::size_t limit_;
    std::shared_ptr<PendingUpload> pending_;
    bool started_ = false;
};

} // namespace

S3SplitMailProvider::S3SplitMailProvider(std::shared_ptr<IStorageProvider> inner, Put put,
                                       std::shared_ptr<S3UploadBatcher> uploads, std::size_t max_mail_bytes)
    : inner_(std::move(inner)), put_(std::move(put)), uploads_(std::move(uploads)),
      max_mail_bytes_(max_mail_bytes) {}

std::string S3SplitMailProvider::build_mail_body_key(std::uint64_t id) {
    return storage::build_mail_body_key(inner_, id);
}

std::string S3SplitMailProvider::build_smtp_mail_body_key(std::uint64_t id) {
    return uploads_ ? body_key(id) : build_mail_body_key(id);
}

std::string S3SplitMailProvider::build_attachment_key(std::uint64_t id, const std::string& name) {
    return storage::build_attachment_key(inner_, id, name);
}

bool S3SplitMailProvider::ensure_ready(IoError& error) { return inner_->ensure_ready(error); }

bool S3SplitMailProvider::append_binary(const std::string& key, const char* data,
                                        std::size_t size, IoError& error) {
    if (!is_split_mail_key(key)) return inner_->append_binary(key, data, size, error);
    error = IoError::permanent("cannot append to a versioned split-mail object");
    return false;
}

bool S3SplitMailProvider::remove_object(const std::string& key, IoError& error) {
    if (!is_split_mail_key(key)) return inner_->remove_object(key, error);
    std::string root;
    if (!inner_->read_all(key, root, error)) return false;
    // The S3 one-shot GET represents a missing key with an empty successful response.
    if (root.empty()) return true;
    SplitMailLayout layout;
    std::string_view skeleton;
    if (!read_layout(root, layout, skeleton, error)) return false;
    for (std::size_t i = 0; i < layout.parts.size(); ++i)
        if (!inner_->remove_object(part_key(key, i), error)) return false;
    return inner_->remove_object(key, error);
}

std::unique_ptr<pr::IWriteStream> S3SplitMailProvider::open_write(const std::string& key, IoError& error) {
    if (!is_split_mail_key(key)) return inner_->open_write(key, error);
    if (!uploads_ || !put_) {
        error = IoError::permanent("split-mail writes are disabled on this provider");
        return nullptr;
    }
    return std::make_unique<SplitMailWriteStream>(inner_, put_, uploads_, key, max_mail_bytes_);
}

std::unique_ptr<pr::IDownloadStream> S3SplitMailProvider::open_download(const std::string& key, IoError& error) {
    return inner_->open_download(key, error);
}

bool S3SplitMailProvider::read_all(const std::string& key, std::string& out, IoError& error) {
    if (!is_split_mail_key(key)) return inner_->read_all(key, out, error);
    out.clear();
    std::string root;
    return inner_->read_all(key, root, error) && read_split(*inner_, key, root, out, error);
}

bool S3SplitMailProvider::object_size(const std::string& key, std::uint64_t& size, IoError& error) {
    if (!is_split_mail_key(key)) return inner_->object_size(key, size, error);
    size = 0;
    std::string root;
    SplitMailLayout layout;
    std::string_view skeleton;
    if (!inner_->read_all(key, root, error) || !read_layout(root, layout, skeleton, error)) return false;
    size = layout.raw_size;
    return true;
}

void S3SplitMailProvider::async_open_read(const std::string& key, OpenReadCallback cb) {
    if (!is_split_mail_key(key)) {
        inner_->async_open_read(key, std::move(cb));
        return;
    }
    async_read_all(key, [cb = std::move(cb)](bool ok, std::string bytes, const IoError& error) mutable {
        if (cb) cb(ok ? std::make_unique<pr::BufferedReadStream>(std::move(bytes)) : nullptr, error);
    });
}

void S3SplitMailProvider::async_read_all(const std::string& key, ReadAllCallback cb) {
    if (!is_split_mail_key(key)) {
        inner_->async_read_all(key, std::move(cb));
        return;
    }
    inner_->async_read_all(key, [inner = inner_, key, cb = std::move(cb)]
                           (bool ok, std::string root, const IoError& error) mutable {
        IoError result = error;
        std::string raw;
        const bool restored = ok && read_split(*inner, key, root, raw, result);
        if (cb) cb(restored, std::move(raw), result);
    });
}

void S3SplitMailProvider::async_object_size(const std::string& key, ObjectSizeCallback cb) {
    if (!is_split_mail_key(key)) {
        inner_->async_object_size(key, std::move(cb));
        return;
    }
    inner_->async_read_all(key, [cb = std::move(cb)](bool ok, std::string root, const IoError& error) mutable {
        IoError result = error;
        SplitMailLayout layout;
        std::string_view skeleton;
        const bool found = ok && read_layout(root, layout, skeleton, result);
        if (cb) cb(found, found ? layout.raw_size : 0, result);
    });
}

} // namespace mail_system::storage
