#include "mail_system/back/persist_storage/smtp_durable_spool.h"
#include "mail_system/back/common/logger.h"
#include "mail_system/back/storage/mail_body_key.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace mail_system::persist_storage {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr auto kStagingLimit = SmtpSpoolOptions::max_staging_capacity;
constexpr std::size_t kMaxSlots = 4;
constexpr std::size_t kScanPage = 32;
constexpr std::size_t kBatchSize = 8;
constexpr std::size_t kReadyLimit = 128;
constexpr std::size_t kReadyBytes = 4u * 1024u * 1024u;
constexpr std::size_t kReadBytes = 16u * 1024u * 1024u;
constexpr auto kBatchWait = 1ms;
constexpr auto kRetryInitial = 25ms;
constexpr auto kRetryMax = 1000ms;
constexpr auto kSpacePoll = 250ms;
constexpr auto kProfilePeriod = 250ms;
// State replacement must be able to make progress even while new DATA is paused.
constexpr uint64_t kCheckpointHeadroom = 1024u * 1024u;

enum class Admission { open, unavailable, mailbox_blocked, staged, span, bytes, space, count };

thread_local const void* current_spool_owner = nullptr;

} // namespace

struct SmtpDurableSpool::Impl {
    using Status = SmtpSpoolPublication;

    struct Job {
        SmtpSpoolMail mail;
        Complete complete;
        std::size_t target = 0;
        Clock::time_point queued{};
    };

    struct Done {
        std::size_t slot;
        uint64_t attempt;
        SmtpSpoolBatchResult result;
        Clock::time_point completed_at{};
    };

    using Event = std::variant<Job, Done>;
    static_assert(std::is_nothrow_move_constructible_v<Event>);

    // Jobs are charged until append resolution. Every accepted SQL attempt
    // reserves one of the extra completion entries, even if staging is full.
    struct Inbox {
        std::mutex mutex;
        std::condition_variable cv;
        std::array<std::optional<Event>, kStagingLimit + kMaxSlots> events;
        std::array<bool, 64> blocked{};
        std::array<uint64_t, static_cast<std::size_t>(Admission::count)> rejected{};
        std::size_t head = 0, count = 0, jobs = 0;
        bool stopping = false, closed = false, overflow = false;
        bool span_pressure = false, byte_pressure = false, space_pressure = false;

        Admission admission(std::size_t target, std::size_t staging_limit) const {
            if (stopping || closed) return Admission::unavailable;
            if (blocked[target]) return Admission::mailbox_blocked;
            if (space_pressure) return Admission::space;
            if (span_pressure) return Admission::span;
            if (byte_pressure) return Admission::bytes;
            if (jobs >= staging_limit) return Admission::staged;
            return Admission::open;
        }

        bool admit(std::size_t target, std::size_t staging_limit) {
            const auto result = admission(target, staging_limit);
            if (result == Admission::open) return true;
            ++rejected[static_cast<std::size_t>(result)];
            return false;
        }

        void push(Event event) {
            events[(head + count) % events.size()].emplace(std::move(event));
            ++count;
        }

        Event pop() {
            auto out = std::move(*events[head]);
            events[head].reset();
            head = (head + 1) % events.size();
            --count;
            return out;
        }

