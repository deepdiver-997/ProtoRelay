#ifdef NDEBUG
#undef NDEBUG
#endif
#include "mail_system/back/persist_storage/smtp_durable_spool.h"
#include "test_temp_dir.h"

#include <array>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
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
        expect_entry(attempt.entry, sequence);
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

} // namespace

int main() {
    completion_has_room_with_full_staging();
    span_pressure_reopens_only_at_low_watermark();
    disk_reserve_refuses_new_data_but_drains_recovery();
}
