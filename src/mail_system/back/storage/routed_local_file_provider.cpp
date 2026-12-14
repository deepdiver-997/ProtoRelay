#include "mail_system/back/storage/routed_local_file_provider.h"

#include "framework/storage/local_file_write_stream.h"
#include "mail_system/back/storage/mail_object_key_layout.h"
#include "mail_system/back/storage/routed_mail_body_locator.h"

#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>
#include <stdexcept>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mail_system::storage {
namespace {

using pr::IoError;

class LocalDownload final : public pr::IDownloadStream {
public:
    ~LocalDownload() override { if (fd_ >= 0) ::close(fd_); }

    bool open(int directory, const std::string& name, IoError& error) {
        do {
            fd_ = ::openat(directory, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        } while (fd_ < 0 && errno == EINTR);
        if (fd_ < 0) {
            error = IoError::from_errno("cannot open routed local object", name);
            return false;
        }
        struct stat st {};
        if (::fstat(fd_, &st) != 0) {
            error = IoError::from_errno("cannot stat routed local object", name);
            return false;
        }
        if (!S_ISREG(st.st_mode) || st.st_size < 0) {
            error = IoError::permanent("routed local object is not a regular file", EINVAL);
            return false;
        }
        size_ = static_cast<std::uint64_t>(st.st_size);
        return true;
    }

    std::uint64_t size() const override { return size_; }

    bool read_at(std::uint64_t offset, char* buffer, std::size_t capacity,
                 std::size_t& count, IoError& error) override {
        error = {};
        count = 0;
        if (offset > size_) {
            error = IoError::permanent("download offset exceeds routed local object size", EINVAL);
            return false;
        }
        const auto wanted = static_cast<std::size_t>(std::min<std::uint64_t>(capacity, size_ - offset));
        while (count < wanted) {
            const auto chunk = std::min(wanted - count, static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
            const auto got = ::pread(fd_, buffer + count, chunk, static_cast<off_t>(offset + count));
            if (got < 0) {
                if (errno == EINTR) continue;
                error = IoError::from_errno("cannot read routed local object");
                return false;
            }
            if (got == 0) {
                error = IoError::retryable("routed local object changed during read", EIO);
                return false;
            }
            count += static_cast<std::size_t>(got);
        }
        return true;
    }

private:
    int fd_ = -1;
    std::uint64_t size_ = 0;
};

class RoutedLocalFileProvider final : public pr::storage::IStorageProvider, public IMailObjectKeyLayout {
public:
    RoutedLocalFileProvider(const std::string& root, bool write_smtp,
                            std::shared_ptr<pr::LocalStorageRuntime> runtime)
        : write_smtp_(write_smtp), runtime_(std::move(runtime)) {
        if (root.empty() || root.front() != '/' || root.find('\0') != std::string::npos) {
            root_error_ = IoError::permanent("routed local storage root must be an absolute directory", EINVAL);
            return;
        }
        do {
            directory_ = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        } while (directory_ < 0 && errno == EINTR);
        if (directory_ < 0) root_error_ = IoError::from_errno("cannot open routed local storage root", root);
    }

    ~RoutedLocalFileProvider() override { if (directory_ >= 0) ::close(directory_); }

    bool ensure_ready(IoError& error) override {
        error = root_error_;
        return directory_ >= 0;
    }

    std::string build_mail_body_key(std::uint64_t id) override {
        if (!write_smtp_ || id == 0) return {};
        std::array<unsigned char, 16> nonce{};
        if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1)
            throw std::runtime_error("cannot generate unique routed local file key");
        constexpr char hex[] = "0123456789abcdef";
        auto key = std::string(kRoutedFileKeyPrefix) + std::to_string(id) + '/';
        for (auto byte : nonce) {
            key += hex[byte >> 4];
            key += hex[byte & 15];
        }
        return key;
    }

    std::string build_attachment_key(std::uint64_t, const std::string&) override { return {}; }

    bool append_binary(const std::string&, const char*, std::size_t, IoError& error) override {
        error = IoError::permanent("routed local objects cannot be appended to", ENOTSUP);
        return false;
    }

    std::unique_ptr<pr::IWriteStream> open_write(const std::string& key, IoError& error) override {
        if (!write_smtp_) {
            error = IoError::permanent("routed local storage is read-only", EROFS);
            return nullptr;
        }
        const auto name = resolve(key, error);
        return name.empty() ? nullptr : pr::LocalFileWriteStream::open_exclusive_at(directory_, name, error, runtime_);
    }

    bool remove_object(const std::string& key, IoError& error) override {
        if (!write_smtp_) {
            error = IoError::permanent("routed local storage is read-only", EROFS);
            return false;
        }
        const auto name = resolve(key, error);
        if (name.empty()) return false;
        // The owner calls this after a proven no-append rejection or a matching
        // dedup receipt. Sync even after ENOENT to reconcile an earlier unlink
        // whose directory sync failed before a journal checkpoint.
        struct stat st {};
        if (::fstatat(directory_, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
            if (!S_ISREG(st.st_mode)) {
                error = IoError::permanent("routed local object is not a regular file", EINVAL);
                return false;
            }
            if (::unlinkat(directory_, name.c_str(), 0) != 0 && errno != ENOENT) {
                error = IoError::from_errno("cannot remove routed local object", name);
                return false;
            }
        } else if (errno != ENOENT) {
            error = IoError::from_errno("cannot stat routed local object for removal", name);
            return false;
        }
        int result;
        do { result = ::fsync(directory_); } while (result < 0 && errno == EINTR);
        if (result != 0) error = IoError::from_errno("cannot sync routed local object removal", name);
        return result == 0;
    }

    std::unique_ptr<pr::IDownloadStream> open_download(const std::string& key, IoError& error) override {
        const auto name = resolve(key, error);
        if (name.empty()) return nullptr;
        auto stream = std::make_unique<LocalDownload>();
        if (!stream->open(directory_, name, error)) return nullptr;
        return stream;
    }

    bool object_size(const std::string& key, std::uint64_t& size, IoError& error) override {
        auto stream = open_download(key, error);
        if (!stream) return false;
        size = stream->size();
        return true;
    }

    bool read_all(const std::string& key, std::string& out, IoError& error) override {
        auto stream = open_download(key, error);
        if (!stream) {
            out.clear();
            return false;
        }
        std::string data;
        if (stream->size() > data.max_size()) {
            out.clear();
            error = IoError::permanent("routed local object is too large for read_all", EFBIG);
            return false;
        }
        data.resize(static_cast<std::size_t>(stream->size()));
        std::size_t count;
        if (!stream->read_at(0, data.data(), data.size(), count, error)) {
            out.clear();
            return false;
        }
        out = std::move(data);
        return true;
    }

private:
    std::string resolve(const std::string& key, IoError& error) {
        std::uint64_t id = 0;
        if (!parse_routed_file_key(key, id)) {
            error = IoError::permanent("invalid routed local file key", EINVAL);
            return {};
        }
        if (!ensure_ready(error)) return {};
        return std::to_string(id) + '-' + key.substr(key.rfind('/') + 1);
    }

    const bool write_smtp_;
    const std::shared_ptr<pr::LocalStorageRuntime> runtime_;
    int directory_ = -1;
    IoError root_error_;
};

} // namespace

std::shared_ptr<pr::storage::IStorageProvider> make_routed_local_file_provider(
    std::string root, bool write_smtp, std::shared_ptr<pr::LocalStorageRuntime> runtime) {
    return std::make_shared<RoutedLocalFileProvider>(root, write_smtp, std::move(runtime));
}

} // namespace mail_system::storage
