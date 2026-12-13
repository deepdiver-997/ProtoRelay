#ifndef MAIL_SYSTEM_STORAGE_MAIL_BODY_WRITER_H
#define MAIL_SYSTEM_STORAGE_MAIL_BODY_WRITER_H

#include "mail_system/back/storage/i_storage_provider.h"
#include "mail_system/back/storage/local_segment_locator.h"
#include "mail_system/back/storage/mail_object_key_layout.h"
#include "mail_system/back/storage/routed_mail_body_provider.h"

#include <atomic>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mail_system {
namespace storage {

struct CommittedMailBody {
    std::string locator;
    bool requires_provider = false;
    bool requires_confirmed_publication = false;
    bool skip_read_without_metadata_or_verification = false;
};

// 邮件正文的缓冲写入器：固定容量缓冲 + 单一偏移量 + RAII 兜底。
//
// 取代了此前散落在 SmtpsSession 里的 expand_buffer / flush_buffer_to_disk /
// async_flush_buffer_to_disk / wait_for_async_writes / flush_body_and_wait 五件套。
// 三条关键设计：
//   1. offset_ 是文件位置的唯一真相，且只在 emit() 一处推进 —— 写错位在结构上无法表达。
//   2. 写入保持同步和单写者顺序，只有 commit 可以异步卸载；page cache 写入
//      也可能阻塞，不能将它当成无成本的纯内存操作。
//   3. 未 commit 就析构 = abort，半成品文件不会留在盘上被当成正常邮件解析。
//
// 非线程安全：刻意如此。单个会话的正文只允许一个写者。
class MailBodyWriter {
public:
    static constexpr std::size_t DEFAULT_BUFFER_SIZE = 64 * 1024;

    explicit MailBodyWriter(std::unique_ptr<IWriteStream> stream,
                            std::size_t buffer_capacity = DEFAULT_BUFFER_SIZE)
        : stream_(std::move(stream)),
          buffer_(buffer_capacity == 0 ? DEFAULT_BUFFER_SIZE : buffer_capacity) {}

    // Retain an open failure until the protocol has consumed DATA and can reply.
    explicit MailBodyWriter(IoError error) : failure_(std::move(error)), failed_(true) {}

    ~MailBodyWriter() { abort(); }

    MailBodyWriter(const MailBodyWriter&) = delete;
    MailBodyWriter& operator=(const MailBodyWriter&) = delete;

    // A storage open failure is retained until DATA_END instead of exposing an
    // unusable locator or permitting fallback for a configured provider.
    static std::shared_ptr<MailBodyWriter> open_smtp(
        const std::shared_ptr<pr::storage::IStorageProvider>& provider,
        std::uint64_t mail_id, const std::string& legacy_root) {
        try {
            std::string locator;
            auto target = provider;
            auto route = std::dynamic_pointer_cast<const RoutedMailBodyProvider>(provider);
            if (route && route->has_active_smtp_writer()) target = route->smtp_write_provider();
            else route.reset();
            if (target) {
                auto* layout = dynamic_cast<IMailObjectKeyLayout*>(target.get());
                if (!layout) {
                    return std::make_shared<MailBodyWriter>(
                        IoError::permanent("storage provider has no mail object key layout"));
                }
                locator = layout->build_smtp_mail_body_key(mail_id);
            } else {
                locator = normalize_mail_storage_root(legacy_root) + std::to_string(mail_id);
            }
            if (locator.empty() || (route && !is_pending_local_segment_key(locator) &&
                !route->accepts_committed(make_routed_mail_body_locator(route->smtp_write_source(), locator), mail_id))) {
                return std::make_shared<MailBodyWriter>(IoError::permanent("invalid SMTP body write locator"));
            }
            IoError error;
            std::unique_ptr<IWriteStream> stream;
            if (target) stream = target->open_write(locator, error);
            else stream = LocalFileWriteStream::open(locator, error);
            if (!stream) {
                if (error.message.empty() && error.code == 0) error.message = "no mail body write stream";
                return std::make_shared<MailBodyWriter>(std::move(error));
            }
            auto writer = std::make_shared<MailBodyWriter>(std::move(stream));
            writer->smtp_provider_ = std::move(target);
            writer->smtp_route_ = std::move(route);
            writer->smtp_mail_id_ = mail_id;
            writer->smtp_open_locator_ = std::move(locator);
            return writer;
        } catch (const std::exception& error) {
            return std::make_shared<MailBodyWriter>(IoError::retryable(error.what(), EIO));
        } catch (...) {
            return std::make_shared<MailBodyWriter>(IoError::retryable("cannot open mail body write stream", EIO));
        }
    }

