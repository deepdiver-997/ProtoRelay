#include "mail_system/back/persist_storage/inbound_durable_spool.h"
#include "test_temp_dir.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using namespace mail_system::persist_storage;
using namespace mail_system::repository;

constexpr char kUuid[] = "0123456789abcdef0123456789abcdef";
constexpr char kNamespace[] = "isolated-test-database/source";
const std::vector<std::string> kDomain{"stage.example"};
constexpr char kBodyBytes[] = "fixture body data must not be journaled";
constexpr char kAttachmentContent[] = "fixture attachment payload must not be journaled";
constexpr auto kTimeout = 10s;

void require(bool condition, const char* explanation) {
    if (!condition) throw std::runtime_error(explanation);
}

[[noreturn]] void io_error(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

class Fd {
public:
    Fd(int value, const char* what) : value_(value) { if (value_ < 0) io_error(what); }
    ~Fd() { ::close(value_); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int get() const { return value_; }
private:
    int value_;
};

int sync_file(int fd) {
    int result;
    do { result = ::fsync(fd); } while (result < 0 && errno == EINTR);
    return result;
}

void write_all(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        const auto written = ::write(fd, bytes.data(), bytes.size());
        if (written < 0 && errno == EINTR) continue;
        if (written < 0) io_error("write fixture bytes");
        require(written != 0, "fixture write made no progress");
        bytes.remove_prefix(static_cast<std::size_t>(written));
    }
}

void write_immutable(const fs::path& path, std::string_view content) {
    const Fd file(::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600), "create private fixture file");
    write_all(file.get(), content);
    if (sync_file(file.get()) < 0) io_error("sync private fixture file");
    const Fd dir(::open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC), "open private fixture directory");
    if (sync_file(dir.get()) < 0) io_error("sync private fixture directory");
}

std::string read_all(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    require(input.is_open(), "could not read private fixture file");
    std::string result((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    require(!input.bad(), "error reading private fixture file");
    return result;
}

class Pipe {
public:
    Pipe() { if (::pipe(ends_) != 0) io_error("create fixture pipe"); }
    ~Pipe() { close_reader(); close_writer(); }
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;
    int reader() const { return ends_[0]; }
    int writer() const { return ends_[1]; }
    void close_reader() { if (ends_[0] >= 0) ::close(std::exchange(ends_[0], -1)); }
    void close_writer() { if (ends_[1] >= 0) ::close(std::exchange(ends_[1], -1)); }
private:
    int ends_[2];
};

class OwnedChild {
public:
    explicit OwnedChild(pid_t pid) : pid_(pid) { require(pid_ > 0, "fixture child PID must be positive"); }
    ~OwnedChild() {
        if (pid_ <= 0) return;
        (void)::kill(pid_, SIGKILL);
        int status;
        while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
    }
    OwnedChild(const OwnedChild&) = delete;
    OwnedChild& operator=(const OwnedChild&) = delete;
    void kill_at_checkpoint() {
        if (::kill(pid_, SIGKILL) != 0) io_error("kill owned fixture child at checkpoint");
        int status;
        pid_t result;
        do { result = ::waitpid(pid_, &status, 0); } while (result < 0 && errno == EINTR);
        if (result < 0) io_error("reap owned fixture child");
        require(result == std::exchange(pid_, -1) && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
                "fixture child did not die by the expected SIGKILL");
    }
private:
    pid_t pid_;
};

char read_event(int fd, std::chrono::steady_clock::time_point deadline) {
    for (;;) {
        const auto left = deadline - std::chrono::steady_clock::now();
        require(left > 0ms, "timed out waiting for child ACK/checkpoint barrier");
        pollfd event{fd, POLLIN, 0};
        const auto ms = std::chrono::ceil<std::chrono::milliseconds>(left).count();
        const int ready = ::poll(&event, 1, static_cast<int>(ms));
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) io_error("poll fixture child");
        require(ready != 0, "timed out waiting for child ACK/checkpoint barrier");
        char result = 0;
        const auto count = ::read(fd, &result, 1);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) io_error("read fixture child event");
        require(count == 1, "fixture child closed its event pipe before reaching the barrier");
        return result;
    }
}

