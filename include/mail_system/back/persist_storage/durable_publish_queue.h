#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace mail_system::persist_storage {

struct DurablePublishRecord {
    uint64_t mail_id = 0;
    std::string storage_namespace;
    std::string body_locator;
    uint32_t metadata_version = 0;
    std::string metadata;
};

struct DurablePublishEntry {
    uint64_t sequence = 0;
    DurablePublishRecord record;
};

struct DurablePublishRange {
    uint64_t first = 0;
    uint64_t last = 0;
};

struct DurablePublishQueueOptions {
    uint64_t max_segment_bytes = 16u * 1024u * 1024u;
    // Leave room to rotate while the previous active segment still exists.
    uint64_t max_journal_bytes = 128u * 1024u * 1024u;
    // Bounds written_through - published_through, including sparse completions.
    std::size_t max_pending_records = 65536;
};

struct DurablePublishQueueStatus {
    uint64_t written_through = 0;
    uint64_t published_through = 0;
    uint64_t journal_bytes = 0;
    std::size_t segments = 0;
    bool poisoned = false;
};

enum class DurablePublishSync { segment, state_file, directory };
enum class DurablePublishPressure { none, record_span, retained_bytes };

struct DurablePublishIo {
    // Optional fsync replacement, with the same return and errno convention.
    std::function<int(int fd, DurablePublishSync)> sync;
};

// Synchronous local journal, with one exclusively locked owner per dedicated,
// pre-existing directory. Handles no body I/O and makes no database calls.
// The metadata payload codec belongs to the publisher, not the journal.
class DurablePublishQueue {
public:
    explicit DurablePublishQueue(const std::filesystem::path& root,
                                 DurablePublishQueueOptions options = {}, DurablePublishIo io = {});
    ~DurablePublishQueue();
    DurablePublishQueue(const DurablePublishQueue&) = delete;
    DurablePublishQueue& operator=(const DurablePublishQueue&) = delete;

    // The caller certifies that every locator refers to committed body data.
    // Returns nullopt without writing on capacity pressure. Invalid records or
    // batches that cannot fit in one segment throw. On I/O failure the queue
    // is poisoned; reopen to determine the durable outcome, never assume rollback.
    std::optional<DurablePublishRange> append_batch(const std::vector<DurablePublishRecord>& records,
                                                  DurablePublishPressure* pressure = nullptr);

    // Ordered from the oldest unfinished record, omitting durable completions.
    // A too-small byte budget for the oldest record throws length_error.
    std::vector<DurablePublishEntry> read_pending(std::size_t max_records, std::size_t max_bytes) const;

    // Same selection without loading payloads; a cache can supply some of them.
    std::vector<uint64_t> pending_sequences(std::size_t max_records, std::size_t max_bytes) const;
    // Page unfinished IDs in (after, through] without claiming them.
    std::vector<uint64_t> pending_sequences_after(uint64_t after, uint64_t through,
                                                  std::size_t max_records, std::size_t max_bytes) const;
    // Read just the selected cache misses (strictly increasing durable IDs).
    // Completions since selection are omitted. Neither read API claims work.
    std::vector<DurablePublishEntry> read_pending_sequences(const std::vector<uint64_t>& sequences) const;

    // Certify exact sequences already committed at the destination. A complete
    // run at the front folds into the prefix. Duplicate confirmations are no-ops.
    // Returns the durable contiguous frontier, which can advance past the inputs.
    uint64_t confirm_published(const std::vector<uint64_t>& sequences);

    // Certifies the entire prefix through `sequence`, not just that record.
    // A recovered older checkpoint can cause replay.
    void checkpoint_published(uint64_t sequence);

    // Remove only sealed journal segments covered by the durable checkpoint.
    // Does not remove any MIME, attachment, or other referenced object.
    std::size_t reclaim_published_segments();
    DurablePublishQueueStatus status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mail_system::persist_storage