    bool valid() const { return static_cast<bool>(stream_); }
    bool committed() const { return committed_; }
    // 底层写入是否已失败。失败后 write/commit 恒返回 false，
    // 调用方（如 SmtpsSession::append_body_data）据此对后续数据只丢弃不再重试。
    bool failed() const { return failed_; }

    // 已接收的正文总字节数（含尚未刷盘的缓冲部分）。
    std::uint64_t bytes_total() const { return offset_ + buffer_used_; }

    bool write(const char* data, std::size_t size, IoError& error) {
        if (commit_pending_) {
            error = IoError::retryable("mail body commit is in progress", EBUSY);
            return false;
        }
        if (failed_) {
            error = failure_.value_or(IoError::permanent("mail body writer already failed"));
            return false;
        }
        if (!stream_) {
            error = IoError::permanent("mail body writer has no write stream");
            return false;
        }
        if (!data || size == 0) {
            return true;
        }

        if (buffer_used_ + size > buffer_.size() && !flush(error)) {
            return false;
        }
        // 刷过之后仍放不下，说明单块就超过缓冲容量：直穿，省掉一次无谓的拷贝。
        // 走的仍是 emit()，同样推进 offset_，不是特例分支。
        if (size > buffer_.size()) {
            return emit(data, size, error);
        }

        std::memcpy(buffer_.data() + buffer_used_, data, size);
        buffer_used_ += size;
        return true;
    }

    // 冲刷剩余缓冲并持久化。返回 true 后才可以回 250。
    bool commit(IoError& error) {
        if (commit_pending_) {
            error = IoError::retryable("mail body commit is in progress", EBUSY);
            return false;
        }
        if (committed_) {
            return true;
        }
        if (failed_) {
            error = failure_.value_or(IoError::permanent("mail body writer already failed"));
            return false;
        }
        if (!stream_) {
            error = IoError::permanent("mail body writer has no write stream");
            return false;
        }
        if (!flush(error)) {
            return false;
        }
        if (!stream_->commit(error)) {
            failure_ = error;
            failed_ = true;
            return false;
        }
        committed_ = true;
        return true;
    }

    // flush 仍可能执行同步 pwrite；持久化可由底层流卸载。指定 dispatcher
    // 时，在该 executor 上更新结果并续跑业务。调用方必须持有 writer 到回调
    // 返回，不能只保活内层流；abort 可以请求取消，但不保证中断在途 syscall。
    void commit_async(IWriteStream::CommitCallback cb,
                      IWriteStream::CompletionDispatcher dispatcher = {}) {
        if (commit_pending_) {
            if (cb) cb(false, IoError::retryable("mail body commit is in progress", EBUSY));
            return;
        }
        if (committed_) {
            if (cb) cb(true, IoError{});
            return;
        }
        if (failed_) {
            if (cb) cb(false, failure_.value_or(IoError::permanent("mail body writer already failed")));
            return;
        }
        if (!stream_) {
            failed_ = true;
            if (cb) cb(false, IoError::permanent("mail body writer has no write stream"));
            return;
        }
        IoError error;
        if (!flush(error)) {
            if (cb) cb(false, std::move(error));
            return;
        }
        commit_pending_ = true;
        try {
            stream_->commit_async_on(std::move(dispatcher),
                [this, cb = std::move(cb)](bool ok, const IoError& err) mutable {
                    auto result = err;
                    if (aborted_) {
                        ok = false;
                        result = IoError::retryable("mail body commit cancelled", ECANCELED);
                    }
                    committed_ = ok;
                    failed_ = !ok;
                    commit_pending_ = false;
                    if (cb) cb(ok, result);
                });
        } catch (...) {
            commit_pending_ = false;
            failed_ = true;
            throw;
        }
    }