        void completed(Done result) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (closed) return; // durable work can be recovered after an owner failure
                if (count == events.size()) overflow = stopping = true;
                else push(result);
            }
            cv.notify_one();
        }
    };

    struct Mailbox {
        std::deque<uint64_t> pending;
        Clock::time_point oldest{}, retry_at{};
        std::chrono::milliseconds retry_delay = kRetryInitial;
        bool reserved = false, conflict = false;
    };

    struct Slot {
        std::array<uint64_t, kBatchSize> sequences{};
        uint64_t attempt = 0;
        std::size_t target = 0, count = 0;
        Clock::time_point finished_at{};
    };

    struct ProfileWindow {
        uint64_t appended = 0, append_calls = 0, append_us = 0;
        uint64_t attempts = 0, rows = 0, dispatch_us = 0, cold_rows = 0;
        uint64_t done = 0, confirmed = 0, done_queue_us = 0, checkpoint_us = 0, refill_us = 0, refills = 0;
        uint64_t executor_us = 0, checkout_us = 0, transaction_us = 0, commit_us = 0, release_us = 0;
        uint64_t busy_slot_us = 0, runnable_free_us = 0, deferred_free_us = 0, no_work_free_us = 0;
    };

    static uint64_t micros(Clock::duration d) {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(d).count());
    }

    Clock::time_point profile_now() const { return options.profile ? Clock::now() : Clock::time_point{}; }

    static std::size_t payload_bytes(const DurablePublishRecord& record) {
        return record.storage_namespace.size() + record.body_locator.size() + record.metadata.size();
    }

    Impl(const std::filesystem::path& root, std::string name_space, std::vector<SmtpSpoolTarget> pinned,
         Submit submit_batch, SmtpSpoolHold phase, std::size_t batch, std::size_t connections,
         SmtpSpoolOptions config)
        : targets(std::move(pinned)), storage_namespace(std::move(name_space)), publish(std::move(submit_batch)),
          hold(phase), batch_size(batch), concurrency(connections), options(std::move(config)), journal_root(root),
          journal(root, options.journal), mailboxes(targets.size()) {
        if (!publish || targets.empty() || targets.size() > inbox->blocked.size() ||
            (!batch && (targets.size() != 1 || connections != 1 || options.routed)) || batch > kBatchSize ||
            (connections != 1 && connections != 2 && connections != 4) ||
            (hold != SmtpSpoolHold::none && targets.size() != 1) ||
            options.staging_limit == 0 || options.staging_limit > kStagingLimit ||
            options.low_span >= options.high_span || options.high_span > options.journal.max_pending_records ||
            (options.min_available_bytes && !options.routed && options.body_root.empty()))
            throw std::invalid_argument("invalid SMTP durable spool writer configuration");
        for (std::size_t i = 0; i < targets.size(); ++i) {
            if (!mailbox_indices.emplace(targets[i].mailbox_id, i).second)
                throw std::invalid_argument("duplicate pinned SMTP spool mailbox");
        }
        records.reserve(kBatchSize);
    }

    ~Impl() { shutdown(); }

    void start() {
        const auto recovered = journal.status();
        auto after = recovered.published_through;
        // Reject a different profile, namespace or pin before accepting new work.
        while (after < recovered.written_through) {
            auto sequences = journal.pending_sequences_after(after, recovered.written_through, kScanPage, kReadBytes);
            if (sequences.empty()) break;
            for (const auto& entry : journal.read_pending_sequences(sequences)) {
                const auto found = mailbox_indices.find(smtp_spool_record_mailbox(entry.record, options.routed));
                if (entry.record.storage_namespace != storage_namespace || found == mailbox_indices.end())
                    throw std::runtime_error("SMTP durable spool journal/profile or mailbox mismatch");
                (void)decode_smtp_spool_record(entry.record, targets[found->second], storage_namespace, options.routed);
                index(found->second, entry.sequence, Clock::now() - kBatchWait);
            }
            after = sequences.back();
        }
        update_journal_pressure();
        if (options.min_available_bytes) space_at = Clock::time_point::min();
        refresh_space();
        if (batch_size) {
            std::string addresses;
            for (const auto& target : targets) {
                if (!addresses.empty()) addresses += ',';
                addresses += target.address;
            }
            LOG_SMTP_INFO("SMTP_DURABLE_BATCH_READY recipients={} batch={} connections={}",
                          addresses, batch_size, concurrency);
        } else {
            LOG_SMTP_INFO("SMTP_DURABLE_READY recipient={}", targets.front().address);
        }
        owner = std::thread([this] {
            current_spool_owner = this;
            run();
        });
    }

    std::size_t recipient_index(std::string_view address) const {
        return static_cast<std::size_t>(std::find_if(targets.begin(), targets.end(), [&](const auto& target) {
            return target.address == address;
        }) - targets.begin());
    }

    bool allows_data(std::string_view recipient) {
        const auto target = recipient_index(recipient);
        if (target == targets.size()) return false;
        std::lock_guard<std::mutex> lock(inbox->mutex);
        return inbox->admit(target, options.staging_limit);
    }

    bool submit(SmtpSpoolMail mail, std::string_view recipient, Complete completion) {
        const auto target = recipient_index(recipient);
        if (target == targets.size()) return false;
        {
            std::lock_guard<std::mutex> lock(inbox->mutex);
            if (!inbox->admit(target, options.staging_limit)) return false;
            inbox->push(Job{std::move(mail), std::move(completion), target, Clock::now()});
            ++inbox->jobs;
        }
        inbox->cv.notify_one();
        return true;
    }

    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(inbox->mutex);
            inbox->stopping = true;
        }
        inbox->cv.notify_one();
        if (current_spool_owner == this) return;
        std::lock_guard<std::mutex> lock(join_mutex);
        if (!owner.joinable()) return;
        owner.join();
        std::lock_guard<std::mutex> inbox_lock(inbox->mutex);
        const auto count = [&](Admission reason) { return inbox->rejected[static_cast<std::size_t>(reason)]; };
        LOG_SMTP_INFO("SMTP_DURABLE_ADMISSION unavailable={} mailbox={} staged={} span={} bytes={} space={} unknown={}",
                      count(Admission::unavailable), count(Admission::mailbox_blocked), count(Admission::staged),
                      count(Admission::span), count(Admission::bytes), count(Admission::space), unknown_appends);
    }

    void update_journal_pressure(DurablePublishPressure refusal = DurablePublishPressure::none,
                                 std::size_t refused_records = 0) {
        const auto state = journal.status();
        const auto span = state.written_through - state.published_through;
        bool changed = false, high = false;
        {
            std::lock_guard<std::mutex> lock(inbox->mutex);
            high = inbox->span_pressure ? span > options.low_span
                                        : span >= options.high_span;
            changed = high != inbox->span_pressure;
            inbox->span_pressure = high;
            if (state.journal_bytes < last_journal_bytes || span == 0) inbox->byte_pressure = false;
            if (span != 0 && (refusal == DurablePublishPressure::retained_bytes ||
                              state.journal_bytes >= options.journal.max_journal_bytes))
                inbox->byte_pressure = true;
            if (refused_records) {
                const auto reason = refusal == DurablePublishPressure::retained_bytes ? Admission::bytes : Admission::span;
                inbox->rejected[static_cast<std::size_t>(reason)] += refused_records;
            }
        }
        last_journal_bytes = state.journal_bytes;
        if (changed) LOG_SMTP_INFO("SMTP_DURABLE_PRESSURE high={} span={}", high ? 1 : 0, span);
    }

    Clock::time_point eligible_at(const Mailbox& box) const {
        const auto limit = batch_size ? batch_size : 1;
        return box.pending.size() < limit ? std::max(box.retry_at, box.oldest + kBatchWait) : box.retry_at;
    }

    void observe_slots(Clock::time_point now) {
        if (!options.profile) return;
        const auto elapsed = micros(now - slot_observed);
        const auto free = concurrency - observed_busy;
        profile.busy_slot_us += elapsed * observed_busy;
        if (!observed_eligible) profile.no_work_free_us += elapsed * free;
        else {
            const auto deadline = std::clamp(*observed_eligible, slot_observed, now);
            const auto deferred = micros(deadline - slot_observed);
            profile.deferred_free_us += deferred * free;
            profile.runnable_free_us += (elapsed - deferred) * free;
        }
        observed_busy = in_flight;
        observed_eligible.reset();
        if (!publication_held && !journal_failed && in_flight < concurrency) {
            for (const auto& box : mailboxes) {
                if (box.pending.empty() || box.reserved || box.conflict) continue;
                const auto ready = eligible_at(box);
                if (!observed_eligible || ready < *observed_eligible) observed_eligible = ready;
            }
        }
        slot_observed = now;
    }

    void emit_profile(Clock::time_point now) {
        observe_slots(now);
        const auto to_epoch = [&](auto point) { return profile_epoch + micros(point - profile_origin); };
        LOG_SMTP_INFO("SMTP_DURABLE_PROFILE start_us={} end_us={} appended={} append_calls={} append_us={} "
                      "attempts={} rows={} dispatch_us={} cold_rows={} done={} confirmed={} done_queue_us={} "
                      "checkpoint_us={} refill_us={} refills={} executor_us={} checkout_us={} transaction_us={} "
                      "commit_us={} release_us={} busy_slot_us={} runnable_free_us={} deferred_free_us={} no_work_free_us={}",
                      to_epoch(profile_start), to_epoch(now), profile.appended, profile.append_calls, profile.append_us,
                      profile.attempts, profile.rows, profile.dispatch_us, profile.cold_rows, profile.done,
                      profile.confirmed, profile.done_queue_us, profile.checkpoint_us, profile.refill_us, profile.refills,
                      profile.executor_us, profile.checkout_us, profile.transaction_us, profile.commit_us,
                      profile.release_us, profile.busy_slot_us, profile.runnable_free_us, profile.deferred_free_us,
                      profile.no_work_free_us);
        profile = {};
        profile_start = now;
        profile_at = now + kProfilePeriod;
    }

    void refresh_space() {
        if (!options.min_available_bytes || Clock::now() < space_at) return;
        const auto short_on_space = [&](const auto& path) {
            std::error_code ec;
            const auto available = std::filesystem::space(path, ec).available;
            return ec || available < kCheckpointHeadroom || available - kCheckpointHeadroom < options.min_available_bytes;
        };
        const bool low = short_on_space(journal_root) ||
            (options.routed ? std::any_of(options.routed_body_roots.begin(), options.routed_body_roots.end(), short_on_space)
                            : short_on_space(options.body_root));
        {
            std::lock_guard<std::mutex> lock(inbox->mutex);
            inbox->space_pressure = low;
        }
        space_at = Clock::now() + kSpacePoll;
    }

    void index(std::size_t target, uint64_t sequence, Clock::time_point when) {
        auto& box = mailboxes[target];
        if (box.pending.empty()) box.oldest = when;
        box.pending.push_back(sequence);
    }

    void mark_failed() {
        journal_failed = true;
        std::lock_guard<std::mutex> lock(inbox->mutex);
        inbox->stopping = true;
    }

    static void answer(Job job, SmtpSpoolCompletion result) {
        try {
            if (job.complete) job.complete(result);
        } catch (...) {
            LOG_SMTP_ERROR("SMTP durable spool completion threw mail_id={}", job.mail.mail_id);
        }
    }

    void flush() {
        std::array<SmtpSpoolCompletion, kBatchSize> outcomes;
        outcomes.fill(SmtpSpoolCompletion::rejected);
        std::array<std::size_t, kBatchSize> indices{};
        records.clear();
        bool low_space;
        {
            std::lock_guard<std::mutex> lock(inbox->mutex);
            low_space = inbox->space_pressure;
            if (low_space) inbox->rejected[static_cast<std::size_t>(Admission::space)] += staged_count;
        }
        if (!journal_failed && !low_space) {
            for (std::size_t i = 0; i < staged_count; ++i) {
                auto& job = staged[i];
                try {
                    auto record = encode_smtp_spool_record(job.mail, targets[job.target], storage_namespace, options.routed);
                    indices[records.size()] = i;
                    records.push_back(std::move(record));
                } catch (...) {
                    LOG_SMTP_WARN("SMTP durable spool rejected metadata mail_id={}", job.mail.mail_id);
                }
            }
        }
        if (!records.empty()) {
            std::optional<DurablePublishRange> range;
            DurablePublishPressure pressure{};
            const auto append_started = profile_now();
            try {
                range = journal.append_batch(records, &pressure);
            } catch (const std::exception& e) {
                LOG_SMTP_ERROR("SMTP durable spool append failed: {}", e.what());
                if (journal.status().poisoned) {
                    for (std::size_t i = 0; i < records.size(); ++i) outcomes[indices[i]] = SmtpSpoolCompletion::unknown;
                    unknown_appends += records.size();
                    mark_failed();
                }
            }
            if (options.profile) {
                ++profile.append_calls;
                profile.append_us += micros(Clock::now() - append_started);
                if (range) profile.appended += records.size();
            }
            if (range) update_journal_pressure();
            else if (pressure != DurablePublishPressure::none) update_journal_pressure(pressure, records.size());
            if (range) {
                // A published result may never precede these durable accept markers.
                for (std::size_t i = 0; i < records.size(); ++i) {
                    outcomes[indices[i]] = SmtpSpoolCompletion::durable;
                    LOG_SMTP_INFO("SMTP_DURABLE_ACK seq={} mail_id={}", range->first + i, records[i].mail_id);
                }
                try {
                    for (std::size_t i = 0; i < records.size(); ++i) {
                        const auto& job = staged[indices[i]];
                        index(job.target, range->first + i, job.queued);
                    }
                } catch (...) {
                    // The durable journal is still recoverable; stop instead of
                    // publishing past a missing in-memory routing entry.
                    mark_failed();
                    LOG_SMTP_ERROR("SMTP durable spool routing stopped after durable append");
                }
                for (std::size_t i = 0; i < records.size(); ++i) {
                    const auto bytes = payload_bytes(records[i]);
                    if (ready_cache.size() == kReadyLimit || bytes > kReadyBytes - ready_bytes) break;
                    try {
                        ready_cache.emplace_hint(ready_cache.end(), range->first + i, std::move(records[i]));
                        ready_bytes += bytes;
                    } catch (const std::bad_alloc&) {
                        break; // the journal is still authoritative
                    }
                }
            }
        }
        records.clear();
        if (options.profile) observe_slots(Clock::now());
        const auto count = std::exchange(staged_count, 0);
        {
            std::lock_guard<std::mutex> lock(inbox->mutex);
            inbox->jobs -= count;
        }
        for (std::size_t i = 0; i < count; ++i) answer(std::move(staged[i]), outcomes[i]);
    }

    void retry(Mailbox& box) {
        box.retry_at = Clock::now() + box.retry_delay;
        box.retry_delay = std::min(box.retry_delay * 2, kRetryMax);
    }

    void finish(Done done) {
        if (done.slot >= concurrency) throw std::logic_error("unexpected SMTP durable spool completion slot");
        auto& slot = slots[done.slot];
        const auto status = done.result.status;
        const auto count = done.result.confirmed_prefix;
        if (options.profile && done.completed_at != Clock::time_point{}) {
            const auto& timing = done.result.timing;
            ++profile.done;
            profile.confirmed += count;
            profile.done_queue_us += micros(Clock::now() - done.completed_at);
            profile.executor_us += timing.executor_us;
            profile.checkout_us += timing.checkout_us;
            profile.transaction_us += timing.transaction_us;
            profile.commit_us += timing.commit_us;
            profile.release_us += timing.release_us;
        }
        if (slot.count == 0 || slot.attempt != done.attempt || count > slot.count ||
            (status == Status::inserted && count != slot.count) ||
            (status == Status::already_committed && count == 0) ||
            ((status == Status::retry || status == Status::conflict) && count != 0))
            throw std::logic_error("invalid SMTP durable spool batch completion");
        auto& box = mailboxes[slot.target];
        const auto box_id = targets[slot.target].mailbox_id;
        if (batch_size) {
            const auto label = status == Status::inserted ? "inserted" : status == Status::already_committed
                               ? "already_committed" : status == Status::retry ? "retry" : "conflict";
            LOG_SMTP_INFO("SMTP_DURABLE_BATCH_RESULT mailbox={} first={} count={} lane={} status={} confirmed={}",
                          box_id, slot.sequences.front(), slot.count, done.slot + 1, label, count);
        }
        if (!journal_failed && status == Status::inserted && hold == SmtpSpoolHold::after_commit) {
            LOG_SMTP_INFO("SMTP_DURABLE_BLOCKED phase=after-commit seq={}", slot.sequences.front());
            publication_held = true;
        } else if (count && !journal_failed) {
            if (box.pending.size() < count || !std::equal(slot.sequences.begin(), slot.sequences.begin() + count,
                                                          box.pending.begin()))
                throw std::logic_error("out-of-order SMTP mailbox publication completion");
            const auto checkpoint_started = profile_now();
            journal.confirm_published(std::vector<uint64_t>(slot.sequences.begin(), slot.sequences.begin() + count));
            for (std::size_t i = 0; i < count; ++i) {
                const auto sequence = slot.sequences[i];
                const auto it = ready_cache.find(sequence);
                if (it != ready_cache.end()) {
                    ready_bytes -= payload_bytes(it->second);
                    ready_cache.erase(it);
                }
                box.pending.pop_front();
                LOG_SMTP_INFO("SMTP_DURABLE_PUBLISHED seq={} replayed={}", sequence,
                              status == Status::already_committed ? 1 : 0);
            }
            journal.reclaim_published_segments();
            if (options.profile) profile.checkpoint_us += micros(Clock::now() - checkpoint_started);
            update_journal_pressure();
            box.retry_delay = kRetryInitial;
            box.retry_at = {};
        } else if (status == Status::retry) {
            retry(box);
        } else if (status == Status::conflict) {
            box.conflict = true;
            {
                std::lock_guard<std::mutex> lock(inbox->mutex);
                inbox->blocked[slot.target] = true;
            }
            LOG_SMTP_ERROR("SMTP durable spool publication conflict mailbox={} seq={}", box_id, slot.sequences.front());
        }
        box.reserved = false;
        slot.count = 0;
        slot.finished_at = done.completed_at;
        --in_flight;
        if (options.profile) observe_slots(Clock::now());
    }

    void dispatch(std::size_t i, std::size_t target, std::size_t count) {
        const auto dispatch_started = profile_now();
        auto& slot = slots[i];
        auto& box = mailboxes[target];
        std::vector<uint64_t> misses;
        std::vector<DurablePublishEntry> entries;
        entries.reserve(count);
        for (std::size_t item = 0; item < count; ++item) {
            const auto seq = box.pending[item];
            slot.sequences[item] = seq;
            if (ready_cache.find(seq) == ready_cache.end()) misses.push_back(seq);
        }
        auto cold = misses.empty() ? std::vector<DurablePublishEntry>{} : journal.read_pending_sequences(misses);
        auto next = cold.begin();
        for (std::size_t item = 0; item < count; ++item) {
            const auto seq = slot.sequences[item];
            const auto cached = ready_cache.find(seq);
            LOG_SMTP_INFO("SMTP_DURABLE_PUBLISH_START seq={} source={}", seq,
                          cached != ready_cache.end() ? "memory" : "journal");
            if (cached != ready_cache.end()) entries.push_back({seq, cached->second});
            else {
                if (next == cold.end() || next->sequence != seq)
                    throw std::logic_error("SMTP durable spool missing indexed sequence");
                entries.push_back(std::move(*next++));
            }
            // Do not hand an unknown source or a changed record to the SQL
            // executor, including cold records re-read after recovery.
            if (options.routed)
                (void)decode_smtp_spool_record(entries.back().record, targets[target], storage_namespace, options.routed);
        }
        slot.target = target;
        slot.count = count;
        const auto attempt = ++slot.attempt;
        box.reserved = true;
        ++in_flight;
        if (batch_size) LOG_SMTP_INFO("SMTP_DURABLE_BATCH_START mailbox={} first={} count={} lane={}",
                                     targets[target].mailbox_id, slot.sequences.front(), count, i + 1);
        if (options.profile) {
            const auto now = Clock::now();
            observe_slots(now);
            ++profile.attempts;
            profile.rows += count;
            profile.cold_rows += misses.size();
            profile.dispatch_us += micros(now - dispatch_started);
            if (slot.finished_at != Clock::time_point{}) {
                ++profile.refills;
                profile.refill_us += micros(now - slot.finished_at);
                slot.finished_at = {};
            }
        }
        bool accepted = false;
        try {
            accepted = publish(targets[target], storage_namespace, std::move(entries),
                               [sink = std::weak_ptr<Inbox>(inbox), i, attempt, timed = options.profile](auto result) {
                const auto completed_at = timed ? Clock::now() : Clock::time_point{};
                if (auto events = sink.lock()) events->completed({i, attempt, result, completed_at});
            });
        } catch (...) {
            // A submission exception is required to mean no job was accepted.
        }
        if (!accepted) finish({i, attempt, {}});
    }

    Clock::time_point schedule() {
        auto wake = Clock::time_point::max();
        if (publication_held || journal_failed) return wake;
        if (hold == SmtpSpoolHold::before_publish && !mailboxes.front().pending.empty()) {
            publication_held = true;
            LOG_SMTP_INFO("SMTP_DURABLE_BLOCKED phase=before-publish seq={}", mailboxes.front().pending.front());
            return wake;
        }
        const auto limit = batch_size ? batch_size : 1;
        for (std::size_t i = 0; i < concurrency; ++i) {
            if (slots[i].count) continue;
            const auto now = Clock::now();
            for (std::size_t offset = 0; offset < mailboxes.size(); ++offset) {
                const auto target = (next_mailbox + offset) % mailboxes.size();
                auto& box = mailboxes[target];
                if (box.pending.empty() || box.reserved || box.conflict) continue;
                const auto earliest = eligible_at(box);
                if (earliest > now) {
                    wake = std::min(wake, earliest);
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lock(inbox->mutex);
                    if (inbox->stopping) return Clock::time_point::max();
                }
                dispatch(i, target, std::min(limit, box.pending.size()));
                if (!slots[i].count) wake = std::min(wake, box.retry_at);
                next_mailbox = (target + 1) % mailboxes.size();
                break;
            }
        }
        return in_flight == concurrency ? Clock::time_point::max() : wake;
    }

    void event_loop() {
        journal.reclaim_published_segments();
        update_journal_pressure();
        const auto append_limit = std::min(kBatchSize, options.journal.max_pending_records);
        if (options.profile) {
            profile_origin = profile_start = slot_observed = Clock::now();
            profile_epoch = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
            profile_at = profile_start + kProfilePeriod;
            observe_slots(profile_start);
        }
        for (;;) {
            refresh_space();
            if (options.profile) {
                const auto now = Clock::now();
                if (now >= profile_at) emit_profile(now);
            }
            // Bound a turn so incoming traffic cannot indefinitely defer a fsync
            // or vice versa. The owner alone touches journal and mailbox state.
            for (std::size_t i = 0; i < kBatchSize + kMaxSlots && staged_count < append_limit; ++i) {
                std::optional<Event> event;
                {
                    std::lock_guard<std::mutex> lock(inbox->mutex);
                    if (inbox->overflow) throw std::logic_error("SMTP durable spool completion capacity violated");
                    if (inbox->count) event.emplace(inbox->pop());
                }
                if (!event) break;
                if (auto* done = std::get_if<Done>(&*event)) finish(*done);
                else staged[staged_count++] = std::move(std::get<Job>(*event));
            }
            bool stopping;
            {
                std::lock_guard<std::mutex> lock(inbox->mutex);
                stopping = inbox->stopping;
            }
            auto append_at = staged_count ? staged.front().queued + kBatchWait : Clock::time_point::max();
            if (staged_count && (stopping || staged_count == append_limit || Clock::now() >= append_at)) {
                flush();
                append_at = Clock::time_point::max();
            }
            auto wake = std::min(append_at, stopping ? Clock::time_point::max() : schedule());
            if (!stopping) wake = std::min({wake, space_at, profile_at});
            std::unique_lock<std::mutex> lock(inbox->mutex);
            if (inbox->stopping && inbox->jobs == 0 && in_flight == 0) {
                inbox->closed = true;
                return;
            }
            const auto changed = [&] { return inbox->count || inbox->overflow || inbox->stopping != stopping; };
            if (wake == Clock::time_point::max()) inbox->cv.wait(lock, changed);
            else inbox->cv.wait_until(lock, wake, changed);
        }
    }

    void run() {
        try {
            event_loop();
            return;
        } catch (const std::exception& e) {
            LOG_SMTP_ERROR("SMTP durable spool owner stopped: {}", e.what());
        } catch (...) {
            LOG_SMTP_ERROR("SMTP durable spool owner stopped");
        }
        {
            std::lock_guard<std::mutex> lock(inbox->mutex);
            inbox->closed = inbox->stopping = true;
        }
        // Accepted SQL can finish safely with owned inputs; its exact result is
        // replayable if this owner cannot checkpoint it.
        unknown_appends += staged_count;
        for (std::size_t i = 0; i < staged_count; ++i) answer(std::move(staged[i]), SmtpSpoolCompletion::unknown);
        while (inbox->count) {
            auto event = inbox->pop();
            if (auto* job = std::get_if<Job>(&event)) answer(std::move(*job), SmtpSpoolCompletion::rejected);
        }
    }

    const std::vector<SmtpSpoolTarget> targets;
    const std::string storage_namespace;
    const Submit publish;
    const SmtpSpoolHold hold;
    const std::size_t batch_size, concurrency;
    const SmtpSpoolOptions options;
    const std::filesystem::path journal_root;
    DurablePublishQueue journal;
    std::map<uint64_t, std::size_t> mailbox_indices;
    std::vector<Mailbox> mailboxes;
    std::array<Slot, kMaxSlots> slots{};
    std::size_t in_flight = 0, next_mailbox = 0;
    bool publication_held = false, journal_failed = false;
    uint64_t last_journal_bytes = 0, unknown_appends = 0;
    Clock::time_point space_at = Clock::time_point::max();

    ProfileWindow profile;
    uint64_t profile_epoch = 0;
    Clock::time_point profile_origin{}, profile_start{}, profile_at = Clock::time_point::max();
    Clock::time_point slot_observed{};
    std::size_t observed_busy = 0;
    std::optional<Clock::time_point> observed_eligible;

    std::shared_ptr<Inbox> inbox = std::make_shared<Inbox>();
    std::array<Job, kBatchSize> staged;
    std::size_t staged_count = 0;
    std::vector<DurablePublishRecord> records;
    std::map<uint64_t, DurablePublishRecord> ready_cache;
    std::size_t ready_bytes = 0;
    std::mutex join_mutex;
    std::thread owner;
};

