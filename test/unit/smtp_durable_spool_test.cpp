#ifdef NDEBUG
#undef NDEBUG
#endif
#include "mail_system/back/persist_storage/smtp_durable_spool.h"
#include "mail_system/back/storage/routed_mail_body_locator.h"
#include "mock_db_pool.h"
#include "test_temp_dir.h"

#include <array>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace mail_system::persist_storage;

namespace {

using namespace std::chrono_literals;
constexpr auto kWait = 5s;
constexpr auto kStagingLimit = SmtpSpoolOptions::max_staging_capacity;
const SmtpSpoolTarget kTarget{"inbox@example.test", 10, 20, 30};
const std::string kNamespace = "smtp-durable-spool-test";

SmtpSpoolMail mail_for(std::uint64_t sequence) {
    const auto id = sequence + 100;
    return {id, id + 1000, 1700000000,
            "local-segment-v1/0123456789abcdef0123456789abcdef/64/120/" + std::to_string(id),
            "sender@example.test", "message " + std::to_string(sequence)};
}

void expect_entry(const DurablePublishEntry& entry, std::uint64_t sequence) {
    assert(entry.sequence == sequence);
    const auto expected = mail_for(sequence);
    const auto actual = decode_smtp_spool_record(entry.record, kTarget, kNamespace);
    assert(actual.mail_id == expected.mail_id && actual.recipient_id == expected.recipient_id);
    assert(actual.body_locator == expected.body_locator && actual.send_time == expected.send_time);
    assert(actual.sender == expected.sender && actual.subject == expected.subject);
}

// The writer queues callbacks here; only the test thread delivers them, never
// inline on the writer. No database service is opened.
class FakePublisher {
public:
    using Expect = std::function<void(const DurablePublishEntry&, uint64_t)>;
    explicit FakePublisher(Expect expect = expect_entry) : expect_(std::move(expect)) {}

    SmtpDurableSpool::Submit submitter() {
        return [this](const SmtpSpoolTarget& target, const std::string& storage_namespace,
                      std::vector<DurablePublishEntry> entries, SmtpSpoolPublishCompletion complete) {
            assert(target.mailbox_id == kTarget.mailbox_id && storage_namespace == kNamespace);
            assert(entries.size() == 1);
            {
                std::lock_guard lock(mutex_);
                attempts_.push_back({std::move(entries.front()), std::move(complete)});
            }
            cv_.notify_all();
            return true;
        };
    }

    SmtpSpoolPublishCompletion next_attempt(std::uint64_t sequence) {
        std::unique_lock lock(mutex_);
        assert(cv_.wait_for(lock, kWait, [&] { return !attempts_.empty(); }) && "missing publication attempt");
        auto attempt = std::move(attempts_.front());
        attempts_.pop_front();
        expect_(attempt.entry, sequence);
        return std::move(attempt.complete);
    }

    bool submit_mail(SmtpDurableSpool& spool, std::size_t sequence, bool hold_owner = false) {
        return spool.submit(mail_for(sequence), kTarget.address, [this, sequence, hold_owner](auto result) {
            std::unique_lock lock(mutex_);
            assert(result == SmtpSpoolCompletion::durable);
            assert(!acknowledged_.at(sequence) && "duplicate durable callback");
            acknowledged_.at(sequence) = true;
            cv_.notify_all();
            if (hold_owner) {
                assert(cv_.wait_for(lock, kWait, [&] { return owner_released_; }) && "owner was not released");
            }
        });
    }

    void wait_for_durable(std::size_t sequence) {
        std::unique_lock lock(mutex_);
        assert(cv_.wait_for(lock, kWait, [&] { return acknowledged_.at(sequence); }) && "missing durable callback");
    }

    void release_owner() {
        {
            std::lock_guard lock(mutex_);
            owner_released_ = true;
        }
        cv_.notify_all();
    }

