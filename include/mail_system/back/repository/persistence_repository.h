#pragma once
#include "framework/db/db_error.h"
#include "mail_system/back/entities/mail.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pr { class DBPool; }
namespace mail_system::diagnostics { class SmtpPipelineTrace; }
namespace mail_system::router { class IShardRouter; }
namespace mail_system::repository {
struct PersistenceOptions {
    std::string local_domain = "example.com";
    // Controls PENDING rows. The legacy reserved insertion keeps its fixed 8.
    size_t max_attempts = 8;
    std::string reserve_owner;
    int reserve_lease_seconds = 0;
    bool require_confirmed_commit = false;
};
struct InboundSpoolTarget {
    std::string address;
    uint64_t user_id = 0, mailbox_id = 0;
    uint32_t uidvalidity = 0;
};
enum class InboundSpoolPublication { local, relay, submission };
struct InboundSpoolReplay {
    std::string journal_uuid;
    uint64_t sequence = 0;
    std::string record_digest;
    std::vector<InboundSpoolTarget> targets;
    // Called only after an authoritative receipt lookup misses.
    std::function<bool()> verify_body;
    InboundSpoolPublication publication = InboundSpoolPublication::local;
    // Local pins and relay recipients are ordered disjoint subsets of message.to.
    std::vector<std::string> relay_recipients = {};
};
// Syntax supported by the outbound SMTP/MX path. Check before accepting RCPT.
bool inbound_spool_queueable_recipient(std::string_view address) noexcept;
struct PersistenceRequest {
    std::shared_ptr<const ::mail> message;
    PersistenceOptions options;
    // Checked only between attempts; cannot cancel a transaction already in progress.
    std::function<bool()> retry_cancelled = {};
    std::shared_ptr<diagnostics::SmtpPipelineTrace> trace = {};
    std::optional<size_t> body_storage_shard = std::nullopt;
    std::optional<InboundSpoolReplay> inbound_spool = std::nullopt;
};
enum class InboundSpoolDisposition { none, committed, deduplicated, conflict, retry };
enum class PersistenceDisposition { failed, committed, file_only, deduplicated };
// commit_uncertain: COMMIT was attempted, but durable evidence for this exact
// split-mail key or inbound spool receipt could not be confirmed. Do not erase anything.
enum class PersistenceTransaction { not_started, committed, rolled_back, rollback_failed, commit_uncertain };
// The persistence boundary returns records, not mutable output pointers or an
// OutboundServer dependency. Records are publishable only after commit.
struct PersistedOutboxRecord {
    uint64_t id = 0, mail_id = 0;
    std::string sender, recipient, body_path;
    int attempt_count = 0, max_attempts = 8;
};
// Server-side diagnostic for the failed operation, independent of cleanup.
struct PersistenceDbFailure {
    std::string stage;
    pr::DBErrorSnapshot error;
};
struct PersistenceResult {
    PersistenceDisposition disposition = PersistenceDisposition::failed;
    PersistenceTransaction transaction = PersistenceTransaction::not_started;
    int source_shard = 0;
    std::string error;
    std::vector<PersistedOutboxRecord> outbox_records;
    std::optional<PersistenceDbFailure> db_failure = std::nullopt;
    // Batch transaction results may not use legacy ID-only compensation.
    bool batch_publication = false;
    InboundSpoolDisposition inbound_spool = InboundSpoolDisposition::none;
    // Result confirmed by matching an existing receipt rather than a COMMIT acknowledgment.
    bool spool_replayed = false;
    bool success() const { return disposition != PersistenceDisposition::failed; }
};
struct RecipientPersistenceResult {
    std::string recipient;
    int shard = 0;
    bool ok = false;
    PersistenceTransaction transaction = PersistenceTransaction::not_started;
    std::string error;
    std::optional<PersistenceDbFailure> db_failure = std::nullopt;
};
struct PersistenceEraseRequest {
    int shard = 0;
    std::vector<uint64_t> mail_ids;
    bool delete_attachment_metadata = false;
};
struct PersistenceEraseResult { bool ok = true; std::string error; };
class IPersistenceRepository {
public:
    using Complete = std::function<void(PersistenceResult)>;
    virtual ~IPersistenceRepository() = default;
    // Owns mail/options/pool/lease until completion, preserving inline/deferred
    // driver callbacks. Never holds a queue or schedules storage/file cleanup.
    virtual void persist_async(PersistenceRequest, Complete) = 0;
    // Independent transactions on the caller's Worker, after primary commit.
    // Failures cannot rewrite a previously confirmed primary result.
    virtual std::vector<RecipientPersistenceResult> persist_recipient_copies(const PersistenceRequest&, int source_shard) = 0;
    // Best effort metadata-only cleanup; the queue owns body/attachment files.
    virtual PersistenceEraseResult erase_metadata(const PersistenceEraseRequest&) = 0;
};
enum class InboundSpoolWriterBackend { mysql, mariadb };
struct InboundSpoolWriterIdentity {
    std::string schema_name;
    std::string server_uuid; // Oracle MySQL's @@GLOBAL.server_uuid
    InboundSpoolWriterBackend backend = InboundSpoolWriterBackend::mysql;
    std::string writer_generation = {}; // MariaDB's explicitly provisioned marker
};
// Throws on an unsupported writer or incompatible schema. Supplying a MariaDB
// UUID selects the relay-only writer; submission selects the additional MySQL outbox gate.
InboundSpoolWriterIdentity check_inbound_spool_database(
    pr::DBPool&, const std::string& expected_schema,
    std::optional<std::string> maria_relay_uuid = std::nullopt,
    InboundSpoolPublication publication = InboundSpoolPublication::local);

std::shared_ptr<IPersistenceRepository> make_sql_persistence_repository(
    std::shared_ptr<router::IShardRouter>, bool async_mailbox = false,
    std::optional<InboundSpoolWriterIdentity> spool_writer = std::nullopt);
} // namespace mail_system::repository
