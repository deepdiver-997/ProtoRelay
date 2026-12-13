#pragma once

#include "mail_system/back/persist_storage/durable_publish_queue.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace pr { class IDBConnection; struct DBPoolConfig; }

namespace mail_system::persist_storage {

struct SmtpSpoolTarget {
    std::string address;
    uint64_t user_id = 0;
    uint64_t mailbox_id = 0;
    uint64_t uidvalidity = 0;
};

struct SmtpSpoolMail {
    uint64_t mail_id = 0;
    uint64_t recipient_id = 0;
    int64_t send_time = 0;
    std::string body_locator;
    std::string sender;
    std::string subject;
};

enum class SmtpSpoolPublication { inserted, already_committed, retry, conflict };

struct SmtpSpoolBatchTiming {
    uint64_t executor_us = 0;    // Submission to worker pickup.
    uint64_t checkout_us = 0;    // Lease acquisition, including replacement if needed.
    uint64_t transaction_us = 0; // Full repository call, including commit_us.
    uint64_t commit_us = 0;      // Sum of issued COMMIT call durations, including failures.
    uint64_t release_us = 0;     // Return of the acquired lease.
};

struct SmtpSpoolBatchResult {
    SmtpSpoolPublication status = SmtpSpoolPublication::retry;
    std::size_t confirmed_prefix = 0;
    SmtpSpoolBatchTiming timing{}; // Zero when profiling is disabled or a phase is not reached.
};

// Null selects the original segment-only codec. A routed fixture shares one
// immutable storage policy between journal admission/recovery and the SQL worker.
// The predicate checks configuration only, never performs body I/O.
using SmtpSpoolRoutedLocator = std::function<bool(std::string_view, uint64_t)>;
using SmtpSpoolRoutedLocatorPolicy = std::shared_ptr<const SmtpSpoolRoutedLocator>;

bool accepts_smtp_spool_locator(std::string_view locator, uint64_t mail_id,
                                const SmtpSpoolRoutedLocatorPolicy& routed);

using SmtpSpoolPublishCompletion = std::function<void(SmtpSpoolBatchResult)>;
// True accepts ownership and completes once on a DB worker, after lease release.
// False rejects without completion. Completion never runs inline.
using SmtpSpoolSubmitBatch = std::function<bool(const SmtpSpoolTarget&, const std::string& storage_namespace,
                                              std::vector<DurablePublishEntry>, SmtpSpoolPublishCompletion)>;

struct SmtpSpoolWriter {
    SmtpSpoolTarget target;
    std::string namespace_id;
    SmtpSpoolSubmitBatch submit;
};

struct SmtpSpoolBatchWriter {
    std::vector<SmtpSpoolTarget> targets;
    std::string namespace_id;
    SmtpSpoolSubmitBatch submit;
};

// Pin the fixture target and verify the same private instance on every new connection.
// Uses the legacy transaction and accepts one record per job. Profile is opt-in on both writers.
SmtpSpoolWriter open_smtp_spool_writer(const pr::DBPoolConfig& config, const std::filesystem::path& datadir,
                                      const std::string& address, bool profile = false);
// Pin distinct fixture INBOXes in input order. Requires the fixture receipt table.
SmtpSpoolBatchWriter open_smtp_spool_batch_writer(const pr::DBPoolConfig& config,
                                                 const std::filesystem::path& datadir,
                                                 const std::vector<std::string>& addresses,
                                                 std::size_t concurrency, bool profile = false,
                                                 SmtpSpoolRoutedLocatorPolicy routed = {});
DurablePublishRecord encode_smtp_spool_record(const SmtpSpoolMail& mail, const SmtpSpoolTarget& target,
                                             const std::string& storage_namespace,
                                             const SmtpSpoolRoutedLocatorPolicy& routed = {});
SmtpSpoolMail decode_smtp_spool_record(const DurablePublishRecord& record, const SmtpSpoolTarget& target,
                                       const std::string& storage_namespace,
                                       const SmtpSpoolRoutedLocatorPolicy& routed = {});

// Read the mailbox from the chosen codec's envelope. The selected target and
// namespace must still be checked by full decoding.
uint64_t smtp_spool_record_mailbox(const DurablePublishRecord& record,
                                   const SmtpSpoolRoutedLocatorPolicy& routed = {});

// Entries for one pinned INBOX, in strictly increasing sequence order (gaps
// allowed). Inserted confirms every entry; already_committed confirms only the
// positive exact prefix and performs no inserts. Otherwise the prefix is zero.
SmtpSpoolBatchResult publish_smtp_spool_batch(pr::IDBConnection& conn, const SmtpSpoolTarget& target,
                                             const std::vector<DurablePublishEntry>& entries,
                                             const std::string& storage_namespace,
                                             const SmtpSpoolRoutedLocatorPolicy& routed = {});

// Only the isolated no-delete/no-remap fixture can use live rows as replay
// evidence. Every attempt owns one transaction on the authoritative writer.
SmtpSpoolPublication publish_smtp_spool(pr::IDBConnection& conn, const SmtpSpoolTarget& target,
                                      const SmtpSpoolMail& mail);

} // namespace mail_system::persist_storage