    void expect_durable_through(std::size_t last) {
        std::lock_guard lock(mutex_);
        for (std::size_t i = 1; i < acknowledged_.size(); ++i) assert(acknowledged_[i] == (i <= last));
        assert(attempts_.empty());
    }

private:
    struct Attempt {
        DurablePublishEntry entry;
        SmtpSpoolPublishCompletion complete;
    };

    const Expect expect_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Attempt> attempts_;
    std::array<bool, kStagingLimit + 4> acknowledged_{};
    bool owner_released_ = false;
};

void completion_has_room_with_full_staging() {
    const test_support::TestTempRoot tmp;
    FakePublisher publisher;
    SmtpSpoolOptions options;
    // Fill the maximum staging count so the test needs the extra completion slot.
    options.staging_limit = kStagingLimit;
    constexpr auto last = kStagingLimit + 2;
    {
        SmtpDurableSpool spool(tmp.path(), kNamespace, {kTarget}, publisher.submitter(),
                               SmtpSpoolHold::none, 1, 1, options);
        assert(publisher.submit_mail(spool, 1));
        auto first = publisher.next_attempt(1);
        assert(publisher.submit_mail(spool, 2, true));
        publisher.wait_for_durable(2); // The owner cannot pop inbox entries until released.

        for (std::size_t seq = 3; seq <= last; ++seq) assert(publisher.submit_mail(spool, seq));
        assert(!spool.allows_data(kTarget.address));
        assert(!publisher.submit_mail(spool, last + 1));
        first({SmtpSpoolPublication::inserted, 1}); // Queue one DB completion with staging still full.
        publisher.release_owner();

        // Dispatching sequence 2 proves the owner consumed sequence 1's result.
        // Leave the suffix pending so recovery checks both sides of the checkpoint.
        auto second = publisher.next_attempt(2);
        publisher.wait_for_durable(last);
        second({SmtpSpoolPublication::conflict, 0});
        spool.shutdown();
        publisher.expect_durable_through(last);
    }

    DurablePublishQueue reopened(tmp.path(), options.journal);
    const auto status = reopened.status();
    assert(!status.poisoned && status.written_through == last && status.published_through == 1);
    const auto pending = reopened.read_pending(last + 1, 1024 * 1024);
    assert(pending.size() == last - 1);
    for (std::size_t i = 0; i < pending.size(); ++i) expect_entry(pending[i], i + 2);
}

void span_pressure_reopens_only_at_low_watermark() {
    const test_support::TestTempRoot tmp;
    FakePublisher publisher;
    SmtpSpoolOptions options;
    options.high_span = 3;
    options.low_span = 1;
    {
        SmtpDurableSpool spool(tmp.path(), kNamespace, {kTarget}, publisher.submitter(),
                               SmtpSpoolHold::none, 1, 1, options);
        assert(publisher.submit_mail(spool, 1));
        auto first = publisher.next_attempt(1);
        assert(publisher.submit_mail(spool, 2));
        publisher.wait_for_durable(2);
        assert(spool.allows_data(kTarget.address)); // Span 2: below high while open.
        assert(publisher.submit_mail(spool, 3));
        publisher.wait_for_durable(3);
        assert(!spool.allows_data(kTarget.address)); // Span 3: hits high.
        assert(!publisher.submit_mail(spool, 5));

        // Next same-mailbox dispatch is a barrier after the previous checkpoint.
        first({SmtpSpoolPublication::inserted, 1});
        auto second = publisher.next_attempt(2);
        assert(!spool.allows_data(kTarget.address)); // Span 2: still closed above low.
        assert(!publisher.submit_mail(spool, 5));
        second({SmtpSpoolPublication::inserted, 1});
        auto third = publisher.next_attempt(3);
        assert(spool.allows_data(kTarget.address)); // Span 1: reopens at low.
        assert(publisher.submit_mail(spool, 4));
        third({SmtpSpoolPublication::inserted, 1});
        publisher.next_attempt(4)({SmtpSpoolPublication::inserted, 1});
        spool.shutdown();
        publisher.expect_durable_through(4);
    }

    DurablePublishQueue reopened(tmp.path(), options.journal);
    const auto status = reopened.status();
    assert(!status.poisoned && status.written_through == 4 && status.published_through == 4);
    assert(reopened.read_pending(5, 1024 * 1024).empty());
}

void disk_reserve_refuses_new_data_but_drains_recovery() {
    const test_support::TestTempRoot tmp;
    FakePublisher publisher;
    SmtpSpoolOptions options;
    options.min_available_bytes = UINT64_MAX; // Deliberately impossible; do not fill the volume.
    options.body_root = tmp.path();
    {
        DurablePublishQueue journal(tmp.path(), options.journal);
        assert(journal.append_batch({encode_smtp_spool_record(mail_for(1), kTarget, kNamespace)}));
    }
    {
        SmtpDurableSpool spool(tmp.path(), kNamespace, {kTarget}, publisher.submitter(),
                               SmtpSpoolHold::none, 1, 1, options);
        assert(!spool.allows_data(kTarget.address));
        assert(!publisher.submit_mail(spool, 2));
        publisher.next_attempt(1)({SmtpSpoolPublication::inserted, 1});
        spool.shutdown();
    }
    options.min_available_bytes = 0;
    SmtpDurableSpool reopened(tmp.path(), kNamespace, {kTarget}, publisher.submitter(),
                              SmtpSpoolHold::none, 1, 1, options);
    assert(reopened.allows_data(kTarget.address));
    assert(publisher.submit_mail(reopened, 2));
    publisher.next_attempt(2)({SmtpSpoolPublication::inserted, 1});
    reopened.shutdown();
}

template <typename Exception, typename Fn>
void expect_failure(Fn fn) {
    try {
        fn();
    } catch (const Exception&) {
        return;
    }
    assert(false && "expected incompatible publication record to be rejected");
}

void rejects_incompatible_locators_and_replay_identities() {
    const test_support::TestTempRoot tmp;
    const auto mail = mail_for(1);
    const auto record = encode_smtp_spool_record(mail, kTarget, kNamespace);
    for (const std::string& locator : {std::string("local-segment-v1/pending/101/0123456789abcdef0123456789abcdef"),
                                       mail_for(2).body_locator}) {
        auto invalid = mail;
        invalid.body_locator = locator;
        expect_failure<std::invalid_argument>([&] { encode_smtp_spool_record(invalid, kTarget, kNamespace); });
    }
    auto mismatched = record;
    // Valid syntax and the right mail ID are insufficient: the payload pins the exact locator.
    mismatched.body_locator = "local-segment-v1/0123456789abcdef0123456789abcdef/512/120/101";
    expect_failure<std::invalid_argument>([&] { decode_smtp_spool_record(mismatched, kTarget, kNamespace); });

    {
        DurablePublishQueue journal(tmp.path());
        assert(journal.append_batch({record}));
    }
    auto unexpected_submit = [](const auto&, const auto&, auto, auto) {
        assert(false && "incompatible startup must never dispatch pending records");
        return false;
    };
    expect_failure<std::runtime_error>([&] {
        SmtpDurableSpool spool(tmp.path(), kNamespace + "-elsewhere", kTarget, unexpected_submit, SmtpSpoolHold::none);
    });
    auto different_epoch = kTarget;
    ++different_epoch.uidvalidity;
    expect_failure<std::invalid_argument>([&] {
        SmtpDurableSpool spool(tmp.path(), kNamespace, different_epoch, unexpected_submit, SmtpSpoolHold::none);
    });
    {
        DurablePublishQueue journal(tmp.path());
        const auto status = journal.status();
        assert(status.written_through == 1 && status.published_through == 0);
        const auto pending = journal.read_pending(2, 1024 * 1024);
        assert(pending.size() == 1);
        expect_entry(pending.front(), 1);
    }
    {
        FakePublisher publisher;
        SmtpDurableSpool reopened(tmp.path(), kNamespace, kTarget, publisher.submitter(), SmtpSpoolHold::none);
        publisher.next_attempt(1)({SmtpSpoolPublication::inserted, 1});
        reopened.shutdown();
    }
    DurablePublishQueue journal(tmp.path());
    assert(journal.status().published_through == 1);
    assert(journal.read_pending(2, 1024 * 1024).empty());
}

namespace storage = mail_system::storage;
using SourceKind = storage::MailBodySourceKind;
constexpr auto kNonce = "0123456789abcdef0123456789abcdef";

SmtpSpoolMail routed_mail(uint64_t sequence, SourceKind kind) {
    auto mail = mail_for(sequence);
    switch (kind) {
    case SourceKind::local_file:
        mail.body_locator = storage::make_routed_mail_body_locator(
            "file", "file-v1/" + std::to_string(mail.mail_id) + "/" + kNonce);
        break;
    case SourceKind::local_segment:
        mail.body_locator = storage::make_routed_mail_body_locator("segment", mail.body_locator);
        break;
    case SourceKind::s3_split:
        mail.body_locator = storage::make_routed_mail_body_locator(
            "object", "mail-split-v1/" + std::to_string(mail.mail_id) + "-" + kNonce);
        break;
    }
    assert(!mail.body_locator.empty());
    return mail;
}

SmtpSpoolRoutedLocatorPolicy routed_policy(bool include_s3) {
    return std::make_shared<const SmtpSpoolRoutedLocator>([include_s3](std::string_view key, uint64_t mail_id) {
        storage::RoutedMailBodyLocator locator;
        return storage::parse_routed_mail_body_locator(key, locator) && locator.mail_id == mail_id &&
            ((locator.store_id == "file" && locator.kind == SourceKind::local_file) ||
             (locator.store_id == "segment" && locator.kind == SourceKind::local_segment) ||
             (include_s3 && locator.store_id == "object" && locator.kind == SourceKind::s3_split));
    });
}

void routed_codec_and_sql_require_configured_exact_locator() {
    const auto policy = routed_policy(true);
    const auto prefix = routed_mail(1, SourceKind::local_file);
    const auto split = routed_mail(2, SourceKind::s3_split);
    const auto record = encode_smtp_spool_record(prefix, kTarget, kNamespace, policy);
    const auto legacy = encode_smtp_spool_record(mail_for(1), kTarget, kNamespace);
    assert(legacy.metadata_version == 1 && legacy.metadata.compare(0, 8, "SMTPPUB1") == 0);
    assert(record.metadata_version == 2 && record.metadata.compare(0, 8, "SMTPPUB2") == 0);
    expect_failure<std::invalid_argument>([&] { decode_smtp_spool_record(record, kTarget, kNamespace); });
    expect_failure<std::invalid_argument>([&] { decode_smtp_spool_record(legacy, kTarget, kNamespace, policy); });
    assert(decode_smtp_spool_record(record, kTarget, kNamespace, policy).body_locator == prefix.body_locator);
    auto changed = record;
    changed.body_locator.back() = '0'; // A different valid nonce for the same mail and source.
    expect_failure<std::invalid_argument>([&] { decode_smtp_spool_record(changed, kTarget, kNamespace, policy); });
    changed = record;
    ++changed.mail_id;
    expect_failure<std::invalid_argument>([&] { decode_smtp_spool_record(changed, kTarget, kNamespace, policy); });
    auto wrong_kind = mail_for(2);
    wrong_kind.body_locator = storage::make_routed_mail_body_locator("file", wrong_kind.body_locator);
    expect_failure<std::invalid_argument>([&] { encode_smtp_spool_record(wrong_kind, kTarget, kNamespace, policy); });

    struct NoSql final : mail_system::test::MockDbConnection {
        Dialect dialect() const override { return Dialect::MySQL; }
        bool begin_transaction() override {
            assert(false && "an unknown locator in a batch reached SQL");
            return false;
        }
    } conn;
    const auto result = publish_smtp_spool_batch(conn, kTarget,
        {{1, record}, {2, encode_smtp_spool_record(split, kTarget, kNamespace, policy)}},
        kNamespace, routed_policy(false));
    assert(result.status == SmtpSpoolPublication::conflict && result.confirmed_prefix == 0);
}

void routed_spool_rejects_unknown_admission_and_recovery() {
    const test_support::TestTempRoot tmp;
    const auto file = routed_mail(1, SourceKind::local_file);
    const auto split = routed_mail(2, SourceKind::s3_split);
    const auto segment = routed_mail(3, SourceKind::local_segment);
    const auto should_not_publish = [](const auto&, const auto&, auto, auto) {
        assert(false && "held or incompatible spool dispatched work");
        return false;
    };
    SmtpSpoolOptions options;
    options.routed = routed_policy(false);
    {
        SmtpDurableSpool spool(tmp.path(), kNamespace, {kTarget}, should_not_publish,
                              SmtpSpoolHold::before_publish, 1, 1, options);
        assert(!spool.submit(split, kTarget.address, {}));
        auto wrong_id = file;
        ++wrong_id.mail_id;
        assert(!spool.submit(wrong_id, kTarget.address, {}));
        assert(!spool.submit(mail_for(1), kTarget.address, {}));
        std::promise<SmtpSpoolCompletion> acknowledged;
        auto done = acknowledged.get_future();
        assert(spool.submit(file, kTarget.address, [&](auto result) { acknowledged.set_value(result); }));
        assert(done.wait_for(kWait) == std::future_status::ready && done.get() == SmtpSpoolCompletion::durable);
        spool.shutdown();
    }
    const auto all = routed_policy(true);
    {
        DurablePublishQueue journal(tmp.path());
        assert(journal.append_batch({encode_smtp_spool_record(split, kTarget, kNamespace, all),
                                     encode_smtp_spool_record(segment, kTarget, kNamespace, all)}));
    }
    expect_failure<std::invalid_argument>([&] {
        SmtpDurableSpool spool(tmp.path(), kNamespace, {kTarget}, should_not_publish,
                              SmtpSpoolHold::none, 1, 1, options);
    });
    {
        DurablePublishQueue journal(tmp.path());
        assert(journal.status().written_through == 3 && journal.status().published_through == 0);
    }
    options.routed = all;
    FakePublisher publisher([&](const DurablePublishEntry& entry, uint64_t seq) {
        const auto& expected = seq == 1 ? file : seq == 2 ? split : segment;
        assert(entry.sequence == seq && entry.record.mail_id == expected.mail_id);
        assert(decode_smtp_spool_record(entry.record, kTarget, kNamespace, all).body_locator == expected.body_locator);
    });
    {
        SmtpDurableSpool spool(tmp.path(), kNamespace, {kTarget}, publisher.submitter(),
                              SmtpSpoolHold::none, 1, 1, options);
        publisher.next_attempt(1)({SmtpSpoolPublication::already_committed, 1});
        publisher.next_attempt(2)({SmtpSpoolPublication::inserted, 1});
        publisher.next_attempt(3)({SmtpSpoolPublication::inserted, 1});
        spool.shutdown();
    }
    DurablePublishQueue journal(tmp.path());
    assert(journal.status().published_through == 3);
}

} // namespace

int main() {
    completion_has_room_with_full_staging();
    span_pressure_reopens_only_at_low_watermark();
    disk_reserve_refuses_new_data_but_drains_recovery();
    rejects_incompatible_locators_and_replay_identities();
    routed_codec_and_sql_require_configured_exact_locator();
    routed_spool_rejects_unknown_admission_and_recovery();
}
