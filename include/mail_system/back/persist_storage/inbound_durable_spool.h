#pragma once

#include "mail_system/back/persist_storage/durable_publish_queue.h"
#include "mail_system/back/repository/persistence_repository.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mail_system::persist_storage {

struct InboundDurableSpoolStatus {
    uint64_t written_through = 0;
    uint64_t published_through = 0;
    uint64_t journal_bytes = 0;
    std::size_t staged = 0; // Includes a record currently being appended.
    std::size_t staged_bytes = 0;
    uint64_t admitted = 0;
    uint64_t durable = 0;
    uint64_t unconfirmed = 0;
    uint64_t published = 0;
    uint64_t replayed = 0;
    uint64_t retries = 0;
    uint64_t in_flight_sequence = 0;
    uint64_t blocked_sequence = 0;
    bool retrying = false;
    bool blocked = false;
    bool stopping = false;
    bool stopped = false;
    bool drained = false; // No staged or unconfirmed durable records remain for replay.
    std::string error;
};

struct InboundSpoolEnvelope {
    repository::InboundSpoolPublication publication = repository::InboundSpoolPublication::local;
    // Exact, ordered subsets of message.to. Together they cover the envelope.
    std::vector<repository::InboundSpoolTarget> targets;
    std::vector<std::string> relay_recipients;
    std::size_t max_attempts = 8; // Pinned for relay/submission; unused by local v1.
};

// Local journal for fully received SMTP messages with pinned destinations.
// The caller must commit the body before staging it. Only an authoritative
// deduplication receipt allows the spool to ask the caller to remove that body.
class InboundDurableSpool {
public:
    using VerifyBody = std::function<bool(const std::string&, uint64_t)>;
    using DurableCompletion = std::function<void(bool)>;
    // Runs on the publication worker before checkpointing a dedup receipt.
    // Must be idempotent: return true only once the exact locator's removal is
    // durable (including when already removed). Failure is retried; without it,
    // a dedup receipt blocks the FIFO.
    using RemoveDeduplicatedBody = std::function<bool(const std::string&, uint64_t)>;

    // The root must already contain .protorelay-inbound-spool-id with the
    // configured journal UUID, optionally followed by one newline.
    InboundDurableSpool(std::filesystem::path root, std::string journal_uuid,
                        std::string storage_namespace, std::vector<std::string> local_domains,
                        std::shared_ptr<repository::IPersistenceRepository> repository,
                        VerifyBody verify_body, DurablePublishQueueOptions options = {},
                        DurablePublishIo io = {}, RemoveDeduplicatedBody remove_deduplicated_body = {});
    ~InboundDurableSpool();
    InboundDurableSpool(const InboundDurableSpool&) = delete;
    InboundDurableSpool& operator=(const InboundDurableSpool&) = delete;

    // A false return rejects ownership and does not invoke completion. A true
    // return transfers ownership even if completion later reports false (an
    // append may have an uncertain durable outcome). Completion runs outside
    // spool locks on its staging worker; it must not block that worker.
    bool try_stage(std::shared_ptr<const ::mail> message,
                   std::vector<repository::InboundSpoolTarget> targets,
                   DurableCompletion durable_completion);
    // Same ownership contract as try_stage(). Local envelopes still use v1.
    bool try_stage_envelope(std::shared_ptr<const ::mail> message,
                            const InboundSpoolEnvelope& envelope,
                            DurableCompletion durable_completion);
    // A pre-DATA advisory check, not a reservation for staging.
    bool can_admit() const;
    InboundDurableSpoolStatus status() const;
    // Stop admission, finish staged appends, and stop publication for restart.
    // An in-flight repository call can finish asynchronously. When invoked by
    // a spool worker (e.g. from a completion), requests stop without waiting.
    InboundDurableSpoolStatus shutdown();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace mail_system::persist_storage
