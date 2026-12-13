#pragma once

#include "mail_system/back/persist_storage/smtp_spool_publication.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mail_system::persist_storage {

enum class SmtpSpoolCompletion { durable, rejected, unknown };
enum class SmtpSpoolHold { none, before_publish, after_commit };

struct SmtpSpoolOptions {
    static constexpr std::size_t max_staging_capacity = 128;
    DurablePublishQueueOptions journal;
    std::size_t staging_limit = max_staging_capacity;
    std::size_t high_span = 49152;
    std::size_t low_span = 32768;
    uint64_t min_available_bytes = 0;
    std::filesystem::path body_root;
    bool profile = false;
    SmtpSpoolRoutedLocatorPolicy routed;
    std::vector<std::filesystem::path> routed_body_roots;
};

class SmtpDurableSpool {
public:
    using Complete = std::function<void(SmtpSpoolCompletion)>;
    using Submit = SmtpSpoolSubmitBatch;

    SmtpDurableSpool(std::filesystem::path root, std::string storage_namespace,
                     SmtpSpoolTarget target, Submit publish, SmtpSpoolHold hold, SmtpSpoolOptions options = {});
    SmtpDurableSpool(std::filesystem::path root, std::string storage_namespace,
                     std::vector<SmtpSpoolTarget> targets, Submit publish, SmtpSpoolHold hold,
                     std::size_t batch, std::size_t connections, SmtpSpoolOptions options = {});
    ~SmtpDurableSpool();
    SmtpDurableSpool(const SmtpDurableSpool&) = delete;
    SmtpDurableSpool& operator=(const SmtpDurableSpool&) = delete;

    bool accepts_recipient(std::string_view address) const;
    bool batched() const;
    // Cheap advisory check before receiving DATA; does not reserve capacity.
    bool allows_data(std::string_view recipient) const;
    // Synchronous admission only. False means no work queued. The completion
    // runs on the writer thread and is not coupled to database publication.
    bool submit(SmtpSpoolMail mail, std::string_view recipient, Complete complete);
    void shutdown();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mail_system::persist_storage