template <class T>
T await(std::future<T> result, const char* why) {
    require(result.wait_for(kTimeout) == std::future_status::ready, why);
    return result.get();
}

class FixtureRepository final : public IPersistenceRepository {
public:
    using Dispatch = std::function<void(PersistenceRequest, Complete)>;
    explicit FixtureRepository(Dispatch dispatch) : dispatch_(std::move(dispatch)) {}
    void persist_async(PersistenceRequest request, Complete complete) override {
        try { dispatch_(std::move(request), std::move(complete)); }
        catch (const std::exception& error) {
            std::fprintf(stderr, "inbound spool fixture repository: %s\n", error.what());
            throw;
        }
    }
    std::vector<RecipientPersistenceResult> persist_recipient_copies(const PersistenceRequest&, int) override {
        throw std::logic_error("inbound spool must not persist independent recipient copies");
    }
    PersistenceEraseResult erase_metadata(const PersistenceEraseRequest&) override {
        throw std::logic_error("inbound spool must not erase repository metadata");
    }
private:
    Dispatch dispatch_;
};

std::vector<InboundSpoolTarget> targets() {
    return {{"z@stage.example", 12, 31, 41}, {"a@stage.example", 13, 32, 42}};
}

std::shared_ptr<const ::mail> message(const fs::path& body) {
    auto mail = std::make_shared<::mail>();
    mail->id = 71;
    mail->ids = {82, 81};
    mail->from = "sender@outside.example";
    mail->to = {"z@stage.example", "a@stage.example"};
    mail->source_message_id = "<receipt-window@outside.example>";
    mail->subject = "spooled test message";
    mail->header = "X-Fixture: immutable\r\n";
    mail->send_time = 1760000000;
    mail->box_id = 1;
    mail->status = 1;
    mail->mail_over = true;
    mail->body_path = body.string();
    mail->body = kBodyBytes; // The test deliberately supplies an incidental raw copy.
    ::attachment item{};
    item.filename = "test.txt";
    item.filepath = "stored-with-body";
    item.file_size = 123;
    item.mime_type = "text/plain";
    item.upload_time = 1760000001;
    item.content = kAttachmentContent;
    mail->attachments.push_back(std::move(item));
    return mail;
}

std::string receipt_key(const PersistenceRequest& request, const fs::path& body) {
    require(request.message && request.inbound_spool, "expected inbound spool replay request");
    const auto& m = *request.message;
    const auto& r = *request.inbound_spool;
    require(r.journal_uuid == kUuid && r.sequence == 1 && m.id == 71, "unexpected receipt identity");
    require(r.record_digest.size() == 64 && r.record_digest.find_first_not_of("0123456789abcdef") == std::string::npos,
            "receipt digest is not lowercase SHA-256 hex");
    require(m.ids == std::vector<std::size_t>({82, 81}) && m.to == std::vector<std::string>({"z@stage.example", "a@stage.example"}) &&
            r.targets.size() == 2 && m.to[0] == r.targets[0].address && m.to[1] == r.targets[1].address &&
            r.targets[0].user_id == 12 && r.targets[0].mailbox_id == 31 && r.targets[0].uidvalidity == 41 &&
            r.targets[1].user_id == 13 && r.targets[1].mailbox_id == 32 && r.targets[1].uidvalidity == 42,
            "ordered RCPT IDs or pinned targets changed");
    require(m.body_path == body.string() && m.body.empty() && m.source_message_id == "<receipt-window@outside.example>" &&
            m.subject == "spooled test message" && m.header == "X-Fixture: immutable\r\n", "message metadata changed");
    require(m.attachments.size() == 1 && m.attachments[0].filename == "test.txt" &&
            m.attachments[0].filepath == "stored-with-body" && m.attachments[0].file_size == 123 &&
            m.attachments[0].mime_type == "text/plain" && m.attachments[0].upload_time == 1760000001 &&
            m.attachments[0].content.empty(), "normal attachment metadata changed or payload was journaled");
    return r.journal_uuid + '\n' + std::to_string(r.sequence) + '\n' + std::to_string(m.id) + '\n' + r.record_digest + '\n';
}

PersistenceResult committed(bool replayed) {
    PersistenceResult result;
    result.inbound_spool = InboundSpoolDisposition::committed;
    result.disposition = PersistenceDisposition::committed;
    result.transaction = PersistenceTransaction::committed;
    result.spool_replayed = replayed;
    return result;
}

