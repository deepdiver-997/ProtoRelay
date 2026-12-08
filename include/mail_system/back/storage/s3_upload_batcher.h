#ifndef MAIL_SYSTEM_BACK_STORAGE_S3_UPLOAD_BATCHER_H
#define MAIL_SYSTEM_BACK_STORAGE_S3_UPLOAD_BATCHER_H

#include "framework/storage/io_error.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <vector>

namespace mail_system::storage {

// Dedicated scheduler for blocking uploads. Individual operations must not wait for
// other work from this batcher. Parts from the same request may execute concurrently.
class S3UploadBatcher {
public:
    struct Limits {
        std::size_t max_groups = 64;
        std::size_t max_buffered_bytes = 64 * 1024 * 1024;
        std::size_t max_active_uploads = 4;
        // Seal up to this many initial uploads at a time across requests. A larger
        // request spans batches; this is not a limit on the size of one request.
        std::size_t max_batch_objects = 16;
        std::chrono::milliseconds batch_wait{2};
    };

    using IoError = ::pr::IoError;
    using Operation = std::function<bool(IoError&)>;
    using Completion = std::function<void(bool, const IoError&)>;

    struct Request {
        // Caller-supplied size of the payload retained by the request's closures.
        std::size_t retained_bytes = 0;
        std::vector<Operation> parts;
        Operation publish;
        Completion complete;
    };

    S3UploadBatcher();
    explicit S3UploadBatcher(Limits limits);
    ~S3UploadBatcher();

    S3UploadBatcher(const S3UploadBatcher&) = delete;
    S3UploadBatcher& operator=(const S3UploadBatcher&) = delete;

    // Thread-safe, with no waiting for capacity. A rejected request never runs an
    // operation or callback. The group/byte reservation covers queued, running and
    // completing work. Completion, if provided, runs once on an upload worker,
    // after all started operations settle. A failed part prevents publication and
    // discards any parts not yet assigned to workers.
    bool try_submit(Request request);

    // Stop admitting work, bypass the remaining batch delay, and wait for accepted
    // work and its callbacks before joining the workers. Idempotent; call from an
    // owner thread, never from an operation/callback. Destruction calls close();
    // callers must keep this object alive until their member calls have returned.
    void close();

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mail_system::storage

#endif // MAIL_SYSTEM_BACK_STORAGE_S3_UPLOAD_BATCHER_H