SmtpDurableSpool::SmtpDurableSpool(std::filesystem::path root, std::string storage_namespace,
                                   SmtpSpoolTarget target, Submit publish, SmtpSpoolHold hold, SmtpSpoolOptions options)
    : SmtpDurableSpool(std::move(root), std::move(storage_namespace),
                       std::vector<SmtpSpoolTarget>{std::move(target)}, std::move(publish), hold, 0, 1,
                       std::move(options)) {}

SmtpDurableSpool::SmtpDurableSpool(std::filesystem::path root, std::string storage_namespace,
                                   std::vector<SmtpSpoolTarget> targets, Submit publish, SmtpSpoolHold hold,
                                   std::size_t batch, std::size_t connections, SmtpSpoolOptions options)
    : impl_(std::make_unique<Impl>(root, std::move(storage_namespace), std::move(targets),
                                   std::move(publish), hold, batch, connections, std::move(options))) {
    impl_->start();
}

SmtpDurableSpool::~SmtpDurableSpool() = default;

bool SmtpDurableSpool::accepts_recipient(std::string_view address) const {
    return impl_->recipient_index(address) < impl_->targets.size();
}

bool SmtpDurableSpool::batched() const { return impl_->batch_size != 0; }

bool SmtpDurableSpool::allows_data(std::string_view recipient) const {
    return impl_->allows_data(recipient);
}

bool SmtpDurableSpool::submit(SmtpSpoolMail mail, std::string_view recipient, Complete complete) {
    if (impl_->options.routed) {
        // Callers still own the body on synchronous rejection. Never stage an
        // unknown source, a non-final key, or another mail's locator.
        if (!accepts_smtp_spool_locator(mail.body_locator, mail.mail_id, impl_->options.routed)) return false;
    } else if (!storage::is_local_segment_key(mail.body_locator) ||
               storage::is_pending_local_segment_key(mail.body_locator)) {
        return false;
    }
    return impl_->submit(std::move(mail), recipient, std::move(complete));
}

void SmtpDurableSpool::shutdown() {
    impl_->shutdown();
}

} // namespace mail_system::persist_storage