void checkpoint_replays_immutable_receipt_after_sigkill() {
    const test_support::TestTempRoot temp;
    const auto spool_root = temp.path() / "spool";
    const auto body = temp.path() / "message.eml";
    const auto receipt_file = temp.path() / "immutable-fake-receipt";
    require(fs::create_directory(spool_root), "could not create private spool root");
    write_immutable(spool_root / ".protorelay-inbound-spool-id", kUuid);
    write_immutable(body, kBodyBytes);

    Pipe events, gate;
    // Fork before constructing any spool or starting any worker in this test binary.
    const pid_t pid = ::fork();
    if (pid < 0) io_error("fork private inbound spool fixture");
    if (pid == 0) {
        events.close_reader();
        gate.close_writer();
        try {
            std::atomic<bool> receipt_returned{false};
            const auto repo = std::make_shared<FixtureRepository>([&](PersistenceRequest request, IPersistenceRepository::Complete complete) {
                const auto key = receipt_key(request, body);
                require(request.inbound_spool->verify_body(), "fixture body unavailable before first publication");
                // This file is a durable fake repository receipt, not a MySQL COMMIT.
                write_immutable(receipt_file, key);
                complete(committed(false));
                receipt_returned = true;
            });
            const DurablePublishIo io{[&](int fd, DurablePublishSync point) {
                if (point == DurablePublishSync::state_file && receipt_returned.load()) {
                    // This is the checkpoint state temp file, not the earlier
                    // append state. Block before its fsync, rename and dir sync.
                    write_all(events.writer(), "C");
                    char release = 0;
                    while (::read(gate.reader(), &release, 1) < 0 && errno == EINTR) {}
                    throw std::runtime_error("checkpoint gate was released instead of killing the fixture child");
                }
                return sync_file(fd);
            }};
            InboundDurableSpool spool(spool_root, kUuid, kNamespace, kDomain, repo,
                [&](const std::string& key, uint64_t id) { return key == body.string() && id == 71 && read_all(body) == kBodyBytes; }, {}, io);
            require(spool.try_stage(message(body), targets(), [&](bool durable) {
                write_all(events.writer(), durable ? "A" : "F");
            }), "fixture spool did not admit the record");
            for (;;) ::pause(); // The parent kills this process only after both markers.
        } catch (const std::exception& error) {
            std::fprintf(stderr, "inbound spool fixture child: %s\n", error.what());
            ::_exit(2);
        }
    }
    OwnedChild child(pid);
    events.close_writer();
    gate.close_reader();
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    const char first = read_event(events.reader(), deadline);
    require(first == 'A' || first == 'C', "fixture append failed before the checkpoint barrier");
    const char second = read_event(events.reader(), deadline);
    require((first == 'A' && second == 'C') || (first == 'C' && second == 'A'),
            "did not observe durable ACK and post-receipt pre-checkpoint barrier");
    child.kill_at_checkpoint();
    require(read_all(body) == kBodyBytes, "spool-owned body was not preserved across process death");
    {
        DurablePublishQueue journal(spool_root);
        const auto state = journal.status();
        require(state.written_through == 1 && state.published_through == 0, "checkpoint advanced before process death");
        const auto pending = journal.read_pending(1, 2 * 1024 * 1024);
        require(pending.size() == 1 && pending.front().sequence == 1 &&
                pending.front().record.metadata.find(kBodyBytes) == std::string::npos &&
                pending.front().record.metadata.find(kAttachmentContent) == std::string::npos, "wrong pending record or raw body bytes in journal");
    }

    // Remove only this test's private body to exercise receipt-first recovery.
    require(fs::remove(body), "could not remove private fixture body");
    const auto saved_receipt = read_all(receipt_file);
    std::atomic<unsigned> receipts_seen{0}, body_checks{0};
    std::atomic<bool> receipt_returned{false}, signalled_checkpoint{false};
    std::promise<void> checkpoint_synced;
    const auto repo = std::make_shared<FixtureRepository>([&](PersistenceRequest request, IPersistenceRepository::Complete complete) {
        require(read_all(receipt_file) == receipt_key(request, body), "restart could not match the original immutable receipt");
        ++receipts_seen;
        complete(committed(true)); // No body verification or second fake write after an exact match.
        receipt_returned = true;
    });
    const DurablePublishIo io{[&](int fd, DurablePublishSync point) {
        const int result = sync_file(fd);
        if (result == 0 && point == DurablePublishSync::directory && receipt_returned.load() && !signalled_checkpoint.exchange(true))
            checkpoint_synced.set_value();
        return result;
    }};
    InboundDurableSpool reopened(spool_root, kUuid, kNamespace, kDomain, repo,
        [&](const std::string&, uint64_t) { ++body_checks; return fs::exists(body); }, {}, io);
    await(checkpoint_synced.get_future(), "restart did not sync the receipt-confirmed checkpoint");
    const auto status = reopened.shutdown(); // Join after the scoped checkpoint signal.
    require(status.stopped && status.drained && !status.blocked && status.written_through == 1 &&
            status.published_through == 1 && status.published == 1 && status.replayed == 1, "restart did not drain at exactly the matched receipt");
    require(receipts_seen == 1 && body_checks == 0 && read_all(receipt_file) == saved_receipt,
            "receipt replay verified a body, rewrote the fixture receipt, or published more than once");
    DurablePublishQueue journal(spool_root);
    require(journal.status().published_through == 1 && journal.read_pending(1, 2 * 1024 * 1024).empty(),
            "receipt-confirmed checkpoint did not survive reopen");
}