    // SMTP only: durability alone is insufficient. The stream may assign
    // the publishable locator at commit time. As with commit_async, the
    // caller must keep this writer alive through completion.
    void commit_body_async(std::function<void(std::optional<CommittedMailBody>, const IoError&)> cb,
                           IWriteStream::CompletionDispatcher dispatcher = {}) {
        if (commit_pending_) {
            if (cb) cb(std::nullopt, IoError::retryable("mail body commit is in progress", EBUSY));
            return;
        }
        if (smtp_committed_body_) {
            if (cb) cb(smtp_committed_body_, IoError{});
            return;
        }
        if (failed_) {
            if (cb) cb(std::nullopt, failure_.value_or(IoError::permanent("mail body writer already failed")));
            return;
        }
        if (aborted_) {
            if (cb) cb(std::nullopt, IoError::retryable("mail body commit cancelled", ECANCELED));
            return;
        }
        if (!stream_ || smtp_open_locator_.empty() || committed_) {
            if (cb) cb(std::nullopt, IoError::permanent("no uncommitted SMTP body write stream"));
            return;
        }

        const auto complete = [this, cb = std::move(cb)](bool ok, const IoError& stream_error) {
            if (!commit_pending_) return;
            std::optional<CommittedMailBody> body;
            IoError error;
            try {
                if (aborted_) error = IoError::retryable("mail body commit cancelled", ECANCELED);
                else if (ok) body = prepare_smtp_body(error);
                else error = stream_error;

                if (body) smtp_committed_body_ = *body;
                else failure_ = error;
            } catch (...) {
                // A locator must never be published if preparing it fails.
                body.reset();
                error = {IoError::Kind::Retryable, EIO, {}};
                failure_ = error;
            }
            committed_ = body.has_value();
            failed_ = !body;
            commit_pending_ = false;
            if (cb) cb(std::move(body), error);
        };
        commit_pending_ = true;
        try {
            IoError error;
            if (!flush(error)) {
                complete(false, error);
                return;
            }
            stream_->commit_async_on(std::move(dispatcher), complete);
        } catch (...) {
            if (!commit_pending_) throw; // The caller's completion already ran.
            complete(false, IoError{IoError::Kind::Retryable, EIO, {}});
        }
    }

    // 幂等：重复调用、以及 commit 之后再调用都安全。
    void abort() noexcept {
        aborted_ = true;
        if (!stream_) {
            return;
        }
        if (!committed_) {
            stream_->abort();
        }
        stream_.reset();
        buffer_used_ = 0;
    }

private:
    std::optional<CommittedMailBody> prepare_smtp_body(IoError& error) const {
        const auto* late = dynamic_cast<const ICommittedMailBodyLocator*>(stream_.get());
        auto locator = late ? late->committed_locator() : smtp_open_locator_;
        const bool segment = smtp_provider_ && is_local_segment_key(locator);
        local_segment_locator::Locator parsed;
        if (locator.empty() ||
            (segment && (!local_segment_locator::parse_final(locator, parsed) || parsed.mail_id != smtp_mail_id_)) ||
            (smtp_provider_ && is_pending_local_segment_key(smtp_open_locator_) && !segment)) {
            error = IoError::retryable("missing or invalid committed mail body locator", EIO);
            return std::nullopt;
        }

        const bool split = smtp_provider_ && is_split_mail_key(locator);
        if (smtp_route_) {
            auto routed = make_routed_mail_body_locator(smtp_route_->smtp_write_source(), locator);
            if (!smtp_route_->accepts_committed(routed, smtp_mail_id_)) {
                error = IoError::retryable("invalid committed SMTP body source", EIO);
                return std::nullopt;
            }
            return CommittedMailBody{std::move(routed), true, true, true};
        }
        const bool versioned = split || segment;
        return CommittedMailBody{std::move(locator), versioned, versioned, split};
    }

    bool flush(IoError& error) {
        if (buffer_used_ == 0) {
            return true;
        }
        if (!emit(buffer_.data(), buffer_used_, error)) {
            return false;
        }
        buffer_used_ = 0;
        return true;
    }

    bool emit(const char* data, std::size_t size, IoError& error) {
        if (!stream_->write_at(offset_, data, size, error)) {
            failure_ = error;
            failed_ = true;
            return false;
        }
        offset_ += size;
        return true;
    }

    // Some providers' streams borrow their provider; destroy the stream first.
    std::shared_ptr<pr::storage::IStorageProvider> smtp_provider_;
    std::shared_ptr<const RoutedMailBodyProvider> smtp_route_;
    std::unique_ptr<IWriteStream> stream_;
    std::string smtp_open_locator_;
    std::uint64_t smtp_mail_id_ = 0;
    std::optional<CommittedMailBody> smtp_committed_body_;
    std::vector<char> buffer_;
    std::size_t buffer_used_ = 0;
    std::uint64_t offset_ = 0;   // 已写入流的字节数，不代表已持久化
    std::optional<IoError> failure_; // Open and synchronous write errors belong to the DATA owner.
    std::atomic<bool> committed_{false};
    std::atomic<bool> failed_{false};
    std::atomic<bool> commit_pending_{false};
    std::atomic<bool> aborted_{false};
};

} // namespace storage
} // namespace mail_system

#endif // MAIL_SYSTEM_STORAGE_MAIL_BODY_WRITER_H