void relay_envelope_survives_restart() {
    const test_support::TestTempRoot temp;
    const auto spool_root = temp.path() / "spool";
    const auto body = temp.path() / "message.eml";
    require(fs::create_directory(spool_root), "could not create private relay spool root");
    write_immutable(spool_root / ".protorelay-inbound-spool-id", kUuid);
    write_immutable(body, kBodyBytes);
    auto relay = std::make_shared<::mail>(*message(body));
    relay->from.clear(); // Valid bounce reverse path; do not derive it from From:.
    relay->to = {"first@destination.test", "second@origin.test"};
    const InboundSpoolEnvelope envelope{InboundSpoolPublication::relay, {}, relay->to, 17};
    const auto verify = [&](const std::string& key, uint64_t id) { return key == body.string() && id == 71; };
    std::promise<bool> durable;
    {
        const auto retry = std::make_shared<FixtureRepository>([](PersistenceRequest, IPersistenceRepository::Complete done) {
            PersistenceResult result;
            result.inbound_spool = InboundSpoolDisposition::retry;
            done(std::move(result));
        });
        InboundDurableSpool spool(spool_root, kUuid, kNamespace, kDomain, retry, verify);
        auto invalid = envelope;
        invalid.relay_recipients[1] = "incomplete";
        const auto ack = [&](bool value) { durable.set_value(value); };
        require(!spool.try_stage_envelope(relay, invalid, ack), "mismatched relay partition was admitted");
        require(spool.try_stage_envelope(relay, envelope, ack), "valid relay envelope refused");
        require(await(durable.get_future(), "relay record did not return an ACK") &&
                spool.shutdown().published_through == 0, "relay ACK depended on the repository");
    }
    {
        DurablePublishQueue journal(spool_root);
        const auto pending = journal.read_pending(1, 2 * 1024 * 1024);
        require(pending.size() == 1 && pending[0].record.metadata_version == 2 &&
                pending[0].record.metadata.find(kBodyBytes) == std::string::npos,
                "versioned relay journal must not contain MIME bytes");
    }
    std::promise<void> checkpoint;
    std::atomic<bool> receipt_returned{false}, checkpoint_signalled{false};
    const auto publish = std::make_shared<FixtureRepository>([&](PersistenceRequest request, IPersistenceRepository::Complete done) {
        const auto& record = *request.inbound_spool;
        require(record.publication == InboundSpoolPublication::relay && record.targets.empty() &&
                record.relay_recipients == envelope.relay_recipients && record.sequence == 1 &&
                request.options.max_attempts == 17 && request.message->from.empty() &&
                request.message->to == relay->to && request.message->ids == relay->ids &&
                request.message->id == relay->id && record.verify_body(), "relay replay changed the accepted envelope");
        done(committed(false));
        receipt_returned = true;
    });
    const DurablePublishIo io{[&](int fd, DurablePublishSync point) {
        const int result = sync_file(fd);
        if (result == 0 && point == DurablePublishSync::directory && receipt_returned.load() && !checkpoint_signalled.exchange(true))
            checkpoint.set_value();
        return result;
    }};
    InboundDurableSpool reopened(spool_root, kUuid, kNamespace, kDomain, publish, verify, {}, io);
    await(checkpoint.get_future(), "relay receipt did not advance the checkpoint");
    require(reopened.shutdown().published_through == 1, "relay checkpoint lost after restart");
}

void failed_append_does_not_acknowledge() {
    const test_support::TestTempRoot temp;
    const auto spool_root = temp.path() / "spool";
    const auto body = temp.path() / "message.eml";
    require(fs::create_directory(spool_root), "could not create private spool root");
    write_immutable(spool_root / ".protorelay-inbound-spool-id", kUuid);
    write_immutable(body, kBodyBytes);
    std::promise<bool> completion;
    std::atomic<unsigned> writes{0};
    const auto repo = std::make_shared<FixtureRepository>([&](PersistenceRequest, IPersistenceRepository::Complete complete) {
        ++writes;
        complete(committed(false));
    });
    const DurablePublishIo io{[](int fd, DurablePublishSync point) {
        if (point == DurablePublishSync::segment) { errno = EIO; return -1; }
        return sync_file(fd);
    }};
    InboundDurableSpool spool(spool_root, kUuid, kNamespace, kDomain, repo,
        [](const std::string&, uint64_t) { return true; }, {}, io);
    require(spool.try_stage(message(body), targets(), [&](bool durable) { completion.set_value(durable); }),
            "failed-append fixture was not admitted");
    require(!await(completion.get_future(), "failed append did not invoke completion"), "failed append acknowledged durability");
    require(!spool.can_admit(), "uncertain append did not block admission");
    const auto status = spool.shutdown();
    require(status.blocked && status.unconfirmed == 1 && status.durable == 0 && !status.drained && writes == 0,
            "uncertain append was treated as acknowledged or sent to the repository");
    require(read_all(body) == kBodyBytes, "uncertain append removed the spool-owned body");
}

void capacity_rejection_has_no_completion() {
    const test_support::TestTempRoot temp;
    const auto spool_root = temp.path() / "spool";
    const auto body = temp.path() / "message.eml";
    require(fs::create_directory(spool_root), "could not create private spool root");
    write_immutable(spool_root / ".protorelay-inbound-spool-id", kUuid);
    write_immutable(body, kBodyBytes);
    std::promise<bool> first;
    std::atomic<unsigned> rejected_completions{0};
    const auto repo = std::make_shared<FixtureRepository>([](PersistenceRequest, IPersistenceRepository::Complete complete) {
        PersistenceResult result;
        result.inbound_spool = InboundSpoolDisposition::retry; // Keep the only journal slot occupied.
        complete(std::move(result));
    });
    DurablePublishQueueOptions limits;
    limits.max_pending_records = 1;
    InboundDurableSpool spool(spool_root, kUuid, kNamespace, kDomain, repo,
        [](const std::string&, uint64_t) { return true; }, limits);
    require(spool.try_stage(message(body), targets(), [&](bool durable) { first.set_value(durable); }), "first record not admitted");
    require(await(first.get_future(), "first record did not become durable"), "first record not acknowledged");
    require(!spool.can_admit(), "pre-DATA advisory did not reflect a full journal");
    require(!spool.try_stage(message(body), targets(), [&](bool) { ++rejected_completions; }), "second record admitted at the journal limit");
    const auto status = spool.shutdown();
    require(rejected_completions == 0 && status.admitted == 1 && status.written_through == 1 &&
            status.published_through == 0 && !status.drained && !status.blocked, "capacity rejection acknowledged or changed journal ownership");
}
} // namespace

int main() {
    try {
        checkpoint_replays_immutable_receipt_after_sigkill();
        relay_envelope_survives_restart();
        failed_append_does_not_acknowledge();
        capacity_rejection_has_no_completion();
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "inbound_durable_spool_test: %s\n", error.what());
        return 1;
    }
}
